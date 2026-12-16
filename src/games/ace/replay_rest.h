// Where our replays leave a texture between their steps (replay_lighting.cpp rest_of), by what the texture can be.
// Pure: tests/ace_fingerprint_test.cpp.
#pragma once

#include <d3d12.h>

namespace simqvfr::replay_detail {

// A texture made without ALLOW_DEPTH_STENCIL never rests in DEPTH_WRITE, one without ALLOW_RENDER_TARGET never in
// RENDER_TARGET (both read as shader resources instead): a barrier from such a state is invalid, the list's Close
// fails with E_INVALIDARG and the device is removed.
inline D3D12_RESOURCE_STATES rest_by_flags(D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES otherwise) {
    const D3D12_RESOURCE_STATES read =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (otherwise == D3D12_RESOURCE_STATE_DEPTH_WRITE && !(flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        return read;
    if (otherwise == D3D12_RESOURCE_STATE_RENDER_TARGET && !(flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return read;
    return otherwise;
}

}  // namespace simqvfr::replay_detail
