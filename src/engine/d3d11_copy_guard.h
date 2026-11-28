// CopySubresourceRegion with its bounds checked: a source box past the source's size, or a region past the
// destination's, is undefined behaviour in D3D11 (no runtime check without the debug layer), and on NVIDIA it can fault
// the GPU and remove the device. 2026-11-28: ACC at 300% focus density copied a 3114x2500 box out of its focus views'
// 3080x1248 drawn-size image on the first composed frame (our DLSS hadn't run yet) and lost the device; at 250% the
// same overrun went unnoticed. Every copy of ours goes through copy_region: a copy out of bounds is skipped and logged
// (once per call site) instead of reaching the GPU.
#pragma once

#include <cstdint>

#include <d3d11.h>
#include <wrl/client.h>

namespace simqvfr {

struct CopyExtent {
    uint32_t width = 0, height = 0, depth = 1;  // a buffer: width in bytes, height and depth 1
};

// Whether a copy of `box` (null: the whole source) from a source of `src` extent to (dx, dy, dz) in a destination of
// `dst` extent stays inside both. Pure (tests/d3d11_copy_guard_test.cpp).
inline bool copy_inside(const CopyExtent& src, const CopyExtent& dst, uint32_t dx, uint32_t dy, uint32_t dz,
                        const D3D11_BOX* box) {
    D3D11_BOX b = box ? *box : D3D11_BOX{0, 0, 0, src.width, src.height, src.depth};
    if (b.left >= b.right || b.top >= b.bottom || b.front >= b.back)
        return false;
    if (b.right > src.width || b.bottom > src.height || b.back > src.depth)
        return false;
    const uint64_t w = b.right - b.left, h = b.bottom - b.top, d = b.back - b.front;
    return dx + w <= dst.width && dy + h <= dst.height && dz + d <= dst.depth;
}

// The extent of `resource`'s subresource `sub` (textures 1D/2D/3D at that mip, buffers by bytes); false: unknown.
bool copy_extent(ID3D11Resource* resource, UINT sub, CopyExtent& out);

// `context`->CopySubresourceRegion(dst, dstSub, dx, dy, dz, src, srcSub, box) when it stays inside both; else nothing
// and a log line naming `where` (once per call site). True: copied.
bool copy_region(ID3D11DeviceContext* context, ID3D11Resource* dst, UINT dstSub, UINT dx, UINT dy, UINT dz,
                 ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box, const char* where);
// (a context held in a ComPtr)
template <class C>
bool copy_region(const Microsoft::WRL::ComPtr<C>& context, ID3D11Resource* dst, UINT dstSub, UINT dx, UINT dy, UINT dz,
                 ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box, const char* where) {
    return copy_region(static_cast<ID3D11DeviceContext*>(context.Get()), dst, dstSub, dx, dy, dz, src, srcSub, box, where);
}

}  // namespace simqvfr
