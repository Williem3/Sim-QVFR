// Room textures: the creations the service gives a second slice.
#include "engine/multiview/rooms.h"
#include "engine/multiview/live_specks.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/live_ahead.h"
#include "engine/multiview/sky_eye.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- the room: creations ----

// A creation gets the room: the eye atlas's size (room_verdict), a heap of its own that isn't shared, made by the game
// (not by the runtime for a swap chain, not by us).
template <typename Desc>
bool room_wanted(const Desc* desc, D3D12_HEAP_FLAGS heapFlags, void* caller) {
    if (!hooked.load(std::memory_order_relaxed) || failed.load(std::memory_order_relaxed) || ownCalls || !desc ||
        !opts.rooms)
        return false;
    uint32_t w, h;
    eye_size(w, h);
    if (!w || room_verdict(*reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), 2 * w, h, opts.roomsExtra) !=
                  RoomVerdict::kRoom)
        return false;
    if (heapFlags & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)) {
        if (say(kSayShared, 4))
            log_line("d3d12 multiview: an eye-atlas texture in a shared heap: left as made (no room)");
        return false;
    }
    if (runtime_module(caller, false)) {
        if (say(kSayRuntime, 4))
            log_line("d3d12 multiview: an eye-atlas texture made by the runtime (a swap chain's): left as made");
        return false;
    }
    return true;
}
SRWLOCK createdLock = SRWLOCK_INIT;
std::atomic<uint64_t> aaSubmitSeqNow{0}, aaUnfollowedSeq{0};  // (note_submitted: the last unfollowed list's)
void note_created(void* out, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
    if (out) sky_note_created(out, flags);  // (the own map: its age as made, against its address's old views)
    if (!out || !aa_auto()) return;
    Created c;
    c.state = static_cast<uint32_t>(state);
    c.simultaneous = (flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
    c.seq = aaSubmitSeqNow.load(std::memory_order_relaxed);
    AcquireSRWLockExclusive(&createdLock);
    created[out] = c;
    enhancedNamed.erase(out);
    ReleaseSRWLockExclusive(&createdLock);
}
void forget_address(void* out) {  // a resource made at an address a room texture had (its sentinel should have gone)
    if (!out || module_ending()) return;  // (a resource made while the process ends: our tables left alone)
    if (aa_auto()) {
        AcquireSRWLockExclusive(&createdLock);
        created.erase(out);
        enhancedNamed.erase(out);
        ReleaseSRWLockExclusive(&createdLock);
    }
    forget_book_entry(out);  // (a new resource at an old one's address: none of the old one's states)
    erase_room(static_cast<ID3D12Resource*>(out), 0);
    forget_records(static_cast<ID3D12Resource*>(out), "made at its address");
    note_live(out);
    sky_texture_made(out);  // (the sky eye fix: a texture of the grid's map there before is that no more)
    live_specks_made(out);  // (live eyes under MSAA: a resolve output made again there is cleared again)
}

thread_local const D3D12_CLEAR_VALUE* roomClear = nullptr;  // (the creation being made: its clear value, for note_room)
void note_room(void* object, const D3D12_RESOURCE_DESC& d, const char* how) {
    auto* r = static_cast<ID3D12Resource*>(object);
    const uint64_t generation = roomGeneration.fetch_add(1) + 1;
    // The mips as made: MipLevels 0 asks the whole chain, and every slice-1 subresource index counts them.
    const D3D12_RESOURCE_DESC real = real_desc(r);
    const uint32_t mips = mip_count(real);
    uint64_t bytes = 0, one = 0;
    {
        ComPtr<ID3D12Device> dev;
        D3D12_RESOURCE_DESC asked = real;
        asked.DepthOrArraySize = 1;
        if (SUCCEEDED(r->GetDevice(IID_PPV_ARGS(&dev)))) {
            bytes = dev->GetResourceAllocationInfo(0, 1, &real).SizeInBytes;
            one = dev->GetResourceAllocationInfo(0, 1, &asked).SizeInBytes;
        }
    }
    const uint64_t slice = bytes > one ? bytes - one : 0;
    AcquireSRWLockExclusive(&roomLock);
    if (const auto old = rooms.find(r); old != rooms.end()) {
        roomBytes.fetch_sub(old->second.bytes);
        roomSliceBytes.fetch_sub(old->second.slice);
        roomsLive.fetch_sub(1);
    }
    rooms[r] = {d.Format,
                mips,
                d.SampleDesc.Count,
                generation,
                bytes,
                slice,
                static_cast<uint32_t>(std::min<uint64_t>(d.Width, UINT32_MAX)),
                d.Height,
                d.Flags,
                roomClear != nullptr,
                roomClear ? *roomClear : D3D12_CLEAR_VALUE{}};
    roomBytes.fetch_add(bytes);
    roomSliceBytes.fetch_add(slice);
    roomsLive.fetch_add(1);
    ReleaseSRWLockExclusive(&roomLock);
    if (!attach_sentinel(r, kKindRoom, generation) && say(kSayDropped, 4))
        logf("d3d12 multiview: room texture %p: its lifetime can't be followed (private data refused)", object);
    report_one_slice(r);
    bump(kRoomTextures);
    if (say(kSayRoom, 32))
        logf(
            "d3d12 multiview: room texture %p (%s) %llux%u fmt %d samples %u mips %u (asked %u) flags 0x%x (%s), %llu "
            "MB both slices: made with a second array slice for the focus views",
            object, how, static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
            d.SampleDesc.Count, mips, d.MipLevels, static_cast<unsigned>(d.Flags), room_flags_name(d.Flags),
            static_cast<unsigned long long>(bytes >> 20));
}

template <typename Desc, typename Make>
HRESULT make_resource(ID3D12Device* dev, const Desc* desc, D3D12_HEAP_FLAGS heapFlags, void* caller, void** out,
                      const char* how, Make make) {
    bool room = room_wanted(desc, heapFlags, caller);
    const bool wanted = room;
    Desc wide = room ? *desc : Desc{};
    wide.DepthOrArraySize = 2;
    bool past = false;
    uint64_t slice = 0;
    if (room && opts.vramGuardPercent) {  // the second slice's bytes: the wide texture's less the one asked
        const uint64_t w = alloc_bytes(dev, *reinterpret_cast<const D3D12_RESOURCE_DESC*>(&wide)),
                       a = alloc_bytes(dev, *reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc));
        slice = w > a ? w - a : 0;
        room = vram_room_for(dev, slice, kVramRoom, &past);
    }
    // Each room the guard let past or took, with its texture (which of the game's targets: an MSAA set made live), once
    // each; one let past with the process's usage right after it was made.
    const auto guardLine = [&](const char* what) {
        if (!say(kSayRoomGuard, 48)) return;
        DXGI_QUERY_VIDEO_MEMORY_INFO m{};
        const bool known = past && memory_info(dev, m);
        logf("d3d12 multiview: memory: a room texture %llux%u fmt %d samples %u flags 0x%x (second slice %llu MB) %s%s",
             static_cast<unsigned long long>(desc->Width), desc->Height, static_cast<int>(desc->Format),
             desc->SampleDesc.Count, static_cast<unsigned>(desc->Flags), static_cast<unsigned long long>(slice >> 20),
             what,
             known ? (": the process now uses " + std::to_string(m.CurrentUsage >> 20) + " of " +
                      std::to_string(m.Budget >> 20) + " MB (budget)" + (vramOver.load() ? ", shedding" : ""))
                         .c_str()
                   : "");
    };
    if (!room) {
        if (wanted)
            guardLine(
                "left out by the guard: made as the game asked, its passes get no focus views "
                "(ace_multiview_vram_guard_rooms=1)");
        const HRESULT hr = make(desc);
        if (SUCCEEDED(hr) && out) forget_address(*out);
        return hr;
    }
    HRESULT hr = make(&wide);
    if (SUCCEEDED(hr) && out && *out) {
        forget_address(*out);
        note_room(*out, *reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), how);
        if (past) guardLine("made past the guard (a room is the focus views'; ace_multiview_vram_guard_rooms=0)");
        return hr;
    }
    if (say(kSayRoomFail, 8))
        logf(
            "d3d12 multiview: a room texture %llux%u fmt %d refused by D3D12 (0x%08lx): made as asked, its passes get "
            "no focus views",
            static_cast<unsigned long long>(desc->Width), desc->Height, static_cast<int>(desc->Format),
            static_cast<unsigned long>(hr));
    hr = make(desc);
    if (SUCCEEDED(hr) && out) forget_address(*out);
    return hr;
}

HRESULT STDMETHODCALLTYPE committedHook(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                        const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s,
                                        const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out) {
    HookClock clock(kHookResources);
    roomClear = cv;  // (note_room keeps it: a focus texture made beside the room gets the same)
    const HRESULT hr =
        make_resource(d, desc, hf, _ReturnAddress(), out, "committed", [&](const D3D12_RESOURCE_DESC* x) {
            return clock.d3d12([&] { return committedOriginal(d, hp, hf, x, s, cv, riid, out); });
        });
    if (SUCCEEDED(hr) && out && desc) {
        note_created(*out, s, desc->Flags);
        live_buffer_made(*out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc));  // (live eyes' copy bounds)
        live_buffer_heap(*out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), hp ? hp->Type : D3D12_HEAP_TYPE(0));
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE committed1Hook(ID3D12Device4* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid,
                                         void** out) {
    HookClock clock(kHookResources);
    roomClear = cv;  // (note_room keeps it: a focus texture made beside the room gets the same)
    const HRESULT hr =
        make_resource(d, desc, hf, _ReturnAddress(), out, "committed1", [&](const D3D12_RESOURCE_DESC* x) {
            return clock.d3d12([&] { return committed1Original(d, hp, hf, x, s, cv, ps, riid, out); });
        });
    if (SUCCEEDED(hr) && out && desc) {
        note_created(*out, s, desc->Flags);
        live_buffer_made(*out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc));  // (live eyes' copy bounds)
        live_buffer_heap(*out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), hp ? hp->Type : D3D12_HEAP_TYPE(0));
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE committed2Hook(ID3D12Device8* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC1* desc, D3D12_RESOURCE_STATES s,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid,
                                         void** out) {
    HookClock clock(kHookResources);
    roomClear = cv;  // (note_room keeps it: a focus texture made beside the room gets the same)
    const HRESULT hr =
        make_resource(d, desc, hf, _ReturnAddress(), out, "committed2", [&](const D3D12_RESOURCE_DESC1* x) {
            return clock.d3d12([&] { return committed2Original(d, hp, hf, x, s, cv, ps, riid, out); });
        });
    if (SUCCEEDED(hr) && out && desc) {
        note_created(*out, s, desc->Flags);
        live_buffer_made(*out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc));  // (live eyes' copy bounds)
        live_buffer_heap(*out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), hp ? hp->Type : D3D12_HEAP_TYPE(0));
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE committed3Hook(ID3D12Device10* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC1* desc, D3D12_BARRIER_LAYOUT layout,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, UINT32 nf,
                                         const DXGI_FORMAT* formats, REFIID riid, void** out) {
    HookClock clock(kHookResources);
    roomClear = cv;  // (note_room keeps it: a focus texture made beside the room gets the same)
    const HRESULT hr =
        make_resource(d, desc, hf, _ReturnAddress(), out, "committed3", [&](const D3D12_RESOURCE_DESC1* x) {
            return clock.d3d12(
                [&] { return committed3Original(d, hp, hf, x, layout, cv, ps, nf, formats, riid, out); });
        });
    // (live eyes' copy bounds: a buffer made with an initial layout counts as the others do; DESC1 starts as DESC)
    if (SUCCEEDED(hr) && out && desc) {
        sky_note_created(*out, desc->Flags);  // (the own map: its age as made)
        live_buffer_made(*out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc));
        live_buffer_heap(*out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), hp ? hp->Type : D3D12_HEAP_TYPE(0));
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE placedHook(ID3D12Device* d, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
                                     D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out) {
    HookClock clock(kHookResources);
    const HRESULT hr = clock.d3d12([&] { return placedOriginal(d, heap, offset, desc, s, cv, riid, out); });
    if (SUCCEEDED(hr) && out) forget_address(*out);
    if (SUCCEEDED(hr) && out && desc) {
        sky_note_placed(*out);  // (the own map: a placed texture can be aliased)
        note_created(*out, s, desc->Flags);
        live_buffer_made(*out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc));  // (live eyes' copy bounds)
        live_buffer_heap(*out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc),
                         heap ? heap->GetDesc().Properties.Type : D3D12_HEAP_TYPE(0));
    }
    if (SUCCEEDED(hr) && room_wanted(desc, D3D12_HEAP_FLAG_NONE, _ReturnAddress()) && say(kSayPlaced, 8))
        logf(
            "d3d12 multiview: an eye-atlas texture placed in a heap (%llux%u fmt %d): left as made (no room), its "
            "passes get "
            "no focus views",
            static_cast<unsigned long long>(desc->Width), desc->Height, static_cast<int>(desc->Format));
    return hr;
}

}  // namespace impl
}  // namespace simqvfr::mv12
