// DXGI format helpers both compositors share (compositor.cpp, d3d11_compositor.cpp).
#pragma once

#include <dxgiformat.h>

namespace simqvfr {

// The typeless colour formats the compositors' images may come in: their views take the compositor's view format.
inline bool is_typeless_colour(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return true;
    default:
        return false;
    }
}

// The format a compositor reads an image in: a typeless one in its view format, a typed one as it is.
inline DXGI_FORMAT compose_read_format(DXGI_FORMAT resource, DXGI_FORMAT view) {
    return is_typeless_colour(resource) ? view : resource;
}

// Whether reading in `f` decodes sRGB.
inline bool is_srgb_colour(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

}  // namespace simqvfr
