// The D3D12 multi-view service's pure parts (d3d12_multiview.h), checked offline (tests/d3d12_multiview_test.cpp):
// which textures get a room slice, the focus views' sizes and places in that slice, the remap constants the rewritten
// shaders read (dxil_rewrite.h's rows), the four viewports of a stereo pass, and the deep copy of a pipeline stream.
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

// ---- the coverage gate: focus views shown only once the stereo passes are drawn into them whole ----

// Each frame: the stereo passes' draws made twice (drawn into the focus views) and those still waiting for their twin.
// Draws that never get one (not a stereo vertex shader, a refused twin or root signature) don't count: they are the
// game's by design or logged. On after `frames` frames in a row at `share` or more; off at the first frame below it.
// A frame with no stereo draw (a menu, a loading screen) changes nothing.
struct CoverageGate {
    double share = 0.995;
    uint32_t frames = 30;
    bool on = false;
    uint32_t streak = 0;
    double last = 0;  // the last counted frame's coverage
    enum class Step { kSame, kOn, kOff };
    Step step(uint64_t made, uint64_t waiting) {
        if (made + waiting == 0) return Step::kSame;
        last = static_cast<double>(made) / static_cast<double>(made + waiting);
        if (last >= share) {
            streak = streak < UINT32_MAX ? streak + 1 : streak;
            if (!on && streak >= frames) {
                on = true;
                return Step::kOn;
            }
            return Step::kSame;
        }
        streak = 0;
        if (on) {
            on = false;
            return Step::kOff;
        }
        return Step::kSame;
    }
};

// ---- a vertex shader's signature, read from its container's parts (no compiler: runs on the game's threads) ----

// The input and output signature parts (ISG1/OSG1 of DXIL, ISGN/OSGN/OSG5 of DXBC) searched for one system value, by
// its D3D_NAME (8 SV_InstanceID, 5 SV_ViewportArrayIndex) or its semantic name. Bounds-checked: a container that isn't
// one, or a part out of its bounds, answers false.
inline bool read_u32(const uint8_t* p, size_t size, size_t at, uint32_t& out) {
    if (at > size || size - at < 4) return false;
    std::memcpy(&out, p + at, 4);
    return true;
}
inline bool same_name(const uint8_t* p, size_t size, size_t at, const char* name) {
    for (size_t i = 0;; ++i) {
        if (at + i >= size) return false;
        auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
        const char a = lower(static_cast<char>(p[at + i])), b = lower(name[i]);  // (HLSL semantics ignore case)
        if (a != b) return false;
        if (!b) return true;
    }
}
inline bool signature_has(const uint8_t* p, size_t size, bool output, uint32_t systemValue, const char* name) {
    uint32_t parts = 0, total = 0;  // (a container cut short of its own size answers no)
    if (size < 32 || std::memcmp(p, "DXBC", 4) != 0 || !read_u32(p, size, 24, total) || total > size ||
        !read_u32(p, size, 28, parts) || parts > 64)
        return false;
    for (uint32_t i = 0; i < parts; ++i) {
        uint32_t at = 0, length = 0;
        if (!read_u32(p, size, 32 + 4 * static_cast<size_t>(i), at) ||
            !read_u32(p, size, static_cast<size_t>(at) + 4, length))
            return false;
        const uint8_t* f = p + at;     // (read_u32 checked at + 8 <= size)
        size_t stride = 0, first = 0;  // an element's size; the offset of its name field
        if (std::memcmp(f, output ? "OSG1" : "ISG1", 4) == 0)
            stride = 32, first = 4;
        else if (std::memcmp(f, output ? "OSGN" : "ISGN", 4) == 0)
            stride = 24, first = 0;
        else if (output && std::memcmp(f, "OSG5", 4) == 0)
            stride = 28, first = 4;
        else
            continue;
        const size_t base = static_cast<size_t>(at) + 8;
        if (length > size - base) return false;
        const uint8_t* part = p + base;
        uint32_t count = 0, offset = 0;
        if (!read_u32(part, length, 0, count) || !read_u32(part, length, 4, offset)) return false;
        for (uint32_t e = 0; e < count; ++e) {
            const size_t el = offset + static_cast<size_t>(e) * stride;
            uint32_t nameAt = 0, value = 0;
            if (!read_u32(part, length, el + first, nameAt) || !read_u32(part, length, el + first + 8, value))
                return false;
            if (value == systemValue || same_name(part, length, nameAt, name)) return true;
        }
    }
    return false;
}
// A stereo vertex shader: reads SV_InstanceID, writes SV_ViewportArrayIndex.
inline bool stereo_signature(const void* code, size_t size) {
    const auto* p = static_cast<const uint8_t*>(code);
    return p && signature_has(p, size, false, 8, "SV_InstanceID") &&
           signature_has(p, size, true, 5, "SV_ViewportArrayIndex");
}

// What delayed the first frame, from our hooks' own time and D3D12's pipeline time (both summed over the game's
// threads) against the wall time since the hooks went in: ours past a tenth of it; else the game's pipelines compiled
// in D3D12 (the driver) when they took half of it; else the game's own loading.
enum class LaunchVerdict { kOurs, kPipelinesCompiled, kGameLoading };
inline LaunchVerdict launch_verdict(double oursMs, double pipelinesD3d12Ms, double wallMs) {
    if (oursMs > 0.1 * wallMs) return LaunchVerdict::kOurs;
    if (pipelinesD3d12Ms > 0.5 * wallMs) return LaunchVerdict::kPipelinesCompiled;
    return LaunchVerdict::kGameLoading;
}

// ---- F1b stage 1 (option A): the game's post passes made a second time on slice 1, at the same coordinates ----

// The stages a mod opts into (SqvfrD3D12MultiViewStart::stages, appended 2026-12-15): none for a mod built before it.
inline constexpr uint32_t kStagePost = 1;    // full-screen draws and dispatches into room textures doubled on slice 1
inline constexpr uint32_t kStagePerEye = 2;  // per-eye draws into room targets drawn a second time into the focus view
inline constexpr uint32_t kStageDlss = 4;    // DLSS per focus view: the mod upscales them (focus_source, focus_copy,
                                             // focus_hand_back), needs kStagePost

// A compute shader's thread group size from its container's PSV0 part (PSVRuntimeInfo2, validator 1.6 on: bytes 36-47
// of the runtime info; its stage byte at 24 says compute). False: no PSV0, an older one, or not a compute shader.
inline bool psv_numthreads(const void* code, size_t size, uint32_t (&out)[3]) {
    const auto* p = static_cast<const uint8_t*>(code);
    uint32_t parts = 0, total = 0;
    if (!p || size < 32 || std::memcmp(p, "DXBC", 4) != 0 || !read_u32(p, size, 24, total) || total > size ||
        !read_u32(p, size, 28, parts) || parts > 64)
        return false;
    for (uint32_t i = 0; i < parts; ++i) {
        uint32_t at = 0, length = 0;
        if (!read_u32(p, size, 32 + 4 * static_cast<size_t>(i), at) ||
            !read_u32(p, size, static_cast<size_t>(at) + 4, length))
            return false;
        if (std::memcmp(p + at, "PSV0", 4) != 0) continue;
        const size_t base = static_cast<size_t>(at) + 8;
        if (length > size - base) return false;
        uint32_t infoSize = 0;
        if (!read_u32(p + base, length, 0, infoSize) || infoSize < 48 || infoSize > length - 4) return false;
        const uint8_t* info = p + base + 4;
        if (info[24] != 5) return false;  // PSVShaderKind::Compute
        for (int k = 0; k < 3; ++k) std::memcpy(&out[k], info + 36 + 4 * k, 4);
        return out[0] && out[1] && out[2];
    }
    return false;
}

// Whether a shader declares a UAV (PSV0's resource bindings: a typed, raw or structured UAV): 1 yes, 0 no, -1 not known
// (no PSV0, a DXBC container, or one cut short). A per-eye draw whose shaders write a UAV is never made again.
inline int psv_declares_uav(const void* code, size_t size) {
    const auto* p = static_cast<const uint8_t*>(code);
    uint32_t parts = 0, total = 0;
    if (!p || size < 32 || std::memcmp(p, "DXBC", 4) != 0 || !read_u32(p, size, 24, total) || total > size ||
        !read_u32(p, size, 28, parts) || parts > 64)
        return -1;
    for (uint32_t i = 0; i < parts; ++i) {
        uint32_t at = 0, length = 0;
        if (!read_u32(p, size, 32 + 4 * static_cast<size_t>(i), at) ||
            !read_u32(p, size, static_cast<size_t>(at) + 4, length))
            return -1;
        if (std::memcmp(p + at, "PSV0", 4) != 0) continue;
        const size_t base = static_cast<size_t>(at) + 8;
        if (length > size - base) return -1;
        const uint8_t* part = p + base;
        uint32_t infoSize = 0, count = 0, entry = 0;
        if (!read_u32(part, length, 0, infoSize) || !read_u32(part, length, 4 + static_cast<size_t>(infoSize), count))
            return -1;
        if (!count) return 0;
        const size_t first = 8 + static_cast<size_t>(infoSize) + 4;
        if (!read_u32(part, length, first - 4, entry) || entry < 16) return -1;
        for (uint32_t k = 0; k < count; ++k) {
            uint32_t type = 0;  // PSVResourceType: 6-9 the UAVs (typed, raw, structured, with a counter)
            if (!read_u32(part, length, first + static_cast<size_t>(k) * entry, type)) return -1;
            if (type >= 6 && type <= 9) return 1;
        }
        return 0;
    }
    return -1;
}

// A dispatch over the eye atlas cut to the focus views' area (0, 0 to areaW x areaH in slice 1): each axis's groups x
// numthreads x k pixels a thread (1, 2, 4, 8 or 16) must cover the atlas once (the game's own dispatch over it); then
// as few groups as cover the area. False with `why`: a dispatch that covers part of the atlas (one eye) or some other
// grid (the focus views would be left half done or read with another eye's constants).
struct DispatchCut {
    uint32_t groups[3] = {};
    uint32_t perThread[2] = {};
    const char* why = nullptr;
};
// The pixels a thread covers when `cover` threads span `extent` once (1-16, a power of two), 0: none.
inline uint32_t per_thread(uint64_t cover, uint32_t threads, uint32_t extent) {
    for (uint32_t f = 1; f <= 16; f *= 2)
        if (cover * f >= extent && cover * f < extent + static_cast<uint64_t>(f) * threads) return f;
    return 0;
}
inline bool dispatch_cut(const uint32_t (&groups)[3], const uint32_t (&threads)[3], uint32_t atlasW, uint32_t atlasH,
                         uint32_t areaW, uint32_t areaH, DispatchCut& out) {
    out = {};
    if (!threads[0] || !threads[1]) {
        out.why = "its numthreads is 0";
        return false;
    }
    const uint64_t cover[2] = {static_cast<uint64_t>(groups[0]) * threads[0],
                               static_cast<uint64_t>(groups[1]) * threads[1]};
    const uint32_t kx = per_thread(cover[0], threads[0], atlasW), ky = per_thread(cover[1], threads[1], atlasH);
    // One eye's width at some k pixels a thread is the atlas's at 2k: the same groups fit both. Taken as the atlas
    // only when its height agrees (the same k each way) and the eye reading doesn't; else kept single.
    const uint32_t keye = per_thread(cover[0], threads[0], atlasW / 2);
    if (keye && !(kx && ky == kx && keye != ky)) {
        out.why = "its groups cover one eye's width (a per-eye dispatch, or not told apart from one: kept single)";
        return false;
    }
    if (!kx) {
        out.why = "its groups don't cover the atlas's width once";
        return false;
    }
    if (!ky) {
        out.why = "its groups don't cover the atlas's height once";
        return false;
    }
    const uint32_t k[2] = {kx, ky}, area[2] = {areaW, areaH};
    for (int a = 0; a < 2; ++a) {
        const uint64_t step = static_cast<uint64_t>(threads[a]) * k[a];
        out.groups[a] = static_cast<uint32_t>(std::min<uint64_t>(groups[a], (area[a] + step - 1) / step));
        out.perThread[a] = k[a];
    }
    out.groups[2] = groups[2];
    return true;
}

// A texture the doubled passes read that is the atlas at 1 / 2^k each way (k 1-5: a veil, bloom or blur level of the
// eyes): resampled per focus box into a texture of ours before the doubled pass reads it. 0: not one.
inline uint32_t veil_level(uint64_t w, uint32_t h, uint32_t atlasW, uint32_t atlasH) {
    for (uint32_t k = 1; k <= 5; ++k) {
        const uint64_t lw = atlasW >> k, hw = (atlasW + (1u << k) - 1) >> k;
        const uint32_t lh = atlasH >> k, hh = (atlasH + (1u << k) - 1) >> k;
        if ((w == lw || w == hw) && (h == lh || h == hh) && w && h) return k;
    }
    return 0;
}

// The game's view of a room texture (slice 0: TEXTURE2D or TEXTURE2DMS) as slice 1's (the same mips, format and
// mapping). False: a view of another kind (an array, a buffer: never made of a room texture by a game that sees one
// layer).
inline bool slice_srv(D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
    if (v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
        const D3D12_TEX2D_SRV t = v.Texture2D;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray = {t.MostDetailedMip, t.MipLevels, 1, 1, t.PlaneSlice, t.ResourceMinLODClamp};
        return true;
    }
    if (v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
        v.Texture2DMSArray = {1, 1};
        return true;
    }
    return false;
}
// Focus textures: how the game's view of a room (`v`; null: its default view) is made again over the room's focus
// texture (one mip, one slice, single-sample, the room's format). kTop: the view reads the top mip alone, all the focus
// texture holds; kTopIfMip0: it also covers lower mips, right only where every read of it is at mip 0 (the guard's
// same-pixel loads); kRefused: `why` (static text). `ms`: a 2D multisampled view of a single-sample room (an
// MSAA-agnostic shader's), remade as one of the focus texture (its one sample); `plane`: the view's plane. (A 2D array
// view never comes here: the pass's census keeps it single first, as no slice-1 view can be made of it.)
enum class CompViewFit : uint8_t { kRefused, kTop, kTopIfMip0 };
struct CompView {
    CompViewFit fit = CompViewFit::kRefused;
    bool ms = false;
    UINT plane = 0;
    const char* why = nullptr;
};
inline CompView comp_view_fit(const D3D12_SHADER_RESOURCE_VIEW_DESC* v, bool roomTypeless, uint32_t roomMips,
                              uint32_t roomSamples) {
    CompView out;
    if (roomSamples > 1) return out.why = "a multisampled room (its focus texture is single-sample)", out;
    const uint32_t mips = roomMips ? roomMips : 1;
    UINT most = 0, levels = mips;
    float clamp = 0.0f;
    if (!v) {
        if (roomTypeless) return out.why = "a default view of a typeless room (no format to read it in)", out;
    } else if (v->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
        most = v->Texture2D.MostDetailedMip, levels = v->Texture2D.MipLevels, out.plane = v->Texture2D.PlaneSlice;
        clamp = v->Texture2D.ResourceMinLODClamp;
    } else if (v->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
        if (mips != 1) return out.why = "a multisampled view of a room with several mips", out;
        out.ms = true;
        levels = 1;
    } else {
        return out.why = "a view that is neither a 2D nor a 2D multisampled one (an array, cube, 3D or a buffer)", out;
    }
    if (most != 0) return out.why = "a view whose first mip is past the top (the focus texture has one mip)", out;
    if (levels == 0) return out.why = "a view of no mips", out;
    if (clamp != 0.0f) return out.why = "a view with a minimum LOD clamp", out;
    const uint32_t covered = levels == UINT(-1) || levels > mips ? mips : levels;
    out.fit = covered <= 1 ? CompViewFit::kTop : CompViewFit::kTopIfMip0;
    return out;
}
inline bool slice_uav(D3D12_UNORDERED_ACCESS_VIEW_DESC& v) {
    if (v.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D) return false;
    const D3D12_TEX2D_UAV t = v.Texture2D;
    v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    v.Texture2DArray = {t.MipSlice, 1, 1, t.PlaneSlice};
    return true;
}

// Descriptors of ours in the tail of the game's shader-visible heap, a ring freed by the GPU: a slot is taken while
// the list it was recorded into isn't submitted (kPending), stamped at the submission with the fence value our signal
// after it gets on that queue (stamp_of), and free again once that queue's fence has passed it. A list reset without a
// submission gives its slots back (release). False: the slots ahead are still in flight.
struct DescriptorRing {
    static constexpr uint32_t kQueues = 8;            // queues followed (a stamp names its queue)
    static constexpr uint64_t kPending = UINT64_MAX;  // recorded, not submitted yet
    static constexpr uint64_t kValueMask = (1ull << 56) - 1;
    uint32_t size = 0, cursor = 0;
    std::vector<uint64_t> stamp;  // each slot's: 0 free, kPending, or stamp_of(queue, value)
    static uint64_t stamp_of(uint32_t queue, uint64_t value) {
        return (static_cast<uint64_t>(queue + 1) << 56) | (value & kValueMask);
    }
    static bool done(uint64_t s, const uint64_t (&completed)[kQueues]) {
        if (!s) return true;
        if (s == kPending) return false;
        const uint64_t q = (s >> 56) - 1;
        return q < kQueues && (s & kValueMask) <= completed[q];
    }
    void reset(uint32_t n) {
        size = n;
        cursor = 0;
        stamp.assign(n, 0);
    }
    bool alloc(uint32_t n, const uint64_t (&completed)[kQueues], uint32_t& at) {
        if (!n || n > size) return false;
        const uint32_t start = cursor + n > size ? 0 : cursor;
        for (uint32_t i = start; i < start + n; ++i)
            if (!done(stamp[i], completed)) return false;
        for (uint32_t i = start; i < start + n; ++i) stamp[i] = kPending;
        at = start;
        cursor = start + n == size ? 0 : start + n;
        return true;
    }
    void submit(uint32_t at, uint32_t n, uint64_t s) {
        for (uint32_t i = at; i < at + n && i < size; ++i) stamp[i] = s;
    }
    void release(uint32_t at, uint32_t n) {
        for (uint32_t i = at; i < at + n && i < size; ++i)
            if (stamp[i] == kPending) stamp[i] = 0;
    }
    uint32_t busy(const uint64_t (&completed)[kQueues]) const {
        uint32_t b = 0;
        for (const uint64_t s : stamp) b += done(s, completed) ? 0 : 1;
        return b;
    }
};

// Each root signature's descriptor tables (the table census, F1b's remade tables): per parameter, the descriptors a
// table spans (bounded ranges only), which of them its ranges use and which are UAVs, whether it has an unbounded range
// (bindless) and whether that one holds UAVs, whether it holds samplers (a sampler heap's: never remade) and whether it
// is a root UAV (a buffer the pass writes). directHeap: the shaders may index the heap themselves (SM 6.6
// ResourceDescriptorHeap): what they read and write isn't in the tables.
struct TableShape {
    bool table = false, unbounded = false, sampler = false, rootUav = false;
    bool unboundedUav = false;  // an unbounded range of UAVs (a bindless pass that may write anything)
    uint32_t count = 0;
    uint64_t used = 0;  // a bit per descriptor its ranges name (count <= 64)
    uint64_t uav = 0;   // ... of them UAVs
    bool rootCbv = false;  // a root CBV: its register and space (focus_aa's projection rows)
    uint32_t cbvReg = 0, cbvSpace = 0;
    // The parameter's type (D3D12_ROOT_PARAMETER_TYPE: 0 table, 1 constants, 2 CBV, 3 SRV, 4 UAV) and, for
    // constants, how many (focus_aa's deferred redraw sets each parameter as the game did).
    uint8_t type = 0;
    uint32_t constants = 0;
    // A table's SRV ranges (focus screen masks: a shader register's descriptor in the table, bindless ones too).
    struct SrvRange {
        uint32_t space = 0, base = 0, count = 0, offset = 0;
    };
    std::vector<SrvRange> srvRanges;
    // (focus culling) a table's UAV ranges, and the register and space of root constants or a root SRV/UAV
    std::vector<SrvRange> uavRanges;
    uint32_t reg = 0, space = 0;
};
// The descriptor (from the table's start) a table gives SRV register `reg` of `space`; false: not in the table.
inline bool srv_descriptor(const TableShape& t, uint32_t space, uint32_t reg, uint32_t& at) {
    for (const TableShape::SrvRange& r : t.srvRanges)
        if (r.space == space && reg >= r.base && (r.count == UINT_MAX || reg - r.base < r.count)) {
            at = r.offset + (reg - r.base);
            return true;
        }
    return false;
}
struct RootShape {
    std::vector<TableShape> params;
    bool directHeap = false;  // D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
};
inline RootShape root_shape(const D3D12_ROOT_SIGNATURE_DESC1& d) {
    RootShape shape;
    shape.directHeap = (d.Flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) != 0;
    shape.params.resize(d.NumParameters);
    for (UINT i = 0; i < d.NumParameters; ++i) {
        const D3D12_ROOT_PARAMETER1& p = d.pParameters[i];
        TableShape& t = shape.params[i];
        t.type = static_cast<uint8_t>(p.ParameterType);
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            t.constants = p.Constants.Num32BitValues;
            t.reg = p.Constants.ShaderRegister;
            t.space = p.Constants.RegisterSpace;
        }
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV || p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            t.reg = p.Descriptor.ShaderRegister;
            t.space = p.Descriptor.RegisterSpace;
        }
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) t.rootUav = true;
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
            t.rootCbv = true;
            t.cbvReg = p.Descriptor.ShaderRegister;
            t.cbvSpace = p.Descriptor.RegisterSpace;
        }
        if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        t.table = true;
        uint32_t end = 0, at = 0;
        for (UINT k = 0, from = 0; k < p.DescriptorTable.NumDescriptorRanges; ++k) {
            const D3D12_DESCRIPTOR_RANGE1& range = p.DescriptorTable.pDescriptorRanges[k];
            const bool isUav = range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
                t.sampler = true;
                continue;
            }
            // (every range's place, past 64 too: where a register's descriptor is)
            if (range.OffsetInDescriptorsFromTableStart != D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
                from = range.OffsetInDescriptorsFromTableStart;
            if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV)
                t.srvRanges.push_back({range.RegisterSpace, range.BaseShaderRegister, range.NumDescriptors, from});
            if (isUav)
                t.uavRanges.push_back({range.RegisterSpace, range.BaseShaderRegister, range.NumDescriptors, from});
            from = range.NumDescriptors == UINT_MAX ? from : from + range.NumDescriptors;
            if (range.NumDescriptors == UINT_MAX) {
                t.unbounded = true;
                t.unboundedUav = t.unboundedUav || isUav;
                continue;
            }
            if (range.OffsetInDescriptorsFromTableStart != D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
                at = range.OffsetInDescriptorsFromTableStart;
            for (uint32_t n = 0; n < range.NumDescriptors && at + n < 64; ++n) {
                t.used |= 1ull << (at + n);
                if (isUav) t.uav |= 1ull << (at + n);
            }
            if (isUav && at + range.NumDescriptors > 64) t.unboundedUav = true;  // (UAVs past what we read)
            at += range.NumDescriptors;
            end = std::max(end, at);
        }
        // A table past 64 descriptors is a bindless one (ACE's: 131072 SRVs, bounded): not read, counted as such.
        if (end > 64) {
            t.unbounded = true;
            t.used = 0;
            t.uav = 0;
        }
        t.count = end > 64 ? 0 : end;
    }
    return shape;
}
// Where MSAA (b)'s four bindings sit (the multisampled scene, the depth, the history: SRVs of space 0; the output: a
// UAV of space 0): each one's table parameter and descriptor in it, in one table or in several (SRVs in one table and
// UAVs in another, or a table each). Each table must be bounded (64 descriptors or fewer, no bindless range): it is
// remade whole in our heap tail. Null: all four found; else why not.
struct MsaaPlaces {
    int param[4] = {-1, -1, -1, -1};
    uint32_t at[4] = {};
};
inline const char* msaa_places(const RootShape& shape, uint32_t msReg, uint32_t depthReg, uint32_t historyReg,
                               uint32_t uavReg, MsaaPlaces& p) {
    p = MsaaPlaces{};
    const uint32_t srvRegs[3] = {msReg, depthReg, historyReg};
    bool unboundedHas[4] = {};
    for (size_t i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& ts = shape.params[i];
        if (!ts.table || ts.sampler) continue;
        for (int k = 0; k < 4; ++k) {
            uint32_t at = 0;
            bool found = false;
            if (k < 3) {
                found = srv_descriptor(ts, 0, srvRegs[k], at);
            } else {
                for (const TableShape::SrvRange& u : ts.uavRanges)
                    if (u.space == 0 && uavReg >= u.base && (u.count == UINT_MAX || uavReg - u.base < u.count))
                        at = u.offset + (uavReg - u.base), found = true;
            }
            if (!found || p.param[k] >= 0) continue;
            if (ts.unbounded || !ts.count || ts.count > 64 || at >= ts.count) {
                unboundedHas[k] = true;
                continue;
            }
            p.param[k] = static_cast<int>(i);
            p.at[k] = at;
        }
    }
    static constexpr const char* kNames[4] = {"the multisampled scene's SRV", "the depth's SRV", "the history's SRV",
                                              "the output's UAV"};
    for (int k = 0; k < 4; ++k)
        if (p.param[k] < 0) {
            static thread_local char text[160];
            std::snprintf(text, sizeof(text), "%s is %s", kNames[k],
                          unboundedHas[k] ? "in a table past 64 descriptors or with a bindless range (not remade)"
                                          : "in no table of its root signature");
            return text;
        }
    return nullptr;
}
// The parameters msaa_places found, each once, in order (1 to 4).
inline uint32_t msaa_tables(const MsaaPlaces& p, int (&out)[4]) {
    uint32_t n = 0;
    for (int k = 0; k < 4; ++k)
        if (p.param[k] >= 0 && std::find(out, out + n, p.param[k]) == out + n) out[n++] = p.param[k];
    return n;
}
// A root signature's tables as text (their parameter, ranges and size): what an MSAA (b) refusal names.
inline std::string root_tables_text(const RootShape& shape) {
    std::string t;
    char b[96];
    for (size_t i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& ts = shape.params[i];
        if (!ts.table) {
            std::snprintf(b, sizeof(b), "%s%zu: type %u", t.empty() ? "" : "; ", i, static_cast<unsigned>(ts.type));
            t += b;
            continue;
        }
        std::snprintf(b, sizeof(b), "%s%zu: table of %u%s%s", t.empty() ? "" : "; ", i, ts.count,
                      ts.unbounded ? " (bindless or past 64)" : "", ts.sampler ? " (samplers)" : "");
        t += b;
        for (int uav = 0; uav < 2; ++uav)
            for (const TableShape::SrvRange& r : uav ? ts.uavRanges : ts.srvRanges) {
                if (r.count == UINT_MAX)
                    std::snprintf(b, sizeof(b), " %c%u.. space%u at %u", uav ? 'u' : 't', r.base, r.space, r.offset);
                else
                    std::snprintf(b, sizeof(b), " %c%u-%u space%u at %u", uav ? 'u' : 't', r.base, r.base + r.count - 1,
                                  r.space, r.offset);
                t += b;
            }
    }
    return t;
}

// Whether a draw under `shape` may write a UAV (its pixel shader: an OIT list, a counter): a UAV range in a bound table
// (bounded or not), a root UAV set, or a heap its shaders index themselves. Such a draw is never made again.
inline bool draw_may_write_uav(const RootShape& shape, const uint64_t* tables /* 64, 0: unbound */,
                               uint64_t rootUavSet) {
    if (rootUavSet || shape.directHeap) return true;
    for (size_t i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& t = shape.params[i];
        if (t.rootUav || (t.table && tables[i] && (t.uav || t.unboundedUav))) return true;
    }
    return false;
}

// What a pass outside a stereo pass reads and writes, as its root arguments, tables and targets name them.
struct PassTally {
    uint32_t roomSrv = 0, roomUav = 0, otherUav = 0, veils = 0, otherSrv = 0;
    uint32_t hands = 0;        // a pending hand-back's game output read (stage 3): read as our upscaled focus view
    uint32_t unrecorded = 0;   // a table slot whose view we never saw made (or saw only in a heap we can't follow)
    uint32_t unbounded = 0;    // a bound table past 64 descriptors (bindless): not read
    uint32_t badView = 0;      // a room view of a kind we can't make slice 1's of
    uint32_t noTail = 0;       // a table to remake in a heap without our tail (a library's own: NGX's, a UI's)
    uint32_t unboundedUav = 0;  // a bound table with an unbounded range of UAVs (may write anything)
    uint32_t atlasOther = 0;    // an atlas-size texture that isn't a room texture read (eye layout: wrong in slice 1)
    uint32_t dummyUav = 0;      // ... of the other UAVs: null views or 1x1 textures (a dummy binding)
    const void* otherUavRes = nullptr;  // the first other UAV's resource and size (the log names it)
    uint64_t otherUavW = 0;
    uint32_t otherUavH = 0;
    bool directHeap = false;    // its root signature lets the shaders index the heap themselves
    bool rootUav = false;      // a root UAV (a buffer written)
    bool otherTarget = false;  // a render target or depth that isn't a room texture
    bool roomTarget = false;   // a room render target bound (draws)
    bool roomDepth = false;    // a room depth bound (draws)
    uint32_t uavMipLo = UINT32_MAX, uavMipHi = 0;  // the room UAVs' mips (a mip chain's dispatch: the log names them)
};
enum class PostVerdict {
    kDouble,
    kNoRoomOutput,  // writes no room texture
    kOtherOutput,   // writes a texture or buffer that isn't a room texture (a histogram, a tile list, a swapchain)
    kRootUav,       // a root UAV
    kUnrecorded,    // a table slot we can't remake
    kBadView,       // a room view that isn't a TEXTURE2D(MS) one
    kNoRoomRead,    // reads no room texture and no veil through its tables (a bindless pass: per-eye territory)
    kDepthBound,    // a room depth bound: a scene draw, not a post (stage 2's)
    kNoTail,        // a table to remake in a heap without our tail: its room outputs' slice 1 stays as it was
    kUnboundedUav,  // a bound table with an unbounded UAV range: what it writes isn't known
    kDirectHeap,    // a root signature whose shaders index the heap themselves: what it reads and writes isn't known
};
inline PostVerdict post_verdict(const PassTally& t, bool dispatch) {
    if (t.directHeap) return PostVerdict::kDirectHeap;
    if (t.rootUav) return PostVerdict::kRootUav;
    if (t.unboundedUav) return PostVerdict::kUnboundedUav;
    if (t.otherUav || t.otherTarget) return PostVerdict::kOtherOutput;
    if (!dispatch && t.roomDepth) return PostVerdict::kDepthBound;
    if (dispatch ? !t.roomUav : !t.roomTarget) return PostVerdict::kNoRoomOutput;
    if (t.unrecorded) return PostVerdict::kUnrecorded;
    if (t.noTail) return PostVerdict::kNoTail;
    if (t.badView) return PostVerdict::kBadView;
    if (!t.roomSrv && !t.veils && !t.hands && !(dispatch && t.roomUav)) return PostVerdict::kNoRoomRead;
    return PostVerdict::kDouble;
}
inline const char* post_verdict_name(PostVerdict v) {
    switch (v) {
        case PostVerdict::kDouble:
            return "doubled on slice 1";
        case PostVerdict::kNoRoomOutput:
            return "writes no room texture";
        case PostVerdict::kOtherOutput:
            return "writes a non-room output (never doubled)";
        case PostVerdict::kRootUav:
            return "writes a root UAV (never doubled)";
        case PostVerdict::kUnrecorded:
            return "a table slot whose view wasn't seen made (kept single)";
        case PostVerdict::kBadView:
            return "a room view that isn't a 2D one (kept single)";
        case PostVerdict::kNoRoomRead:
            return "reads no room texture through its tables (kept single)";
        case PostVerdict::kDepthBound:
            return "a room depth bound: a scene draw, not a post (stage 2's)";
        case PostVerdict::kNoTail:
            return "its tables are in a heap without our tail (a library's own, e.g. NGX's): kept single, its room "
                   "outputs' slice 1 stays as it was";
        case PostVerdict::kUnboundedUav:
            return "a bound table with an unbounded UAV range (may write anything: never doubled)";
        case PostVerdict::kDirectHeap:
            return "its root signature lets the shaders index the heap themselves (what it touches isn't known: never "
                   "doubled)";
    }
    return "?";
}
// A full-screen draw kept single by stage 1 that stage 2 may still make again (a scene draw, not a post: it reads no
// room texture or binds room depth). Any other refusal keeps it single for both stages.
inline bool per_eye_may_take(PostVerdict v) {
    return v == PostVerdict::kDepthBound || v == PostVerdict::kNoRoomRead;
}
// A format the display reads as it is (8- or 10-bit UNORM): the game's final output, not an HDR intermediate.
inline bool display_referred(DXGI_FORMAT f) {
    const int r = colour_rank(f);
    return r == 1 || r == 2;
}
// The final pass (F1b stage 1): the draw (or copy, or resolve) that writes the image the game submits to OpenXR (a
// swap chain image named by a projection view at xrEndFrame), traced back from that image, whatever pass it is (the
// tonemap, FXAA, an upscaler's output path, the menu's). A draw is made again into a texture of ours of the atlas's size.
// The submitted views of one swap chain image: each view's rect on it (`on` false: that view is on another chain).
struct SubmittedLayout {
    bool on[2] = {};
    int32_t x[2] = {}, y[2] = {}, w[2] = {}, h[2] = {};
};
// The game's viewport over the image (its pixels) to the atlas viewport the room's slice 1 is laid out in: over both
// views side by side (left then right, equal sizes), the whole atlas; over one view (or the whole image when that view
// is the only one on it), that eye. False with why: another viewport, or views laid out otherwise.
inline const char* final_viewport(const Geometry& g, const SubmittedLayout& lay, const D3D12_VIEWPORT& vp,
                                  uint64_t imageW, uint32_t imageH, D3D12_VIEWPORT& atlas) {
    auto about = [](double a, double b) { return std::fabs(a - b) < 1.0; };
    auto over = [&](double x, double y, double w, double h) {
        return about(vp.TopLeftX, x) && about(vp.TopLeftY, y) && about(vp.Width, w) && about(vp.Height, h);
    };
    if (!g.eyeW || !g.eyeH) return "no eye size yet";
    atlas = {0, 0, static_cast<float>(2 * g.eyeW), static_cast<float>(g.eyeH), vp.MinDepth, vp.MaxDepth};
    if (lay.on[0] && lay.on[1]) {
        const bool sideBySide =
            lay.x[1] == lay.x[0] + lay.w[0] && lay.y[0] == lay.y[1] && lay.w[0] == lay.w[1] && lay.h[0] == lay.h[1];
        if (sideBySide && over(lay.x[0], lay.y[0], 2.0 * lay.w[0], lay.h[0])) return nullptr;
        for (int e = 0; e < 2; ++e)
            if (over(lay.x[e], lay.y[e], lay.w[e], lay.h[e])) {
                atlas.TopLeftX = static_cast<float>(e * g.eyeW);
                atlas.Width = static_cast<float>(g.eyeW);
                return sideBySide ? nullptr : "its views aren't side by side on the image (one eye drawn: kept single)";
            }
        return "its viewport isn't over the submitted views";
    }
    for (int e = 0; e < 2; ++e)
        if (lay.on[e] && (over(lay.x[e], lay.y[e], lay.w[e], lay.h[e]) || over(0, 0, double(imageW), imageH))) {
            atlas.TopLeftX = static_cast<float>(e * g.eyeW);
            atlas.Width = static_cast<float>(g.eyeW);
            return nullptr;
        }
    return lay.on[0] || lay.on[1] ? "its viewport isn't over the submitted view" : "not a submitted image";
}
inline const char* final_target_why(uint32_t samples, DXGI_FORMAT view) {
    if (samples != 1) return "its target is multisampled (our texture is single-sample)";
    if (!colour_rank(view)) return "its target isn't a colour format we copy";
    return nullptr;
}
// Our final-pass texture's format (typeless where the family has one: the game's own view format, sRGB or not, made
// on it) and the copy's (the same bytes, read as they are: never decoded from sRGB on the way to the focus image).
inline void final_formats(DXGI_FORMAT view, DXGI_FORMAT& ours, DXGI_FORMAT& copy) {
    switch (view) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            ours = DXGI_FORMAT_R8G8B8A8_TYPELESS;
            copy = DXGI_FORMAT_R8G8B8A8_UNORM;
            return;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            ours = DXGI_FORMAT_B8G8R8A8_TYPELESS;
            copy = DXGI_FORMAT_B8G8R8A8_UNORM;
            return;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            ours = DXGI_FORMAT_R10G10B10A2_TYPELESS;
            copy = DXGI_FORMAT_R10G10B10A2_UNORM;
            return;
        default:
            ours = copy = view;
    }
}
// The focus image is made in the submitted swap chain image's own format (the compositor then reads it by the rule it
// reads the eyes by). Here: that format's copy group (its typeless format: a byte copy between members is allowed) and
// a member a UAV can write (the debug view's stage). False: a format of no group of ours (unknown, depth): group and
// write R8G8B8A8_UNORM.
inline bool focus_image_formats(DXGI_FORMAT submitted, DXGI_FORMAT& image, DXGI_FORMAT& write) {
    switch (submitted) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            image = DXGI_FORMAT_R8G8B8A8_TYPELESS;
            write = DXGI_FORMAT_R8G8B8A8_UNORM;
            return true;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            image = DXGI_FORMAT_B8G8R8A8_TYPELESS;
            write = DXGI_FORMAT_B8G8R8A8_UNORM;
            return true;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            image = DXGI_FORMAT_R10G10B10A2_TYPELESS;
            write = DXGI_FORMAT_R10G10B10A2_UNORM;
            return true;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            image = DXGI_FORMAT_R16G16B16A16_TYPELESS;
            write = DXGI_FORMAT_R16G16B16A16_FLOAT;
            return true;
        default:
            image = write = DXGI_FORMAT_R8G8B8A8_UNORM;
            return false;
    }
}

// The post's focus image source after a frame (post_frame): the final pass's texture of ours when one was drawn (it
// reads the room's last outputs: the latest display image), else the last doubled room output in a display format,
// else, after `fallbackAfter` frames in a row with neither, the debug source (the scene colour's slice 1, tonemapped by
// us) until a post source comes back.
// kDebugFallback: only the debug mode's (Options::debugImage); the post path never switches to it.
enum class FocusFrom { kNone, kRoomOutput, kFinalPass, kDebugFallback };
// The shown source changes only once this frame's candidate has been the same for `holdMs` (a frame's gap or a phase
// that comes and goes never flips it; no source for `holdMs` shows the periphery alone). True when `shown` changed.
struct SourceGate {
    FocusFrom shown = FocusFrom::kNone, want = FocusFrom::kNone;
    uint64_t since = 0;  // when `want` became the candidate (ms)
    bool started = false;
};
inline bool source_step(SourceGate& g, FocusFrom candidate, uint64_t nowMs, uint64_t holdMs) {
    if (!g.started || candidate != g.want) {
        g.want = candidate;
        g.since = nowMs;
        g.started = true;
    }
    if (g.want == g.shown || nowMs - g.since < holdMs) return false;
    g.shown = g.want;
    return true;
}
// A frame's candidate: the final pass while one was drawn again within the last `grace` frames (a frame between two
// isn't an absence), else a doubled room output (the post chain), else none.
inline FocusFrom source_candidate(uint32_t framesSinceFinal, bool roomOutput, bool held, uint32_t grace = 2) {
    if (held) return FocusFrom::kNone;
    if (framesSinceFinal <= grace) return FocusFrom::kFinalPass;
    return roomOutput ? FocusFrom::kRoomOutput : FocusFrom::kNone;
}

// The scene colour the final pass is fed from: a colour render target the stereo passes drew this frame or last (the
// lit scene, by D3D12's bindings: their tally of focus draws). The one the final pass's input descends from in the pass
// graph (`ancestor`) when it is such a target (how 1); else the one of the most colour-like format class, then the most
// focus draws (how 2); none: how 0.
struct SceneCandidate {
    const void* room = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t draws = 0;
};
inline const void* pick_scene(const std::vector<SceneCandidate>& c, const void* ancestor, int& how) {
    how = 0;
    if (ancestor)
        for (const SceneCandidate& s : c)
            if (s.room == ancestor && colour_rank(s.format) > 0) return how = 1, ancestor;
    const SceneCandidate* best = nullptr;
    for (const SceneCandidate& s : c) {
        const int rk = colour_rank(s.format);
        if (rk <= 0) continue;
        if (!best || rk > colour_rank(best->format) || (rk == colour_rank(best->format) && s.draws > best->draws))
            best = &s;
    }
    if (best) how = 2;
    return best ? best->room : nullptr;
}
inline const char* focus_from_name(FocusFrom f) {
    switch (f) {
        case FocusFrom::kNone:
            return "none (held)";
        case FocusFrom::kRoomOutput:
            return "the last doubled room output in a display format (its slice 1)";
        case FocusFrom::kFinalPass:
            return "the final pass drawn again into our texture";
        case FocusFrom::kDebugFallback:
            return "the debug source (the scene colour's slice 1, tonemapped by us): no post source";
    }
    return "?";
}

// A full-screen draw's place in slice 1: over the whole atlas (one viewport), scissored to both focus views; over one
// eye, its viewport moved over that eye's focus view (x = eye x focusW) and scissored to it, so a pass that reads by
// SV_Position reads its own focus view with its own eye's constants. False: another viewport (part of an eye).
inline bool post_draw_area(const Geometry& g, const D3D12_VIEWPORT& vp, D3D12_VIEWPORT& outVp, D3D12_RECT& scissor) {
    auto about = [](float a, double b) { return std::fabs(a - b) < 1.0; };
    outVp = vp;
    if (!about(vp.TopLeftY, 0) || !about(vp.Height, g.eyeH) || !g.focusW || !g.focusH) return false;
    if (about(vp.TopLeftX, 0) && about(vp.Width, 2.0 * g.eyeW)) {
        scissor = {0, 0, static_cast<LONG>(2 * g.focusW), static_cast<LONG>(g.focusH)};
        return true;
    }
    for (int e = 0; e < 2; ++e)
        if (about(vp.TopLeftX, e * static_cast<double>(g.eyeW)) && about(vp.Width, g.eyeW)) {
            outVp.TopLeftX = static_cast<float>(e * g.focusW);
            scissor = {static_cast<LONG>(e * g.focusW), 0, static_cast<LONG>((e + 1) * g.focusW),
                       static_cast<LONG>(g.focusH)};
            return true;
        }
    return false;
}

// Focus textures (a texture of the focus views' own size, 2 x focusW by focusH): a full-screen draw over the whole atlas
// drawn over the whole focus texture instead (a UV over the viewport then spans the focus views as it spans the eyes in
// the atlas), its depth range kept. False: another viewport (one eye, a part).
inline bool comp_draw_area(const Geometry& g, const D3D12_VIEWPORT& vp, D3D12_VIEWPORT& outVp, D3D12_RECT& scissor) {
    auto about = [](float a, double b) { return std::fabs(a - b) < 1.0; };
    if (!g.focusW || !g.focusH || !about(vp.TopLeftX, 0) || !about(vp.TopLeftY, 0) || !about(vp.Width, 2.0 * g.eyeW) ||
        !about(vp.Height, g.eyeH))
        return false;
    outVp = {0, 0, static_cast<float>(2 * g.focusW), static_cast<float>(g.focusH), vp.MinDepth, vp.MaxDepth};
    scissor = {0, 0, static_cast<LONG>(2 * g.focusW), static_cast<LONG>(g.focusH)};
    return true;
}

// A full-screen draw: a few vertices, one instance (a triangle or a quad over the viewport).
inline bool full_screen_draw(uint32_t vertices, uint32_t instances) {
    return instances == 1 && vertices >= 3 && vertices <= 6;
}

// The veil's resample: atlas UV (u, v) of slice 1 to the eye UV its focus view shows there (remap_rows' pixel map);
// false outside both focus views (the veil there is read as it is).
inline bool veil_eye_uv(const Geometry& g, double u, double v, double& eu, double& ev) {
    const double ax = u * 2.0 * g.eyeW, ay = v * g.eyeH;
    eu = u;
    ev = v;
    if (!g.focusW || !g.focusH || ay >= g.focusH || ax >= 2.0 * g.focusW || ax < 0 || ay < 0) return false;
    float rows[kRows * 4];
    remap_rows(g, true, rows);
    const int e = ax >= g.focusW ? 1 : 0;
    const float* m = rows + 8 + 8 * e;
    eu = (m[2] + (ax - m[0]) * m[4]) / (2.0 * g.eyeW);
    ev = (m[3] + (ay - m[1]) * m[5]) / g.eyeH;
    return true;
}

// ---- F1b stage 2 (per eye): a draw into one eye made a second time into that eye's focus view ----

// The eye a per-eye pass draws: one viewport over exactly one eye of the atlas (the full height). False: another.
inline bool eye_of_viewport(const Geometry& g, const D3D12_VIEWPORT& vp, int& eye) {
    auto about = [](float a, double b) { return std::fabs(a - b) < 1.0; };
    if (!g.eyeW || !about(vp.TopLeftY, 0) || !about(vp.Height, g.eyeH) || !about(vp.Width, g.eyeW)) return false;
    for (int e = 0; e < 2; ++e)
        if (about(vp.TopLeftX, e * static_cast<double>(g.eyeW))) {
            eye = e;
            return true;
        }
    return false;
}

// A per-eye twin's constants (dxil_rewrite kPerEyeToPair and its kPixelFocusToEye at first focus viewport 1): row 0
// the eye's clip remap, rows 2-3 its focus view's pixel map, row 6.x the focus flag (1); rows 1, 4, 5 unused.
inline void per_eye_rows(const Geometry& g, int eye, float (&rows)[kRows * 4]) {
    float all[kRows * 4];
    remap_rows(g, true, all);
    std::memset(rows, 0, sizeof(rows));
    std::memcpy(rows, all + 4 * eye, 4 * sizeof(float));
    std::memcpy(rows + 8, all + 8 + 8 * eye, 8 * sizeof(float));
    rows[24] = 1.0f;
    rows[15] = all[15];  // (the store scale: not an eye's, both kept where its pixel shader reads them)
    rows[23] = all[23];
    rows[27] = all[27];
    rows[28] = all[28];
    rows[29] = all[29];
}

// ---- focus screen masks: a mask the game draws at its own scale of the atlas (a half-resolution one) ----

// The eye a per-eye pass draws into a target that holds both eyes side by side at some scale of the atlas (w x h of
// 2 eyeW x eyeH: a half-resolution mask is 1/2 each way, never assumed): one viewport over exactly one eye of it, to a
// target pixel. `scale` its size over the atlas's (x, y). False: another pass, or a target larger than the atlas.
inline bool eye_of_scaled_viewport(const Geometry& g, const D3D12_VIEWPORT& vp, uint64_t w, uint32_t h, int& eye,
                                   double (&scale)[2]) {
    if (!g.eyeW || !g.eyeH || !w || !h) return false;
    scale[0] = static_cast<double>(w) / (2.0 * g.eyeW);
    scale[1] = static_cast<double>(h) / g.eyeH;
    if (scale[0] > 1.0 + 1e-6 || scale[1] > 1.0 + 1e-6) return false;
    const double ew = g.eyeW * scale[0], eh = g.eyeH * scale[1];
    auto about = [](float a, double b) { return std::fabs(a - b) <= 1.0; };  // (an odd width: half an eye at .5)
    if (!about(vp.TopLeftY, 0) || !about(vp.Height, eh) || !about(vp.Width, ew)) return false;
    for (int e = 0; e < 2; ++e)
        if (about(vp.TopLeftX, e * ew)) {
            eye = e;
            return true;
        }
    return false;
}

// The value a mask slot resolves for when one register names different textures at different draws (a shadow mask at
// the materials', the hi-Z at another pipeline's): among the values read back in the last `fresh` frames, those whose
// texture our producer twin drew a focus version of and that named it twice in a row; the one resolved before while
// it still qualifies, else the one read last (then the lowest). The others keep the eye texture through each read's
// own index check. -1: none.
struct MaskValueSeen {
    uint32_t value = 0;
    uint64_t readOf = 0;  // the frame (+1) it was last read back of (0: never)
    uint32_t stable = 0;  // reads in a row that named the same texture
    bool produced = false;
};
inline int mask_pick_value(const MaskValueSeen* v, size_t n, uint64_t now, uint64_t fresh, int64_t current) {
    int best = -1;
    for (size_t i = 0; i < n; ++i) {
        const MaskValueSeen& s = v[i];
        if (!s.readOf || s.readOf + fresh < now || !s.produced || s.stable < 2) continue;
        if (static_cast<int64_t>(s.value) == current) return static_cast<int>(i);
        if (best < 0 || s.readOf > v[best].readOf || (s.readOf == v[best].readOf && s.value < v[best].value))
            best = static_cast<int>(i);
    }
    return best;
}

// ---- F1b stage 3 (DLSS per focus view): the focus views' places and scale, for a caller's upscaler ----

// Each focus view's rectangle in slice 1 (x, y, w, h) and its density (focus pixels per eye pixel, x and y): the factor
// an eye's jitter and motion vectors (in eye pixels) take in the focus view, which the remap scales with the geometry.
inline void focus_rects(const Geometry& g, uint32_t (&rect)[2][4], float (&density)[2]) {
    for (int e = 0; e < 2; ++e) {
        const D3D12_VIEWPORT v = focus_viewport(g, e);
        rect[e][0] = static_cast<uint32_t>(v.TopLeftX);
        rect[e][1] = 0;
        rect[e][2] = g.focusW;
        rect[e][3] = g.focusH;
    }
    const double by = g.boxY > 0 ? g.boxY : g.box;
    density[0] = g.eyeW && g.box > 0 ? static_cast<float>(g.focusW / (g.eyeW * g.box)) : 0.0f;
    density[1] = g.eyeH && by > 0 ? static_cast<float>(g.focusH / (g.eyeH * by)) : 0.0f;
}

// ---- the focus views' temporal AA (focus_aa: FSR on each focus view) ----

// Where eye `e`'s focus view sits in its eye, in eye pixels (its top-left; x right, y down), its density and size.
struct FocusPlace {
    float origin[2] = {};
    float density[2] = {};
    uint32_t w = 0, h = 0;
};
inline FocusPlace focus_place(const Geometry& g, int e) {
    FocusPlace p;
    uint32_t rect[2][4];
    focus_rects(g, rect, p.density);
    const double by = g.boxY > 0 ? g.boxY : g.box;
    p.origin[0] = static_cast<float>((g.centre[e][0] - g.box + 1.0) * 0.5 * g.eyeW);
    p.origin[1] = static_cast<float>((1.0 - (g.centre[e][1] + by)) * 0.5 * g.eyeH);
    p.w = g.focusW;
    p.h = g.focusH;
    return p;
}

// Submit-time states (focus_aa's spliced work, d3d12_multiview.cpp aa_splice): a queue's book of the states its
// submitted lists' explicit barriers left, in submission order. A list's end states (its last barrier per subresource;
// UINT32_MAX: all of them) applied in order give each subresource's state at the start of the next list on that
// queue, exactly: an explicit barrier's state survives ExecuteCommandLists on a texture (rooms are; a promoted state
// decays back to the COMMON it came from, so it leaves the book right).
struct StateBook {
    // By resource: the state an all-subresources barrier left (`hasAll`), then the per-subresource ones after it.
    // Updated in place (no allocation once a resource is known): the game submits hundreds of barriers a frame.
    struct Entry {
        bool hasAll = false;
        uint32_t all = 0;
        std::vector<std::pair<uint32_t, uint32_t>> subs;  // (subresource, state)
    };
    std::unordered_map<const void*, Entry> s;
    // `end`: a list's end states as ListState::states holds them (a map by resource, then subresource, the
    // all-subresources key UINT32_MAX last), already resolved in barrier order: an all-subresources barrier erased the
    // per-subresource entries before it, so it applies first (replacing every entry of that resource) and the
    // per-subresource ones after it.
    template <typename Map>
    void apply(const Map& end) {
        for (auto it = end.begin(); it != end.end();) {
            const void* r = it->first.first;
            auto last = it;
            while (last != end.end() && last->first.first == r) ++last;
            Entry& e = s[r];
            auto back = std::prev(last);
            if (back->first.second == UINT32_MAX) {
                e.hasAll = true;
                e.all = static_cast<uint32_t>(back->second);
                e.subs.clear();
            }
            for (auto k = it; k != last; ++k) {
                if (k->first.second == UINT32_MAX) continue;
                const uint32_t sub = static_cast<uint32_t>(k->first.second), st = static_cast<uint32_t>(k->second);
                auto f = std::find_if(e.subs.begin(), e.subs.end(), [&](const auto& x) { return x.first == sub; });
                if (f != e.subs.end())
                    f->second = st;
                else
                    e.subs.emplace_back(sub, st);
            }
            it = last;
        }
    }
    bool get(const void* r, uint32_t sub, uint32_t& out) const {
        const auto it = s.find(r);
        if (it == s.end()) return false;
        for (const auto& x : it->second.subs)
            if (x.first == sub) return out = x.second, true;
        if (it->second.hasAll) return out = it->second.all, true;
        return false;
    }
    void forget(const void* r) { s.erase(r); }
};

// A state taken from a queue's book is used only when it is still the resource's state where our work runs (focus_aa's
// deferred list, right after the game's whole ExecuteCommandLists: every promotion there has decayed): the core
// follows the barriers (`tracking`: stage post on, every list in the submissions known), an earlier list on this
// queue set it, no list on another queue moved it since, and it doesn't decay (no simultaneous access). COMMON is
// refused: a list after the barrier that set it may have promoted it implicitly (a copy into it: COPY_DEST, a write
// state that doesn't decay), which no barrier shows; a depth texture can't be promoted at all. Null: use it.
inline const char* book_refusal(bool tracking, bool found, uint32_t state, bool simultaneous, bool otherQueueLast) {
    if (!tracking) return "the core doesn't follow every list's barriers on this queue";
    if (!found) return "no list submitted on this queue set its state with a barrier";
    if (otherQueueLast) return "a list on another queue moved it last";
    if (simultaneous) return "a simultaneous-access texture: its state decays to COMMON between submissions";
    if (state == 0) return "COMMON: a later implicit promotion (a copy into it) isn't seen and may not have decayed";
    return nullptr;
}

// A texture the game's own pass reads as a shader resource in the submission our deferred list follows, made read-only
// (no render target, depth, UAV or simultaneous access: only a copy or a barrier can change its state), with no
// barrier on it and nothing written to it in that submission (every list of it followed): the game read it legally in
// the state it has now, which is COMMON (a non-simultaneous texture is promoted implicitly to a shader-resource state
// and decays back at the end of ExecuteCommandLists) or a read state it was made in or moved to before. Our list reads
// it as it is, with no barrier of ours (its exact state isn't known, so it is never transitioned). Null: read as it
// is; else why not.
inline const char* read_as_is_refusal(uint32_t flags, bool allFollowed, bool barrierInSubmission,
                                      bool writtenInSubmission) {
    constexpr uint32_t kWritable = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                                   D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    if (flags & kWritable) return "made writable (render target, depth, UAV or simultaneous access)";
    if (!allFollowed) return "a list of the submission isn't followed";
    if (barrierInSubmission) return "a barrier in the submission moved it";
    if (writtenInSubmission) return "written in the submission";
    return nullptr;
}

// A texture no list the core follows ever moved (on any queue): its state is the one it was made in, when that is
// exact. A non-COMMON state can't be promoted out of and doesn't decay (no simultaneous access); a barrier the core
// can't see could have moved it (an enhanced barrier naming it, or an unfollowed list submitted after it was made).
// Null: its initial state is its state now; else why not.
inline const char* initial_state_refusal(bool creationSeen, uint32_t initialState, bool simultaneous,
                                         bool enhancedBarrier, bool unfollowedSince) {
    if (!creationSeen) return "no list moved it and the core didn't see it made (its state isn't known)";
    if (simultaneous) return "made for simultaneous access: its state decays to COMMON between submissions";
    if (initialState == 0) return "made in COMMON and never moved: an implicit promotion (a copy into it) isn't seen";
    if (enhancedBarrier) return "an enhanced barrier named it (its layout isn't followed)";
    if (unfollowedSince) return "a list the core doesn't follow was submitted after it was made";
    return nullptr;
}

// A room texture's state carried from a list closed before (not moved by the list we record into) is exact only when
// D3D12 keeps it across ExecuteCommandLists and that list runs before ours: it was set by an explicit barrier (a
// promoted state decays to COMMON at the end of its ExecuteCommandLists), the resource is a texture without
// simultaneous access (buffers and simultaneous-access textures decay too), and the list that left it was already
// submitted, on the queue the list we record into runs on (its last submission's; none yet: not known). Null: exact;
// else why not.
struct CarriedRecord {
    bool explicitBarrier = false;  // set by a barrier of that list (not an implicit promotion)
    bool buffer = false;
    bool simultaneous = false;    // D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS
    bool submitted = false;       // the list that left it seen in ExecuteCommandLists after it closed
    const void* queue = nullptr;  // ... on this queue
};
inline const char* carried_state_refusal(const CarriedRecord& r, const void* ourQueue) {
    if (r.buffer) return "a buffer: its state decays to COMMON after its ExecuteCommandLists";
    if (r.simultaneous)
        return "a simultaneous-access texture: its state decays to COMMON after its ExecuteCommandLists";
    if (!r.explicitBarrier) return "its state was promoted, not set by a barrier: it decays to COMMON";
    if (!r.submitted) return "the list that left it isn't submitted yet (it may run after ours)";
    if (!ourQueue) return "the list we record into was never submitted before: its queue isn't known";
    if (r.queue != ourQueue) return "the list that left it was submitted on another queue";
    return nullptr;
}

// focus_aa with the mod's upscaler asked for (exact states only): why a focus view is refused before any work of ours
// (null: go on). stateFrom per input as focus_source answered it (1 this list's barriers, 2 carried, 0 not known).
inline const char* focus_aa_strict_refusal(bool strict, const int (&stateFrom)[3], bool outputIsRoom) {
    for (const int from : stateFrom)
        if (!from) return "a room texture's state not known in this list";
    if (!strict) return nullptr;
    for (const int from : stateFrom)
        if (from != 1 && from != 3)
            return "a room texture's state carried from a closed list that isn't exact (exact states only)";
    if (!outputIsRoom)
        return "the game's output isn't a room texture (its hand-back would wait for a later list: exact states only)";
    return nullptr;
}
// Who anti-aliased a focus view: the mod's upscaler (only asked with the strict flag and one set), else FSR when its
// context is there, else nobody (refused).
enum FocusAaBy : int { kAaByMod = 0, kAaByFsr, kAaByNone };
inline FocusAaBy focus_aa_by(bool strict, bool haveUpscaler, bool upscalerDone, bool fsrDone) {
    if (strict && haveUpscaler && upscalerDone) return kAaByMod;
    return fsrDone ? kAaByFsr : kAaByNone;
}

// Why a focus view's history goes (FSR's reset), or kAaKeep. The box's move since the last evaluation, in focus pixels
// (`shift`: what a still point moved, added to every motion vector: (origin now - origin then) x density).
enum FocusAaReset : int { kAaKeep = 0, kAaFirst, kAaSize, kAaDensity, kAaJump, kAaGame, kAaResets };
inline constexpr const char* kAaResetNames[kAaResets] = {
    "kept", "first frame", "size changed", "density changed", "the box jumped", "the game reset its history"};
struct FocusAaHistory {
    bool have = false;
    FocusPlace last;
};
// `jumpShare`: a box move over this share of the focus view's width (or height) resets instead of reprojecting.
inline int focus_aa_reset(const FocusAaHistory& h, const FocusPlace& now, bool gameReset, double jumpShare,
                          float (&shift)[2]) {
    shift[0] = shift[1] = 0;
    if (!h.have) return kAaFirst;
    if (h.last.w != now.w || h.last.h != now.h) return kAaSize;
    for (int c = 0; c < 2; ++c)
        if (std::fabs(h.last.density[c] - now.density[c]) > 1e-4f * std::max(1.0f, now.density[c])) return kAaDensity;
    for (int c = 0; c < 2; ++c) shift[c] = (now.origin[c] - h.last.origin[c]) * now.density[c];
    if (std::fabs(shift[0]) > jumpShare * now.w || std::fabs(shift[1]) > jumpShare * now.h) return kAaJump;
    if (gameReset) return kAaGame;
    return kAaKeep;
}

// The focus view's motion vectors for FSR: the game's (as copied out of slice 1, in eye pixels x the game's scale)
// times the density, plus the box's move: focus pixels, to where the texel was. Root constants b0: scale.xy, shift.xy,
// size.xy (uint); t0 the copy, u0 ours (RG16F).
inline constexpr char kFocusMvCs[] = R"(
cbuffer c : register(b0) { float2 scale; float2 shift; uint2 size; };
Texture2D<float2> src : register(t0);
RWTexture2D<float2> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= size.x || id.y >= size.y) return;
    dst[id.xy] = src[id.xy] * scale + shift;
}
)";
inline void focus_mv_value(const float (&in)[2], const float (&scale)[2], const float (&shift)[2], float (&out)[2]) {
    for (int c = 0; c < 2; ++c) out[c] = in[c] * scale[c] + shift[c];
}

// The eye's projection jitter from the two projections of its stereo vertex shader (dxil::ProjectionPair): the rows
// SV_Position's x, y and w are made with (`drawn`) and the other output's (`plain`). A jitter adds j x the w row to the
// x (or y) row: j (NDC) = (drawn - plain) / w at w's largest term; `residual` the largest disagreement of the other
// terms (a pure jitter: ~0). In eye pixels, FSR's convention (x right, y down): x j x eyeW / 2, y -j x eyeH / 2.
struct JitterRows {
    float drawn[3][4];  // x, y, w rows
    float plain[3][4];
};
inline bool jitter_of(const JitterRows& r, float eyeW, float eyeH, float (&px)[2], float& residual) {
    px[0] = px[1] = 0;
    residual = 0;
    int k = 0;
    for (int i = 1; i < 4; ++i)
        if (std::fabs(r.drawn[2][i]) > std::fabs(r.drawn[2][k])) k = i;
    const float w = r.drawn[2][k];
    if (!(std::fabs(w) > 1e-6f)) return false;
    float scale = 0;
    for (int i = 0; i < 4; ++i) {
        scale = std::max(scale, std::fabs(r.drawn[2][i]));
        residual = std::max(residual, std::fabs(r.drawn[2][i] - r.plain[2][i]));  // (the w rows the same)
    }
    float j[2];
    for (int c = 0; c < 2; ++c) {
        j[c] = (r.drawn[c][k] - r.plain[c][k]) / w;
        for (int i = 0; i < 4; ++i)
            residual = std::max(residual, std::fabs((r.drawn[c][i] - r.plain[c][i]) - j[c] * r.drawn[2][i]));
    }
    residual /= std::max(scale, 1e-6f);
    if (!std::isfinite(j[0]) || !std::isfinite(j[1])) return false;
    px[0] = j[0] * eyeW * 0.5f;
    px[1] = -j[1] * eyeH * 0.5f;
    return true;
}

// The game's upscaler inputs for an eye, among the copies a list made out of room textures before it copied the
// upscaler's output back: kind 0 colour, 1 depth, 2 vectors (by format); `eyes` a bit per eye the copy holds (both:
// a whole double-wide texture). The upscaler's group: three copies of one size, the latest first, of the output's size
// before any other (an upscaling game's render size is smaller). Decoys (a half-size bloom copy, a depth pyramid's
// level) differ in size or leave a kind missing.
struct AaCopy {
    const void* dst = nullptr;
    int kind = -1;
    uint32_t w = 0, h = 0;
    uint8_t eyes = 0;
};
inline bool aa_pick(const std::vector<AaCopy>& copies, int eye, const void* output, uint32_t outW, uint32_t outH,
                    const void* (&in)[3], std::string& why) {
    in[0] = in[1] = in[2] = nullptr;
    for (int pass = 0; pass < 2; ++pass)  // (the output's size first, then any)
        for (size_t i = copies.size(); i-- > 0;) {
            const AaCopy& c = copies[i];
            if (c.kind != 0 || !(c.eyes >> eye & 1) || c.dst == output || (pass == 0 && (c.w != outW || c.h != outH)))
                continue;
            const void* found[3] = {c.dst, nullptr, nullptr};
            for (size_t j = copies.size(); j-- > 0;) {
                const AaCopy& d = copies[j];
                if (d.kind > 0 && !found[d.kind] && (d.eyes >> eye & 1) && d.w == c.w && d.h == c.h && d.dst != output)
                    found[d.kind] = d.dst;
            }
            if (found[1] && found[2]) {
                std::copy(std::begin(found), std::end(found), std::begin(in));
                return true;
            }
        }
    bool kinds[3] = {};
    for (const AaCopy& c : copies)
        if (c.kind >= 0 && (c.eyes >> eye & 1)) kinds[c.kind] = true;
    why = !kinds[0]   ? "no colour copied out of a room texture for it in this list"
          : !kinds[1] ? "no depth copied out of a room texture for it in this list"
          : !kinds[2] ? "no vectors copied out of a room texture for it in this list"
                      : "its colour, depth and vectors weren't copied at one size";
    return false;
}

// Readback slots in the order their frames were recorded (the ring wraps: slot 0 may hold a later frame than slot 15):
// those written `lag` frames before `now` (frame 0: an empty slot).
template <size_t N>
inline std::vector<uint32_t> slots_in_frame_order(const uint64_t (&slotFrame)[N], uint64_t now, uint64_t lag) {
    std::vector<uint32_t> ready;
    for (uint32_t i = 0; i < N; ++i)
        if (slotFrame[i] && slotFrame[i] + lag <= now) ready.push_back(i);
    std::sort(ready.begin(), ready.end(), [&](uint32_t a, uint32_t b) { return slotFrame[a] < slotFrame[b]; });
    return ready;
}

// A camera cut between two frames' view matrices (4 rows of 4): its 3x3 rotation part (where a translation is in
// neither convention) moved more than `rotation`, or a term outside it (the translation) more than `translation`.
inline bool view_jump(const float (&a)[4][4], const float (&b)[4][4], float rotation = 0.5f,
                      float translation = 20.0f) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            const float d = std::fabs(a[r][c] - b[r][c]);
            if (!std::isfinite(d)) return true;
            if (r < 3 && c < 3 ? d > rotation : d > translation) return true;
        }
    return false;
}

// The eyes' projection jitter from the drawn projections alone (no second projection: a game may jitter both, as ACE
// does). A jitter is the offset term of the x and y rows at the w row's largest column, over that w term (NDC); that
// term also holds each eye's static off-axis asymmetry, removed as follows.
// - x: by the eye pair, j = (left + right) / 2. Headsets' horizontal fields of view mirror between the eyes, so their
//   static parts cancel exactly (ACE f1d2: the result is NGX's x x 0.5 to 1e-4 px). A running mean over the sequence's
//   period would keep the sequence's own mean as a constant error (ACE's 8-phase Halton(2): -0.055 px as told, 0.027
//   eye px drawn, 0.18 focus px at a density of 6.7).
// - y: both eyes share their vertical asymmetry (the pair can't remove it): the mean over the period, the shortest
//   (1-64 frames) the offsets repeat with (ACE's 8-phase Halton(3) is centred: mean 0, NGX's y to 1e-4 px).
// A period of 1 (nothing changes from frame to frame): no jitter, 0. Pixels as jitter_of (FSR's: x right, y down):
// x j x eyeW / 2, y -j x eyeH / 2.
inline bool projection_offsets(const float (&drawn)[3][4], float (&o)[2]) {
    int k = 0;
    for (int i = 1; i < 4; ++i)
        if (std::fabs(drawn[2][i]) > std::fabs(drawn[2][k])) k = i;
    const float w = drawn[2][k];
    if (!(std::fabs(w) > 1e-6f)) return false;
    o[0] = drawn[0][k] / w;
    o[1] = drawn[1][k] / w;
    return std::isfinite(o[0]) && std::isfinite(o[1]);
}
struct OffsetJitter {
    std::deque<std::pair<uint64_t, std::array<float, 3>>> v;  // (frame, left x, right x, y), consecutive frames
    void add(uint64_t frame, float leftX, float rightX, float y) {
        if (!v.empty() && frame != v.back().first + 1) v.clear();  // (a gap: the sequence starts again)
        v.push_back({frame, {leftX, rightX, y}});
        if (v.size() > 256) v.pop_front();
    }
    size_t period() const {
        const size_t n = v.size();
        for (size_t p = 1; p <= 64 && 2 * p <= n; ++p) {
            bool same = true;
            for (size_t i = n - p; i < n && same; ++i)
                for (int c = 0; c < 3 && same; ++c) same = std::fabs(v[i].second[c] - v[i - p].second[c]) < 1e-6f;
            if (same) return p;
        }
        return 0;
    }
    // Frame `frame`'s jitter in NDC (x, y); false: not held, or no period yet. `xMeanGap`: the per-eye running mean's x
    // less the pair's over the period (the sequence's own x mean, or a headset whose fields of view don't mirror).
    bool ndc(uint64_t frame, float (&j)[2], float* xMeanGap = nullptr) const {
        j[0] = j[1] = 0;
        if (v.empty() || frame < v.front().first || frame > v.back().first) return false;
        const size_t p = period();
        if (!p) return false;
        const auto& e = v[static_cast<size_t>(frame - v.front().first)].second;
        if (p == 1) return true;  // (no jitter)
        double meanY = 0, meanL = 0, meanR = 0;
        for (size_t i = v.size() - p; i < v.size(); ++i)
            meanL += v[i].second[0], meanR += v[i].second[1], meanY += v[i].second[2];
        meanL /= double(p), meanR /= double(p), meanY /= double(p);
        j[0] = (e[0] + e[1]) * 0.5f;
        j[1] = static_cast<float>(e[2] - meanY);
        if (xMeanGap) *xMeanGap = static_cast<float>((e[0] - meanL) - j[0]);
        return true;
    }
};
inline void ndc_to_eye_px(const float (&j)[2], float eyeW, float eyeH, float (&px)[2]) {
    px[0] = j[0] * eyeW * 0.5f;
    px[1] = -j[1] * eyeH * 0.5f;
}

// The jitter of a frame not read back yet (the copy is read frames later): the sequence's period (the shortest, 1-64,
// whose last two periods repeat over consecutive frames) carries a known frame's value forward.
struct JitterSequence {
    std::deque<std::pair<uint64_t, std::array<float, 2>>> v;  // (frame, x y), consecutive frames, the oldest first
    void add(uint64_t frame, float x, float y) {
        if (!v.empty() && frame != v.back().first + 1) v.clear();  // (a gap: the sequence starts again)
        v.push_back({frame, {x, y}});
        if (v.size() > 256) v.pop_front();
    }
    size_t period() const {
        const size_t n = v.size();
        for (size_t p = 1; p <= 64 && 2 * p <= n; ++p) {
            bool same = true;
            for (size_t i = n - p; i < n && same; ++i)
                same = std::fabs(v[i].second[0] - v[i - p].second[0]) < 1e-4f &&
                       std::fabs(v[i].second[1] - v[i - p].second[1]) < 1e-4f;
            if (same) return p;
        }
        return 0;
    }
    bool at(uint64_t frame, float (&out)[2]) const {
        if (v.empty()) return false;
        if (frame <= v.back().first && frame >= v.front().first) {
            const auto& e = v[static_cast<size_t>(frame - v.front().first)];
            out[0] = e.second[0], out[1] = e.second[1];
            return true;
        }
        const size_t p = period();
        if (!p || frame < v.back().first) return false;
        const uint64_t back = (frame - v.back().first + p - 1) / p * p;  // whole periods back to a known frame
        const uint64_t known = frame - back;
        if (known < v.front().first) return false;
        const auto& e = v[static_cast<size_t>(known - v.front().first)];
        out[0] = e.second[0], out[1] = e.second[1];
        return true;
    }
};

// Two formats a texture copy may join (the same, or one typeless family).
inline DXGI_FORMAT format_family(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
            return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_TYPELESS:
            return DXGI_FORMAT_R16G16_TYPELESS;
        default:
            return f;
    }
}
inline bool copy_compatible(DXGI_FORMAT a, DXGI_FORMAT b) {
    return a == b || format_family(a) == format_family(b);
}

// ---- slice 1's freshness: decided by D3D12 semantics (the writes the API shows), never by a game's pass order ----
// Each room texture's slice 0 and slice 1 last writes, as a sequence of write events: a draw with it bound as a target,
// a UAV in a dispatch's tables, a copy, resolve or clear into it, or a write state entered and left with no write seen
// in between while work whose writes we can't enumerate ran (an unseen writer: a library's own, e.g. NGX, which sees one
// layer; a state round trip with no such work is no write). A pass that reads slice 1 while it is behind slice 0 reads
// stale focus content.
inline bool write_state(D3D12_RESOURCE_STATES s) {
    return (s & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                 D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST |
                 D3D12_RESOURCE_STATE_RESOLVE_DEST)) != 0;
}
constexpr char kUnseenWriter[] =
    "the UAV state entered and left with no write seen while work we can't read ran (a library's own, e.g. NGX's)";
struct SliceWrites {
    uint64_t slice0 = 0, slice1 = 0;  // the sequence of each slice's last write
    const void* writer = nullptr;     // slice 0's last writer that slice 1 didn't follow (a pipeline; null: none seen)
    const char* why = nullptr;        // ... why it stayed single
    bool open = false;                // a write state entered, no write seen since
    const void* from = nullptr;       // lineage: the room texture slice 0's last single write came from
    uint32_t fromSamples = 0;         // ... its samples (a multisampled source is resolved)
    const void* openFrom = nullptr;   // the input made readable when the write window opened
    uint32_t openFromSamples = 0;
    uint64_t openUnknown = 0;  // the count of work with writes not enumerated, when it opened
};
inline bool slice1_stale(const SliceWrites& w) {
    return w.slice0 > w.slice1;
}
inline void slice_written(SliceWrites& w, uint64_t seq, bool both, const void* writer = nullptr,
                          const char* why = nullptr, const void* from = nullptr, uint32_t fromSamples = 0) {
    w.slice0 = seq;
    w.open = false;
    if (both) {
        w.slice1 = seq;
        w.writer = nullptr;
        w.why = nullptr;
        w.from = nullptr;
        w.fromSamples = 0;
    } else {
        w.writer = writer;
        w.why = why;
        w.from = from;
        w.fromSamples = fromSamples;
    }
}
// A transition of slice 0: into the UAV state opens a window (only a UAV can be written by work we don't see: a render
// target needs a bind, a copy a call, both seen); out of it with no write seen in it, while work whose writes we can't
// enumerate ran (`unknown`: a running count of it), is an unseen writer's write of slice 0 (true). `from`: a room
// texture made readable in the same barrier call (its input; the one made readable as the window opened is preferred).
inline bool slice_transition(SliceWrites& w, uint64_t seq, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
                             uint64_t unknown, const void* from = nullptr, uint32_t fromSamples = 0) {
    constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!(before & kUav) && (after & kUav)) {
        w.open = true;
        w.openFrom = from;
        w.openFromSamples = fromSamples;
        w.openUnknown = unknown;
        return false;
    }
    if ((before & kUav) && !(after & kUav) && w.open && unknown == w.openUnknown) {
        w.open = false;  // (a round trip: nothing ran that could have written it unseen)
        return false;
    }
    if ((before & kUav) && !(after & kUav) && w.open) {
        const bool atOpen = w.openFrom != nullptr;
        slice_written(w, seq, false, nullptr, kUnseenWriter, atOpen ? w.openFrom : from,
                      atOpen ? w.openFromSamples : fromSamples);
        return true;
    }
    return false;
}
// ---- the check ([experiment] ace_multiview_check): readbacks of the focus image and the eye, judged on the CPU ----
// A texel's colour as its bytes hold it (display-encoded bytes stay encoded: the focus and the eye compared as stored)
// and its size; 0: a format the check doesn't read.
inline float half_float(uint16_t h) {
    const uint32_t e = (h >> 10) & 31, m = h & 1023;
    const float v = e == 0    ? std::ldexp(static_cast<float>(m), -24)
                    : e == 31 ? 65504.0f
                              : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return h & 0x8000 ? -v : v;
}
inline float small_float(uint32_t bits, uint32_t mantissa) {  // R11G11B10's unsigned 6- and 5-bit mantissas
    const uint32_t e = bits >> mantissa, m = bits & ((1u << mantissa) - 1);
    if (e == 31) return 65000.0f;
    return e == 0 ? std::ldexp(static_cast<float>(m), -14 - static_cast<int>(mantissa))
                  : std::ldexp(static_cast<float>(m | (1u << mantissa)),
                               static_cast<int>(e) - 15 - static_cast<int>(mantissa));
}
inline uint32_t texel_rgb(DXGI_FORMAT f, const uint8_t* p, float (&rgb)[3]) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            for (int c = 0; c < 3; ++c) rgb[c] = p[c] / 255.0f;
            return 4;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            for (int c = 0; c < 3; ++c) rgb[c] = p[2 - c] / 255.0f;
            return 4;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: {
            uint32_t v;
            std::memcpy(&v, p, 4);
            for (int c = 0; c < 3; ++c) rgb[c] = ((v >> (10 * c)) & 1023) / 1023.0f;
            return 4;
        }
        case DXGI_FORMAT_R11G11B10_FLOAT: {
            uint32_t v;
            std::memcpy(&v, p, 4);
            rgb[0] = small_float(v & 2047, 6);
            rgb[1] = small_float((v >> 11) & 2047, 6);
            rgb[2] = small_float(v >> 22, 5);
            return 4;
        }
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: {
            uint16_t h[3];
            std::memcpy(h, p, 6);
            for (int c = 0; c < 3; ++c) rgb[c] = half_float(h[c]);
            return 8;
        }
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            std::memcpy(rgb, p, 12);
            return 16;
        default:
            return 0;
    }
}
inline float luma(const float (&rgb)[3]) {
    return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
}
// The check's verdict on the focus against the eye at the box edge: their mean luma's ratio within 0.9-1.1, or within
// kCheckFloor of each other (a ratio alone over-reads a dim scene: 0.030 against 0.036 is 0.83); both near black,
// under 0.02: no verdict, in range. `bad` counts checks out of range in a row; past `most` the focus image is held.
constexpr double kCheckFloor = 0.02;
inline bool check_ratio(double focus, double eye, double& ratio, uint32_t& bad, uint32_t most) {
    ratio = eye > 1e-6 ? focus / eye : (focus > 1e-6 ? 99.0 : 1.0);
    const bool dark = focus < 0.02 && eye < 0.02;
    const bool close = std::fabs(focus - eye) <= kCheckFloor;
    bad = dark || close || (ratio >= 0.9 && ratio <= 1.1) ? 0 : bad + 1;
    return bad >= most;
}

// How a stale slice 1 is filled from its lineage's slice 1 just before a pass reads it: a multisampled source resolved
// into a single-sample room, a source of the same samples copied; formats that resolve or copy into each other only.
enum class SliceFill { kNone, kResolve, kCopy };
inline SliceFill slice_fill(uint32_t fromSamples, DXGI_FORMAT from, uint32_t toSamples, DXGI_FORMAT to) {
    if (!fromSamples || !toSamples || !copy_compatible(from, to)) return SliceFill::kNone;
    if (fromSamples > 1 && toSamples == 1) return SliceFill::kResolve;
    if (fromSamples == toSamples) return SliceFill::kCopy;
    return SliceFill::kNone;
}
inline const char* slice_fill_name(SliceFill f) {
    return f == SliceFill::kResolve ? "resolve" : f == SliceFill::kCopy ? "copy" : "none";
}

// The nearest fresh ancestor a stale slice 1 is filled from: up the room texture's lineage (slice 0's last single
// writer's input, or the room made readable as an unseen writer's window opened) past ancestors whose slice 1 is stale
// too, to the first fresh one. Each step must be of a format that copies into the target (a step of another format is
// other content); a cycle or kFillHops steps stop it. `lookup(resource, node)`: a room texture's state, false if none.
struct FillNode {
    SliceWrites w;
    uint32_t samples = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};
constexpr uint32_t kFillHops = 6;
template <class Lookup>
inline const void* fill_walk(const void* target, const void* from, uint32_t toSamples, DXGI_FORMAT toFormat,
                             Lookup&& lookup, const void* (&path)[kFillHops], uint32_t& hops, const char*& why) {
    hops = 0;
    for (const void* at = from; hops < kFillHops;) {
        if (!at) {
            why = hops ? "no fresh ancestor (the last stale one has no lineage)"
                       : "no lineage (slice 0's writer read no room texture that copies or resolves into it)";
            return nullptr;
        }
        if (at == target || std::find(path, path + hops, at) != path + hops) {
            why = "its lineage runs in a cycle with no fresh room in it";
            return nullptr;
        }
        FillNode n;
        if (!lookup(at, n)) {
            why = "an ancestor that is no room texture now";
            return nullptr;
        }
        path[hops++] = at;
        if (!copy_compatible(n.format, toFormat)) {
            why = "its nearest ancestor is of a format that doesn't copy into it (other content)";
            return nullptr;
        }
        if (!slice1_stale(n.w)) {
            if (slice_fill(n.samples, n.format, toSamples, toFormat) == SliceFill::kNone) {
                why = "its nearest fresh ancestor's samples don't resolve or copy into it";
                return nullptr;
            }
            return at;
        }
        at = n.w.from;
    }
    why = "no fresh ancestor within the steps followed";
    return nullptr;
}

// The frame's pass graph: what each pass wrote from what it read (textures by identity, room or not), so a stale read
// holds the focus image only when it feeds the image the final pass makes (the root, kFinalRoot's inputs), by this
// frame's and last frame's edges (lists recorded across a frame boundary keep their edges).
inline const void* final_root() {
    static const int root = 0;
    return &root;
}
struct PassGraph {
    struct Edge {
        const void* out;
        const void* in;
    };
    struct Stale {
        const void* reader = nullptr;  // (the pass: its pipeline)
        const void* room = nullptr;    // the room texture read stale
        const void* outs[6] = {};      // what the pass wrote (final_root() for the final pass)
        uint32_t nOuts = 0;
    };
    static constexpr size_t kMostEdges = 4096, kMostStale = 256;
    struct EdgeHash {
        size_t operator()(const std::pair<const void*, const void*>& e) const {
            return std::hash<const void*>()(e.first) * 1099511628211ull ^ std::hash<const void*>()(e.second);
        }
    };
    std::vector<Edge> now, last;
    std::unordered_set<std::pair<const void*, const void*>, EdgeHash> nowKeys;  // (now's, each pass adds its own again)
    std::vector<Stale> stale;
    bool full = false, lastFull = false;  // (an edge dropped: no read judged off the path while it counts)
    void wrote(const void* out, const void* in) {
        if (!out || !in || out == in) return;
        if (now.size() >= kMostEdges) {
            full = true;
            return;
        }
        if (!nowKeys.insert({out, in}).second) return;
        now.push_back({out, in});
    }
    void read_stale(const Stale& s) {
        if (stale.size() < kMostStale) stale.push_back(s);
    }
    bool rooted() const {
        if (full || lastFull) return false;
        auto has = [](const std::vector<Edge>& v) {
            return std::any_of(v.begin(), v.end(), [](const Edge& e) { return e.out == final_root(); });
        };
        return has(now) || has(last);
    }
    // Whether `s`'s pass feeds the root; `path`: the root, the textures between, the pass's output, the room read.
    bool feeds(const Stale& s, std::vector<const void*>& path) const {
        path.clear();
        std::vector<const void*> seen{final_root()}, parent{nullptr};
        for (size_t i = 0; i < seen.size(); ++i) {
            const void* at = seen[i];
            if (std::find(s.outs, s.outs + s.nOuts, at) != s.outs + s.nOuts) {
                for (size_t k = i; k != SIZE_MAX;) {
                    path.insert(path.begin(), seen[k]);
                    const void* p = parent[k];
                    k = p ? static_cast<size_t>(std::find(seen.begin(), seen.end(), p) - seen.begin()) : SIZE_MAX;
                }
                path.push_back(s.room);
                return true;
            }
            for (const std::vector<Edge>* v : {&now, &last})
                for (const Edge& e : *v)
                    if (e.out == at && std::find(seen.begin(), seen.end(), e.in) == seen.end()) {
                        seen.push_back(e.in);
                        parent.push_back(at);
                    }
        }
        return false;
    }
    // The nearest texture at or above `from` (what it was written from, and so on, breadth first over this frame's and
    // last frame's edges) that `pred` takes; null if none in `most` nodes. `path`: `from` first, the one found last.
    template <class Pred>
    const void* ancestor(const void* from, Pred&& pred, std::vector<const void*>* path = nullptr,
                         size_t most = 256) const {
        if (path) path->clear();
        if (!from) return nullptr;
        std::vector<const void*> seen{from};
        std::vector<size_t> parent{SIZE_MAX};
        for (size_t i = 0; i < seen.size() && i < most; ++i) {
            if (pred(seen[i])) {
                if (path)
                    for (size_t k = i; k != SIZE_MAX; k = parent[k]) path->insert(path->begin(), seen[k]);
                return seen[i];
            }
            for (const std::vector<Edge>* v : {&now, &last})
                for (const Edge& e : *v)
                    if (e.out == seen[i] && std::find(seen.begin(), seen.end(), e.in) == seen.end()) {
                        seen.push_back(e.in);
                        parent.push_back(i);
                    }
        }
        return nullptr;
    }
    void next_frame() {
        last = std::move(now);
        now.clear();
        nowKeys.clear();
        stale.clear();
        lastFull = full;
        full = false;
    }
};

// A value logged once (the last N kept): values that come back in turn (a swap chain's images, two textures an index
// names in turn) aren't logged every frame.
template <class T, size_t N>
struct SeenOnce {
    std::array<T, N> items{};
    size_t next = 0, n = 0;
    bool first(const T& x) {
        for (size_t i = 0; i < n; ++i)
            if (items[i] == x) return false;
        items[next++ % N] = x;
        n = std::min(n + 1, N);
        return true;
    }
};

// The chain off: a final pass whose input is display-referred (an LDR pass after the tonemap, such as FXAA) can't be fed
// the HDR scene copy. Its display tail: the display-referred rooms on its input's lineage (`rooms`, the input first),
// each made again on slice 1, and the HDR textures the first of them reads (`heads`: the tonemap's input, fed from the
// scene copy). `why` (a full refusal text) when the lineage can't be followed.
// What a display-referred texture on the final pass's lineage is to its display tail: a room (its slice 1 drawn), an
// atlas-size texture outside the room (a texture of ours holds its focus views), a side input of another size (a
// colour LUT, a noise or vignette texture: the same for both eyes, read as it is and not followed), the eyes at another
// scale of the atlas (refused: read in the eye layout at focus coordinates), or one ours can't stand in for (an array,
// multisampled, depth: refused).
enum class TailNode { kRoom, kOurs, kSide, kScaled, kNo };
inline const char* tail_node_name(TailNode k) {
    switch (k) {
        case TailNode::kRoom:
            return "a room";
        case TailNode::kOurs:
            return "atlas-size, not a room: a texture of ours holds its focus views";
        case TailNode::kSide:
            return "a side input of another size (read as it is)";
        case TailNode::kScaled:
            return "the eyes at another scale of the atlas";
        default:
            return "atlas-size but no texture of ours can stand in (an array, multisampled or depth)";
    }
}
struct DisplayTail {
    std::vector<const void*> rooms;  // the nodes followed (rooms and ours), the input first
    std::vector<TailNode> kinds;     // each one's kind (kRoom or kOurs)
    std::vector<const void*> sides;  // side inputs skipped
    std::vector<const void*> heads;
    const void* blocker = nullptr;  // the node that refused it (`why`), if one did
    const char* why = nullptr;
};
inline bool scene_feed_mismatch(DXGI_FORMAT input, DXGI_FORMAT scene) {
    return display_referred(input) && colour_rank(scene) > 0 && !display_referred(scene);
}
// `kindOf(x)`: the TailNode of a display-referred texture x (the caller's sizes and rooms).
template <class KindOf, class FormatOf>
DisplayTail display_tail(const PassGraph& g, const void* input, KindOf&& kindOf, FormatOf&& formatOf, size_t most = 8) {
    DisplayTail t;
    std::vector<const void*> todo{input};
    for (size_t i = 0; i < todo.size(); ++i) {
        const void* x = todo[i];
        const TailNode k = kindOf(x);
        if (k == TailNode::kSide && i) {  // (a side input of a tail pass: not the image's lineage)
            t.sides.push_back(x);
            continue;
        }
        if (k != TailNode::kRoom && k != TailNode::kOurs) {
            t.blocker = x;
            t.why =
                k == TailNode::kScaled
                    ? "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and a "
                      "display-referred texture on its lineage holds the eyes at another scale of the atlas"
                : k == TailNode::kSide
                    ? "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and isn't "
                      "the atlas's size"
                    : "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and an "
                      "atlas-size display-referred texture on its lineage can't be stood in for (an array, "
                      "multisampled or depth)";
            return t;
        }
        t.rooms.push_back(x);
        t.kinds.push_back(k);
        if (t.rooms.size() > most) {
            t.blocker = x;
            t.why =
                "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and more than 8 "
                "display-referred passes stand between it and the HDR image";
            return t;
        }
        bool written = false;
        for (const std::vector<PassGraph::Edge>* v : {&g.now, &g.last})
            for (const PassGraph::Edge& e : *v) {
                if (e.out != x || e.in == final_root()) continue;
                written = true;
                const DXGI_FORMAT f = formatOf(e.in);
                if (display_referred(f)) {
                    if (std::find(todo.begin(), todo.end(), e.in) == todo.end()) todo.push_back(e.in);
                } else if (colour_rank(f) > 0 && std::find(t.heads.begin(), t.heads.end(), e.in) == t.heads.end()) {
                    t.heads.push_back(e.in);
                }
            }
        if (!written) {
            t.blocker = x;
            t.why =
                "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and a pass on "
                "its lineage wasn't seen (no draw or dispatch into it this frame or last)";
            return t;
        }
    }
    if (t.heads.empty())
        t.why =
            "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and no HDR image is "
            "read on its lineage (the tonemap not seen)";
    return t;
}

// The focus views' jitter for their upscaler. An eye's jitter (as the game tells its upscaler, in eye pixels; `drawnX`
// the share of x the game really draws: ACE's single-pass stereo draws half) reaches the focus views scaled by the
// density, since the remap scales the geometry. Mode 0 (scaled): the focus pass draws as it is, the upscaler is told
// the eye's jitter x density (exact, but past half a focus pixel at a density over 1). Mode 1 (swap): the focus pass
// is shifted by our own sub-pixel sequence less the eye's predicted jitter x density (`sign`: how a jitter moves the
// geometry, x right / y down, +1 or -1), and the upscaler told ours plus what the prediction missed.
inline float halton(uint32_t i, uint32_t base) {
    float f = 1, r = 0;
    for (; i; i /= base) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
    }
    return r;
}
inline void own_jitter(uint64_t frame, float (&out)[2]) {  // 8 phases of Halton(2, 3), in [-0.5, 0.5)
    const uint32_t i = static_cast<uint32_t>(frame % 8) + 1;
    out[0] = halton(i, 2) - 0.5f;
    out[1] = halton(i, 3) - 0.5f;
}
// The eye's next jitter from its history: the shortest period (1-64) the last two periods repeat; false: none found.
struct JitterHistory {
    std::vector<float> v;  // x, y pairs, the oldest first (at most 256 pairs)
    void add(float x, float y) {
        if (v.size() >= 512) v.erase(v.begin(), v.begin() + 2);
        v.push_back(x);
        v.push_back(y);
    }
    bool predict(float (&out)[2]) const {
        const size_t n = v.size() / 2;
        for (size_t p = 1; p <= 64 && 2 * p <= n; ++p) {
            bool same = true;
            for (size_t i = n - p; i < n && same; ++i)
                same = std::fabs(v[2 * i] - v[2 * (i - p)]) < 1e-5f &&
                       std::fabs(v[2 * i + 1] - v[2 * (i - p) + 1]) < 1e-5f;
            if (same) {
                out[0] = v[2 * (n - p)];
                out[1] = v[2 * (n - p) + 1];
                return true;
            }
        }
        return false;
    }
};
// The shift the focus pass draws (mode 1), from our jitter and the eye's predicted one (as told, eye pixels).
inline void focus_shift(const float (&own)[2], const float (&predicted)[2], float drawnX, const float (&density)[2],
                        const float (&sign)[2], float (&shift)[2]) {
    shift[0] = sign[0] * (own[0] - density[0] * drawnX * predicted[0]);
    shift[1] = sign[1] * (own[1] - density[1] * predicted[1]);
}
// The jitter the focus upscaler is told (NGX's convention, focus pixels): mode 0 the eye's scaled; mode 1 ours plus
// the eye's jitter the prediction missed, scaled.
inline void focus_told_jitter(int mode, const float (&eye)[2], const float (&own)[2], const float (&predicted)[2],
                              float drawnX, const float (&density)[2], float (&told)[2]) {
    const float dx = drawnX * (eye[0] - (mode ? predicted[0] : 0.0f)), dy = eye[1] - (mode ? predicted[1] : 0.0f);
    told[0] = (mode ? own[0] : 0.0f) + density[0] * dx;
    told[1] = (mode ? own[1] : 0.0f) + density[1] * dy;
}

// Focus quality (ace_multiview_focus_jitter): our own jitter for focus views drawn below their output size, in
// `phases` phases of Halton(2, 3) (dlss::jitter_phases: 18, 24, 32 at 67, 58, 50%), in [-0.5, 0.5).
inline void focus_own_jitter(uint64_t frame, uint32_t phases, float (&out)[2]) {
    const uint32_t i = static_cast<uint32_t>(frame % (phases ? phases : 8u)) + 1;
    out[0] = halton(i, 2) - 0.5f;
    out[1] = halton(i, 3) - 0.5f;
}
// The focus pass's shift (focus pixels, x right, y down: how far its geometry moves, the core's jitter convention):
// ours less the eye's predicted jitter (eye pixels as drawn) scaled into the focus view, so the two add up to ours.
inline void focus_core_shift(const float (&own)[2], const float (&predicted)[2], const float (&density)[2],
                             float (&shift)[2]) {
    for (int c = 0; c < 2; ++c) shift[c] = own[c] - density[c] * predicted[c];
}
// The jitter the focus upscaler is told: the eye's (as drawn) x density plus the shift the image's slot drew.
inline void focus_told_shifted(const float (&eye)[2], const float (&density)[2], const float (&shift)[2],
                               float (&told)[2]) {
    for (int c = 0; c < 2; ++c) told[c] = density[c] * eye[c] + shift[c];
}
// Rows 2-5 (remap_rows' pixel maps) moved with the shift: a focus pixel shows the eye's point `shift` focus pixels
// back (eyeOrigin -= shift x inv), so a screen-mask read lands on the eye pixel the geometry there came from.
inline void shift_pixel_rows(const Geometry& g, float (&rows)[kRows * 4]) {
    if (!g.coreShift) return;
    for (int e = 0; e < 2; ++e) {
        float* map = rows + 8 + 8 * e;
        map[2] -= g.shift[e][0] * map[4];
        map[3] -= g.shift[e][1] * map[5];
    }
}
// The same for a per-eye twin's rows (per_eye_rows: rows 2-3 hold `eye`'s map).
inline void shift_per_eye_rows(const Geometry& g, int eye, float (&rows)[kRows * 4]) {
    if (!g.coreShift || eye < 0 || eye > 1) return;
    rows[10] -= g.shift[eye][0] * rows[12];
    rows[11] -= g.shift[eye][1] * rows[13];
}
// Which slot drew the focus image an upscaler call takes: the slots of the focus draws submitted since the last call
// (bits, `latest` the last one; ShiftSlotsSubmitted), one image drawn with two slots that carry different shifts
// counted as mixed; past kMixedLimit of them the core's jitter is off for the session (ACE's kept). (list_slot gives
// the slot now: a game that records across our frame call can draw one image with two.)
struct FocusShiftWatch {
    static constexpr uint64_t kMixedLimit = 8;
    uint32_t drawn = UINT32_MAX;  // the slot the last image was drawn with
    uint64_t mixed = 0;
    bool fallback = false;
    // `differ`: whether two of the `used` slots' shifts differ. Returns the slot to tell (UINT32_MAX: none yet).
    uint32_t take(uint32_t used, uint32_t latest, bool differ, bool& mixedNow) {
        mixedNow = (used & (used - 1)) != 0 && differ;
        if (mixedNow && ++mixed > kMixedLimit) fallback = true;
        if (used) drawn = latest;
        return drawn;
    }
};
// The slots an upscaler trigger's image was drawn with, in submission order: each list keeps its focus draws' slots,
// added here as it is submitted; the trigger's own submission takes them with its list's slots before the trigger.
// A list recorded early for the next frame counts only once submitted, so it never mixes into this frame's image.
struct ShiftSlotsSubmitted {
    uint32_t pending = 0, last = UINT32_MAX;
    void add(uint32_t slots, uint32_t lastSlot) {
        if (!slots) return;
        pending |= slots;
        last = lastSlot;
    }
    void take(uint32_t listSlots, uint32_t listLast, uint32_t& used, uint32_t& latest) {
        add(listSlots, listLast);
        used = pending;
        latest = last;
        pending = 0;
    }
};

// The jitter check (focus quality below DLAA): how far the slot's clip rows move focus view `eye`'s geometry (focus
// pixels, x right, y down), read back from remap_rows against the same geometry unshifted.
inline void focus_row_displacement(const Geometry& g, int eye, float (&d)[2]) {
    d[0] = d[1] = 0.0f;
    if (eye < 0 || eye > 1 || !g.focusW || !g.focusH) return;
    Geometry plain = g;
    plain.shift[0][0] = plain.shift[0][1] = plain.shift[1][0] = plain.shift[1][1] = 0.0f;
    float a[kRows * 4], b[kRows * 4];
    remap_rows(g, true, a);
    remap_rows(plain, true, b);
    d[0] = (a[4 * eye + 2] - b[4 * eye + 2]) * 0.5f * static_cast<float>(g.focusW);
    d[1] = -(a[4 * eye + 3] - b[4 * eye + 3]) * 0.5f * static_cast<float>(g.focusH);
}
// The image's real displacement (the slot's rows plus the eye's measured jitter, scaled into the focus view) against the
// jitter told: the larger axis's gap in focus pixels.
inline float focus_jitter_gap(const float (&rowDisp)[2], const float (&measured)[2], const float (&density)[2],
                              const float (&told)[2], float (&displacement)[2]) {
    float gap = 0.0f;
    for (int c = 0; c < 2; ++c) {
        displacement[c] = rowDisp[c] + density[c] * measured[c];
        gap = std::max(gap, std::fabs(told[c] - displacement[c]));
    }
    return gap;
}
// The jitter check's watch: a few lines per eye and per mode (a render scale), each disagreement counted; past
// kDisagreeLimit the core's jitter is off for the session (the game's kept).
struct FocusJitterWatch {
    static constexpr uint32_t kLinesPerMode = 3;
    static constexpr uint64_t kDisagreeLimit = 3;
    static constexpr float kTolerance = 0.05f;  // focus px
    float mode = -1.0f;
    uint32_t lines[2] = {};
    uint64_t checked = 0, disagreed = 0;
    bool fallback = false;
    // Returns whether to log this check; `fellBack` true on the check that turned the core's jitter off.
    bool note(int eye, float renderScale, bool agree, bool& fellBack) {
        fellBack = false;
        if (renderScale != mode) mode = renderScale, lines[0] = lines[1] = 0;
        ++checked;
        if (!agree && ++disagreed >= kDisagreeLimit && !fallback) fallback = fellBack = true;
        const bool say = lines[eye & 1] < kLinesPerMode || (!agree && disagreed <= kDisagreeLimit);
        if (say) ++lines[eye & 1];
        return say;
    }
};

// Objects a list recorded before may still use (a texture or feature replaced on a size change): kept until a count
// the caller advances as the GPU moves on (evaluations, frames) has passed their due, then handed back to be released.
template <typename T>
struct RetireQueue {
    std::vector<std::pair<uint64_t, T>> held;
    void retire(T t, uint64_t due) { held.emplace_back(due, std::move(t)); }
    std::vector<T> due(uint64_t now) {
        std::vector<T> out;
        for (size_t i = 0; i < held.size();)
            if (held[i].first <= now) {
                out.push_back(std::move(held[i].second));
                held[i] = std::move(held.back());
                held.pop_back();
            } else {
                ++i;
            }
        return out;
    }
};

// ---- a pipeline stream, copied deep (the twin is made later, on our worker) ----

// The stream's bytes with every pointer it holds copied into `store` (input layout and its names, stream output,
// view instancing) and the cached blob dropped; the VS / PS subobjects' places noted so the twin's shaders go in.
// False with `why` on a subobject type it doesn't know (its size isn't known: nothing after it can be found).
struct StreamCopy {
    std::vector<uint8_t> bytes;
    std::vector<std::vector<uint8_t>> store;  // the copied arrays and strings (the stream points into them)
    size_t vsAt = SIZE_MAX, psAt = SIZE_MAX, layoutAt = SIZE_MAX, rootAt = SIZE_MAX;
    size_t csAt = SIZE_MAX;  // a compute stream's shader (the copy is refused: only noted, for its numthreads)
    size_t cachedBytes = 0;  // the game's cached blob, as given (the copy drops it)
    std::string why;
};

inline const void* keep(StreamCopy& c, const void* p, size_t size) {
    if (!p || !size) return nullptr;
    c.store.emplace_back(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + size);
    return c.store.back().data();
}

inline bool copy_layout(StreamCopy& c, D3D12_INPUT_LAYOUT_DESC& l) {
    if (!l.NumElements || !l.pInputElementDescs) return true;
    std::vector<D3D12_INPUT_ELEMENT_DESC> e(l.pInputElementDescs, l.pInputElementDescs + l.NumElements);
    for (auto& x : e)
        if (x.SemanticName)
            x.SemanticName = static_cast<const char*>(keep(c, x.SemanticName, std::strlen(x.SemanticName) + 1));
    l.pInputElementDescs = static_cast<const D3D12_INPUT_ELEMENT_DESC*>(keep(c, e.data(), e.size() * sizeof(e[0])));
    return true;
}

inline bool copy_stream(const void* stream, size_t total, StreamCopy& c) {
    c = {};
    if (!stream || !total) {
        c.why = "an empty stream";
        return false;
    }
    c.bytes.assign(static_cast<const uint8_t*>(stream), static_cast<const uint8_t*>(stream) + total);
    // (the store holds every copied array: reserve so no reallocation moves the vector of vectors' heads; each
    // element's own buffer never moves)
    c.store.reserve(256);
    auto up = [](size_t v, size_t a) { return (v + a - 1) / a * a; };
    size_t at = 0;
    uint8_t* p = c.bytes.data();
    while (at + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= total) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        std::memcpy(&type, p + at, sizeof(type));
        size_t size = 0, align = 0;
        switch (type) {
#define SQ_SUB(t, T)                              \
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_##t: \
        size = sizeof(T);                         \
        align = alignof(T);                       \
        break;
            SQ_SUB(ROOT_SIGNATURE, ID3D12RootSignature*)
            SQ_SUB(VS, D3D12_SHADER_BYTECODE)
            SQ_SUB(PS, D3D12_SHADER_BYTECODE) SQ_SUB(DS, D3D12_SHADER_BYTECODE) SQ_SUB(HS, D3D12_SHADER_BYTECODE)
                SQ_SUB(GS, D3D12_SHADER_BYTECODE) SQ_SUB(CS, D3D12_SHADER_BYTECODE) SQ_SUB(
                    STREAM_OUTPUT, D3D12_STREAM_OUTPUT_DESC) SQ_SUB(BLEND, D3D12_BLEND_DESC) SQ_SUB(SAMPLE_MASK, UINT)
                    SQ_SUB(RASTERIZER, D3D12_RASTERIZER_DESC) SQ_SUB(DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC)
                        SQ_SUB(INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC)
                            SQ_SUB(IB_STRIP_CUT_VALUE, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)
                                SQ_SUB(PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE)
                                    SQ_SUB(RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY)
                                        SQ_SUB(DEPTH_STENCIL_FORMAT, DXGI_FORMAT) SQ_SUB(SAMPLE_DESC, DXGI_SAMPLE_DESC)
                                            SQ_SUB(NODE_MASK, UINT) SQ_SUB(CACHED_PSO, D3D12_CACHED_PIPELINE_STATE)
                                                SQ_SUB(FLAGS, D3D12_PIPELINE_STATE_FLAGS)
                                                    SQ_SUB(DEPTH_STENCIL1, D3D12_DEPTH_STENCIL_DESC1)
                                                        SQ_SUB(VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC)
                                                            SQ_SUB(AS, D3D12_SHADER_BYTECODE)
                                                                SQ_SUB(MS, D3D12_SHADER_BYTECODE)
                                                                    SQ_SUB(DEPTH_STENCIL2, D3D12_DEPTH_STENCIL_DESC2)
                                                                        SQ_SUB(RASTERIZER1, D3D12_RASTERIZER_DESC1)
                                                                            SQ_SUB(RASTERIZER2, D3D12_RASTERIZER_DESC2)
#undef SQ_SUB
                                                                                default : c.why =
                "a stream subobject of type " + std::to_string(static_cast<int>(type)) + " this build doesn't know";
            return false;
        }
        const size_t inner = up(at + sizeof(type), align);
        if (inner + size > total) {
            c.why = "a stream cut short";
            return false;
        }
        uint8_t* s = p + inner;
        switch (type) {
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
                c.vsAt = inner;
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
                c.psAt = inner;
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
                c.rootAt = inner;
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
                c.layoutAt = inner;
                D3D12_INPUT_LAYOUT_DESC l;
                std::memcpy(&l, s, sizeof(l));
                copy_layout(c, l);
                std::memcpy(s, &l, sizeof(l));
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: {
                D3D12_STREAM_OUTPUT_DESC so;
                std::memcpy(&so, s, sizeof(so));
                if (so.NumEntries) {
                    std::vector<D3D12_SO_DECLARATION_ENTRY> e(so.pSODeclaration, so.pSODeclaration + so.NumEntries);
                    for (auto& x : e)
                        if (x.SemanticName)
                            x.SemanticName =
                                static_cast<const char*>(keep(c, x.SemanticName, std::strlen(x.SemanticName) + 1));
                    so.pSODeclaration =
                        static_cast<const D3D12_SO_DECLARATION_ENTRY*>(keep(c, e.data(), e.size() * sizeof(e[0])));
                }
                so.pBufferStrides = static_cast<const UINT*>(keep(c, so.pBufferStrides, so.NumStrides * sizeof(UINT)));
                std::memcpy(s, &so, sizeof(so));
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: {
                D3D12_VIEW_INSTANCING_DESC vi;
                std::memcpy(&vi, s, sizeof(vi));
                vi.pViewInstanceLocations = static_cast<const D3D12_VIEW_INSTANCE_LOCATION*>(
                    keep(c, vi.pViewInstanceLocations, vi.ViewInstanceCount * sizeof(D3D12_VIEW_INSTANCE_LOCATION)));
                std::memcpy(s, &vi, sizeof(vi));
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: {
                D3D12_CACHED_PIPELINE_STATE given;
                std::memcpy(&given, s, sizeof(given));
                c.cachedBytes = given.CachedBlobSizeInBytes;
                const D3D12_CACHED_PIPELINE_STATE none{};
                std::memcpy(s, &none, sizeof(none));  // the game's cache holds its own pipeline, not the twin
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: {
                D3D12_SHADER_BYTECODE b;
                std::memcpy(&b, s, sizeof(b));
                if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) c.csAt = inner;
                if (b.pShaderBytecode && b.BytecodeLength) {
                    c.why = "a stage other than VS / PS";  // (only the vertex and pixel stages are rewritten)
                    return false;
                }
                break;
            }
            default:
                break;
        }
        at = up(inner + size, sizeof(void*));
    }
    if (c.vsAt == SIZE_MAX) {
        c.why = "no vertex shader";
        return false;
    }
    return true;
}

inline D3D12_SHADER_BYTECODE stream_shader(const StreamCopy& c, size_t at) {
    D3D12_SHADER_BYTECODE b{};
    if (at != SIZE_MAX) std::memcpy(&b, c.bytes.data() + at, sizeof(b));
    return b;
}
inline void set_stream_shader(StreamCopy& c, size_t at, const std::vector<uint8_t>& code) {
    const D3D12_SHADER_BYTECODE b{code.data(), code.size()};
    if (at != SIZE_MAX) std::memcpy(c.bytes.data() + at, &b, sizeof(b));
}

// A graphics desc as a stream (the twin is always made from a stream): the same subobjects.
inline std::vector<uint8_t> stream_of_desc(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
    std::vector<uint8_t> out;
    auto put = [&](D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t, const void* v, size_t size, size_t align) {
        auto up = [](size_t x, size_t a) { return (x + a - 1) / a * a; };
        size_t at = up(out.size(), sizeof(void*));
        const size_t inner = up(at + sizeof(t), align);
        out.resize(up(inner + size, sizeof(void*)), 0);
        std::memcpy(out.data() + at, &t, sizeof(t));
        std::memcpy(out.data() + inner, v, size);
    };
#define SQ_PUT(t, v) put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_##t, &(v), sizeof(v), alignof(decltype(v)))
    ID3D12RootSignature* root = d.pRootSignature;
    SQ_PUT(ROOT_SIGNATURE, root);
    SQ_PUT(VS, d.VS);
    if (d.PS.pShaderBytecode) SQ_PUT(PS, d.PS);
    if (d.DS.pShaderBytecode) SQ_PUT(DS, d.DS);
    if (d.HS.pShaderBytecode) SQ_PUT(HS, d.HS);
    if (d.GS.pShaderBytecode) SQ_PUT(GS, d.GS);
    if (d.StreamOutput.NumEntries) SQ_PUT(STREAM_OUTPUT, d.StreamOutput);
    SQ_PUT(BLEND, d.BlendState);
    SQ_PUT(SAMPLE_MASK, d.SampleMask);
    SQ_PUT(RASTERIZER, d.RasterizerState);
    SQ_PUT(DEPTH_STENCIL, d.DepthStencilState);
    SQ_PUT(INPUT_LAYOUT, d.InputLayout);
    SQ_PUT(IB_STRIP_CUT_VALUE, d.IBStripCutValue);
    SQ_PUT(PRIMITIVE_TOPOLOGY, d.PrimitiveTopologyType);
    D3D12_RT_FORMAT_ARRAY rts{};
    rts.NumRenderTargets = d.NumRenderTargets;
    std::memcpy(rts.RTFormats, d.RTVFormats, sizeof(rts.RTFormats));
    SQ_PUT(RENDER_TARGET_FORMATS, rts);
    SQ_PUT(DEPTH_STENCIL_FORMAT, d.DSVFormat);
    SQ_PUT(SAMPLE_DESC, d.SampleDesc);
    SQ_PUT(NODE_MASK, d.NodeMask);
    SQ_PUT(FLAGS, d.Flags);
#undef SQ_PUT
    return out;
}

// ---- instance doubling: one stereo draw fills all four views ----

// The twin's input layout: each per-instance element's step rate doubled, so the twin's instance id' (2 x the game's id
// + focus) fetches what the game's instance fetched: StartInstanceLocation + id' / (2 x rate) = Start + id / rate (D3D11.3
// functional spec 8.4.1: per-instance fetch starts at StartInstanceLocation and steps once every rate instances; 8.18:
// SV_InstanceID starts at 0, Start not in it). Rate 0 (never stepped) stays 0. False with `why`: a rate past UINT_MAX/2.
inline bool double_instance_steps(StreamCopy& c, uint32_t& doubled, std::string& why) {
    doubled = 0;
    if (c.layoutAt == SIZE_MAX) return true;
    D3D12_INPUT_LAYOUT_DESC l;
    std::memcpy(&l, c.bytes.data() + c.layoutAt, sizeof(l));
    if (!l.NumElements || !l.pInputElementDescs) return true;
    std::vector<D3D12_INPUT_ELEMENT_DESC> e(l.pInputElementDescs, l.pInputElementDescs + l.NumElements);
    for (D3D12_INPUT_ELEMENT_DESC& x : e) {
        if (x.InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA || !x.InstanceDataStepRate) continue;
        if (x.InstanceDataStepRate > UINT_MAX / 2) {
            why = "a per-instance element's step rate " + std::to_string(x.InstanceDataStepRate) + " can't be doubled";
            return false;
        }
        x.InstanceDataStepRate *= 2;
        ++doubled;
    }
    if (!doubled) return true;
    // (the names stay where copy_layout kept them: only the element array is copied again)
    l.pInputElementDescs = static_cast<const D3D12_INPUT_ELEMENT_DESC*>(keep(c, e.data(), e.size() * sizeof(e[0])));
    std::memcpy(c.bytes.data() + c.layoutAt, &l, sizeof(l));
    return true;
}

// A command signature's layout, as an ExecuteIndirect under a twin needs it: where each command's draw arguments are
// (DRAW and DRAW_INDEXED both keep InstanceCount at +4; StartInstanceLocation stays the game's), the bytes the command's
// arguments take and the stride between commands. kind 0: no draw argument (a dispatch, or a signature not seen).
// One binding a command signature's commands set before their draw (or dispatch): D3D12 leaves it reset after the
// ExecuteIndirect (a null view or buffer, constants 0), whatever the commands set.
enum IndirectSetWhat : uint8_t { kSetVb = 1, kSetIb, kSetConsts, kSetCbv, kSetSrv, kSetUav };
struct IndirectSet {
    uint8_t what = 0;   // IndirectSetWhat
    uint8_t index = 0;  // the root parameter, or the vertex buffer slot
    uint8_t first = 0;  // (constants) the first 32-bit value set, and how many
    uint8_t n = 0;
};
constexpr uint32_t kIndirectMostSets = 16;
struct IndirectLayout {
    int kind = 0;  // 0 none, 1 DRAW, 2 DRAW_INDEXED, 3 something else (a dispatch, mesh, rays): left alone
    uint32_t stride = 0, commandBytes = 0, instanceOffset = 0;
    uint32_t before = 0;  // root constants, views and buffer views set before the draw argument (logged)
    // What its commands set (graphics bindings unless `compute`); `setsCut`: more than kIndirectMostSets, or one not
    // known (an incrementing constant past what we follow), so what it leaves isn't all known.
    uint8_t setN = 0;
    bool setsCut = false, compute = false;
    IndirectSet sets[kIndirectMostSets];
    const void* root = nullptr;  // the root signature it was made with (null: it changes no root argument)
};
inline IndirectLayout indirect_layout(const D3D12_COMMAND_SIGNATURE_DESC& d) {
    IndirectLayout out;
    out.stride = d.ByteStride;
    uint32_t at = 0;
    const auto note = [&](uint8_t what, UINT index, UINT first, UINT n) {
        if (out.setN >= kIndirectMostSets || index > 255 || first > 255 || n > 255) {
            out.setsCut = true;
            return;
        }
        out.sets[out.setN++] = {what, static_cast<uint8_t>(index), static_cast<uint8_t>(first),
                                static_cast<uint8_t>(n)};
    };
    for (UINT i = 0; i < d.NumArgumentDescs && d.pArgumentDescs; ++i) {
        const D3D12_INDIRECT_ARGUMENT_DESC& a = d.pArgumentDescs[i];
        uint32_t size = 0;
        switch (a.Type) {
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
                out.kind = 1;
                out.instanceOffset = at + 4;
                size = sizeof(D3D12_DRAW_ARGUMENTS);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
                out.kind = 2;
                out.instanceOffset = at + 4;
                size = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
                out.kind = 3;
                out.compute = true;
                size = sizeof(D3D12_DISPATCH_ARGUMENTS);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                size = sizeof(D3D12_VERTEX_BUFFER_VIEW);
                ++out.before;
                note(kSetVb, a.VertexBuffer.Slot, 0, 1);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                size = sizeof(D3D12_INDEX_BUFFER_VIEW);
                ++out.before;
                note(kSetIb, 0, 0, 0);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                size = a.Constant.Num32BitValuesToSet * 4;
                ++out.before;
                note(kSetConsts, a.Constant.RootParameterIndex, a.Constant.DestOffsetIn32BitValues,
                     a.Constant.Num32BitValuesToSet);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
                size = sizeof(D3D12_GPU_VIRTUAL_ADDRESS);
                ++out.before;
                // (the three share the one RootParameterIndex at the union's start)
                note(a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW   ? kSetCbv
                     : a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW ? kSetSrv
                                                                                   : kSetUav,
                     a.ConstantBufferView.RootParameterIndex, 0, 0);
                break;
            default:  // (rays, mesh, incremental constants: nothing the stereo twins draw)
                out.kind = 3;
                if (a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS) out.compute = true;
                // (an incrementing constant sets a root constant too, and more may follow: not all known)
                if (a.Type != D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS &&
                    a.Type != D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)
                    out.setsCut = true;
                return out;
        }
        at += size;
    }
    out.commandBytes = at;
    if (out.kind == 3 || out.commandBytes > out.stride || (out.stride & 3)) out.kind = out.kind ? 3 : 0;
    return out;
}

// The bytes an ExecuteIndirect of `maxCommands` reads from its argument buffer (the last command's arguments only, not
// its stride's padding); 0 for none, or past `limit`.
inline uint64_t indirect_bytes(const IndirectLayout& l, uint32_t maxCommands, uint64_t limit = UINT64_MAX) {
    if (!maxCommands || l.kind < 1 || l.kind > 2) return 0;
    const uint64_t n = uint64_t(maxCommands - 1) * l.stride + l.commandBytes;
    return n > limit ? 0 : n;
}

// The argument copy before a doubled ExecuteIndirect (our compute pass): each command's argument dwords copied from
// the game's buffer (t0, at its ArgumentBufferOffset) into our ring (u0) at the same layout, its InstanceCount doubled
// (capped below 2^32). One thread a dword; the commands past the game's count (t1, when it gives a count buffer) aren't
// copied (the ExecuteIndirect never reads them). b0: commands at most, stride bytes, argument dwords, the
// InstanceCount's dword, 1 when t1 holds the count.
inline constexpr char kArgDoubleCs[] = R"(
ByteAddressBuffer src : register(t0);
ByteAddressBuffer cnt : register(t1);
RWByteAddressBuffer dst : register(u0);
cbuffer K : register(b0) { uint commands; uint stride; uint dwords; uint instanceDword; uint counted; };
[numthreads(64, 1, 1)] void main(uint3 t : SV_DispatchThreadID) {
    const uint n = counted != 0 ? min(cnt.Load(0), commands) : commands;
    if (t.x >= n * dwords) return;
    const uint c = t.x / dwords, k = t.x % dwords;
    const uint at = c * stride + k * 4;
    uint v = src.Load(at);
    if (k == instanceDword) v = min(v, 0x7fffffffu) * 2;
    dst.Store(at, v);
}
)";
inline constexpr uint32_t kArgDoubleGroup = 64;

// The batched argument copy (ace_multiview_ei_batch, on by default): one dispatch of ours, recorded at the first doubled
// ExecuteIndirect of a run, copies the arguments of every ExecuteIndirect of that run (the same argument and count
// buffers, nothing written to them between: ei_batch_cut). Its table (an upload buffer of ours) grows as the run's
// ExecuteIndirects are recorded, and the dispatch's group count is read from it (an indirect dispatch), so both are final
// when the list is submitted. Table: a header (uint4: groups, 1, 1, entries; also the indirect dispatch's arguments),
// then one 32-byte entry per ExecuteIndirect: its first thread, commands at most, stride, argument dwords, the
// InstanceCount's dword, its argument offset in t0, its copy's offset in u0, its count's offset in t1 (~0: no count).
// One thread a command (wide groups); an entry's commands past the game's count aren't copied.
inline constexpr char kArgBatchCs[] = R"(
ByteAddressBuffer src : register(t0);
ByteAddressBuffer cnt : register(t1);
ByteAddressBuffer tab : register(t2);
RWByteAddressBuffer dst : register(u0);
[numthreads(256, 1, 1)] void main(uint3 t : SV_DispatchThreadID) {
    const uint n = tab.Load(12);
    if (n == 0) return;
    uint lo = 0, hi = n;
    while (hi - lo > 1) {
        const uint mid = (lo + hi) / 2;
        if (tab.Load(16 + mid * 32) <= t.x) lo = mid; else hi = mid;
    }
    const uint4 a = tab.Load4(16 + lo * 32), b = tab.Load4(32 + lo * 32);
    const uint c = t.x - a.x;
    if (c >= a.y) return;
    // (HLSL's && doesn't short-circuit: with no count buffer t1 is the argument buffer, read at 0, never at ~0)
    const bool counted = b.w != 0xffffffffu;
    if (counted && c >= cnt.Load(counted ? b.w : 0)) return;
    const uint from = b.y + c * a.z, to = b.z + c * a.z;
    for (uint k = 0; k < a.w; ++k) {
        uint v = src.Load(from + k * 4);
        if (k == b.x) v = min(v, 0x7fffffffu) * 2;
        dst.Store(to + k * 4, v);
    }
}
)";
inline constexpr uint32_t kArgBatchGroup = 256;
inline constexpr uint32_t kArgBatchHeader = 16, kArgBatchEntry = 32;
inline constexpr uint32_t kArgBatchMost = 255;  // entries a batch at most (its table: 8 KB)
inline constexpr uint32_t kArgBatchBytes = kArgBatchHeader + kArgBatchMost * kArgBatchEntry;
inline constexpr uint64_t kArgBatchThreads = uint64_t(65535) * kArgBatchGroup;  // (one dimension of groups)
struct ArgBatchEntry {
    uint32_t firstThread, commands, stride, dwords, instanceDword, argOffset, copyOffset, countOffset;
};
static_assert(sizeof(ArgBatchEntry) == kArgBatchEntry, "the shader's entry layout");

// Why a run of batched ExecuteIndirects ends (the per-second line counts them).
enum EiCut : int {
    kEiCutBarrier,  // a game barrier that may make written arguments readable (or a UAV, aliasing or enhanced one)
    kEiCutWrite,    // a game dispatch or copy (it may write them)
    kEiCutOtherEi,  // a game ExecuteIndirect we didn't batch (it may write UAVs)
    kEiCutBuffers,  // another argument or count buffer
    kEiCutFull,     // the table's entries or the dispatch's threads full
    kEiCuts
};
// Whether a game barrier ends the run reading `args` and `count`: a write to them that a later ExecuteIndirect reads
// needs a transition into a read state after it (INDIRECT_ARGUMENT in it), or names them; a UAV or aliasing barrier
// (a write's sync, or memory taking another resource's) ends it too.
inline bool ei_batch_cut(const D3D12_RESOURCE_BARRIER& b, const void* args, const void* count) {
    if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) return true;
    const void* r = b.Transition.pResource;
    return r == args || (count && r == count) || (b.Transition.StateAfter & D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
}
// The groups of a batch of `threads` commands.
inline uint32_t ei_batch_groups(uint64_t threads) {
    return static_cast<uint32_t>((threads + kArgBatchGroup - 1) / kArgBatchGroup);
}

// A state an argument buffer may be read in by our copy pass: read-only (a write state stays as it is: never a
// UAV | NON_PIXEL_SHADER_RESOURCE).
inline bool read_only_state(D3D12_RESOURCE_STATES s) {
    return (s & ~D3D12_RESOURCE_STATE_GENERIC_READ) == 0;
}

// All or none (instance doubling): the twins draw the eyes, so a frame either doubles every stereo draw into the room
// targets (every eye from the twins) or none (every eye from the game's pipelines): never a depth prepass of one set
// tested EQUAL by the other. Decided at xrEndFrame for the lists reset from then on. On after `frames` frames in a row
// with no blocker (a stereo draw or ExecuteIndirect that couldn't be doubled) and no stereo twin pending; off at once
// with either; off for the session when a stereo pipeline drawn into the room targets has its twin refused.
struct DoublingMode {
    uint32_t frames = 30;
    bool on = false, sessionOff = false;
    uint32_t streak = 0;
    enum class Step { kSame, kOn, kOff, kSessionOff };
    Step step(uint64_t blockers, uint64_t pending, bool refused) {
        if (sessionOff) return Step::kSame;
        if (refused) {
            sessionOff = true;
            on = false;
            return Step::kSessionOff;
        }
        if (blockers || pending) {
            streak = 0;
            if (!on) return Step::kSame;
            on = false;
            return Step::kOff;
        }
        streak = streak < UINT32_MAX ? streak + 1 : streak;
        if (on || streak < frames) return Step::kSame;
        on = true;
        return Step::kOn;
    }
};

// Whether a draw in a stereo pass is doubled, else why it is left as the game made it.
enum class DoubleVerdict { kDouble, kTargetsNotRooms, kSwitchOff, kTooManyInstances };
inline DoubleVerdict double_verdict(bool roomTargets, bool secondDraw, uint32_t instances) {
    if (!roomTargets) return DoubleVerdict::kTargetsNotRooms;
    if (!secondDraw) return DoubleVerdict::kSwitchOff;
    if (instances > UINT32_MAX / 2) return DoubleVerdict::kTooManyInstances;  // (2 x instances must not wrap)
    return DoubleVerdict::kDouble;
}

// ---- safe validation (ace_multiview_validate): our own copies, resolves and views checked against the real resource
// desc before they are issued. Without the debug layer an out-of-range copy or view reaches the driver as it is. Each
// returns nullptr when the call is valid, else why not.

// A texture's mip count as made (MipLevels 0 asks the whole chain).
inline uint32_t mip_count(const D3D12_RESOURCE_DESC& d) {
    if (d.MipLevels) return d.MipLevels;
    uint64_t most = std::max<uint64_t>(d.Width, d.Height);
    uint32_t n = 1;
    while (most > 1) most >>= 1, ++n;
    return n;
}
inline uint32_t subresource_count(const D3D12_RESOURCE_DESC& d) {
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return 1;
    const uint32_t layers = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : d.DepthOrArraySize;
    return mip_count(d) * layers * (planar_format(d.Format) ? 2u : 1u);
}
// Subresource `sub`'s size (its mip's).
inline void subresource_size(const D3D12_RESOURCE_DESC& d, uint32_t sub, uint64_t& w, uint32_t& h) {
    const uint32_t mip = sub % mip_count(d);
    w = std::max<uint64_t>(1, d.Width >> mip);
    h = std::max<uint32_t>(1, d.Height >> mip);
}

// A texture-to-texture CopyTextureRegion (both SUBRESOURCE_INDEX).
inline const char* copy_fault(const D3D12_RESOURCE_DESC& dst, uint32_t dstSub, uint32_t x, uint32_t y, uint32_t z,
                              const D3D12_RESOURCE_DESC& src, uint32_t srcSub, const D3D12_BOX* box) {
    if (dst.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
        return "not two 2D textures";
    if (dstSub >= subresource_count(dst)) return "the destination subresource is past the texture's";
    if (srcSub >= subresource_count(src)) return "the source subresource is past the texture's";
    if (dst.SampleDesc.Count != src.SampleDesc.Count) return "sample counts differ";
    if (!copy_compatible(dst.Format, src.Format)) return "formats that don't copy into each other";
    uint64_t sw, dw;
    uint32_t sh, dh;
    subresource_size(src, srcSub, sw, sh);
    subresource_size(dst, dstSub, dw, dh);
    const uint64_t l = box ? box->left : 0, r = box ? box->right : sw;
    const uint32_t t = box ? box->top : 0, b = box ? box->bottom : sh;
    if (box && (box->front != 0 || box->back != 1)) return "a box that isn't one layer deep";
    if (l >= r || t >= b) return "an empty box";
    if (r > sw || b > sh) return "the box is past the source subresource";
    if (z != 0) return "a destination z past 0";
    if (x + (r - l) > dw || y + (b - t) > dh) return "the copy is past the destination subresource";
    const bool whole = l == 0 && t == 0 && r == sw && b == sh && x == 0 && y == 0 && sw == dw && sh == dh;
    const bool depth = ((dst.Flags | src.Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    if ((depth || src.SampleDesc.Count > 1) && !whole) return "part of a depth or multisampled subresource";
    return nullptr;
}
// Bytes of one texel of the uncompressed colour formats our copies touch; 0: not one of them.
inline uint32_t texel_bytes(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            return 16;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
            return 8;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_D32_FLOAT:
            return 4;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_UINT:
            return 2;
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
            return 1;
        default:
            return 0;
    }
}
// The bytes a placed footprint spans, as GetCopyableFootprints sizes it: every row but the last at its pitch, the last
// only its texels (a format not known: the last row at its pitch too, the stricter bound).
inline uint64_t footprint_bytes(const D3D12_SUBRESOURCE_FOOTPRINT& f) {
    if (!f.Height || !f.Depth) return 0;
    const uint64_t rows = static_cast<uint64_t>(f.Height) * f.Depth;
    const uint32_t texel = texel_bytes(f.Format);
    const uint64_t last = texel ? static_cast<uint64_t>(f.Width) * texel : f.RowPitch;
    return f.RowPitch * (rows - 1) + std::min<uint64_t>(last, f.RowPitch);
}
// A texture subresource into a buffer's placed footprint (the slice probe's copies).
inline const char* footprint_fault(const D3D12_RESOURCE_DESC& buffer, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
                                   uint32_t x, uint32_t y, const D3D12_RESOURCE_DESC& src, uint32_t srcSub,
                                   const D3D12_BOX* box) {
    if (buffer.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return "a footprint in something not a buffer";
    if (src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || src.SampleDesc.Count != 1)
        return "a source that isn't a single-sample 2D texture";
    if (srcSub >= subresource_count(src)) return "the source subresource is past the texture's";
    if (!copy_compatible(fp.Footprint.Format, src.Format)) return "a footprint format the source doesn't copy into";
    uint64_t sw;
    uint32_t sh;
    subresource_size(src, srcSub, sw, sh);
    const uint64_t l = box ? box->left : 0, r = box ? box->right : sw;
    const uint32_t t = box ? box->top : 0, b = box ? box->bottom : sh;
    if (l >= r || t >= b) return "an empty box";
    if (r > sw || b > sh) return "the box is past the source subresource";
    if (x + (r - l) > fp.Footprint.Width || y + (b - t) > fp.Footprint.Height) return "the copy is past the footprint";
    if (fp.Offset + footprint_bytes(fp.Footprint) > buffer.Width) return "the footprint is past the buffer";
    return nullptr;
}
inline const char* resolve_fault(const D3D12_RESOURCE_DESC& dst, uint32_t dstSub, const D3D12_RESOURCE_DESC& src,
                                 uint32_t srcSub, DXGI_FORMAT f) {
    if (dst.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
        return "not two 2D textures";
    if (dstSub >= subresource_count(dst)) return "the destination subresource is past the texture's";
    if (srcSub >= subresource_count(src)) return "the source subresource is past the texture's";
    if (dst.SampleDesc.Count != 1 || src.SampleDesc.Count < 2) return "not a multisampled source into a single one";
    uint64_t sw, dw;
    uint32_t sh, dh;
    subresource_size(src, srcSub, sw, sh);
    subresource_size(dst, dstSub, dw, dh);
    if (sw != dw || sh != dh) return "subresources of different sizes";
    if (!copy_compatible(f, src.Format) || !copy_compatible(f, dst.Format)) return "a format of another family";
    return nullptr;
}
// A shader resource view of `res` (null: a null descriptor, always valid).
inline const char* srv_fault(const D3D12_RESOURCE_DESC* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* v, bool typeless) {
    if (!res) return nullptr;
    if (res->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) return "a texture made without shader reads";
    if (!v) return typeless ? "a default view of a typeless texture" : nullptr;
    const uint32_t mips = mip_count(*res), layers = res->DepthOrArraySize;
    const bool tex2d = res->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    auto mipsFault = [&](UINT most, UINT n) -> const char* {
        if (most >= mips) return "its first mip is past the texture's";
        if (n != UINT(-1) && (n == 0 || most + n > mips)) return "its mips are past the texture's";
        return nullptr;
    };
    switch (v->ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE2D:
            if (!tex2d || res->SampleDesc.Count != 1) return "a 2D view of a texture that isn't a single-sample 2D one";
            return mipsFault(v->Texture2D.MostDetailedMip, v->Texture2D.MipLevels);
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            if (!tex2d || res->SampleDesc.Count != 1) return "a 2D view of a texture that isn't a single-sample 2D one";
            if (!v->Texture2DArray.ArraySize ||
                v->Texture2DArray.FirstArraySlice + v->Texture2DArray.ArraySize > layers)
                return "its slices are past the texture's";
            return mipsFault(v->Texture2DArray.MostDetailedMip, v->Texture2DArray.MipLevels);
        // (A multisampled view of a single-sample texture is valid: the debug layer takes it, a Texture2DMS shader
        // reads sample 0. A game whose MSAA is off keeps its MSAA shaders' views that way.)
        case D3D12_SRV_DIMENSION_TEXTURE2DMS:
            if (!tex2d) return "a multisampled view of a texture that isn't a 2D one";
            return nullptr;
        case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
            if (!tex2d) return "a multisampled view of a texture that isn't a 2D one";
            if (!v->Texture2DMSArray.ArraySize ||
                v->Texture2DMSArray.FirstArraySlice + v->Texture2DMSArray.ArraySize > layers)
                return "its slices are past the texture's";
            return nullptr;
        case D3D12_SRV_DIMENSION_BUFFER:
            return res->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? nullptr : "a buffer view of a texture";
        default:
            return nullptr;  // (other kinds: never made of the textures we touch)
    }
}
// A recorded view's resource (its desc when the view was made) against the live one at the same address: false, the
// record is stale (the address now holds another texture).
inline bool view_record_current(uint64_t w, uint32_t h, DXGI_FORMAT format, uint32_t mips, uint32_t samples,
                                const D3D12_RESOURCE_DESC& live) {
    return w == live.Width && h == live.Height && format == live.Format && mips == live.MipLevels &&
           (!samples || samples == live.SampleDesc.Count);
}
// Slice 1's view of a room texture made from the live desc (a record that doesn't fit it): Texture2DArray or
// Texture2DMSArray by its samples, the game's view's format if it is of the texture's family and typed, else the
// texture's own; the game's first mip if a 2D view's and inside the texture, else 0, to the last. False: no typed
// format (a typeless texture and no typed view format of its family).
inline bool room_slice_srv_from_live(const D3D12_RESOURCE_DESC& live, bool liveTypeless,
                                     const D3D12_SHADER_RESOURCE_VIEW_DESC* game, bool gameTypeless,
                                     D3D12_SHADER_RESOURCE_VIEW_DESC& out) {
    out = {};
    const bool gameFormat =
        game && game->Format != DXGI_FORMAT_UNKNOWN && !gameTypeless && copy_compatible(game->Format, live.Format);
    out.Format = gameFormat ? game->Format : live.Format;
    if (!gameFormat && liveTypeless) return false;
    out.Shader4ComponentMapping = game && game->Shader4ComponentMapping ? game->Shader4ComponentMapping
                                                                        : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (live.SampleDesc.Count > 1) {
        out.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
        out.Texture2DMSArray = {1, 1};
        return true;
    }
    const uint32_t mips = mip_count(live);
    UINT most = 0;
    if (game && game->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) most = game->Texture2D.MostDetailedMip;
    if (game && game->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) most = game->Texture2DArray.MostDetailedMip;
    if (most >= mips) most = 0;
    out.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    out.Texture2DArray = {most, mips - most, 1, 1, 0, 0.0f};
    return true;
}
inline const char* uav_fault(const D3D12_RESOURCE_DESC* res, const D3D12_UNORDERED_ACCESS_VIEW_DESC* v, bool typeless) {
    if (!res) return nullptr;
    if (!(res->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return "a texture made without UAV access";
    if (!v) return typeless ? "a default view of a typeless texture" : nullptr;
    const uint32_t mips = mip_count(*res), layers = res->DepthOrArraySize;
    const bool tex2d = res->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && res->SampleDesc.Count == 1;
    switch (v->ViewDimension) {
        case D3D12_UAV_DIMENSION_TEXTURE2D:
            if (!tex2d) return "a 2D view of a texture that isn't a single-sample 2D one";
            return v->Texture2D.MipSlice < mips ? nullptr : "its mip is past the texture's";
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            if (!tex2d) return "a 2D view of a texture that isn't a single-sample 2D one";
            if (v->Texture2DArray.MipSlice >= mips) return "its mip is past the texture's";
            if (!v->Texture2DArray.ArraySize ||
                v->Texture2DArray.FirstArraySlice + v->Texture2DArray.ArraySize > layers)
                return "its slices are past the texture's";
            return nullptr;
        case D3D12_UAV_DIMENSION_BUFFER:
            return res->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? nullptr : "a buffer view of a texture";
        default:
            return nullptr;
    }
}
// A transition of one subresource (or all).
inline const char* barrier_fault(const D3D12_RESOURCE_DESC& d, uint32_t sub) {
    return sub == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || sub < subresource_count(d)
               ? nullptr
               : "a transition of a subresource past the texture's";
}

// MSAA in the game (the scene colour multisampled) with the final pass's input reached through a pass that isn't a
// room's (its input outside the room, a texture between it and the scene colour that isn't a room, or no lineage
// found): the game's own resolve (and what it does besides a box filter) isn't made again for the focus views, so they
// would differ from the eyes: off on purpose until the scene is single-sampled again.
inline bool msaa_focus_off(uint32_t sceneSamples, bool inputIsRoom, bool lineageFound, bool lineageAllRooms) {
    return sceneSamples > 1 && (!inputIsRoom || !lineageFound || !lineageAllRooms);
}

// What the focus views get under MSAA when msaa_focus_off says the game's own resolve feeds the final pass
// ([experiment] ace_multiview_msaa_focus: 2, the default, the game's resolve made again for them, else the box resolve;
// 1 the box resolve; 0 off as before): (b) the game's resolve made again on slice 1 (dxil::msaa_resolve_shape, its
// output ours, fresh this frame or last); (a) our box resolve of slice 1 (the scene copy); off.
enum MsaaPath : int { kMsaaNone = 0, kMsaaGameResolve, kMsaaBoxResolve, kMsaaOff };
inline constexpr const char* kMsaaPathNames[] = {"not MSAA through the game's resolve",
                                                 "(b) the game's resolve made again", "(a) our box resolve", "off"};
inline MsaaPath msaa_path(bool throughGameResolve, int mode, bool oursFresh) {
    if (!throughGameResolve) return kMsaaNone;
    if (mode <= 0) return kMsaaOff;
    return mode >= 2 && oursFresh ? kMsaaGameResolve : kMsaaBoxResolve;
}

// Whether a shader reads a multisampled texture (PSV0's bindings, ResKind 3 Texture2DMS or 8 Texture2DMSArray, in a
// record of 24 bytes or more): 1 yes, 0 no, -1 not known. Only these compute shaders are read for the MSAA resolve.
inline int psv_ms_srv(const void* code, size_t size) {
    const auto* p = static_cast<const uint8_t*>(code);
    uint32_t parts = 0, total = 0;
    if (!p || size < 32 || std::memcmp(p, "DXBC", 4) != 0 || !read_u32(p, size, 24, total) || total > size ||
        !read_u32(p, size, 28, parts) || parts > 64)
        return -1;
    for (uint32_t i = 0; i < parts; ++i) {
        uint32_t at = 0, length = 0;
        if (!read_u32(p, size, 32 + 4 * static_cast<size_t>(i), at) ||
            !read_u32(p, size, static_cast<size_t>(at) + 4, length))
            return -1;
        if (std::memcmp(p + at, "PSV0", 4) != 0) continue;
        const size_t base = static_cast<size_t>(at) + 8;
        if (length > size - base) return -1;
        const uint8_t* part = p + base;
        uint32_t infoSize = 0, count = 0, entry = 0;
        if (!read_u32(part, length, 0, infoSize) || !read_u32(part, length, 4 + static_cast<size_t>(infoSize), count))
            return -1;
        if (!count) return 0;
        const size_t first = 8 + static_cast<size_t>(infoSize) + 4;
        if (!read_u32(part, length, first - 4, entry) || entry < 16) return -1;
        if (entry < 24) return -1;  // (no ResKind before PSV version 2)
        for (uint32_t k = 0; k < count; ++k) {
            uint32_t type = 0, kind = 0;
            const size_t rec = first + static_cast<size_t>(k) * entry;
            if (!read_u32(part, length, rec, type) || !read_u32(part, length, rec + 16, kind)) return -1;
            if (type == 3 && (kind == 3 || kind == 8)) return 1;  // (PSVResourceType::SRVTyped is 3: 2 is a CBV)
        }
        return 0;
    }
    return -1;
}

// Whether a compute shader is read for the MSAA resolve's shape: when PSV0 says it reads a multisampled texture, and
// when it can't say (records before PSV version 2, 16 or 20 bytes, carry no resource kind: ACE's resolves); the shape
// check itself then finds the Texture2DMS read or not.
inline bool msaa_shape_wanted(int psvMs) {
    return psvMs != 0;
}

// The game's MSAA resolve's constants for a focus view (its registers as float4s, patched in place): the viewport at
// the focus view's place and size; the inverse block taking focus NDC (focus = a x eye + b, remap_rows' clip rows
// a.x, a.y, b.x, b.y) back to the eye's; the previous block projecting into last frame's focus NDC (its box: `was`);
// `reset`: the previous block's w 0, so the shader's own guard takes no history. NDC y up unless `yUp` is false.
inline void msaa_focus_constants(float (*r)[4], int offsetRow, int inverse, int previous, bool yUp, int eye,
                                 uint32_t focusW, uint32_t focusH, const float (&cur)[4], const float (&was)[4],
                                 bool reset) {
    const float cb = yUp ? cur[3] : -cur[3], wb = yUp ? was[3] : -was[3];
    r[offsetRow][0] = static_cast<float>(eye * focusW);
    r[offsetRow][1] = 0;
    r[offsetRow][2] = static_cast<float>(focusW);
    r[offsetRow][3] = static_cast<float>(focusH);
    for (int c = 0; c < 4; ++c) {
        const float c0 = r[inverse][c], c1 = r[inverse + 1][c];
        r[inverse][c] = c0 / cur[0];
        r[inverse + 1][c] = c1 / cur[1];
        r[inverse + 3][c] -= c0 * (cur[2] / cur[0]) + c1 * (cb / cur[1]);
    }
    for (int k = 0; k < 4; ++k) {
        float* p = r[previous + k];
        p[0] = was[0] * p[0] + was[2] * p[3];
        p[1] = was[1] * p[1] + wb * p[3];
        if (reset) p[3] = 0;
    }
}
// The same on the GPU, one thread: b0 the game's buffer (its root CBV's address), b1 ours (k0: offset row, inverse,
// previous, registers; k1: y up, reset bits (1 left, 2 right), the slot's byte offset; k2: focus w, h, the x past
// which an offset is the right eye's; cur, was: each eye's a.x, a.y, b.x, b.y), u0 our buffer (a root UAV).
inline constexpr char kMsaaPatchCs[] = R"(
cbuffer G : register(b0) { float4 g[32]; };
cbuffer K : register(b1) { uint4 k0; uint4 k1; float4 k2; float4 cur[2]; float4 was[2]; };
RWByteAddressBuffer o : register(u0);
[numthreads(1, 1, 1)] void main() {
    float4 r[32];
    [loop] for (uint i = 0; i < 32; ++i) r[i] = i < k0.w ? g[i] : 0;
    const uint R = k0.x, I = k0.y, P = k0.z;
    const uint eye = g[R].x >= k2.z ? 1 : 0;
    const float4 c = cur[eye], w = was[eye];
    const float cb = k1.x ? c.w : -c.w, wb = k1.x ? w.w : -w.w;
    r[R] = float4(eye * k2.x, 0, k2.x, k2.y);
    const float4 c0 = r[I], c1 = r[I + 1];
    r[I] = c0 / c.x;
    r[I + 1] = c1 / c.y;
    r[I + 3] -= c0 * (c.z / c.x) + c1 * (cb / c.y);
    const bool reset = ((k1.y >> eye) & 1) != 0;
    [unroll] for (uint k = 0; k < 4; ++k) {
        float4 p = r[P + k];
        p.x = w.x * p.x + w.z * p.w;
        p.y = w.y * p.y + wb * p.w;
        if (reset) p.w = 0;
        r[P + k] = p;
    }
    [loop] for (uint j = 0; j < k0.w; ++j) o.Store4(k1.z + j * 16, asuint(r[j]));
}
)";
// The depth the resolve reads for the focus views: sample 0 of the multisampled depth room's slice 1 (t0: a
// Texture2DMSArray view of that slice) into ours (u1), over both focus views (k2.x x 2 by k2.y).
inline constexpr char kMsaaDepthCs[] = R"(
cbuffer K : register(b1) { uint4 k0; uint4 k1; float4 k2; float4 cur[2]; float4 was[2]; };
Texture2DMSArray<float> d : register(t0);
RWTexture2D<float> o : register(u1);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)(2 * k2.x) || id.y >= (uint)k2.y) return;
    o[id.xy] = d.Load(int3(id.xy, 0), 0);
}
)";
inline constexpr uint32_t kMsaaConsts = 28;  // (b1's dwords)
inline constexpr uint32_t kMsaaSlotBytes = 512, kMsaaSlots = 64;

// ---- the video memory guard ([experiment] ace_multiview_vram_guard_percent) ----

// The bytes the guard allows the process: `percent` of the OS's budget for it (local segment).
inline uint64_t vram_guard_bytes(uint64_t budget, uint32_t percent) {
    return budget / 100 * percent + budget % 100 * percent / 100;
}
// Something of ours (a room's second slice, a texture, the heap tail) of `extra` bytes: made only while the process's
// usage plus it stays under the guard. percent 0 (guard off) or a budget not known (0) allow it.
inline bool vram_allows(uint64_t usage, uint64_t budget, uint64_t extra, uint32_t percent) {
    return !percent || !budget || usage + extra <= vram_guard_bytes(budget, percent);
}
// Each frame: past the guard (or the OS said the process is over its budget): the service fails safe for the session.
inline bool vram_over(uint64_t usage, uint64_t budget, uint32_t percent, bool osOverBudget) {
    if (!percent) return false;
    return osOverBudget || (budget && usage > vram_guard_bytes(budget, percent));
}

// The guard over time (each frame's usage and budget, the OS's budget moving as other processes take video memory).
// Past the guard only blocks making new things of ours (vram_allows); a game may sit at 95% of its budget for a whole
// race. Over the OS's budget itself for osMs in a row (the eviction risk): shedding (nothing new of ours, our optional
// buffers released; the focus views stay on: pausing them frees nothing, so the usage would never come down). Under
// the lower mark (the budget less lowerPoints of it) for underMs in a row: restored (the optional buffers made again
// as they are needed). Flapping: a shed that makes maxSheds within windowMs holds the next restore back holdMs more.
inline uint64_t vram_less(uint64_t have, uint64_t bytes) {  // (a count of ours less `bytes`, never below 0)
    return have - (bytes < have ? bytes : have);
}
struct VramGuard {
    uint32_t percent = 85, lowerPoints = 3, maxSheds = 3;
    double osMs = 500, underMs = 10000, windowMs = 60000, holdMs = 30000;
    bool shedding = false, flapping = false;
    double osSince = -1, underSince = -1, holdUntil = 0;
    double shedsAt[8] = {};
    uint32_t shedsN = 0;
    enum Step { kStay, kShed, kRestore };
    uint64_t lower(uint64_t budget) const { return vram_guard_bytes(budget, 100 - lowerPoints); }
    void enter(double t) {
        shedding = true;
        underSince = -1;
        uint32_t kept = 0;  // (the sheds within the window, this one with them)
        for (uint32_t i = 0; i < shedsN; ++i)
            if (t - shedsAt[i] <= windowMs) shedsAt[kept++] = shedsAt[i];
        if (kept == 8) std::memmove(shedsAt, shedsAt + 1, sizeof(double) * --kept);
        shedsAt[kept++] = t;
        shedsN = kept;
        flapping = shedsN >= maxSheds;
        holdUntil = flapping ? t + holdMs : 0;
    }
    // A shed asked now (a texture the focus views need about to take the process past the OS's budget): shedding from
    // here, restored by step() as any shed; false when it already was.
    bool shed_now(double t) {
        if (shedding) return false;
        enter(t);
        return true;
    }
    Step step(double t, uint64_t usage, uint64_t budget, bool osOver) {
        if (!percent || !budget) {  // (off, or not known: never shedding by it)
            osSince = underSince = -1;
            if (!shedding) return kStay;
            shedding = false;
            return kRestore;
        }
        const bool os = osOver || usage > budget;
        osSince = os ? (osSince < 0 ? t : osSince) : -1;
        if (!shedding) {
            if (osSince < 0 || t - osSince < osMs) return kStay;
            enter(t);
            return kShed;
        }
        underSince = usage <= lower(budget) && !os ? (underSince < 0 ? t : underSince) : -1;
        if (underSince < 0 || t - underSince < underMs || t < holdUntil) return kStay;
        shedding = false;
        osSince = -1;
        return kRestore;
    }
};

}  // namespace simqvfr::mv12
