// The service's pure parts: room textures, one draw for four views, and the focus views' sizes, places and constants. A
// part of d3d12_multiview_logic.h (include that one).
#pragma once


#include <d3d12.h>

#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace simqvfr::mv12 {

// The remap constants' rows (dxil_rewrite.h kRemapRows): 0-5 as there, row 6.x the focus flag (1 in the focus pass),
// row 7 the focus screen masks' (the atlas size; the slots resolved), rows 8-15 the index values they were resolved for
// (written by the service each frame).
inline constexpr uint32_t kRows = 16;
inline constexpr uint32_t kCbvBytes = 256;  // one constant buffer view of them, aligned as D3D12 asks

// ---- the room: an eye-atlas texture made with a second array slice ----

enum class RoomVerdict { kRoom, kNotTexture2D, kNotAtlasSize, kNotTarget, kArray, kPlanar };

inline bool planar_format(
    DXGI_FORMAT f) {  // depth-stencil formats with a stencil plane: their subresource indices move
    switch (f) {
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        case DXGI_FORMAT_NV12:
        case DXGI_FORMAT_P010:
        case DXGI_FORMAT_P016:
            return true;
        default:
            return false;
    }
}

// A creation gets the room when it is the eye atlas (both eyes side by side: 2 x eyeW by eyeH) that the stereo passes
// draw into: 2D, one layer, a render target or depth, no stencil plane (one layer more would move its plane's indices).
// extra false: render targets and depth only (as before F1b; ace_multiview_rooms_extra=0).
inline RoomVerdict room_verdict(const D3D12_RESOURCE_DESC& d, uint32_t atlasW, uint32_t atlasH, bool extra = true) {
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return RoomVerdict::kNotTexture2D;
    if (d.Width != atlasW || d.Height != atlasH || !atlasW) return RoomVerdict::kNotAtlasSize;
    if (!extra && !(d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
        return RoomVerdict::kNotTarget;
    // Render targets and depth, and (F1b) UAV textures and plain ones: a game's compute post writes atlas-size UAV
    // textures and copies its scene colour into plain ones (F1b run 6), so the focus views need their slice there too.
    // Any other flag (cross-adapter, video, ...) leaves it as made.
    constexpr D3D12_RESOURCE_FLAGS kRoomFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    if (d.Flags & ~kRoomFlags) return RoomVerdict::kNotTarget;
    if (d.DepthOrArraySize != 1) return RoomVerdict::kArray;
    if (planar_format(d.Format)) return RoomVerdict::kPlanar;
    return RoomVerdict::kRoom;
}

inline const char* room_verdict_name(RoomVerdict v) {
    switch (v) {
        case RoomVerdict::kRoom:
            return "room";
        case RoomVerdict::kNotTexture2D:
            return "not a 2D texture";
        case RoomVerdict::kNotAtlasSize:
            return "not the eye atlas size";
        case RoomVerdict::kNotTarget:
            return "not a render target or depth";
        case RoomVerdict::kArray:
            return "an array already";
        case RoomVerdict::kPlanar:
            return "a stencil plane (its plane's indices would move)";
    }
    return "?";
}

// What a room texture may be bound as (its creation flags): only a render target or depth can be drawn into by a
// view-instanced stereo draw, whose view 1 goes to slice 1; a UAV or plain texture is written by compute or copies.
inline const char* room_flags_name(D3D12_RESOURCE_FLAGS f) {
    if (f & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) return "depth";
    if (f & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
        return (f & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ? "render target + UAV" : "render target";
    return (f & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ? "UAV only" : "plain";
}

// ---- one draw, four views: D3D12 view instancing (offline only), or instance doubling (the service's route) ----

// The twin's view instancing: 2 view instances, view 0 where the game draws (its own viewport index, slice 0), view 1
// at its viewport index + 2 (the focus viewports 2 and 3) and slice 1. D3D12 adds a location to the index the shader
// writes ("added to the view instance locations ... via 32 bit UINT arithmetic"); out-of-range goes to 0, so every
// render target and depth bound to the twin must have its slice 1, or view 1 lands in slice 0.
inline constexpr uint32_t kViewInstances = 2;
inline constexpr D3D12_VIEW_INSTANCE_LOCATION kViewLocations[kViewInstances] = {{0, 0}, {2, 1}};

enum class FourViews { kViewInstancing, kInstanceDoubling };

// The route from the device's tier and whether D3D12 made the view-instanced twin. Tier 1 loops the draw in the driver
// (one call from us still; the spec's tier 1 text forbids a viewport index from the shader feeding the rasterizer, a
// later revision allows it on any tier: the twin's creation says which); tier 0 or a refused twin: the fallback.
inline FourViews four_views_route(D3D12_VIEW_INSTANCING_TIER tier, bool twinMade, const char*& why) {
    if (tier == D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED) {
        why = "the device has no view instancing (tier 0)";
        return FourViews::kInstanceDoubling;
    }
    if (!twinMade) {
        why = "D3D12 refused the view-instanced twin";
        return FourViews::kInstanceDoubling;
    }
    why = tier == D3D12_VIEW_INSTANCING_TIER_1   ? "view instancing tier 1 (the driver loops the draw per view)"
          : tier == D3D12_VIEW_INSTANCING_TIER_2 ? "view instancing tier 2 (the driver may loop the draw)"
                                                 : "view instancing tier 3 (in the first stage that reads SV_ViewID)";
    return FourViews::kViewInstancing;
}

// What instance doubling does (the service's route): the twin by kStereoToQuad (instances x2: the game's code sees its
// own id), its per-instance step rates x2, a direct draw's InstanceCount x2 (StartInstanceLocation as given), and an
// ExecuteIndirect's arguments copied by a compute pass of ours with each command's InstanceCount x2 (its count buffer
// as is), executed from our copy.
inline const char* instance_doubling_needs() {
    return "a kStereoToQuad twin (instances x2, per-instance step rates x2), DrawInstanced/DrawIndexedInstanced with "
           "InstanceCount x2 (StartInstanceLocation as given), and per ExecuteIndirect a compute copy of its arguments "
           "with each command's InstanceCount x2 (count buffer as is), executed from the copy";
}

// A subresource's index, as D3D12 numbers them (d3dx12.h's D3D12CalcSubresource): mip, then array slice, then plane.
inline uint32_t subresource(uint32_t mip, uint32_t slice, uint32_t plane, uint32_t mips, uint32_t slices) {
    return mip + slice * mips + plane * mips * slices;
}

// How likely a render target holds the lit scene colour, by its format (the debug compose's source): 0 not a colour
// image (one or two channels, integers: flags, velocity, depth copies), higher for the HDR formats scenes are lit into.
inline int colour_rank(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R11G11B10_FLOAT:
            return 5;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return 4;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32_FLOAT:
            return 3;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return 2;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return 1;
        default:
            return 0;
    }
}

// ---- the focus views: sizes, places, constants ----

struct Geometry {
    uint32_t eyeW = 0, eyeH = 0;      // one eye of the atlas
    double box = 0, boxY = 0;         // the focus box's half extent in each eye's NDC
    float centre[2][2] = {};          // each eye's box centre in its NDC (x right, y up)
    uint32_t focusW = 0, focusH = 0;  // one focus view
    bool capped = false;              // the asked size didn't fit the room (focus_size)
    // As the mod gave it: `given` each box's centre (in the eye's NDC, or off its forward axis with offAxis, the
    // compositor's way: SqvfrFocusImage::offset); `tan` each eye's FOV tangents (left, right, up, down) that placed it.
    float given[2][2] = {};
    bool offAxis = false;
    bool tanKnown = false;
    float tan[2][4] = {};
    // F1b stage 3: a sub-pixel shift of each focus view's geometry in the focus pass, in focus pixels (x right, y down):
    // the caller's own jitter for the focus views' DLSS in place of the eye's (0, 0: none).
    float shift[2][2] = {};
    // The focus view's size as asked (focus_size, before the room's cap; even, saturated): what a home beyond slice 1
    // would draw (focus_home_logic.h). 0: not sized by focus_size (the caller's focusW/H stand).
    uint32_t askedW = 0, askedH = 0;
    // The focus views drawn into focus textures of their own (ace_multiview_focus_textures), not slice 1: row 6.w 0.
    bool companion = false;
    // Live eyes (d3d12_multiview_live_eyes.h): the eyes drawn into the region liveW x liveH of each eye's launch size
    // (eyeW x eyeH stays the targets'); 0, 0: the launch size. The focus constants keep eyeW x eyeH.
    uint32_t liveW = 0, liveH = 0;
    // Focus quality: the share of the focus size drawn each way, as the mod asked it (render_scale; 1 DLAA), and the
    // size focus AA's output takes (the focus view as asked: focusW/H is what is drawn). outW/H 0: as focusW/H.
    float renderScale = 1.0f;
    uint32_t outW = 0, outH = 0;
    // Focus quality: `shift` is the core's own jitter for the focus views drawn below their output size
    // (ace_multiview_focus_jitter), not the mod's: rows 2-5 move with it and the upscaler is told it.
    bool coreShift = false;
    float predicted[2][2] = {};  // ... the eye's jitter it took out (eye px as drawn, the measured sequence's)
    // [experiment] multiview_focus_mask: the corner mask this frame is drawn with (focus_corners_frame), so a focus
    // depth's clear and focus AA's fill of the same frame, deferred lists too, take one shape: the rounded box's
    // radius (0: none) and the player's margin in texels.
    float cornerRadius = 0;
    int32_t cornerMargin = 0;
};

// A mod's render scale (SqvfrD3D12MultiViewFrame::renderScale): 0 or not a number 1 (DLAA), else within 0.5..1.
inline float render_scale(float asked) {
    if (!std::isfinite(asked) || asked <= 0.0f) return 1.0f;
    return std::clamp(asked, 0.5f, 1.0f);
}
// The size drawn for an output of outW x outH at `share` each way: even, at least 16, our own rounding (to nearest);
// the output's own at a share of 1.
inline void focus_drawn_size(uint32_t outW, uint32_t outH, float share, uint32_t& w, uint32_t& h) {
    if (!(share < 1.0f)) {
        w = outW, h = outH;
        return;
    }
    auto drawn = [&](uint32_t out) {
        const uint32_t v = static_cast<uint32_t>(static_cast<double>(out) * share + 0.5) & ~1u;
        return std::min(out, std::max<uint32_t>(16, v));
    };
    w = drawn(outW), h = drawn(outH);
}
// Focus quality: the focus views drawn smaller than focus AA's output (outW/outH set and larger).
inline bool focus_upscaled(const Geometry& g) {
    return g.outW && g.outH && (g.outW != g.focusW || g.outH != g.focusH);
}
// The geometry as focus AA's output lays the focus views out (focusW/H the output's size): the final pass's target,
// viewport and scissor, the focus image. As it is at DLAA.
inline Geometry out_geometry(Geometry g) {
    if (focus_upscaled(g)) g.focusW = g.outW, g.focusH = g.outH;
    return g;
}
// The render pass hooks at instance creation: BeginRenderPass is needed (a room's pass is refused there, our work
// inside one never recorded); EndRenderPass only lets a list's stereo draws after a pass group again, so its refusal
// turns focus groups off (`groups`) instead of the instance. True: the instance's hooks stand.
inline bool render_pass_hooks(bool beginOk, bool endOk, bool& groups) {
    groups = endOk;
    return beginOk;
}
// Focus quality's gate: a share below 1 only while both eyes' focus AA runs. It steps down once both eyes ran within
// the last kUpFreshMs (or kUpFreshFrames) without a break for kUpSettleMs; it steps up (DLAA) once an eye hasn't run
// for more than kUpFreshMs and kUpFreshFrames (the focus image held until then, never longer).
// Each drop and return makes both eyes' DLSS features and the focus-texture set again, twice; our own NGX features in a
// game's process once took the PC down in NVIDIA's driver (0x139). So after a drop it backs off before stepping down
// again (UpscaleGateRules::backoffMs by the drops since the last clean stretch), and the steps down are capped a
// minute and a session (then DLAA, the line and the menu say why). (recon: ace/four-views-focus-quality)
constexpr uint64_t kUpFreshMs = 1000, kUpFreshFrames = 30, kUpSettleMs = 1000;
struct UpscaleGateRules {
    uint64_t backoffMs[4] = {1000, 4000, 16000, 60000};  // after the 1st, 2nd, 3rd, later drops
    uint64_t cleanMs = 60000;                            // both eyes fresh this long without a break: backoff reset
    uint32_t perMinute = 4, perSession = 16;             // steps below DLAA (0: no cap; perMinute at most 16)
};
enum class UpGateHold : uint8_t { kNone, kNoFocusAa, kSettling, kBackoff, kCappedMinute, kCappedSession };
struct UpscaleGate {
    bool on = false;
    bool idle = false;      // the game drew no focus views (a pause, a loading screen): nothing judged
    bool askedOff = false;  // stepped off because DLAA was asked: the next step down isn't the gate's (no cap)
    uint64_t graceUntilMs = 0, graceFrame = 0;  // back from idle: the eyes this long to run again before a drop
    uint64_t freshSinceMs = 0;  // both eyes fresh without a break since (0: not now)
    uint64_t offAtMs = 0;       // when it last stepped up (0: never on)
    uint32_t drops = 0;         // steps up since the last clean stretch (the backoff's step)
    uint32_t downs = 0;         // steps down this session
    uint64_t downAtMs[16] = {};  // the last steps down (a ring, downs % 16)
    UpGateHold hold = UpGateHold::kSettling;
    uint64_t holdUntilMs = 0;  // the backoff's end (kBackoff)
};
// ranMs/ranFrame: each eye's last run (0: never). `why`: what keeps it at DLAA (null when on; a static string, the same
// pointer while the reason is the same). True: below DLAA allowed.
// asked: a share below 1 asked (DLAA asked: the gate steps off, not a drop, and keeps watching the eyes, so it is never
// stale when a lower mode comes back; that step down isn't capped: the mod's own budget covers what it makes).
// drawing: the game draws its focus views (false in a pause or a loading screen: as it was, nothing counted; back, the
// eyes kUpFreshMs or kUpFreshFrames to run again before it drops).
inline bool upscale_gate(UpscaleGate& s, uint64_t nowMs, uint64_t nowFrame, const uint64_t (&ranMs)[2],
                         const uint64_t (&ranFrame)[2], const char*& why, const UpscaleGateRules& rules = {},
                         bool asked = true, bool drawing = true) {
    bool fresh = true;
    for (int e = 0; e < 2; ++e)
        fresh = fresh && ranMs[e] && ranFrame[e] &&
                (nowMs <= ranMs[e] + kUpFreshMs || nowFrame <= ranFrame[e] + kUpFreshFrames);
    why = nullptr;
    if (!drawing) {
        s.idle = true;
        if (!s.on) why = "the game draws no focus views now (a pause or a loading screen): as it was, nothing counted";
        return s.on;
    }
    if (s.idle) {
        s.idle = false;
        s.graceUntilMs = nowMs + kUpFreshMs;
        s.graceFrame = nowFrame + kUpFreshFrames;
        if (!s.on) s.freshSinceMs = 0;
    }
    if (!fresh && s.on && (nowMs <= s.graceUntilMs || nowFrame <= s.graceFrame)) {
        s.hold = UpGateHold::kNone;  // (back from a pause: focus AA a moment to run again)
        return true;
    }
    if (!asked) {
        if (s.on) s.on = false, s.askedOff = true;
        s.freshSinceMs = fresh ? (s.freshSinceMs ? s.freshSinceMs : nowMs) : 0;
        s.hold = fresh ? UpGateHold::kNone : UpGateHold::kNoFocusAa;
        why = "DLAA asked (the gate watches the eyes, steps nothing)";
        return false;
    }
    if (!fresh) {
        if (s.on) s.offAtMs = nowMs, ++s.drops;
        s.on = false;
        s.freshSinceMs = 0;
        s.hold = UpGateHold::kNoFocusAa;
        why =
            "focus AA hasn't run on both eyes for over a second (no trigger: the game's own upscaler isn't one the "
            "mod hands over, e.g. its FSR; or an eye declined)";
        return false;
    }
    if (!s.freshSinceMs) s.freshSinceMs = nowMs;
    if (s.drops && nowMs >= s.freshSinceMs + rules.cleanMs) s.drops = 0;  // (a clean stretch: the backoff starts over)
    if (s.on) {
        s.hold = UpGateHold::kNone;
        return true;
    }
    if (nowMs < s.freshSinceMs + kUpSettleMs || nowMs < s.offAtMs + kUpSettleMs) {
        s.hold = UpGateHold::kSettling;
        why = "settling: both eyes' focus AA must run for a second first (a session starts at DLAA)";
        return false;
    }
    if (s.drops) {
        static const char* const kBackoffWhy[4] = {
            "backing off: below DLAA again 1 s after focus AA stopped and came back (the 1st time)",
            "backing off: below DLAA again 4 s after focus AA stopped and came back (the 2nd time)",
            "backing off: below DLAA again 16 s after focus AA stopped and came back (the 3rd time)",
            "backing off: below DLAA again 60 s after focus AA stopped and came back (4 times or more)"};
        const uint32_t step = std::min<uint32_t>(s.drops, 4) - 1;
        if (nowMs < s.offAtMs + rules.backoffMs[step]) {
            s.hold = UpGateHold::kBackoff;
            s.holdUntilMs = s.offAtMs + rules.backoffMs[step];
            why = kBackoffWhy[step];
            return false;
        }
    }
    if (s.askedOff) {  // (the player's own change back below DLAA: not a step of the gate's, not capped)
        s.askedOff = false;
        s.on = true;
        s.hold = UpGateHold::kNone;
        return true;
    }
    if (rules.perSession && s.downs >= rules.perSession) {
        s.hold = UpGateHold::kCappedSession;
        why =
            "capped for this session: below DLAA too many times (each remakes both eyes' DLSS features and the focus "
            "textures, which once took the PC down in NVIDIA's driver): DLAA until the next launch";
        return false;
    }
    const uint32_t perMinute = std::min<uint32_t>(rules.perMinute, 16);
    if (perMinute) {
        uint32_t inMinute = 0;
        for (uint32_t i = 0; i < std::min<uint32_t>(s.downs, 16); ++i)
            if (nowMs < s.downAtMs[i] + 60000) ++inMinute;
        if (inMinute >= perMinute) {
            s.hold = UpGateHold::kCappedMinute;
            why =
                "capped this minute: below DLAA too many times in the last minute (each remakes both eyes' DLSS "
                "features and the focus textures): DLAA until a minute has passed";
            return false;
        }
    }
    s.on = true;
    s.downAtMs[s.downs % 16] = nowMs;
    ++s.downs;
    s.hold = UpGateHold::kNone;
    return true;
}

// Focus quality, below DLAA: an eye not upscaled in our deferred list holds the last image at most kUpHoldFrames
// lists; then the current frame's own focus views, stretched to the output's size by the final pass itself (it reads
// our scene copy, the drawn size, in place of focus AA's output): no AA, but no frozen focus. That look stays until both
// eyes were upscaled kUpBackFrames lists running (never a flicker between the two looks).
constexpr uint32_t kUpHoldFrames = 3, kUpBackFrames = 15;
enum class UpLook : uint8_t { kUpscaled, kHold, kCurrent };
struct UpFallback {
    uint32_t held = 0, clean = 0;
    bool current = false;
};
// Each deferred redraw below DLAA: `both` eyes upscaled in it. holdForever: the old rule (the tests' control).
inline UpLook up_fallback_step(UpFallback& s, bool both, bool holdForever = false) {
    if (holdForever) return both ? UpLook::kUpscaled : UpLook::kHold;
    if (both) {
        s.held = 0;
        if (!s.current) return UpLook::kUpscaled;
        if (++s.clean < kUpBackFrames) return UpLook::kCurrent;
        s.current = false, s.clean = 0;
        return UpLook::kUpscaled;
    }
    s.clean = 0;
    if (s.current) return UpLook::kCurrent;
    if (++s.held <= kUpHoldFrames) return UpLook::kHold;
    s.current = true, s.held = 0;
    return UpLook::kCurrent;
}

// Focus quality, below DLAA: why an image wasn't published (the last one held), counted once a second
// (up_second_log). The eyes: our deferred list ran and redrew, without an eye upscaled. The others: our deferred list
// didn't draw the final pass again (the game list's redraw isn't published below DLAA either).
enum UpHold : uint8_t {
    kUpHoldEye0,
    kUpHoldEye1,
    kUpHoldCapture,      // the final pass not captured for our deferred list (aa_capture_final's line says why)
    kUpHoldDescriptors,  // its descriptors rewritten after it was recorded
    kUpHoldOld,          // the capture frames old
    kUpHoldNoList,       // no list of ours for that queue
    kUpHoldRingBusy,     // our lists' ring busy
    kUpHoldRead,         // a texture it reads can't be read exactly
    kUpHoldReset,        // our list didn't reset
    kUpHoldClose,        // our list didn't close
    kUpHolds
};
inline const char* up_hold_name(int why) {
    static const char* const kNames[kUpHolds] = {"eye 0 not upscaled",
                                                 "eye 1 not upscaled",
                                                 "the final pass not captured",
                                                 "its descriptors rewritten",
                                                 "the capture frames old",
                                                 "no list of ours for the queue",
                                                 "our ring busy",
                                                 "a read not exact",
                                                 "our list not reset",
                                                 "our list not closed"};
    return why >= 0 && why < kUpHolds ? kNames[why] : "?";
}
// One second's focus-quality counts (deltas): views upscaled, images published, the game list's final passes held or
// not drawn again (each frame below DLAA: not a hold of the image), holds by why, and the longest gap between published
// images (ms, an image still held counted to now).
struct UpSecond {
    uint64_t views = 0, published = 0, gameHeld = 0, skipped = 0, held[kUpHolds] = {}, longestMs = 0;
    uint64_t current = 0;  // images of the current frame's own focus views (UpLook::kCurrent), of `published`
};
// Whether the second's line speaks: anything happened below DLAA, the game list's holds and skips alone included.
inline bool up_second_speaks(const UpSecond& d) {
    bool any = d.views || d.published || d.gameHeld || d.skipped;
    for (const uint64_t h : d.held) any = any || h;
    return any;
}
// The holds by why, e.g. "2 eye 1 not upscaled, 1 our ring busy"; "none".
inline std::string up_second_held(const UpSecond& d) {
    std::string t;
    for (int i = 0; i < kUpHolds; ++i)
        if (d.held[i]) t += (t.empty() ? "" : ", ") + std::to_string(d.held[i]) + " " + up_hold_name(i);
    return t.empty() ? "none" : t;
}

// A focus view's DLSS mode from its drawn and output sizes, both axes: DLAA (the same), else by the pair's mean share
// (quality from 62%, balanced from 54%, else performance); `why` notes a pair that isn't one share both ways (each axis
// within its rounding to even). None when no mode fits: drawn larger than the output, under kUpMinDrawn, or one axis
// at the output's size while the other is smaller.
constexpr uint32_t kUpMinDrawn = 16;  // (focus_drawn_size's floor)
enum class UpscalePair : uint8_t { kDlaa, kQuality, kBalanced, kPerformance, kNone };
inline UpscalePair upscale_pair(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, const char*& why) {
    why = nullptr;
    if (!w || !h || !ow || !oh) return why = "a size of 0", UpscalePair::kNone;
    if (w == ow && h == oh) return UpscalePair::kDlaa;
    if (w > ow || h > oh) return why = "drawn larger than the output", UpscalePair::kNone;
    if (w < kUpMinDrawn || h < kUpMinDrawn || w == ow || h == oh)
        return why = "too small to draw smaller (an axis under 16 px, or at the output's size)", UpscalePair::kNone;
    const double rx = static_cast<double>(w) / ow, ry = static_cast<double>(h) / oh;
    if (std::fabs(rx - ry) > 1.5 / ow + 1.5 / oh + 0.005) why = "not one share both ways (the mode by their mean)";
    const double share = 0.5 * (rx + ry);
    return share >= 0.62 ? UpscalePair::kQuality : share >= 0.54 ? UpscalePair::kBalanced : UpscalePair::kPerformance;
}
// Focus quality: why `share` can't be drawn for an output of outW x outH (null: it can): an axis under focus_drawn_size's
// 16 px floor at that share (the floor would draw another share that way), or a drawn size no DLSS mode takes.
inline const char* focus_share_too_small(uint32_t outW, uint32_t outH, float share) {
    if (!(share < 1.0f)) return nullptr;
    if (static_cast<double>(outW) * share < kUpMinDrawn - 0.5 || static_cast<double>(outH) * share < kUpMinDrawn - 0.5)
        return "too small to draw smaller: under 16 px a side at this share (drawn at the output's size)";
    uint32_t w = 0, h = 0;
    focus_drawn_size(outW, outH, share, w, h);
    const char* why = nullptr;
    return upscale_pair(w, h, outW, outH, why) == UpscalePair::kNone ? why : nullptr;
}

// An eye's forward axis in its NDC: (0, 0) only for a symmetric FOV (tangents left, right, up, down).
inline void axis_ndc(const float (&t)[4], float (&out)[2]) {
    const float w = t[1] - t[0], h = t[2] - t[3];
    out[0] = w > 1e-6f ? -(t[0] + t[1]) / w : 0.0f;
    out[1] = h > 1e-6f ? -(t[2] + t[3]) / h : 0.0f;
}

// The box centres in each eye's NDC from centres off the forward axis (in units of the eye's half tangent span, as the
// compositor places a focus image): plus the axis's NDC. The compositor's box is centred on tangent `off x half span`;
// the NDC origin is the FOV's middle, which an asymmetric (canted) eye's axis isn't.
inline void place_off_axis(Geometry& g, const float (&tan)[2][4]) {
    std::memcpy(g.tan, tan, sizeof(g.tan));
    g.tanKnown = true;
    for (int e = 0; e < 2; ++e) {
        float axis[2];
        axis_ndc(tan[e], axis);
        g.centre[e][0] = g.given[e][0] + axis[0];
        g.centre[e][1] = g.given[e][1] + axis[1];
    }
}

// The rectangle eye `e`'s focus view renders, in that eye's tangents (left, right, up, down): NDC [centre +- box].
inline void rendered_tangents(const Geometry& g, int e, float (&out)[4]) {
    const float* t = g.tan[e];
    const double by = g.boxY > 0 ? g.boxY : g.box;
    auto tx = [&](double ndc) { return static_cast<float>(t[0] + (ndc + 1) / 2 * (t[1] - t[0])); };
    auto ty = [&](double ndc) { return static_cast<float>(t[3] + (ndc + 1) / 2 * (t[2] - t[3])); };
    out[0] = tx(g.centre[e][0] - g.box);
    out[1] = tx(g.centre[e][0] + g.box);
    out[2] = ty(g.centre[e][1] + by);
    out[3] = ty(g.centre[e][1] - by);
}

// The focus view's size: the box at `scale` focus pixels per eye pixel, each way (even, at least 16), within the room
// (the second slice is the atlas: two focus views side by side need 2 x focusW <= 2 x eyeW and focusH <= eyeH). A size
// that doesn't fit is scaled down whole (aspect kept) and `capped` set (the caller logs it: never a silent cap).
inline void focus_size(Geometry& g, double scale, double scaleY) {
    if (!(scaleY > 0) || !std::isfinite(scaleY)) scaleY = scale;
    const double boxY = g.boxY > 0 ? g.boxY : g.box;
    double w = g.eyeW * g.box * scale, h = g.eyeH * boxY * scaleY;
    if (!std::isfinite(w) || !(w > 0)) w = 16;  // (geometry_usable refuses these first; never a cast of a NaN)
    if (!std::isfinite(h) || !(h > 0)) h = 16;
    auto asked = [](double v) { return static_cast<uint32_t>(std::clamp(v, 16.0, 2147483646.0)) & ~1u; };
    g.askedW = asked(w);
    g.askedH = asked(h);
    g.capped = false;
    const double fit = std::min(w > g.eyeW ? g.eyeW / w : 1.0, h > g.eyeH ? g.eyeH / h : 1.0);
    if (fit < 1.0) {
        w *= fit;
        h *= fit;
        g.capped = true;
    }
    w = std::clamp(w, 16.0, static_cast<double>(std::max<uint32_t>(16, g.eyeW)));
    h = std::clamp(h, 16.0, static_cast<double>(std::max<uint32_t>(16, g.eyeH)));
    auto even = [](double v) { return std::max<uint32_t>(16, static_cast<uint32_t>(v) & ~1u); };
    g.focusW = std::min(even(w), std::max<uint32_t>(16, g.eyeW & ~1u));
    g.focusH = std::min(even(h), std::max<uint32_t>(16, g.eyeH & ~1u));
}

// Whether a frame's geometry can be used: an eye size, a box in (0, 1] each way, centres and densities finite (the box
// as a mod passed it; a NaN or 0 would make inverse scales infinite). False with `why`.
inline bool geometry_usable(const Geometry& g, double scale, double scaleY, std::string* why) {
    auto bad = [&](const char* w) {
        if (why) *why = w;
        return false;
    };
    if (!g.eyeW || !g.eyeH) return bad("no eye size yet");
    if (!std::isfinite(g.box) || !(g.box > 0) || g.box > 1) return bad("the box isn't in (0, 1]");
    if (!std::isfinite(g.boxY) || g.boxY < 0 || g.boxY > 1) return bad("the box's height isn't in [0, 1]");
    for (const auto& c : g.centre)
        for (const float v : c)
            if (!std::isfinite(v) || std::fabs(v) > 2) return bad("a box centre isn't finite or is off the view");
    if (!std::isfinite(scale) || !(scale > 0)) return bad("the density isn't a finite number above 0");
    if (!std::isfinite(scaleY) || scaleY < 0) return bad("the height density isn't finite");
    return true;
}

// Focus view `eye` in the second slice: side by side from its top-left.
inline D3D12_VIEWPORT focus_viewport(const Geometry& g, int eye, float minDepth = 0, float maxDepth = 1) {
    return {static_cast<float>(eye * g.focusW), 0.0f,     static_cast<float>(g.focusW),
            static_cast<float>(g.focusH),       minDepth, maxDepth};
}

// The constants for one pass (dxil_rewrite.h rows; 4 floats a row), `focus` the flag of row 6:
//  rows 0/1: each eye's clip remap (scale.xy, offset.xy): the focus view sees NDC' = (NDC - centre) / box;
//  rows 2-5: each focus view's pixel map back to its eye's pixels in the atlas (focusOrigin.xy, eyeOrigin.xy; inv.xy).
inline void remap_rows(const Geometry& g, bool focus, float (&rows)[kRows * 4]) {
    std::memset(rows, 0, sizeof(rows));
    const double bx = g.box, by = g.boxY > 0 ? g.boxY : g.box;
    for (int e = 0; e < 2; ++e) {
        const double cx = g.centre[e][0], cy = g.centre[e][1];
        float* clip = rows + 4 * e;
        clip[0] = static_cast<float>(1.0 / bx);
        clip[1] = static_cast<float>(1.0 / by);
        clip[2] = static_cast<float>(-cx / bx);
        clip[3] = static_cast<float>(-cy / by);
        if (focus && g.focusW && g.focusH) {  // (NDC' += 2 shift / size: clip' = clip * scale + offset * w)
            clip[2] += static_cast<float>(2.0 * g.shift[e][0] / g.focusW);
            clip[3] -= static_cast<float>(2.0 * g.shift[e][1] / g.focusH);
        }
        const D3D12_VIEWPORT v = focus_viewport(g, e);
        float* map = rows + 8 + 8 * e;
        map[0] = v.TopLeftX;
        map[1] = v.TopLeftY;
        map[2] = static_cast<float>(e * g.eyeW + g.eyeW / 2.0 * (cx + 1 - bx));
        map[3] = static_cast<float>(g.eyeH / 2.0 * (1 - cy - by));
        map[4] = static_cast<float>(g.eyeW * bx / v.Width);
        map[5] = static_cast<float>(g.eyeH * by / v.Height);
    }
    rows[24] = focus ? 1.0f : 0.0f;
    rows[27] = g.companion ? 0.0f : 1.0f;  // (the focus views' array slice: 1 in slice 1, 0 in a focus texture)
    rows[28] = static_cast<float>(2 * g.eyeW);
    rows[29] = static_cast<float>(g.eyeH);
    // (3.w, 5.w: a UV over the atlas to one over the store the focus views are read from: exactly 1 in slice 1)
    rows[15] = g.companion && g.focusW ? static_cast<float>(static_cast<double>(g.eyeW) / g.focusW) : 1.0f;
    rows[23] = g.companion && g.focusH ? static_cast<float>(static_cast<double>(g.eyeH) / g.focusH) : 1.0f;
}

// Texture detail per view: the mip levels the twins' pixel shaders add to their implicit-LOD samples, row 6.y in an eye
// and 6.z in a focus view (dxil Options::mipBias). Clamped to 0-4 (a NaN: 0): never sharper than the game, and past
// 4 levels nothing a player would want.
inline float periphery_mip_clamp(float levels) {
    return std::isfinite(levels) ? std::clamp(levels, 0.0f, 4.0f) : 0.0f;
}
inline void periphery_mip_rows(float (&rows)[kRows * 4], float eyes, float focus) {
    rows[25] = periphery_mip_clamp(eyes);
    rows[26] = periphery_mip_clamp(focus);
}

// Focus quality (ace_multiview_focus_mip): the focus views' texture detail for their drawn size, log2(drawn / output)
// over both axes (-0.58, -0.79, -1 at 67, 58, 50%), clamped to -2..0 (a NaN: 0): sharper for the upscaler, never
// coarser; the eyes keep periphery_mip_clamp's 0..4.
inline float focus_mip_clamp(float levels) {
    return std::isfinite(levels) ? std::clamp(levels, -2.0f, 0.0f) : 0.0f;
}
inline float focus_mip_levels(uint32_t drawnW, uint32_t drawnH, uint32_t outW, uint32_t outH) {
    if (!drawnW || !drawnH || !outW || !outH) return 0.0f;
    return static_cast<float>(0.5 *
                              std::log2((static_cast<double>(drawnW) * drawnH) / (static_cast<double>(outW) * outH)));
}
inline void focus_mip_rows(float (&rows)[kRows * 4], float focus) {
    rows[26] = focus_mip_clamp(focus);
}

// Row 7's resolved slots (z: 0-31, w: 32-63) as their bits (the pixel shader reads them as words).
// Rows 8-15: each resolved slot's index value at uint (slot & 31).
inline void mask_bits(float (&rows)[kRows * 4], uint64_t bits, const uint32_t (&values)[32]) {
    const uint32_t lo = static_cast<uint32_t>(bits), hi = static_cast<uint32_t>(bits >> 32);
    std::memcpy(rows + 30, &lo, 4);
    std::memcpy(rows + 31, &hi, 4);
    std::memcpy(rows + 32, values, sizeof(values));
}

// ACE-style single-pass stereo: two viewports of one size side by side from the target's left (an eye each).
inline bool stereo_viewports(uint32_t n, const D3D12_VIEWPORT* v) {
    return n == 2 && v && v[0].TopLeftX == 0 && v[0].TopLeftY == 0 && v[1].TopLeftY == 0 && v[0].Width == v[1].Width &&
           v[0].Height == v[1].Height && v[1].TopLeftX == v[0].Width && v[0].Width >= 64;
}

// A side-by-side pair each a quarter of its target's width (a game's half-resolution stereo pair in a full-width
// target): widened to the target's halves (Options::widenQuarterStereo). False: not such a pair.
inline bool quarter_stereo_widen(const D3D12_VIEWPORT* v, uint64_t targetWidth, D3D12_VIEWPORT (&out)[2]) {
    if (!targetWidth || !stereo_viewports(2, v) || std::fabs(v[0].Width * 4.0 - static_cast<double>(targetWidth)) > 4)
        return false;
    out[0] = v[0];
    out[1] = v[1];
    out[0].Width = out[1].Width = out[1].TopLeftX = static_cast<float>(targetWidth / 2);
    return true;
}
// The target width a quarter-width pair is measured against: the bound room's, else the bound target's that isn't a
// room (rooms off, or this target refused one: widened all the same, as the replay does). 0: not widened (the mod
// didn't opt in, the switch is off, or no target is known).
inline uint64_t quarter_widen_width(bool optIn, bool switchOn, uint64_t roomWidth, uint64_t plainWidth) {
    if (!optIn || !switchOn) return 0;
    return roomWidth ? roomWidth : plainWidth;
}
inline bool quarter_stereo_widen(const D3D12_RECT* r, uint64_t targetWidth, D3D12_RECT (&out)[2]) {
    const LONG w = r[0].right - r[0].left;
    if (!targetWidth ||
        !(r[0].left == 0 && r[0].top == 0 && r[1].top == 0 && r[1].left == r[0].right && r[1].right - r[1].left == w &&
          r[0].bottom == r[1].bottom) ||
        std::llabs(static_cast<long long>(w) * 4 - static_cast<long long>(targetWidth)) > 4)
        return false;
    const LONG half = static_cast<LONG>(targetWidth / 2);
    out[0] = {0, 0, half, r[0].bottom};
    out[1] = {half, 0, static_cast<LONG>(targetWidth), r[1].bottom};
    return true;
}

// The scene colour's composite (a transparency composite: it reads rooms the stereo passes drew and writes the lit
// scene) made again on slice 1 with the chain off: on (ace_multiview_oit_composite), it writes the stereo-drawn scene
// colour, every room it reads was drawn by the stereo passes this frame or last (not the scene colour itself), and it
// reads nothing in the eye layout (an atlas-size texture outside the room, a veil, a hand-back).
inline bool scene_composite(bool on, bool writesScene, uint32_t roomReads, uint32_t roomReadsDrawn, bool readsScene,
                            uint32_t atlasOther, uint32_t veils, uint32_t hands) {
    return on && writesScene && roomReads && roomReadsDrawn == roomReads && !readsScene && !atlasOther && !veils &&
           !hands;
}
// A multisampled room's state msaa_again may add NON_PIXEL_SHADER_RESOURCE to for its read: a read-only one (the
// generic read bits, a read-only depth's DEPTH_READ), never COMMON or one with a write bit.
inline bool msaa_read_state(D3D12_RESOURCE_STATES st) {
    const auto reads =
        static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_GENERIC_READ | D3D12_RESOURCE_STATE_DEPTH_READ);
    return st != D3D12_RESOURCE_STATE_COMMON && !(st & ~reads);
}

// A multisampled depth room our depth copy can read through its R32_FLOAT view: a typeless 32-bit one only (a view's
// format must match a typed resource's: an R32_FLOAT view of a D32_FLOAT texture is invalid).
inline bool msaa_depth_viewable(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R32_TYPELESS;
}

// A mask producer's room read (focus screen masks): what its focus draw reads for it. Under MSAA the game makes its
// single-sample depth (a 32-bit float room) from the multisampled depth with a compute pass the chain off keeps
// single, so that room's slice 1 holds no focus depth: read as it is, a deferred shadow producer finds no geometry and
// the focus views come out fully lit. Such a read gets its slice 1 filled first from the multisampled depth's slice 1
// (sample 0, our compute); one made from that depth that can't be filled refuses the producer (its readers read the eye
// masks). Every other read (single-sample depth, the chain on, no lineage to the multisampled depth) reads slice 1 as
// before. `passesUp`: passes from the multisampled depth in the pass graph (0: no lineage).
enum class ProducerRead : uint8_t { kSlice1, kFillFromMsDepth, kRefuse };
inline ProducerRead producer_room_read(uint32_t samples, DXGI_FORMAT format, uint32_t depthSamples,
                                       DXGI_FORMAT depthFormat, bool sameSize, uint32_t passesUp, bool chainOn,
                                       const char*& why) {
    if (depthSamples < 2)
        return why = "the scene depth single-sample: its slice 1 read as before", ProducerRead::kSlice1;
    if (chainOn) return why = "the post chain on: its writer made again on slice 1", ProducerRead::kSlice1;
    if (!passesUp)
        return why = "not made from the multisampled depth (no lineage): its slice 1 read as before",
               ProducerRead::kSlice1;
    if (passesUp > 2) return why = "three or more passes from the multisampled depth", ProducerRead::kRefuse;
    if (samples != 1 || (format != DXGI_FORMAT_R32_FLOAT && format != DXGI_FORMAT_R32_TYPELESS))
        return why = "made from the multisampled depth but not a single-sample 32-bit float texture",
               ProducerRead::kRefuse;
    if (!sameSize) return why = "not the multisampled depth's size", ProducerRead::kRefuse;
    if (!msaa_depth_viewable(depthFormat))
        return why = "the multisampled depth isn't R32_TYPELESS (no R32_FLOAT view of it)", ProducerRead::kRefuse;
    return why = "made from the multisampled depth by a pass kept single: its slice 1 filled from the depth's slice 1",
           ProducerRead::kFillFromMsDepth;
}

// A list's resource states as its barriers leave them ((resource, subresource), UINT_MAX: all of it), and the
// split barriers begun and not ended yet (their subresources in no known state). `mirror`: a room texture's slice-1
// subresource the core moved with the game's barrier (barrierHook mirrors a per-subresource one), UINT_MAX: none; it
// is booked as the game's own is, so a slice-1 lookup never falls back to an all-subresources state a later
// per-subresource barrier moved on.
template <class States, class Open, class Res>
inline void record_transition(States& states, Open& open, Res* r, uint32_t sub, D3D12_RESOURCE_STATES after,
                              D3D12_RESOURCE_BARRIER_FLAGS flags, uint32_t mirror = UINT32_MAX) {
    const auto set = [&](uint32_t at) {
        if (at == UINT32_MAX) states.erase(states.lower_bound({r, 0}), states.upper_bound({r, UINT32_MAX}));
        states[{r, at}] = after;
    };
    if (flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) {
        open.insert({r, sub});
        if (mirror != UINT32_MAX) open.insert({r, mirror});
        return;
    }
    if (flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY) {
        open.erase({r, sub});
        if (mirror != UINT32_MAX) open.erase({r, mirror});
    }
    set(sub);
    if (mirror != UINT32_MAX && sub != UINT32_MAX) set(mirror);
}
enum class ListStateIs : uint8_t { kKnown, kNotInList, kInFlight };
// A subresource's state in the list: known, not set by its barriers, or in a split barrier's flight (no state).
template <class States, class Open, class Res>
inline ListStateIs list_state(const States& states, const Open& open, Res* r, uint32_t sub,
                              D3D12_RESOURCE_STATES& out) {
    if (open.count({r, sub}) || open.count({r, UINT32_MAX})) return ListStateIs::kInFlight;
    if (const auto it = open.lower_bound({r, 0}); sub == UINT32_MAX && it != open.end() && it->first == r)
        return ListStateIs::kInFlight;  // (the whole resource asked: any subresource in flight)
    if (const auto it = states.find({r, sub}); it != states.end()) return out = it->second, ListStateIs::kKnown;
    if (const auto it = states.find({r, UINT32_MAX}); it != states.end()) return out = it->second, ListStateIs::kKnown;
    return ListStateIs::kNotInList;
}
// A closed list's end states into the book of closed states: per resource its all-subresources state first (it came
// before the per-subresource ones left in `end`), then those; a resource with a split barrier still open is dropped
// (no state of it is exact). `make(state)`: the book's entry.
template <class Closed, class End, class Open, class Make>
inline void closed_apply(Closed& closed, const End& end, const Open& open, Make&& make) {
    for (const auto& [key, st] : end)
        if (key.second == UINT32_MAX) {
            closed.erase(closed.lower_bound({key.first, 0}), closed.upper_bound({key.first, UINT32_MAX}));
            closed[key] = make(st);
        }
    for (const auto& [key, st] : end)
        if (key.second != UINT32_MAX) closed[key] = make(st);
    for (const auto& key : open)
        closed.erase(closed.lower_bound({key.first, 0}), closed.upper_bound({key.first, UINT32_MAX}));
}

// Widened flags passes (ace_multiview_flags_eyes_game): why a stereo draw in one wasn't split (the eyes by the game's
// pipeline, the focus views by its focus-flag twin), for the per-second line. kFlagsSplit: it was.
enum FlagsSplitWhy : uint8_t {
    kFlagsSplit,
    kFlagsNotDoubled,     // the draw wasn't doubled at all (its twin not ready or refused, left to the eyes)
    kFlagsNoTwinRecord,   // no twin record for its pipeline
    kFlagsFlagPending,    // its focus-flag twin not made yet
    kFlagsFlagRefused,    // its focus-flag twin refused
    kFlagsEyesOnlyPhase,  // doubling off for the list, or the GPU profile's eyes-only phase
    kFlagsWhys
};
inline constexpr const char* kFlagsSplitNames[kFlagsWhys] = {"split",
                                                             "not doubled (its twin not ready or refused)",
                                                             "no twin record",
                                                             "its focus-flag twin not made yet",
                                                             "its focus-flag twin refused",
                                                             "doubling off or the GPU profile's eyes-only phase"};
inline FlagsSplitWhy flags_split_why(bool doubled, bool doubling, bool twinRecord, bool flagTwin, bool flagRefused) {
    if (!doubled) return kFlagsNotDoubled;
    if (!twinRecord) return kFlagsNoTwinRecord;
    if (!flagTwin) return flagRefused ? kFlagsFlagRefused : kFlagsFlagPending;
    if (!doubling) return kFlagsEyesOnlyPhase;
    return kFlagsSplit;
}
// The rooms widened flags passes drew into (their rect clears made whole). A room the game re-creates is added; one it
// releases is forgotten (a texture made later at its address isn't a flags room); full, the oldest gives way.
struct FlagsRoomList {
    static constexpr size_t kMost = 8;
    std::vector<const void*> rooms;
    bool add(const void* r) {
        if (!r || std::find(rooms.begin(), rooms.end(), r) != rooms.end()) return false;
        if (rooms.size() >= kMost) rooms.erase(rooms.begin());
        rooms.push_back(r);
        return true;
    }
    bool forget(const void* r) {
        const auto it = std::find(rooms.begin(), rooms.end(), r);
        if (it == rooms.end()) return false;
        rooms.erase(it);
        return true;
    }
    bool has(const void* r) const { return std::find(rooms.begin(), rooms.end(), r) != rooms.end(); }
};

// Why scene_composite said no (null: it says yes), for its log line.
inline const char* scene_composite_why(bool on, bool writesScene, uint32_t roomReads, uint32_t roomReadsDrawn,
                                       bool readsScene, uint32_t atlasOther, uint32_t veils, uint32_t hands) {
    if (!on) return "the switch off (ace_multiview_oit_composite=0)";
    if (!writesScene) return "it doesn't write the scene colour";
    if (!roomReads) return "it reads no room texture";
    if (readsScene) return "it reads the scene colour it writes";
    if (atlasOther || veils || hands) return "it reads an eye-layout texture outside the rooms (a veil, a hand-back)";
    if (roomReadsDrawn != roomReads) return "a room it reads had no focus pass drawn into it this frame or last";
    return nullptr;
}

// A depth derivative a focus view's screen-space read takes our depth copy for (mask_depth_derived): a single-sample
// 32-bit float room (`r32`) of the copy's size, made from the scene depth by at most two passes (`passesUp`, 0: no
// lineage found), its own slice 1 not drawn by focus passes, our copy of the depth's slice 1 made in the last 2 frames.
// Why not (null: taken), in the order a line names it: `copyMade` focus_aa's depth copy exists (it is made only with the
// core's focus AA on its auto triggers).
inline const char* depth_derivative_why(uint32_t samples, bool r32, bool copyMade, bool sameSize, uint32_t passesUp,
                                        bool slice1Drawn, bool copyFresh) {
    if (samples != 1) return "multisampled (our depth copy is single-sample: MSAA not covered)";
    if (!r32) return "not a 32-bit float texture";
    if (!copyMade) return "no depth copy of ours (focus_aa off, not on its auto triggers, or no stereo depth pass yet)";
    if (!sameSize) return "not the depth copy's size";
    if (slice1Drawn) return "its own slice 1 holds focus views";
    if (!passesUp) return "not made from the scene depth (no lineage in the pass graph)";
    if (passesUp > 2) return "three or more passes from the scene depth";
    if (!copyFresh) return "our depth copy not made in the last 2 frames";
    return nullptr;
}
inline bool depth_derivative(uint32_t samples, bool r32, bool sameSize, uint32_t passesUp, bool slice1Drawn,
                             bool copyFresh) {
    return !depth_derivative_why(samples, r32, true, sameSize, passesUp, slice1Drawn, copyFresh);
}

// Rooms whose slice 1 holds the focus views: every target (each render target and the depth) of a pass that drew focus
// views, this frame or last (scene_composite's inputs). Every target, not only the first: ACE's per-eye transparents
// write their accumulation and reveal in one pass, and its composite reads both.
struct SliceDrawn {
    std::unordered_set<const void*> now, last;
    void pass(const void* const* targets, uint32_t n, uint32_t focusDraws) {
        if (!focusDraws) return;
        for (uint32_t i = 0; i < n; ++i)
            if (targets[i]) now.insert(targets[i]);
    }
    void frame() {
        last.swap(now);
        now.clear();
    }
    bool drawn(const void* r) const { return now.count(r) != 0 || last.count(r) != 0; }
};

// The four viewports and scissors of a stereo pass: the game's two, then the focus views (in the second slice).
inline void four_views(const Geometry& g, const D3D12_VIEWPORT (&eyes)[2], D3D12_VIEWPORT (&out)[4],
                       D3D12_RECT (&rects)[4],
                       const D3D12_RECT* eyeRects /* the game's two scissors, or null: the viewports' */) {
    for (int i = 0; i < 2; ++i) {
        out[i] = eyes[i];
        out[2 + i] = focus_viewport(g, i, eyes[i].MinDepth, eyes[i].MaxDepth);
        rects[i] = eyeRects ? eyeRects[i]
                            : D3D12_RECT{static_cast<LONG>(eyes[i].TopLeftX), static_cast<LONG>(eyes[i].TopLeftY),
                                         static_cast<LONG>(eyes[i].TopLeftX + eyes[i].Width),
                                         static_cast<LONG>(eyes[i].TopLeftY + eyes[i].Height)};
        rects[2 + i] = {static_cast<LONG>(out[2 + i].TopLeftX), 0,
                        static_cast<LONG>(out[2 + i].TopLeftX + out[2 + i].Width),
                        static_cast<LONG>(out[2 + i].Height)};
    }
}

}  // namespace simqvfr::mv12
