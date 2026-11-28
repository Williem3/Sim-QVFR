#include "engine/d3d11_copy_guard.h"

#include <algorithm>
#include <mutex>
#include <unordered_set>

#include <wrl/client.h>

#include "log.h"

namespace simqvfr {

bool copy_extent(ID3D11Resource* resource, UINT sub, CopyExtent& out) {
    if (!resource)
        return false;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dim);
    Microsoft::WRL::ComPtr<ID3D11Resource> r(resource);
    switch (dim) {
    case D3D11_RESOURCE_DIMENSION_BUFFER: {
        Microsoft::WRL::ComPtr<ID3D11Buffer> b;
        if (FAILED(r.As(&b)))
            return false;
        D3D11_BUFFER_DESC d{};
        b->GetDesc(&d);
        out = {d.ByteWidth, 1, 1};
        return true;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
        Microsoft::WRL::ComPtr<ID3D11Texture1D> t;
        if (FAILED(r.As(&t)))
            return false;
        D3D11_TEXTURE1D_DESC d{};
        t->GetDesc(&d);
        const UINT mip = d.MipLevels ? sub % d.MipLevels : 0;
        out = {std::max(1u, d.Width >> mip), 1, 1};
        return true;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> t;
        if (FAILED(r.As(&t)))
            return false;
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        const UINT mip = d.MipLevels ? sub % d.MipLevels : 0;
        out = {std::max(1u, d.Width >> mip), std::max(1u, d.Height >> mip), 1};
        return true;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
        Microsoft::WRL::ComPtr<ID3D11Texture3D> t;
        if (FAILED(r.As(&t)))
            return false;
        D3D11_TEXTURE3D_DESC d{};
        t->GetDesc(&d);
        const UINT mip = d.MipLevels ? sub % d.MipLevels : 0;
        out = {std::max(1u, d.Width >> mip), std::max(1u, d.Height >> mip), std::max(1u, d.Depth >> mip)};
        return true;
    }
    default:
        return false;
    }
}

bool copy_region(ID3D11DeviceContext* context, ID3D11Resource* dst, UINT dstSub, UINT dx, UINT dy, UINT dz,
                 ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box, const char* where) {
    if (!context || !dst || !src)
        return false;
    CopyExtent s, d;
    if (copy_extent(src, srcSub, s) && copy_extent(dst, dstSub, d) && !copy_inside(s, d, dx, dy, dz, box)) {
        static std::mutex m;
        static std::unordered_set<const char*> told;
        std::lock_guard guard(m);
        if (told.insert(where).second)
            logf("copy guard: a copy out of bounds skipped at %s: box %u,%u-%u,%u of a %ux%u source to %u,%u of a %ux%u "
                 "destination (later ones here skipped without a line)",
                 where ? where : "?", box ? box->left : 0, box ? box->top : 0, box ? box->right : s.width,
                 box ? box->bottom : s.height, s.width, s.height, dx, dy, d.width, d.height);
        return false;
    }
    context->CopySubresourceRegion(dst, dstSub, dx, dy, dz, src, srcSub, box);
    return true;
}

}  // namespace simqvfr
