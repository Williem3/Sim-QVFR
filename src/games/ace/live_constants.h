// AC Evo's constants under live eyes (the core's set_live_constants): which of ACE 0.10's shaders read the launch eye
// size from a constant buffer, and what the live region makes of it. Shaders by the FNV-1a hash of their bytecode (the
// core's logs print it); rows and fields from each shader's reflection (build 27449094). The focus views keep ACE's
// values. A pass that needs more than a value scaled holds the launch size (HOLD) until it is served.
// (recon: ace/four-views-live-periphery-passes)
#pragma once

#include <cstddef>
#include <cstdint>

namespace ace {

struct LiveConstRule {
    uint32_t stage;   // 1 VS, 2 PS, 4 CS
    uint64_t shader;  // 0: every pixel shader binding b1 space0 (renderPassData, 2048 bytes, in all 272 that do)
    uint32_t reg;     // (space 0 for all of ACE's)
    uint32_t rows;    // the cbuffer's size in rows
    uint32_t row;
    uint32_t components;  // bit 0 x .. bit 3 w
    uint32_t op;          // 0 keep, 1 x fx, 2 x fy, 3 / fx, 4 / fy, 5 x fx x fy, 6 hold
    uint32_t type;        // 0 float, 1 int, 2 uint, 3 float of whole pixels
    const char* pass;
};

inline constexpr uint32_t kRulePs = 2, kRuleCs = 4;
inline constexpr uint32_t kRuleKeep = 0, kRuleX = 1, kRuleY = 2, kRuleInvX = 3, kRuleInvY = 4, kRuleArea = 5,
                          kRuleHold = 6;
inline constexpr uint32_t kRuleF = 0, kRuleI = 1, kRuleU = 2, kRulePx = 3;

inline constexpr LiveConstRule kLiveConstRules[] = {
    // Scene pixel shaders: renderPassData screenOffset 98.xy, screenSizeDiv 98.zw (1 / size), eyeHalfWidthPixels 127.z.
    // jitter 99.xy (eye NDC) and globalMaterialMipBias 105.x kept: the eyes' upscaler at the live size takes the
    // jitter as it is in NDC (step 4).
    {kRulePs, 0, 1, 128, 98, 1, kRuleX, kRuleF, "scene: screenOffset.x"},
    {kRulePs, 0, 1, 128, 98, 2, kRuleY, kRuleF, "scene: screenOffset.y"},
    {kRulePs, 0, 1, 128, 98, 4, kRuleInvX, kRuleF, "scene: screenSizeDiv.x"},
    {kRulePs, 0, 1, 128, 98, 8, kRuleInvY, kRuleF, "scene: screenSizeDiv.y"},
    {kRulePs, 0, 1, 128, 127, 4, kRuleX, kRuleF, "scene: eyeHalfWidthPixels"},
    // tileFrustums: cBuffer rcpResolution 4.xy (root constants 16-17 or a CBV: the root signature says).
    {kRuleCs, 0x9727e7181ec4691cull, 0, 5, 4, 1, kRuleInvX, kRuleF, "tileFrustums: rcpResolution.x"},
    {kRuleCs, 0x9727e7181ec4691cull, 0, 5, 4, 2, kRuleInvY, kRuleF, "tileFrustums: rcpResolution.y"},
    // tiledCulling: cBuffer dimension 13.xy, pixelOffset 13.zw (int2 each).
    {kRuleCs, 0x7c205c232181d3c1ull, 0, 15, 13, 1 | 4, kRuleX, kRuleI, "tiledCulling: dimension.x, pixelOffset.x"},
    {kRuleCs, 0x7c205c232181d3c1ull, 0, 15, 13, 2 | 8, kRuleY, kRuleI, "tiledCulling: dimension.y, pixelOffset.y"},
    // VelocityAndDepthPacking (per eye): rcpRes 12.xy, resolution 15.yz (int2), pixelOffset 17.xy, uvScaleAndOffset 18.
    {kRuleCs, 0xd830c5ebb94c031eull, 0, 20, 12, 1, kRuleInvX, kRuleF, "packing: rcpRes.x"},
    {kRuleCs, 0xd830c5ebb94c031eull, 0, 20, 12, 2, kRuleInvY, kRuleF, "packing: rcpRes.y"},
    {kRuleCs, 0xd830c5ebb94c031eull, 0, 20, 15, 2, kRuleX, kRuleI, "packing: resolution.x"},
    {kRuleCs, 0xd830c5ebb94c031eull, 0, 20, 15, 4, kRuleY, kRuleI, "packing: resolution.y"},
    {kRuleCs, 0xd830c5ebb94c031eull, 0, 20, 17, 1, kRuleX, kRulePx, "packing: pixelOffset.x"},
    {kRuleCs, 0xd830c5ebb94c031eull, 0, 20, 17, 2, kRuleY, kRulePx, "packing: pixelOffset.y"},
    {kRuleCs, 0xd830c5ebb94c031eull, 0, 20, 18, 1 | 4, kRuleX, kRuleF, "packing: uvScaleAndOffset.xz"},
    {kRuleCs, 0xd830c5ebb94c031eull, 0, 20, 18, 2 | 8, kRuleY, kRuleF, "packing: uvScaleAndOffset.yw"},
    // histogram: LuminanceHistogramBuffer resolution 0.zw (uint2). Held: with useFlagsBuffer (1.y) it samples the flags
    // at threadId / resolution, which the scaled resolution stretches; it needs its own divisor (a shader edit).
    {kRuleCs, 0x580dc55e80727863ull, 0, 2, 0, 4, kRuleX, kRuleU, "histogram: resolution.x"},
    {kRuleCs, 0x580dc55e80727863ull, 0, 2, 0, 8, kRuleY, kRuleU, "histogram: resolution.y"},
    {kRuleCs, 0x580dc55e80727863ull, 0, 2, 0, 0, kRuleHold, kRuleF, "histogram: the flags uv needs its own divisor"},
    // histogramAverage: LuminanceHistogramAverageBuffer pixelCount 0.x.
    {kRuleCs, 0xdfb314944c242179ull, 0, 3, 0, 1, kRuleArea, kRuleU, "histogramAverage: pixelCount"},
    // deferredShadows (per eye, three builds of the pass): params uvScaleAndOffset 57.
    {kRulePs, 0x0c302662ca335cebull, 0, 60, 57, 1 | 4, kRuleX, kRuleF, "deferredShadows: uvScaleAndOffset.xz"},
    {kRulePs, 0x0c302662ca335cebull, 0, 60, 57, 2 | 8, kRuleY, kRuleF, "deferredShadows: uvScaleAndOffset.yw"},
    {kRulePs, 0xfa1bc098244e652aull, 0, 60, 57, 1 | 4, kRuleX, kRuleF, "deferredShadows (older): uvScaleAndOffset.xz"},
    {kRulePs, 0xfa1bc098244e652aull, 0, 60, 57, 2 | 8, kRuleY, kRuleF, "deferredShadows (older): uvScaleAndOffset.yw"},
    {kRulePs, 0x2c466bd1fff845aeull, 0, 60, 57, 1 | 4, kRuleX, kRuleF, "deferredShadows (older): uvScaleAndOffset.xz"},
    {kRulePs, 0x2c466bd1fff845aeull, 0, 60, 57, 2 | 8, kRuleY, kRuleF, "deferredShadows (older): uvScaleAndOffset.yw"},
    // vrAntialiasing x4, x2, x8 (per eye): AntialiasingConstants viewportOffset 16.xy, viewportSize 16.zw (pixels).
    {kRuleCs, 0x363036f8fabe1836ull, 0, 17, 16, 1 | 4, kRuleX, kRulePx, "vrAntialiasing x4: viewport x, width"},
    {kRuleCs, 0x363036f8fabe1836ull, 0, 17, 16, 2 | 8, kRuleY, kRulePx, "vrAntialiasing x4: viewport y, height"},
    {kRuleCs, 0x771c93bcadb689eaull, 0, 17, 16, 1 | 4, kRuleX, kRulePx, "vrAntialiasing x2: viewport x, width"},
    {kRuleCs, 0x771c93bcadb689eaull, 0, 17, 16, 2 | 8, kRuleY, kRulePx, "vrAntialiasing x2: viewport y, height"},
    {kRuleCs, 0x9f3f4a9e33d30073ull, 0, 17, 16, 1 | 4, kRuleX, kRulePx, "vrAntialiasing x8: viewport x, width"},
    {kRuleCs, 0x9f3f4a9e33d30073ull, 0, 17, 16, 2 | 8, kRuleY, kRulePx, "vrAntialiasing x8: viewport y, height"},
    // Held: their rows need a matrix remap (a row plus a multiple of another), not a value scaled.
    {kRuleCs, 0xcc30e33a14b49075ull, 0, 36, 0, 0, kRuleHold, kRuleF, "normalReconstruction: inverse projections 16-23"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 0, 0, kRuleHold, kRuleF, "GPU particles: view projection rows 13-20"},
    // Held: local exposure (never seen running): tonemap's 16 literal taps then average the whole fusion texture.
    {kRuleCs, 0x2540aab86be2a1abull, 0, 2, 0, 0, kRuleHold, kRuleF, "exposureFusion: tonemap's literal taps"},
    // Reviewed, no size in their constants: the group count is all (hiZ, blurs, sharpening, veil, depth resolves), or
    // integer loads at SV_Position (oitComposite), or a target that isn't a room (tonemap).
    {kRuleCs, 0xb2c420b3fbf33593ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "hiZGeneration"},
    {kRuleCs, 0x52449d4c91dd7bd1ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "gaussianBlur3x3Float4"},
    {kRuleCs, 0x6b0aff9ba72a2c99ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "gaussianBlur3x3Float3"},
    {kRuleCs, 0x41366839d22908f7ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "contrastAdaptiveSharpen"},
    {kRuleCs, 0x032e8419b6b379f5ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "veilLumaDownsample"},
    {kRuleCs, 0xbb16803eddeab31full, 0, 1, 0, 0, kRuleKeep, kRuleF, "veilDownsample"},
    {kRuleCs, 0xff02010ec9abd4a3ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "veilUpsample"},
    {kRuleCs, 0xaf10a15a14178d5aull, 0, 1, 0, 0, kRuleKeep, kRuleF, "resolveDepthCompute"},
    {kRuleCs, 0x83596d6c41a2c1edull, 0, 1, 0, 0, kRuleKeep, kRuleF, "resolveDepthVelocityCompute"},
    {kRulePs, 0x8a58c180e8dc2687ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "oitComposite"},
    {kRulePs, 0x7d605f40359c534dull, 0, 1, 0, 0, kRuleKeep, kRuleF, "tonemap (final)"},
};
inline constexpr size_t kLiveConstRuleCount = sizeof(kLiveConstRules) / sizeof(kLiveConstRules[0]);

}  // namespace ace
