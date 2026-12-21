// Where a room texture's focus views are stored (the "focus store"): today slice 1 of the room texture itself, so a
// focus view is capped at the eye's size. The pure parts: a mip's subresource index there, and the views of it the
// stereo passes, clears and copies use. d3d12_multiview.cpp asks focus_store() for the place instead of assuming slice 1;
// a texture of the focus views' own (one slice) would be the same calls with another layout. No D3D12 objects here;
// tested offline (tests/focus_store_test.cpp).
#pragma once

#include <d3d12.h>

#include <cstdint>

namespace simqvfr::mv12 {

// The focus views' place inside their texture: its array slice, the texture's mips and array size.
struct FocusLayout {
    uint32_t slice = 1;
    uint32_t mips = 1;
    uint32_t slices = 2;  // 1: a plain 2D texture (the views below are then plain 2D ones)
};

// A room texture's: its second array slice (the game's own layer is slice 0).
inline FocusLayout room_focus_layout(uint32_t mips) {
    return {1, mips, 2};
}

// A mip's subresource index, as D3D12 numbers them (mip, then array slice; no planes).
inline uint32_t focus_subresource(const FocusLayout& p, uint32_t mip) {
    return mip + p.slice * p.mips;
}

// The render target view of the focus views' mip `mip` (a multisampled texture has one mip).
inline D3D12_RENDER_TARGET_VIEW_DESC focus_rtv(const FocusLayout& p, DXGI_FORMAT format, uint32_t samples,
                                               uint32_t mip) {
    D3D12_RENDER_TARGET_VIEW_DESC v{};
    v.Format = format;
    if (p.slices > 1 && samples > 1) {
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
        v.Texture2DMSArray = {p.slice, 1};
    } else if (p.slices > 1) {
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray = {mip, p.slice, 1, 0};
    } else if (samples > 1) {
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
    } else {
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        v.Texture2D = {mip, 0};
    }
    return v;
}
inline D3D12_DEPTH_STENCIL_VIEW_DESC focus_dsv(const FocusLayout& p, DXGI_FORMAT format, uint32_t samples, uint32_t mip,
                                               D3D12_DSV_FLAGS flags) {
    D3D12_DEPTH_STENCIL_VIEW_DESC v{};
    v.Format = format;
    v.Flags = flags;
    if (p.slices > 1 && samples > 1) {
        v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
        v.Texture2DMSArray = {p.slice, 1};
    } else if (p.slices > 1) {
        v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray = {mip, p.slice, 1};
    } else if (samples > 1) {
        v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
    } else {
        v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        v.Texture2D = {mip};
    }
    return v;
}

// A multisampled texture's focus views as one shader resource (our depth copies read the multisampled depth's).
inline D3D12_SHADER_RESOURCE_VIEW_DESC focus_ms_srv(const FocusLayout& p, DXGI_FORMAT format) {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = format;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (p.slices > 1) {
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
        v.Texture2DMSArray = {p.slice, 1};
    } else {
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    }
    return v;
}

}  // namespace simqvfr::mv12
