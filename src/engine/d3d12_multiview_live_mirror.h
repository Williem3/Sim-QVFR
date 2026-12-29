// Live eyes' mirror fix ([experiment] ace_multiview_live_mirror_fix): the game's whole copy of its submitted eye image
// (its desktop mirror) replaced, while the eyes are live, by a pass of ours that stretches the live region (both eyes
// packed from the top left) over the whole of what the copy would fill. Pure logic (no D3D12 calls): which copies
// qualify, the formats our pass views them with, and where a texel of the result samples (the tests' reference).
#pragma once

#include <dxgiformat.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace simqvfr::mv12 {

// The copy as the game recorded it, and what is known of both sides and of the list.
struct LiveMirrorCopy {
    bool key = true;             // [experiment] ace_multiview_live_mirror_fix
    bool inRuntimeCall = false;  // recorded inside a call into the OpenXR runtime (runtime_call)
    bool runtimeList = false;    // on a list made inside such a call
    bool mirrorSource = false;   // a submitted swapchain image
    bool regionKnown = true;     // the image's region recorded this frame or the last (the game's write into it)
    bool regionLatched = true;   // ... by a list whose region was known (latched)
    bool live = false;           // ... and smaller than the launch size
    bool texToTex = false;       // both sides subresource-indexed textures (a footprint side: a readback)
    uint32_t srcSub = 0, dstSub = 0;
    uint32_t x = 0, y = 0, z = 0;
    bool box = false;  // a box given (else the whole source)
    uint32_t boxL = 0, boxT = 0, boxF = 0, boxR = 0, boxB = 0, boxK = 1;
    uint64_t srcW = 0, dstW = 0;
    uint32_t srcH = 0, dstH = 0, srcDepth = 1, dstDepth = 1;
    uint32_t srcSamples = 1, dstSamples = 1;
    uint32_t launchW = 0, launchH = 0;  // one eye at the launch size
    bool dstRoom = false, dstChain = false, dstTexture2d = true;
    bool formatsJoin = true;  // both formats in one copy family
    bool viewable = true;     // our view format reads and stores it (live_mirror_formats, the device's support)
    bool direct = true;       // a direct list (our one pair of textures serves one direct queue)
    const char* listRefused = nullptr;  // why work of ours can't be recorded in this list (live_record_refused)
    bool twoQueues = false;             // lists with our pass already went to two queues
};

// Why the copy is left as the game gave it (null: our pass replaces it). Each reason its own text.
inline const char* live_mirror_refused(const LiveMirrorCopy& c) {
    if (!c.key) return "the key is off (ace_multiview_live_mirror_fix=0)";
    if (c.inRuntimeCall) return "recorded inside a call into the OpenXR runtime (the runtime's own work, or ours)";
    if (c.runtimeList) return "on a list made inside a call into the OpenXR runtime (not the game's)";
    if (!c.mirrorSource) return "its source isn't a swapchain image";
    if (!c.regionKnown) return "no write of the game's into the image seen this frame or the last (its region unknown)";
    if (!c.regionLatched) return "the image was last written by a list whose region isn't known (not latched)";
    if (!c.live) return "the image holds the eyes at their launch size";
    if (!c.texToTex) return "a side is a buffer footprint (a readback)";
    if (c.srcSub || c.dstSub) return "a subresource past 0";
    if (c.x || c.y || c.z) return "its destination point isn't 0,0,0";
    if (!c.launchW || !c.launchH || c.srcW != 2ull * c.launchW || c.srcH != c.launchH || c.srcDepth != 1)
        return "its source isn't the eye atlas's size";
    if (c.box && (c.boxL || c.boxT || c.boxF || c.boxR != c.srcW || c.boxB != c.srcH || c.boxK != 1))
        return "a part of the source (its box isn't the whole image)";
    if (c.dstW != c.srcW || c.dstH != c.srcH || c.dstDepth != 1 || !c.dstTexture2d)
        return "its destination isn't the source's size";
    if (c.srcSamples > 1 || c.dstSamples > 1) return "a side is multisampled";
    if (c.dstRoom) return "its destination is a room";
    if (c.dstChain) return "its destination is a swapchain image";
    if (!c.formatsJoin) return "its formats aren't one copy family";
    if (!c.viewable) return "a format our pass can't view (no typed load and store of its family)";
    if (!c.direct) return "not a direct list (our one pair of textures serves one direct queue)";
    if (c.listRefused) return c.listRefused;
    if (c.twoQueues) return "lists with our pass went to two queues (the pass off for the session)";
    return nullptr;
}

// Our pass's formats for a texture's: its copy family (our two textures, so copies with both sides join) and the view
// that reads and writes its stored values as they are (never an sRGB view: a texel hit exactly comes out as the raw
// copy's bytes). False: not a family our pass takes.
struct LiveMirrorFormats {
    DXGI_FORMAT family = DXGI_FORMAT_UNKNOWN, view = DXGI_FORMAT_UNKNOWN;
};
inline bool live_mirror_formats(DXGI_FORMAT f, LiveMirrorFormats& out) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            out = {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM};
            return true;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            out = {DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM};
            return true;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            out = {DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM};
            return true;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            out = {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT};
            return true;
        case DXGI_FORMAT_R11G11B10_FLOAT:
            out = {DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT};
            return true;
        default:
            out = {};
            return false;
    }
}

// Where texel (X, Y) of the result samples the live region: eye e = X / launchW, its own half of the region
// (e x w .. e x w + w) stretched over its launch half, bilinear, the sample point clamped half a texel inside that
// half and inside the region's rows, so neither the other eye nor what lies outside the region is ever read. The two
// texels each way and the weight of the second. Our shader computes the same (live_mirror.cpp, kMirrorCs).
struct LiveMirrorTaps {
    uint32_t x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    float ax = 0, ay = 0;
};
inline LiveMirrorTaps live_mirror_taps(uint32_t X, uint32_t Y, uint32_t launchW, uint32_t launchH, uint32_t w,
                                       uint32_t h) {
    LiveMirrorTaps t;
    const uint32_t e = X >= launchW ? 1u : 0u;
    const float lo = static_cast<float>(e * w);
    const float sx = std::clamp(lo + (static_cast<float>(X - e * launchW) + 0.5f) * w / launchW, lo + 0.5f,
                                lo + static_cast<float>(w) - 0.5f);
    const float sy = std::clamp((static_cast<float>(Y) + 0.5f) * h / launchH, 0.5f, static_cast<float>(h) - 0.5f);
    const float fx = sx - 0.5f, fy = sy - 0.5f;
    t.x0 = static_cast<uint32_t>(std::floor(fx));
    t.y0 = static_cast<uint32_t>(std::floor(fy));
    t.ax = fx - static_cast<float>(t.x0);
    t.ay = fy - static_cast<float>(t.y0);
    t.x1 = std::min(t.x0 + 1, e * w + w - 1);
    t.y1 = std::min(t.y0 + 1, h - 1);
    return t;
}

}  // namespace simqvfr::mv12
