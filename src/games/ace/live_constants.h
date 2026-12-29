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
    uint32_t op;    // 0 keep, 1 x fx, 2 x fy, 3 / fx, 4 / fy, 5 x fx x fy, 6 hold, 7/8 += c x a source (x, y share),
                    // 9 copy a source, 10 divisor from a source (a shader edit), 11 groups as given,
                    // 12-16 the finer mip (live_exposure.h)
    uint32_t type;  // 0 float, 1 int, 2 uint, 3 float of whole pixels
    const char* pass;
    uint32_t srcRow = 0;
    uint32_t srcComp = 4;  // 0-3, 4 the same component
    uint32_t coef = 0;     // 0 f - 1, 1 1 - f, 2 1 - 1/f, 3 1/f - 1
};

inline constexpr uint32_t kRulePs = 2, kRuleCs = 4;
inline constexpr uint32_t kRuleKeep = 0, kRuleX = 1, kRuleY = 2, kRuleInvX = 3, kRuleInvY = 4, kRuleArea = 5,
                          kRuleHold = 6, kRuleAddX = 7, kRuleAddY = 8, kRuleCopy = 9, kRuleDivisor = 10,
                          kRuleWholeGroups = 11, kRuleMipFiner = 12, kRuleFinerX = 13, kRuleFinerY = 14,
                          kRuleFinerArea = 15, kRuleFiner = 16;
inline constexpr uint32_t kCoefFm1 = 0, kCoef1mF = 1, kCoef1mInv = 2, kCoefInvM1 = 3, kSame = 4;
inline constexpr uint32_t kRuleF = 0, kRuleI = 1, kRuleU = 2, kRulePx = 3;

inline constexpr LiveConstRule kLiveConstRules[] = {
    // Scene pixel shaders: renderPassData screenOffset 98.xy, screenSizeDiv 98.zw (the view's size in pixels, despite
    // its name: every shader divides by it, view uv = (SV_Position - 98.xy) / 98.zw), eyeHalfWidthPixels 127.z.
    // jitter 99.xy (eye NDC) and globalMaterialMipBias 105.x kept: the eyes' upscaler at the live size takes the
    // jitter as it is in NDC (step 4).
    {kRulePs, 0, 1, 128, 98, 1, kRuleX, kRuleF, "scene: screenOffset.x"},
    {kRulePs, 0, 1, 128, 98, 2, kRuleY, kRuleF, "scene: screenOffset.y"},
    {kRulePs, 0, 1, 128, 98, 4, kRuleX, kRuleF, "scene: screenSizeDiv.x (the view's width)"},
    {kRulePs, 0, 1, 128, 98, 8, kRuleY, kRuleF, "scene: screenSizeDiv.y (the view's height)"},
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
    // histogram: LuminanceHistogramBuffer resolution 0.zw (uint2), its bound test the region's. With useFlagsBuffer
    // (1.y) it samples the flags at threadId x (1 / resolution): the eyes' twin divides by the unused pad 1.zw instead
    // (its two uitofp operands, %24 and %28 of 3b57d731), which holds the launch resolution as the game wrote it. No
    // constant alone does it: the flags read is a mask that needs the launch-size uv.
    {kRuleCs, 0x580dc55e80727863ull, 0, 2, 0, 4, kRuleX, kRuleU, "histogram: resolution.x"},
    {kRuleCs, 0x580dc55e80727863ull, 0, 2, 0, 8, kRuleY, kRuleU, "histogram: resolution.y"},
    {kRuleCs, 0x580dc55e80727863ull, 0, 2, 1, 4 | 8, kRuleCopy, kRuleU, "histogram: pad = the launch resolution", 0,
     kSame},
    {kRuleCs, 0x580dc55e80727863ull, 0, 2, 0, 4 | 8, kRuleDivisor, kRuleU, "histogram: the flags uv over pad", 1,
     kSame},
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
    // normalReconstruction (both eyes in one dispatch, by pixel): viewStartX 33 and rcpViewWidth 34 give the x NDC
    // in the region directly; y comes from (y + 0.5) x bufferSize.w (32.w, the atlas's 1 / height, also its depth
    // uv: kept), so its inverseProjection (column_major: register 16 + 4 view + k holds input k's coefficients) takes
    // y' / fy + (1 - 1 / fy): row 17 (21) / fy, row 19 (23) += (1 - 1/fy) x row 17 (21) as written.
    {kRuleCs, 0xcc30e33a14b49075ull, 0, 36, 33, 15, kRuleX, kRuleF, "normalReconstruction: viewStartX"},
    {kRuleCs, 0xcc30e33a14b49075ull, 0, 36, 34, 15, kRuleInvX, kRuleF, "normalReconstruction: rcpViewWidth"},
    {kRuleCs, 0xcc30e33a14b49075ull, 0, 36, 17, 15, kRuleInvY, kRuleF, "normalReconstruction: inverseProj[0] y"},
    {kRuleCs, 0xcc30e33a14b49075ull, 0, 36, 21, 15, kRuleInvY, kRuleF, "normalReconstruction: inverseProj[1] y"},
    {kRuleCs, 0xcc30e33a14b49075ull, 0, 36, 19, 15, kRuleAddY, kRuleF, "normalReconstruction: inverseProj[0] w", 17,
     kSame, kCoef1mInv},
    {kRuleCs, 0xcc30e33a14b49075ull, 0, 36, 23, 15, kRuleAddY, kRuleF, "normalReconstruction: inverseProj[1] w", 21,
     kSame, kCoef1mInv},
    // GPU particles, update (by particle: groups as given). cameraViewProjection 13-16 (register = an output row):
    // uv = (0.5 x/w + 0.5, 0.5 - 0.5 y/w) lands at f x uv with row 13 x fx + (fx - 1) x row 16, row 14 x fy +
    // (1 - fy) x row 16. cameraInverseViewProjection 17-20 takes the region's NDC (from a random uv, or from the
    // patched forward projection): x / fx, y / fy, w += (1/fx - 1) x + (1 - 1/fy) y of its own row. Spawn uvs past
    // the region read depth 0 there (cleared): no spawn, as a uv past the screen gives none.
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 0, 0, kRuleWholeGroups, kRuleF, "GPU particles: by particle"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 13, 15, kRuleX, kRuleF, "GPU particles: viewProjection x"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 13, 15, kRuleAddX, kRuleF, "GPU particles: viewProjection x", 16, kSame,
     kCoefFm1},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 14, 15, kRuleY, kRuleF, "GPU particles: viewProjection y"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 14, 15, kRuleAddY, kRuleF, "GPU particles: viewProjection y", 16, kSame,
     kCoef1mF},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 17, 1, kRuleInvX, kRuleF, "GPU particles: inverseViewProjection 17.x"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 17, 2, kRuleInvY, kRuleF, "GPU particles: inverseViewProjection 17.y"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 17, 8, kRuleAddX, kRuleF, "GPU particles: inverseViewProjection 17.w", 17,
     0, kCoefInvM1},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 17, 8, kRuleAddY, kRuleF, "GPU particles: inverseViewProjection 17.w", 17,
     1, kCoef1mInv},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 18, 1, kRuleInvX, kRuleF, "GPU particles: inverseViewProjection 18.x"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 18, 2, kRuleInvY, kRuleF, "GPU particles: inverseViewProjection 18.y"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 18, 8, kRuleAddX, kRuleF, "GPU particles: inverseViewProjection 18.w", 18,
     0, kCoefInvM1},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 18, 8, kRuleAddY, kRuleF, "GPU particles: inverseViewProjection 18.w", 18,
     1, kCoef1mInv},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 19, 1, kRuleInvX, kRuleF, "GPU particles: inverseViewProjection 19.x"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 19, 2, kRuleInvY, kRuleF, "GPU particles: inverseViewProjection 19.y"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 19, 8, kRuleAddX, kRuleF, "GPU particles: inverseViewProjection 19.w", 19,
     0, kCoefInvM1},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 19, 8, kRuleAddY, kRuleF, "GPU particles: inverseViewProjection 19.w", 19,
     1, kCoef1mInv},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 20, 1, kRuleInvX, kRuleF, "GPU particles: inverseViewProjection 20.x"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 20, 2, kRuleInvY, kRuleF, "GPU particles: inverseViewProjection 20.y"},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 20, 8, kRuleAddX, kRuleF, "GPU particles: inverseViewProjection 20.w", 20,
     0, kCoefInvM1},
    {kRuleCs, 0x55a619037f34f765ull, 0, 31, 20, 8, kRuleAddY, kRuleF, "GPU particles: inverseViewProjection 20.w", 20,
     1, kCoef1mInv},
    // Held: local exposure (never seen running): tonemap's 16 literal taps then average the whole fusion texture.
    {kRuleCs, 0x2540aab86be2a1abull, 0, 2, 0, 0, kRuleHold, kRuleF, "exposureFusion: tonemap's literal taps"},
    // Reviewed, no size in their constants: the group count is all (hiZ, blurs, sharpening, veil, depth resolves), or
    // integer loads at SV_Position (oitComposite), or a target that isn't a room (tonemap). The pixel shaders with rules
    // of their own (deferredShadows x3, oitComposite, tonemap) bind cb0 only: the wildcard's renderPassData (b1) rows
    // aren't theirs. renderPassData rows 106-126 hold the right eye's view and projection matrices (view, projection,
    // prevView, projectionUnjittered, prevProjectionUnjittered, relativeCameraPosition): NDC and camera space, no eye
    // size, so not patched; 127.z (eyeHalfWidthPixels) is.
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
    // Not eye passes (groups as given, nothing patched): each reads and writes only textures and buffers outside the
    // eyes (environment, sky, weather, volumes by the frustum, the mirror, LUTs, the GPU's culling), its constants hold
    // no eye size, and the post stage saw none of them write a room (sizes as seen in the 0.10 four-views run). The core
    // still holds the launch size if one writes a room (a generic one put to another use).
    // (recon: ace/four-views-live-periphery-passes)
    {kRuleCs, 0x0064638ff1a7e55dull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "mip chain (1024x1024, 512x128)"},
    {kRuleCs, 0x9970eac4b5c80525ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "clouds: paraboloid map"},
    {kRuleCs, 0x2071ac624c7e45a4ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "clouds: shadow map"},
    {kRuleCs, 0xea419e5bad40ebe0ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "clouds: denoise of the map"},
    {kRuleCs, 0x979c597741e22a43ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "atmosphere: sunlight scatter LUT"},
    {kRuleCs, 0xe5d897e985f0fa91ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "downsample (2048x2048, the mirror)"},
    {kRuleCs, 0x6cccb69c7e45f958ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "environment cube: prefiltered mips"},
    {kRuleCs, 0x4205f91e7e293a7full, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "environment cube: SH projection"},
    {kRuleCs, 0x6b6a63a9c24a510eull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "environment cube: SH sum"},
    {kRuleCs, 0x6774e6afa855bbb1ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "environment cube: world positions"},
    {kRuleCs, 0x3bf9677ef2c34d28ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "streaming feedback: reset"},
    {kRuleCs, 0xd8c84b69fe3e5709ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "instance culling (buffers only)"},
    {kRuleCs, 0x59597ad29b109750ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "instance culling, shadows (buffers)"},
    {kRuleCs, 0x4bc1c220932a4d5bull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "draw commands (buffers only)"},
    {kRuleCs, 0x878a4564b6140681ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "particle emitter (buffers only)"},
    {kRuleCs, 0x1369866de5d2cc19ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "colour grading LUT (32^3)"},
    {kRuleCs, 0x035f22e02f8bba54ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "LUT (256x256)"},
    {kRuleCs, 0xd321bac3020a8c05ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "noise volume (128^3)"},
    {kRuleCs, 0xcdc13d05810c9f44ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "noise volume (32^3)"},
    {kRuleCs, 0x8d95067ebe19a168ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "volume mip chain"},
    {kRuleCs, 0x0157e3127880ffc9ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "weather map"},
    {kRuleCs, 0x2411962e4e2588fbull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "fog: froxels (by the frustum)"},
    {kRuleCs, 0x5698b674822de8bdull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "fog: froxels integrated"},
    {kRuleCs, 0x97f60be571414a67ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "irradiance volume (world)"},
    {kRuleCs, 0xb50d971b7173188bull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "mirror: FSR1 EASU (1536x384)"},
    {kRuleCs, 0xd171047ced7f4ad8ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "mirror: FSR1 RCAS (1536x384)"},
    // The sky scattering chain, kept whole at the launch size: atmosphericScattering's grid (163x131 at a 2595x2084
    // eye) holds view rays (eyeDirection + x dx + y dy), a share of the frustum and no pixel; its upscaling to half the
    // eye (1298x131, 1298x1042) blurs by uv over its own texture. Their readers take a share of the view too: the
    // scene by view uv (row 98, the region's at the live size), the sky by NDC. A chain cut to the region instead
    // would shrink the sky's scattering into the region's corner.
    {kRuleCs, 0x832bf3b4f9e79a54ull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "atmospheric scattering (view rays)"},
    {kRuleCs, 0x447ee44c3309710aull, 0, 1, 0, 0, kRuleWholeGroups, kRuleF, "scattering upscaling (by uv)"},
    // Pixel shaders that may draw into rooms without renderPassData: no eye size in their constants, no SV_Position
    // or screen position read (a mesh's own values: flags, colours, alpha tests), or integer loads at SV_Position
    // (the region's pixel reads its own pixel of a room laid out the same way).
    {kRulePs, 0xd9f63f9710bd01f4ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "flags: object flags (into the flags room)"},
    {kRulePs, 0x075aac9fb66cc61eull, 0, 1, 0, 0, kRuleKeep, kRuleF, "flags: object flags"},
    {kRulePs, 0x26b426fb597f330aull, 0, 1, 0, 0, kRuleKeep, kRuleF, "flags: object flags"},
    {kRulePs, 0x0c077c58c218c591ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "mesh: colour x intensity"},
    {kRulePs, 0x3ce955ee611a18a9ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "mesh: colour"},
    {kRulePs, 0xea96138d4f5cc133ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "mesh: diffuse by its uv"},
    {kRulePs, 0x3a4402865fd0e7eaull, 0, 1, 0, 0, kRuleKeep, kRuleF, "depth prepass: alpha test by uv"},
    {kRulePs, 0x70d989021695dcceull, 0, 1, 0, 0, kRuleKeep, kRuleF, "depth prepass: alpha test by uv"},
    {kRulePs, 0x62af5630733eb56full, 0, 1, 0, 0, kRuleKeep, kRuleF, "depth prepass: alpha test by uv"},
    {kRulePs, 0xbece6ca5657e6fb6ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "depth prepass: alpha test by uv"},
    {kRulePs, 0x77c0ee0832aff0caull, 0, 1, 0, 0, kRuleKeep, kRuleF, "mesh: selected colour"},
    {kRulePs, 0x9fdb2113b0f48e3bull, 0, 1, 0, 0, kRuleKeep, kRuleF, "mesh: vertex colour"},
    {kRulePs, 0x238e8e095a885a2cull, 0, 1, 0, 0, kRuleKeep, kRuleF, "depth resolve: loads at SV_Position"},
    {kRulePs, 0x9ca1098f94c049faull, 0, 1, 0, 0, kRuleKeep, kRuleF, "normals resolve: loads at SV_Position"},
    {kRulePs, 0xc42939d8217e535dull, 0, 1, 0, 0, kRuleKeep, kRuleF, "colour by mask: loads at SV_Position"},
    // Velocity (7afcce3f: (SCREEN_POS.xy / w - SCREEN_POS_PREVIOUS.xy / w) / 2 into the R16G16 room, an NDC motion,
    // its vertex shader 864c4dbe reading matrices only), normals (75b4c8e2), a copy by integer load at SV_Position
    // (36c92530), and DXBC shaders writing a constant (390c2ff1, 90e32d3d), an interpolant (c8ace9ad) or shapes from
    // interpolants and their derivatives (ff49679f, 72b0d916): nothing of the view's size.
    {kRulePs, 0x7afcce3f72bd9f2eull, 0, 1, 0, 0, kRuleKeep, kRuleF, "velocity: NDC motion from clip positions"},
    {kRulePs, 0x75b4c8e2a6751b88ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "normals and positions from the mesh"},
    {kRulePs, 0x36c92530328fff4bull, 0, 1, 0, 0, kRuleKeep, kRuleF, "copy: loads at SV_Position"},
    {kRulePs, 0x390c2ff1ba39cc92ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "constant 0"},
    {kRulePs, 0x90e32d3dc844dd2full, 0, 1, 0, 0, kRuleKeep, kRuleF, "constant 1"},
    {kRulePs, 0xc8ace9ad551099c9ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "colour from the vertices"},
    {kRulePs, 0xff49679fc319524bull, 0, 1, 0, 0, kRuleKeep, kRuleF, "shapes from interpolants"},
    {kRulePs, 0x72b0d916a7aafd67ull, 0, 1, 0, 0, kRuleKeep, kRuleF, "shapes and depth from interpolants"},
};
inline constexpr size_t kLiveConstRuleCount = sizeof(kLiveConstRules) / sizeof(kLiveConstRules[0]);

}  // namespace ace
