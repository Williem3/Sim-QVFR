// The service's pure parts: safe validation of our own calls, and the video memory guard. A part of
// d3d12_multiview_logic.h (include that one).
#pragma once

#include "logic_doubling.h"

namespace simqvfr::mv12 {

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
