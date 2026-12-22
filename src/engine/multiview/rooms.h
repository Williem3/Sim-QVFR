// What other files use from rooms.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {


// One eye of the atlas: the size the mod gave, else the size the core last offered the game.
inline void eye_size(uint32_t& w, uint32_t& h) {
    w = opts.eyeW;
    h = opts.eyeH;
    if (!w || !h) widen::offered(w, h);
}

void note_live(void* object);
void live_buffer_made(void* out, const D3D12_RESOURCE_DESC* desc);  // (below)
void forget_book_entry(const void* r);  // (focus_aa's book: below)
// (focus_aa's triggers) each resource as it was made: its initial state, whether its state decays, and the submission
// count then. A texture no followed list ever moved and no unfollowed list could have stays in its initial state.
struct Created {
    uint32_t state = 0;
    bool simultaneous = false;
    uint64_t seq = 0;
};
extern SRWLOCK createdLock;
extern std::unordered_map<const void*, Created> created;
extern std::unordered_set<const void*> enhancedNamed;
extern std::atomic<uint64_t> aaSubmitSeqNow, aaUnfollowedSeq;
bool aa_auto();
inline bool created_of(const void* r, Created& out, bool& enhanced) {
    AcquireSRWLockShared(&createdLock);
    const auto it = created.find(r);
    const bool found = it != created.end();
    if (found) out = it->second;
    enhanced = enhancedNamed.count(r) != 0;
    ReleaseSRWLockShared(&createdLock);
    return found;
}
HRESULT STDMETHODCALLTYPE committedHook(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                        const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s,
                                        const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out);
HRESULT STDMETHODCALLTYPE committed1Hook(ID3D12Device4* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid,
                                         void** out);
HRESULT STDMETHODCALLTYPE committed2Hook(ID3D12Device8* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC1* desc, D3D12_RESOURCE_STATES s,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid,
                                         void** out);
HRESULT STDMETHODCALLTYPE committed3Hook(ID3D12Device10* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC1* desc, D3D12_BARRIER_LAYOUT layout,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, UINT32 nf,
                                         const DXGI_FORMAT* formats, REFIID riid, void** out);
HRESULT STDMETHODCALLTYPE placedHook(ID3D12Device* d, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
                                     D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out);

}  // namespace impl
}  // namespace simqvfr::mv12
