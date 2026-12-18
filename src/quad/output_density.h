// Output density: the composed eyes at the focus views' density, not the runtime's native eye size. Composed at native
// size, a focus density above 100% was averaged back down before the runtime's lens pass (antialiasing, no detail);
// composed larger, the runtime resamples the focus texels itself, as mbucchia's Quad-Views-Foveated does
// (recommended x focus multiplier, capped by the runtime's largest image). The periphery keeps its own size against
// the native eye: it is only resampled into the larger output. Pure math; the layer holds the state (OutputDensity).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace simqvfr {

// The step the output's scale moves in (of the native eye), and how far the wanted scale must be from the current
// one to move it (no flicker from a density that sits between two steps).
inline constexpr double kOutputDensityStep = 0.05;
inline constexpr double kOutputDensityHold = 0.75 * kOutputDensityStep;
// A grown output chain: its scale rounded up to this, so a few steps up the menu don't each make a new chain.
inline constexpr double kOutputChainStep = 0.25;

// The focus views' texels per native output pixel, across: `focusTexels` over the focus box's tangent width, against
// the native eye's `nativeW` pixels over the eye's whole (uncropped) tangent width. 1 when anything is unknown.
inline double output_density_wanted(double focusTexels, double focusTanWidth, double nativeW, double eyeTanWidth) {
    if (!(focusTexels > 0) || !(focusTanWidth > 0) || !(nativeW > 0) || !(eyeTanWidth > 0))
        return 1;
    return (focusTexels / focusTanWidth) / (nativeW / eyeTanWidth);
}

// The largest image a D3D11 or D3D12 texture can be across or down (D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION): the
// output chain's limit too where the runtime says none.
inline constexpr uint32_t kOutputImageMax = 16384;

// The largest image across: the runtime's (0: unknown) within the texture limit.
inline uint32_t output_image_max(uint32_t max) { return std::min(max ? max : kOutputImageMax, kOutputImageMax); }

// The largest output eye, in pixels across: the output chain holds both eyes side by side (session.cpp,
// views4_d3d11.cpp: 2 x the eye wide), so half the runtime's largest image width (0: unknown, then the texture limit).
// `slices`: each eye a slice of its own in a two-slice chain (output_eyes_in_slices), so the whole width.
inline uint32_t output_eye_max_width(uint32_t maxW, bool slices = false) {
    return output_image_max(maxW) / (slices ? 1 : 2);
}
inline uint32_t output_eye_max_height(uint32_t maxH) { return output_image_max(maxH); }

// Whether the output's eyes go into two slices of an array chain instead of side by side: when two native eyes don't
// fit across the runtime's largest image. Varjo's is the native eye's own width (4148 for a 4148 eye), so side by side
// each eye got half the native width and the headset showed it stretched (a Varjo report: jaggy, low
// resolution). Elsewhere (SteamVR, Pimax, WMR: room for two) the chain stays side by side, as before.
inline bool output_eyes_in_slices(uint32_t nativeW, uint32_t maxW) {
    return nativeW && 2ull * nativeW > output_image_max(maxW);
}

// The largest scale of the native eye: the output chain's largest eye (output_eye_max_width: half the runtime's
// largest image across, both eyes side by side; earlier the whole width, and above ~158% of a 5190 px eye
// the chain came out wider than a texture can be and the right eye was broken; the whole width again with `slices`)
// and [quad] output_density_max (percent; 100 = native, as before this). At least 1.
inline double output_density_cap(uint32_t nativeW, uint32_t nativeH, uint32_t maxW, uint32_t maxH, int maxPercent,
                                 bool slices = false) {
    double cap = std::max(1.0, maxPercent / 100.0);
    if (nativeW)
        cap = std::min(cap, static_cast<double>(output_eye_max_width(maxW, slices)) / nativeW);
    if (nativeH)
        cap = std::min(cap, static_cast<double>(output_eye_max_height(maxH)) / nativeH);
    return std::max(1.0, cap);
}

// wmr fixed output only (quad/fixed_output.h): maxImageRectWidth/Height taken as OpenXR defines them, a limit per
// projection view, the side-by-side pair within the runtime's largest swapchain image (`maxSwap`, 0: unknown). The
// functions above halve the per-view maximum, which cut the G2's eyes below the recommended size (shown black); every
// other runtime keeps them unchanged (recon: layer/wmr-output-size).
inline uint32_t output_view_eye_max_width(uint32_t maxRectW, uint32_t maxSwapW, bool slices = false) {
    const uint32_t view = std::min(output_image_max(maxRectW), output_image_max(maxSwapW));
    return slices ? view : std::min(view, output_image_max(maxSwapW) / 2);
}
inline uint32_t output_view_eye_max_height(uint32_t maxRectH, uint32_t maxSwapH) {
    return std::min(output_image_max(maxRectH), output_image_max(maxSwapH));
}

// The largest width a game is offered per view (session.cpp, eye_scale / views4; 0: the runtime gave none): the
// runtime's largest image rect, halved for a double-wide swapchain (`pair`, ACE: two views per image); with `perView`
// (wmr fixed output) the output_view_eye_max_* limits instead.
inline uint32_t output_offer_max_width(uint32_t maxRectW, uint32_t maxSwapW, bool pair, bool perView) {
    if (!perView) return maxRectW / (pair ? 2 : 1);
    return pair ? output_view_eye_max_width(maxRectW, maxSwapW) : output_view_eye_max_height(maxRectW, maxSwapW);
}
inline uint32_t output_offer_max_height(uint32_t maxRectH, uint32_t maxSwapH, bool perView) {
    return perView ? output_view_eye_max_height(maxRectH, maxSwapH) : maxRectH;
}

// A size offered the game per view (session.cpp): width x height in pixels.
struct OfferSize {
    uint32_t w = 0, h = 0;
};

// Both stereo eyes offered one size: the larger of the two views' sizes (each already scaled and clamped) on each axis,
// within the smaller of their maxima so both stay equal. A headset with an uneven IPD (Pimax) recommends eyes of
// different widths, and the game paths take one view size from view 0 (LMU crashed at session start). FOVs stay per eye.
inline OfferSize offer_common_size(OfferSize a, OfferSize b, OfferSize maxA, OfferSize maxB) {
    return {std::min(std::max(a.w, b.w), std::min(maxA.w, maxB.w)),
            std::min(std::max(a.h, b.h), std::min(maxA.h, maxB.h))};
}

// A view's largest image rect as an offer_common_size limit: 0 (the runtime names none) is no limit.
inline OfferSize offer_rect_limit(uint32_t maxRectW, uint32_t maxRectH) {
    return {maxRectW ? maxRectW : UINT32_MAX, maxRectH ? maxRectH : UINT32_MAX};
}

// The offered quad views composer's eye (offered_quad.cpp): the native eye, both side by side in its chain, so each at
// most half the runtime's largest image rect (0: no limit); with `perView` (wmr fixed output) output_view_eye_max_*.
inline uint32_t output_composer_eye_width(uint32_t nativeW, uint32_t maxRectW, uint32_t maxSwapW, bool perView) {
    if (perView) return std::min(nativeW, output_view_eye_max_width(maxRectW, maxSwapW));
    return maxRectW ? std::min(nativeW, maxRectW / 2) : nativeW;
}
inline uint32_t output_composer_eye_height(uint32_t nativeH, uint32_t maxRectH, uint32_t maxSwapH, bool perView) {
    if (perView) return std::min(nativeH, output_view_eye_max_height(maxRectH, maxSwapH));
    return maxRectH ? std::min(nativeH, maxRectH) : nativeH;
}

// The next frame's scale: the wanted one in steps, within [1, cap]; the current one kept while the wanted one stays
// within kOutputDensityHold of it.
inline double output_density_next(double wanted, double current, double cap) {
    cap = std::max(1.0, cap);
    if (current >= 1 && current <= cap && std::abs(wanted - current) < kOutputDensityHold)
        return current;
    return std::clamp(std::round(wanted / kOutputDensityStep) * kOutputDensityStep, 1.0, cap);
}

// The scale a chain is made at for `scale`: rounded up to kOutputChainStep, within [1, cap].
inline double output_chain_scale(double scale, double cap) {
    cap = std::max(1.0, cap);
    return std::clamp(std::ceil(scale / kOutputChainStep - 1e-9) * kOutputChainStep, 1.0, cap);
}

// The largest output scale whose chain fits the video memory left: a chain of `images` images of a double-wide eye at
// `scale` x (`nativeW` x `nativeH`), 4 bytes a pixel, counted twice (the runtime's copy of what it is handed), within
// `headroom` bytes less `reserve` (the game's own growth, a focus view made again). In kOutputDensityStep steps, at least
// 1 (the native chain is made whatever is left); `scale` itself when it fits. a 5190 px eye at 158% (a
// 1.2 GB chain) beside ACC at 11.5 of 12.75 GB stopped the game for 30 s at its first composition.
inline double output_vram_scale(double scale, uint32_t nativeW, uint32_t nativeH, uint32_t images, double headroom,
                                double reserve) {
    if (!(scale > 1) || !nativeW || !nativeH || !images)
        return std::max(1.0, scale);
    const double perScale2 = 2.0 * 4.0 * 2.0 * nativeW * nativeH * images;  // bytes at scale 1, both copies
    const double room = headroom - reserve;
    if (perScale2 * scale * scale <= room)
        return scale;
    const double fit = room > 0 ? std::sqrt(room / perScale2) : 1.0;
    return std::clamp(std::floor(fit / kOutputDensityStep + 1e-9) * kOutputDensityStep, 1.0, scale);
}

// `native` pixels at `scale`, times `share` (the FOV crop's kept share), within [1, limit] (the chain's eye; 0: none).
inline int32_t output_density_pixels(uint32_t native, double scale, double share, uint32_t limit) {
    long n = std::lround(native * scale * share);
    if (limit)
        n = std::min<long>(n, static_cast<long>(limit));
    return static_cast<int32_t>(std::max<long>(n, 1));
}

// The output chain views4_output_chain makes: `density` the launch focus density, `target` the scale wanted so far,
// `vramCap` the video memory's cap (below 1: none), `slicesAllowed` the D3D11 chain (an array of two slices).
// `fixedNative` (wmr fixed output): the cap at the native eye; the eye itself is then fixed_output_chain's.
struct OutputChainSize {
    double cap = 1, want = 1, chainScale = 1;
    uint32_t eyeW = 0, eyeH = 0;
    uint32_t eyeMaxW = 0, eyeMaxH = 0;  // the cap per eye the eye was cut to
    bool slices = false;
};
inline OutputChainSize output_chain_size(uint32_t nativeW, uint32_t nativeH, uint32_t maxW, uint32_t maxH,
                                         int maxPercent, double vramCap, double density, double target,
                                         bool slicesAllowed, bool fixedNative = false) {
    OutputChainSize s;
    s.slices = slicesAllowed && output_eyes_in_slices(nativeW, maxW);
    s.cap = output_density_cap(nativeW, nativeH, maxW, maxH, maxPercent, s.slices);
    if (vramCap >= 1) s.cap = std::min(s.cap, vramCap);
    if (fixedNative) s.cap = 1;
    s.want = std::clamp(std::max(density, target), 1.0, s.cap);
    s.chainScale = output_chain_scale(s.want, s.cap);
    // Both eyes side by side in the chain: each at most half its largest width; in slices, the whole width.
    s.eyeMaxW = output_eye_max_width(maxW, s.slices);
    s.eyeMaxH = output_eye_max_height(maxH);
    s.eyeW = std::min(static_cast<uint32_t>(output_density_pixels(nativeW, s.chainScale, 1, 0)), s.eyeMaxW);
    s.eyeH = std::min(static_cast<uint32_t>(output_density_pixels(nativeH, s.chainScale, 1, 0)), s.eyeMaxH);
    return s;
}

}  // namespace simqvfr
