// Slice 1's states (the barrier hook), focus texture makes, and the debug compose.
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/sky_eye.h"
#include "engine/multiview/msaa_vectors.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- slice 1's states, and the debug compose ----
constexpr uint64_t kFocusRetryFrames = 30;
FocusMakeState focusMake[3];
std::atomic<uint32_t> focusMakeFailNext{0};  // (the tests) the next creations of the image or its stage fail
void focus_make_failed(FocusMake k, HRESULT hr, uint64_t w, uint32_t h) {
    FocusMakeState& f = focusMake[k];
    f.next.store(frames.load(std::memory_order_relaxed) + kFocusRetryFrames, std::memory_order_relaxed);
    f.failures.fetch_add(1, std::memory_order_relaxed);
    f.total.fetch_add(1, std::memory_order_relaxed);
    if (f.failedHr.exchange(hr) != hr && f.said.fetch_add(1) < 8)
        logf(
            "d3d12 multiview: focus image: %s %llux%u not made (%s, hr 0x%08lx): the eyes alone until it is (asked "
            "again every %llu frames; the old one kept for a size change back)",
            kFocusMakeNames[k], static_cast<unsigned long long>(w), h,
            hr == E_OUTOFMEMORY ? "out of video memory"
            : hr == S_FALSE     ? "refused by the memory guard"
                                : "failed",
            static_cast<unsigned long>(hr), static_cast<unsigned long long>(kFocusRetryFrames));
}
// A texture of the focus image's, through the guard (kind `what`): S_FALSE when the guard refused it.
HRESULT focus_make(VramWhat what, const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES state,
                   ComPtr<ID3D12Resource>& made, bool* past) {
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const uint64_t bytes = alloc_bytes(device.Get(), d);
    if (!vram_room_for(device.Get(), bytes, what, past)) return S_FALSE;
    uint32_t fail = what == kVramDebugImage ? focusMakeFailNext.load() : 0;  // (the tests': as a full heap answers)
    while (fail && !focusMakeFailNext.compare_exchange_weak(fail, fail - 1)) {
    }
    const HRESULT hr =
        fail ? E_OUTOFMEMORY
             : device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&made));
    vram_alive(SUCCEEDED(hr) ? made.Get() : nullptr, what, bytes);  // (counted while it lives)
    return hr;
}

bool is_typeless(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return true;
        default:
            return false;
    }
}
// A shader view of focus texture `c` for a reader that viewed its room with `rec`: the reader's format (else the
// texture's, made readable), its one mip and slice; with `fit` (comp_view_fit's), multisampled where the game's view
// of its single-sample room is (its one sample), of the game's plane. False: no typed format to read it in.
bool comp_srv(const Companion& c, const ViewRec& rec, D3D12_SHADER_RESOURCE_VIEW_DESC& v,
              const CompView* fit) {
    v = {};
    const DXGI_FORMAT made = c.tex->GetDesc().Format;
    const bool game = rec.hasDesc && rec.srv.Format != DXGI_FORMAT_UNKNOWN && !is_typeless(rec.srv.Format);
    v.Format = game ? rec.srv.Format : readable(made);
    switch (v.Format) {  // (a depth texture read as its float or unorm channel)
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
            v.Format = DXGI_FORMAT_R32_FLOAT;
            break;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
            v.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            break;
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
            v.Format = DXGI_FORMAT_R16_UNORM;
            break;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            v.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            break;
        default:
            break;
    }
    v.Shader4ComponentMapping = game ? rec.srv.Shader4ComponentMapping : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    const UINT plane = fit && game ? fit->plane : 0;
    if (fit && fit->ms) {
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    } else {
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Texture2D = {0, 1, plane, 0.0f};
    }
    return v.Format != DXGI_FORMAT_UNKNOWN &&
           (!is_typeless(v.Format) || v.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
            v.Format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS);
}
DXGI_FORMAT readable(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        default:
            return f;
    }
}

// The debug copy: slice 1's focus views (subresource of mip 0, slice 1), taken from `state` (slice 1's, as mirrored).
// sub >= 0: that subresource of a texture of one slice (the final pass's texture of ours, its focus views at 0,0).
void debug_copy(List* l, ID3D12Resource* target, const Room& room, D3D12_RESOURCE_STATES state, uint32_t slot,
                int sub, bool again) {
    Geometry g;
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[slot % kFrames];  // (the pass's focus draws read this slot's constants)
    ReleaseSRWLockShared(&geometryLock);
    if (!g.focusW || !g.focusH || !device) return;
    // Focus textures: the focus views are copied from the room's texture (its size: the copy made that size too). A
    // list of a set without one for this room, or a slot made for focus textures read from slice 1: nothing copied.
    ListState& ls = state_of(l);
    Companion* comp = sub < 0 ? comp_of(ls, target) : nullptr;
    // (sub >= 0: a texture of ours as given, e.g. the final pass's, of the focus textures' size with a set)
    if ((ls.comp && sub < 0 && !comp) || (g.companion && !comp && sub < 0)) return comp_skip(kCompSkipNoTexture);
    const bool compSize = comp || (g.companion && sub >= 0);
    // (focus quality: the final pass's texture is at focus AA's output size; the focus image then that size too)
    if (sub >= 0 && g.companion) g = out_geometry(g);
    const uint32_t rawW = compSize ? 2 * g.focusW : 2 * g.eyeW, rawH = compSize ? g.focusH : g.eyeH;
    ComPtr<ID3D12Resource> raw;
    {
        std::lock_guard<std::mutex> lock(debug.rawLock);
        if (!debug.raw || debug.rawFormat != room.format || debug.rawW != rawW || debug.rawH != rawH) {
            if (!focus_make_due(kMakeCopy)) return;
            Own own;
            const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                        0,
                                        rawW,
                                        rawH,
                                        1,
                                        1,
                                        room.format,
                                        {1, 0},
                                        D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                        D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> made;
            if (const HRESULT hr = focus_make(kVramDebugRaw, d, D3D12_RESOURCE_STATE_COPY_DEST, made, nullptr);
                hr != S_OK) {
                focus_make_failed(kMakeCopy, hr, d.Width, d.Height);
                return;
            }
            focus_make_ok(kMakeCopy, d.Width, d.Height);
            bury(std::move(debug.raw));  // (a list recorded before may still copy into it)
            debug.raw = made;
            debug.raw->SetName(L"sim-qvfr focus image copy");  // (named for the debug layer's messages)
            debug.rawFormat = room.format;
            debug.rawW = rawW;
            debug.rawH = rawH;
        }
        raw = debug.raw;
        debug.w = 2 * g.focusW;
        debug.h = g.focusH;
        debug.rawGeometry = g;
    }
    const FocusStore fs = focus_store(target, room);  // (sub >= 0: a texture of one slice, as given)
    ID3D12Resource* const from = sub >= 0 ? target : comp ? comp->tex.Get() : fs.resource;
    const UINT second = sub >= 0 ? static_cast<UINT>(sub) : comp ? 0 : fs.sub(0);
    if (comp) {  // (its state is this list's own: moved to COPY_SOURCE, left there for the list's next barrier or close)
        comp_need(l, ls, *comp, D3D12_RESOURCE_STATE_COPY_SOURCE);
        state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    if (room.samples >
        1) {  // MSAA: slice 1 resolved whole into our single-sample copy (the focus views at its top left)
        D3D12_RESOURCE_BARRIER rb[2] = {};
        rb[0].Transition = {from, second, state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
        rb[1].Transition = {raw.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RESOLVE_DEST};
        const bool moveSource = state != D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        if (!safe_barriers(kSiteDebugCopy, rb, 2) ||
            !safe_resolve(kSiteDebugCopy, raw.Get(), 0, from, second, readable(room.format)))
            return;
        barrierOriginal(l, 1, &rb[moveSource ? 0 : 1]);
        if (moveSource) barrierOriginal(l, 1, &rb[1]);
        l->ResolveSubresource(raw.Get(), 0, from, second, readable(room.format));
        std::swap(rb[0].Transition.StateBefore, rb[0].Transition.StateAfter);
        std::swap(rb[1].Transition.StateBefore, rb[1].Transition.StateAfter);
        barrierOriginal(l, 1, &rb[1]);
        if (moveSource) barrierOriginal(l, 1, &rb[0]);
        debug.copies.fetch_add(1);
        debug.copyFrame.store(frames.load());
        if (!again) debug.copyGameFrame.store(frames.load() + 1);
        if (say(kSayDebug, 2))
            logf(
                "d3d12 multiview: debug: the focus views resolved from %p's slice 1 (%u samples, fmt %d) as its pass "
                "ended",
                static_cast<void*>(target), room.samples, static_cast<int>(room.format));
        return;
    }
    D3D12_RESOURCE_BARRIER to{}, back{};
    to.Transition = {from, second, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    back.Transition = {from, second, D3D12_RESOURCE_STATE_COPY_SOURCE, state};
    const bool move = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
    const D3D12_TEXTURE_COPY_LOCATION dst{raw.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION src{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = second;
    const D3D12_BOX box{0, 0, 0, 2 * g.focusW, g.focusH, 1};
    if (!safe_barriers(kSiteDebugCopy, &to, 1) || !safe_copy(kSiteDebugCopy, dst, 0, 0, 0, src, &box)) return;
    if (move) barrierOriginal(l, 1, &to);
    {
        Own own;
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    if (move) barrierOriginal(l, 1, &back);
    debug.copies.fetch_add(1);
    debug.copyFrame.store(frames.load());
    if (!again) debug.copyGameFrame.store(frames.load() + 1);
    if (say(kSayDebug, 2))
        logf("d3d12 multiview: debug: the focus views copied from %p's %s (%ux%u, fmt %d) as its pass ended",
             static_cast<void*>(target), comp ? "focus texture" : "slice 1", 2 * g.focusW, g.focusH,
             static_cast<int>(room.format));
}

// Slice 1's freshness through the game's transitions of slice 0 (mip 0, or the whole texture): a write window opened, or
// closed with no write seen (an unseen writer: slice 0 only). Its input: a colour room texture made readable in the same
// call (or a texture copied from one), the most colour-like that copies into it.
void freshness_barriers(const D3D12_RESOURCE_BARRIER* b, UINT n) {
    constexpr D3D12_RESOURCE_STATES kRead =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* inputs[8];
    uint32_t nInputs = 0;
    bool any = false;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !x.Transition.pResource ||
            (x.Transition.Subresource != 0 && x.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES))
            continue;
        ID3D12Resource* r = x.Transition.pResource;
        const bool room = room_of(r);
        if (room) any = true;
        if ((x.Transition.StateAfter & kRead) && !write_state(x.Transition.StateAfter) && nInputs < 8) {
            if (room) {
                inputs[nInputs++] = r;
            } else {
                AcquireSRWLockShared(&freshLock);
                const auto it = copiedFrom.find(r);
                if (it != copiedFrom.end()) inputs[nInputs++] = it->second;
                ReleaseSRWLockShared(&freshLock);
            }
        }
    }
    if (!any) return;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        Room room;
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
            (x.Transition.Subresource != 0 && x.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) ||
            !room_of(x.Transition.pResource, &room))
            continue;
        ID3D12Resource* from = nullptr;
        uint32_t fromSamples = 0;
        int best = 0;
        for (uint32_t k = 0; k < nInputs; ++k) {  // (its own format first, then the most colour-like)
            Room in;
            if (inputs[k] == x.Transition.pResource || !room_of(inputs[k], &in) ||
                !copy_compatible(in.format, room.format))
                continue;
            const int score = (in.format == room.format ? 100 : 0) + colour_rank(in.format);
            if (score <= best) continue;
            best = score;
            from = inputs[k];
            fromSamples = in.samples;
        }
        const uint64_t seq = writeSeq.fetch_add(1) + 1;
        AcquireSRWLockExclusive(&freshLock);
        SliceWrites& w = freshness[x.Transition.pResource];
        const bool unseen = slice_transition(w, seq, x.Transition.StateBefore, x.Transition.StateAfter,
                                             unknownWrites.load(std::memory_order_relaxed), from, fromSamples);
        const void* input = w.from;
        ReleaseSRWLockExclusive(&freshLock);
        if (unseen) graph_wrote(x.Transition.pResource, input);
    }
}
void STDMETHODCALLTYPE barrierHook(List* l, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    if (mvv_on() && b)  // ([experiment] framegen_msaa_vectors: the depth room aliased after the resolve)
        for (UINT i = 0; i < n; ++i) mvv_aliasing(b[i]);
    HookClock clock(kHookLists);
    if (ownCalls || !b || !n) return barrierOriginal(l, n, b);
    grp_flush(l, kGrpBarrier);
    flush_writes(state_of(l));  // (the draws before it wrote first: a write window it closes saw them)
    if (opts.liveEyes) live_note_barriers(state_of(l), n, b);  // (live eyes: the UAV writes a barrier ends)
    sky_note_barriers(l, n, b);  // (the sky's own map: the states of the chain's textures, while any is watched)
    // Each transition of one subresource of a room texture (slice 0's, as the game knows it) mirrored to slice 1's same
    // mip: slice 1 follows slice 0's states. ALL_SUBRESOURCES covers both already.
    D3D12_RESOURCE_BARRIER local[16];
    std::vector<D3D12_RESOURCE_BARRIER> more;
    std::vector<std::pair<UINT, UINT>> mirrored;  // (the game's barrier, the slice-1 subresource it was mirrored to)
    UINT extra = 0;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        Room room;
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
            x.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
            !room_of(x.Transition.pResource, &room) || x.Transition.Subresource >= room.mips)
            continue;
        const FocusStore store = focus_store(x.Transition.pResource, room);
        D3D12_RESOURCE_BARRIER m = x;
        m.Transition.pResource = store.resource;
        m.Transition.Subresource = store.sub(x.Transition.Subresource);

        if (!safe_barriers(kSiteMirror, &m, 1)) continue;
        if (mirrored.size() < 256) mirrored.emplace_back(i, m.Transition.Subresource);
        if (extra < 16)
            local[extra] = m;
        else
            more.push_back(m);
        ++extra;
    }
    // Focus textures: each transition of a room's mip 0 (or of all of it) moves its texture in this list from the state
    // it is in here to the same state after (a split barrier's begin made whole at once, its end then nothing to do).
    UINT compN = 0;
    if (ListState& cs = state_of(l); cs.comp) {
        for (UINT i = 0; i < n; ++i) {
            const D3D12_RESOURCE_BARRIER& x = b[i];
            if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
                (x.Transition.Subresource != 0 && x.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES))
                continue;
            Companion* c = comp_of(cs, x.Transition.pResource);
            if (!c) continue;
            D3D12_RESOURCE_STATES& cur = comp_state(cs, c->tex.Get());
            if (cur == x.Transition.StateAfter) continue;
            D3D12_RESOURCE_BARRIER m{};
            m.Transition = {c->tex.Get(), 0, cur, x.Transition.StateAfter};
            cur = x.Transition.StateAfter;
            if (opts.stages & kStagePost)
                record_transition(cs.states, cs.splitOpen, c->tex.Get(), 0u, cur, D3D12_RESOURCE_BARRIER_FLAG_NONE);
            if (extra < 16)
                local[extra] = m;
            else
                more.push_back(m);
            ++extra;
            ++compN;
        }
        compBarriers.fetch_add(compN, std::memory_order_relaxed);
    }
    if (!extra) {
        barrierOriginal(l, n, b);
    } else {
        std::vector<D3D12_RESOURCE_BARRIER> all(b, b + n);
        all.insert(all.end(), local, local + std::min<UINT>(extra, 16));
        all.insert(all.end(), more.begin(), more.end());
        barrierOriginal(l, static_cast<UINT>(all.size()), all.data());
        bump(kBarriersMirrored, extra - compN);
    }
    // The pass's debug target: its slice 1's state follows the game's barriers on it (whole, or subresource 0 mirrored).
    ListState& s = state_of(l);
    cull_barriers(l, s, n, b);  // (focus culling: the game's barriers on its culling buffers, on ours too)
    if (s.eiBatch.open)  // (a write to the run's buffers that a later ExecuteIndirect reads: a barrier ends the run)
        for (UINT i = 0; i < n; ++i)
            if (ei_batch_cut(b[i], s.eiBatch.args, s.eiBatch.count)) {
                ei_cut(s, kEiCutBarrier);
                break;
            }
    // Indirect argument buffers' states (the argument copy reads them): a transition into or out of INDIRECT_ARGUMENT.
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
            !((x.Transition.StateBefore | x.Transition.StateAfter) & D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT))
            continue;
        bool found = false;
        for (auto& [r, st] : s.argStates)
            if (r == x.Transition.pResource) st = x.Transition.StateAfter, found = true;
        if (!found && s.argStates.size() < 64)
            s.argStates.emplace_back(x.Transition.pResource, x.Transition.StateAfter);
    }
    if (opts.stages & kStagePost) freshness_barriers(b, n);
    if (opts.stages & kStagePost) {  // (F1b: a veil's state when a doubled pass reads it; stage 3's sources)
        const int64_t t0 = ticks();
        for (UINT i = 0; i < n; ++i) {
            const D3D12_RESOURCE_BARRIER& x = b[i];
            if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !x.Transition.pResource) continue;
            ID3D12Resource* r = x.Transition.pResource;
            UINT mirror = UINT_MAX;  // (its slice-1 twin booked as well: a slice-1 lookup is exact)
            for (const auto& [at, sub] : mirrored)
                if (at == i) mirror = sub;
            record_transition(s.states, s.splitOpen, r, x.Transition.Subresource, x.Transition.StateAfter, x.Flags,
                              mirror);
        }
        recBarriers.fetch_add(n, std::memory_order_relaxed);
        recBarrierTicks.fetch_add(static_cast<uint64_t>(ticks() - t0), std::memory_order_relaxed);
    }
    if (!s.debugTarget) return;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && x.Transition.pResource == s.debugTarget &&
            (x.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || x.Transition.Subresource == 0))
            s.debugState = x.Transition.StateAfter;
    }
}

}  // namespace impl
}  // namespace simqvfr::mv12
