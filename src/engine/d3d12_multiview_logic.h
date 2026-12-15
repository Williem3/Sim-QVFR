// The D3D12 multi-view service's pure parts (d3d12_multiview.h), checked offline (tests/d3d12_multiview_test.cpp):
// which textures get a room slice, the focus views' sizes and places in that slice, the remap constants the rewritten
// shaders read (dxil_rewrite.h's rows), the four viewports of a stereo pass, and the deep copy of a pipeline stream.
#pragma once

#include <d3d12.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace simqvfr::mv12 {

// The remap constants' rows (dxil_rewrite.h kRemapRows): 0-5 as there, row 6.x the focus flag (1 in the focus pass).
inline constexpr uint32_t kRows = 7;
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
inline RoomVerdict room_verdict(const D3D12_RESOURCE_DESC& d, uint32_t atlasW, uint32_t atlasH) {
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return RoomVerdict::kNotTexture2D;
    if (d.Width != atlasW || d.Height != atlasH || !atlasW) return RoomVerdict::kNotAtlasSize;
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
};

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
}

// ACE-style single-pass stereo: two viewports of one size side by side from the target's left (an eye each).
inline bool stereo_viewports(uint32_t n, const D3D12_VIEWPORT* v) {
    return n == 2 && v && v[0].TopLeftX == 0 && v[0].TopLeftY == 0 && v[1].TopLeftY == 0 && v[0].Width == v[1].Width &&
           v[0].Height == v[1].Height && v[1].TopLeftX == v[0].Width && v[0].Width >= 64;
}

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
inline constexpr uint32_t kStageDlss = 4;    // DLSS per focus view (not built yet: logged)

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

// A dispatch over the eye atlas cut to the focus views' area (0, 0 to areaW x areaH in slice 1): each axis's groups x
// numthreads x k pixels a thread (1, 2, 4, 8 or 16) must cover the atlas once (the game's own dispatch over it); then
// as few groups as cover the area. False with `why`: a dispatch that covers part of the atlas (one eye) or some other
// grid (the focus views would be left half done or read with another eye's constants).
struct DispatchCut {
    uint32_t groups[3] = {};
    uint32_t perThread[2] = {};
    const char* why = nullptr;
};
inline bool dispatch_cut(const uint32_t (&groups)[3], const uint32_t (&threads)[3], uint32_t atlasW, uint32_t atlasH,
                         uint32_t areaW, uint32_t areaH, DispatchCut& out) {
    out = {};
    const uint32_t atlas[2] = {atlasW, atlasH}, area[2] = {areaW, areaH};
    for (int a = 0; a < 2; ++a) {
        const uint64_t cover = static_cast<uint64_t>(groups[a]) * threads[a];
        // (one eye's width at a thread a pixel reads as the atlas at two: a per-eye dispatch, refused)
        if (a == 0 && cover >= atlas[0] / 2 && cover < atlas[0] / 2 + threads[0]) {
            out.why = "its groups cover one eye's width (a per-eye dispatch: kept single)";
            return false;
        }
        uint32_t k = 0;
        for (uint32_t f = 1; f <= 16 && !k; f *= 2)
            if (cover * f >= atlas[a] && cover * f < atlas[a] + static_cast<uint64_t>(f) * threads[a]) k = f;
        if (!k || !threads[a]) {
            out.why = a == 0 ? "its groups don't cover the atlas's width once"
                             : "its groups don't cover the atlas's height once";
            return false;
        }
        const uint64_t step = static_cast<uint64_t>(threads[a]) * k;
        out.groups[a] = static_cast<uint32_t>(std::min<uint64_t>(groups[a], (area[a] + step - 1) / step));
        out.perThread[a] = k;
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
inline bool slice_uav(D3D12_UNORDERED_ACCESS_VIEW_DESC& v) {
    if (v.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D) return false;
    const D3D12_TEX2D_UAV t = v.Texture2D;
    v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    v.Texture2DArray = {t.MipSlice, 1, 1, t.PlaneSlice};
    return true;
}

// Descriptors of ours in the tail of the game's shader-visible heap, a ring by frames: a slot used in frame n is
// taken again from frame n + safeFrames on (the GPU long past it). False: the slots ahead are still in flight.
struct DescriptorRing {
    uint32_t size = 0, cursor = 0, safeFrames = 3;
    std::vector<uint64_t> used;  // each slot's frame + 1 (0: never used)
    void reset(uint32_t n) {
        size = n;
        cursor = 0;
        used.assign(n, 0);
    }
    bool alloc(uint32_t n, uint64_t frame, uint32_t& at) {
        if (!n || n > size) return false;
        uint32_t start = cursor + n > size ? 0 : cursor;
        for (uint32_t i = start; i < start + n; ++i)
            if (used[i] && used[i] - 1 + safeFrames > frame) return false;
        for (uint32_t i = start; i < start + n; ++i) used[i] = frame + 1;
        at = start;
        cursor = start + n == size ? 0 : start + n;
        return true;
    }
};

// What a pass outside a stereo pass reads and writes, as its root arguments, tables and targets name them.
struct PassTally {
    uint32_t roomSrv = 0, roomUav = 0, otherUav = 0, veils = 0, otherSrv = 0;
    uint32_t unrecorded = 0;   // a table slot whose view we never saw made (or saw only in a heap we can't follow)
    uint32_t unbounded = 0;    // a bound table past 64 descriptors (bindless): not read
    uint32_t badView = 0;      // a room view of a kind we can't make slice 1's of
    uint32_t noTail = 0;       // a table to remake in a heap without our tail (a library's own: NGX's, a UI's)
    bool rootUav = false;      // a root UAV (a buffer written)
    bool otherTarget = false;  // a render target or depth that isn't a room texture
    bool roomTarget = false;   // a room render target bound (draws)
    bool roomDepth = false;    // a room depth bound (draws)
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
};
inline PostVerdict post_verdict(const PassTally& t, bool dispatch) {
    if (t.rootUav) return PostVerdict::kRootUav;
    if (t.otherUav || t.otherTarget) return PostVerdict::kOtherOutput;
    if (!dispatch && t.roomDepth) return PostVerdict::kDepthBound;
    if (dispatch ? !t.roomUav : !t.roomTarget) return PostVerdict::kNoRoomOutput;
    if (t.unrecorded) return PostVerdict::kUnrecorded;
    if (t.noTail) return PostVerdict::kNoTail;
    if (t.badView) return PostVerdict::kBadView;
    if (!t.roomSrv && !t.veils && !(dispatch && t.roomUav)) return PostVerdict::kNoRoomRead;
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

}  // namespace simqvfr::mv12
