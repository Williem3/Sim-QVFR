// A game's constant buffer rows read back on its own list: what the shadow dump and the leave-out dump share
// (cbv_readback.cpp).
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

#include <string>

namespace simqvfr::mv12 {
namespace impl {

// Our readback buffer of `bytes` (null: not made).
ComPtr<ID3D12Resource> readback_buffer(UINT64 bytes);
// The rows at `va` of a buffer the game made, copied on `l` into `rb` (`bytes` of them, at most `most`); only an
// upload heap's (always a copy source): else `why` says why not.
struct CbvShot {
    ComPtr<ID3D12Resource> rb;
    UINT64 bytes = 0;
    std::string why;
};
CbvShot cbv_shot(ID3D12GraphicsCommandList* l, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 most = 64 * 16);
// "0: a b c d; 1: ..." for `bytes` of float rows.
std::string cbv_rows_text(const float* f, UINT64 bytes);

}  // namespace impl
}  // namespace simqvfr::mv12
