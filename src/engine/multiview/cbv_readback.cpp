// A game's constant buffer rows read back on its own list (the shadow dump's and the leave-out dump's).
#include "engine/multiview/cbv_readback.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/live_consts.h"

#include <cstdio>

namespace simqvfr::mv12 {
namespace impl {

extern SRWLOCK liveBufLock;  // (live_consts.cpp: the game's buffers as made)

ComPtr<ID3D12Resource> readback_buffer(UINT64 bytes) {
    ComPtr<ID3D12Resource> rb;
    const D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    Own own;
    if (FAILED(device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&rb))))
        rb.Reset();
    return rb;
}

CbvShot cbv_shot(ID3D12GraphicsCommandList* l, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 most) {
    CbvShot b;
    ID3D12Resource* buf = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS lo = 0, hi = 0;
    AcquireSRWLockShared(&liveBufLock);
    auto it = liveBufs.upper_bound(va);
    if (it != liveBufs.begin() && (--it)->second.end > va)
        buf = static_cast<ID3D12Resource*>(const_cast<void*>(it->second.buffer)), lo = it->first, hi = it->second.end;
    ReleaseSRWLockShared(&liveBufLock);
    D3D12_HEAP_PROPERTIES hp{};
    if (!buf) {
        b.why = "its buffer wasn't seen made";
    } else if (FAILED(buf->GetHeapProperties(&hp, nullptr)) || hp.Type != D3D12_HEAP_TYPE_UPLOAD) {
        b.why = "a buffer that isn't an upload heap's (its state isn't known: not read)";
    } else {
        b.bytes = std::min<UINT64>(hi - va, most);
        b.rb = readback_buffer(b.bytes);
        if (b.rb) {
            Own own;
            l->CopyBufferRegion(b.rb.Get(), 0, buf, va - lo, b.bytes);  // (an upload heap's: always a copy source)
        } else {
            b.why = "our readback buffer not made";
        }
    }
    return b;
}

std::string cbv_rows_text(const float* f, UINT64 bytes) {
    std::string rows;
    for (UINT r = 0; r * 16 < bytes; ++r) {
        char one[96];
        std::snprintf(one, sizeof(one), "%s%u: %g %g %g %g", rows.empty() ? "" : "; ", r, f[4 * r], f[4 * r + 1],
                      f[4 * r + 2], f[4 * r + 3]);
        rows += one;
    }
    return rows;
}

}  // namespace impl
}  // namespace simqvfr::mv12
