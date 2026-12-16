#pragma once

#include <d3d12.h>

#include <cstddef>

namespace simqvfr::ace_indirect {

// Whether an ExecuteIndirect with these command signature arguments runs compute work (DISPATCH, DISPATCH_RAYS) rather
// than a draw. The focus replays leave such work out: it runs under the compute root signature and arguments, which a
// replay doesn't record, and it writes the game's buffers. DISPATCH_MESH draws (graphics pipeline, render targets).
inline bool runs_compute(const D3D12_INDIRECT_ARGUMENT_DESC* args, size_t n) {
    for (size_t i = 0; args && i < n; ++i)
        if (args[i].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ||
            args[i].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS)
            return true;
    return false;
}

}  // namespace simqvfr::ace_indirect
