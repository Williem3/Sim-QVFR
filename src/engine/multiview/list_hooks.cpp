// Focus groups' shadow of a list's state, our fence on each queue, and the command list hooks (create, reset, pipeline,
// root signature).
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/sky_eye.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/live_mirror.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- focus groups (FocusGroup): the shadow of what a list set, the log of it while a group is open ----
std::atomic<bool> groupKey{true};       // [experiment] ace_multiview_focus_group (each list takes it at its reset)
std::atomic<uint64_t> stateHookGen{0};  // the state hooks went in or out (a list reset before: nothing recorded)
std::atomic<uint64_t> grpGroups{0}, grpDraws{0}, grpFlushes[kGrpWhys] = {}, grpKept[kKeeps] = {};
std::atomic<uint64_t> grpRecordTicks{0}, grpRecordsTimed{0}, grpReplayTicks{0};
// (the tests' controls) the low bits: reasons that don't replay the group; the state left out, the order reversed
std::atomic<uint32_t> grpTest{0};
std::atomic<uint64_t> grpViewsBack{0};                                    // root views the put-back set again
void grp_root(ListState& s, ID3D12RootSignature* r) {
    if (!s.grp.on) return;
    if (r != s.gfxRoot) s.grp.set = 0;  // (another root signature: its arguments unset; the same one keeps them)
    if (s.grp.draws) s.grp.ops.push_back({kGopRoot, 0, 0, 0, reinterpret_cast<uintptr_t>(r)});
}
// After a game's ExecuteIndirect: the graphics bindings its signature sets, as D3D12 leaves them (a null vertex or
// index buffer, root constants 0, a null root view: DirectX-Specs, Indirect Drawing, "State leakage"), in the list's
// shadow and, while a group is open, in its log. A replayed ExecuteIndirect leaves them so too.
void ei_after(ListState& s, const IndirectLayout& lay) {
    if (lay.compute || !lay.setN || (grpTest.load(std::memory_order_relaxed) & kGrpTestNoAfterEi)) return;
    static const uint32_t zeros[64] = {};
    for (uint8_t k = 0; k < lay.setN; ++k) {
        const IndirectSet& x = lay.sets[k];
        const uint64_t bit = x.index < 64 ? 1ull << x.index : 0;
        switch (x.what) {
            case kSetVb:
                if (x.index >= 16) break;
                s.vbs[x.index] = {};
                s.vbMask &= ~(1u << x.index);
                grp_vbs(s, x.index, 1, nullptr);
                break;
            case kSetIb:
                s.hasIb = false;
                s.ib = {};
                grp_ib(s, nullptr);
                break;
            case kSetConsts: {
                if (!bit || x.first >= 64) break;
                const UINT n = std::min<UINT>(x.n, 64 - x.first);
                if (!s.gfxConsts) s.gfxConsts.reset(new uint32_t[64 * 64]());
                std::memset(&s.gfxConsts[x.index * 64 + x.first], 0, size_t{n} * 4);
                for (UINT i = 0; i < n; ++i) s.gfxConstSet[x.index] |= 1ull << (x.first + i);
                grp_consts(s, x.index, n, zeros, x.first);
                break;
            }
            case kSetCbv:
                if (!bit) break;
                s.gfxCbv[x.index] = 0;
                grp_param(s, x.index, kParamCbv, 0);
                break;
            case kSetSrv:
                if (!bit) break;
                s.gfxSrv[x.index] = 0;
                grp_param(s, x.index, kParamSrv, 0);
                break;
            case kSetUav:
                if (!bit) break;
                s.gfxUav[x.index] = 0;
                s.gfxUavSet &= ~bit;
                grp_param(s, x.index, kParamUav, 0);
                break;
            default:
                break;
        }
    }
}
// The state at the group's first draw, as ops (the list's own values, as its hooks followed them).
void group_snapshot(ListState& s) {
    FocusGroup& g = s.grp;
    g.ops.push_back({kGopRoot, 0, 0, 0, reinterpret_cast<uintptr_t>(s.gfxRoot)});
    for (uint64_t m = g.set; m; m &= m - 1) {
        const UINT i = static_cast<UINT>(std::countr_zero(m));
        if (g.kind[i] != kParamConsts) {
            g.ops.push_back({kGopParam, static_cast<uint8_t>(i), g.kind[i], 0, g.val[i]});
            continue;
        }
        if (!s.gfxConsts) continue;
        for (uint64_t c = s.gfxConstSet[i]; c;) {  // (each run of the constants set)
            const UINT first = static_cast<UINT>(std::countr_zero(c));
            UINT n = 0;
            while (first + n < 64 && (c >> (first + n) & 1)) ++n;
            const size_t at = g.words.size();
            g.words.insert(g.words.end(), &s.gfxConsts[i * 64 + first], &s.gfxConsts[i * 64 + first + n]);
            g.ops.push_back({kGopConsts, static_cast<uint8_t>(i), static_cast<uint16_t>(n), first, at});
            c &= n >= 64 ? 0 : ~(((1ull << n) - 1) << first);
        }
    }
    if (g.topologySet) g.ops.push_back({kGopTopology, 0, 0, static_cast<uint32_t>(s.topology), 0});
    for (uint32_t m = g.vbSet; m; m &= m - 1) {
        const UINT i = static_cast<UINT>(std::countr_zero(m));
        uint64_t at = UINT64_MAX;
        if (s.vbMask >> i & 1) {
            at = g.vbViews.size();
            g.vbViews.push_back(s.vbs[i]);
        }
        g.ops.push_back({kGopVb, static_cast<uint8_t>(i), 1, 0, at});
    }
    if (g.ibSet) {
        uint64_t at = UINT64_MAX;
        if (s.hasIb) {
            at = g.ibViews.size();
            g.ibViews.push_back(s.ib);
        }
        g.ops.push_back({kGopIb, 0, 0, 0, at});
    }
    if (g.blendSet) {
        const size_t at = g.words.size();
        g.words.resize(at + 4);
        std::memcpy(&g.words[at], s.blend, 16);
        g.ops.push_back({kGopBlend, 0, 0, 0, at});
    }
    if (g.stencilSet) g.ops.push_back({kGopStencil, 0, 0, s.stencilRef, 0});
}
// A list reset (or made): slots its last recording took and never submitted go back to the ring.
void new_list(List* l, ID3D12PipelineState* initial) {
    if (aa_auto()) {
        aa_drop_jobs(l);
        aa_drop_finals(l);
    }
    ListState& s = state_of(l);
    if (s.fogLane != UINT32_MAX) fog_reset(l, s);
    const std::shared_ptr<const CompSet> oldSet = comp_let_go(s);  // (its last recording's, let go after the reset)
    if (!s.submitted) {
        for (const ListState::RingUse& u : s.ringUses) {
            std::lock_guard<std::mutex> lock(u.heap->ringLock);
            u.heap->ring.release(u.at, u.n);
        }
        for (const std::shared_ptr<Probe>& p : s.probes) drop_probe(p);
    }
    FocusGroup kept;  // (the group's storage kept for the next recording: no allocation per list and frame)
    kept.ops.swap(s.grp.ops);
    kept.words.swap(s.grp.words);
    kept.vbViews.swap(s.grp.vbViews);
    kept.ibViews.swap(s.grp.ibViews);
    kept.recs.swap(s.grp.recs);
    s = ListState{};
    s.grp.ops.swap(kept.ops);
    s.grp.words.swap(kept.words);
    s.grp.vbViews.swap(kept.vbViews);
    s.grp.ibViews.swap(kept.ibViews);
    s.grp.recs.swap(kept.recs);
    s.grp.ops.clear();
    s.grp.words.clear();
    s.grp.vbViews.clear();
    s.grp.ibViews.clear();
    s.grp.recs.clear();
    s.gamePso = initial;
    s.profPhase = prof::phase();  // (P2: no stereo draw doubled in this list, the all-or-none switch's off)
    // (the ghost bisect's phases: focus views off as the profile's P2, focus AA off as its P1, slice-1 writes off)
    const int ghostNow = ghostPhase.load(std::memory_order_relaxed);
    s.profPhase = ghost::list_phase(ghostNow, s.profPhase);
    s.ghostNoSlice1 = !ghost::effective(ghostNow, ghost::Switches{}).slice1;
    s.doubling = doublingOn.load(std::memory_order_acquire) && !prof::phase_eyes_only(s.profPhase);
    s.split = s.doubling && focusCullMode.load(std::memory_order_relaxed) && !splitOff.load(std::memory_order_relaxed);
    // (the eyes by the flag twin only while the player's periphery texture detail is on: else the game's pipeline,
    // its own mask reads and positions, as before the texture-detail opt-in)
    s.splitEyesTwin = s.split && mipTwins.load(std::memory_order_relaxed) &&
                      periphery_mip_clamp(mipEyes.load(std::memory_order_relaxed)) > 0;
    s.recordGen = recordGenNext.fetch_add(1, std::memory_order_relaxed) + 1;
    if (opts.focusTextures) {  // (the set in use and the slot made with it, as frame() published them together)
        AcquireSRWLockShared(&compLock);
        comp_take(s, compActive);
        s.compSlot = frameSlot.load(std::memory_order_acquire);
        ReleaseSRWLockShared(&compLock);
        s.compEpoch = s.comp ? s.comp->epoch : 0;
        if (s.comp && s.doubling)  // (split as focus culling's: the eyes by the flag twin too for the texture detail)
            s.splitEyesTwin = mipTwins.load(std::memory_order_relaxed) &&
                              periphery_mip_clamp(mipEyes.load(std::memory_order_relaxed)) > 0;
        // Focus groups: with a set, the key on, and the hooks that follow the graphics state in before this recording.
        s.grp.on = s.comp && groupKey.load(std::memory_order_relaxed) && aaStateHooked && groupHooksIn &&
                   recording.load(std::memory_order_relaxed) && l->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    // (the state hooks as this recording began: its heaps and tables followed from its start only if they stay so)
    s.grp.hookGen = stateHookGen.load(std::memory_order_relaxed);
}

// ---- our fence on each queue the game submits our work on: the heap tail's slots and the probes freed by it ----
SRWLOCK queueFenceLock = SRWLOCK_INIT;
std::atomic<bool> queuesFullSaid{false};
int queue_index(ID3D12CommandQueue* q) {
    for (uint32_t i = 0; i < DescriptorRing::kQueues; ++i)
        if (queueFences[i].queue.load(std::memory_order_acquire) == q) return static_cast<int>(i);
    AcquireSRWLockExclusive(&queueFenceLock);
    int found = -1;
    for (uint32_t i = 0; i < DescriptorRing::kQueues && found < 0; ++i) {
        ID3D12CommandQueue* at = queueFences[i].queue.load(std::memory_order_acquire);
        if (at == q) found = static_cast<int>(i);
        if (at) continue;
        ComPtr<ID3D12Device> d;
        Own own;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&d))) ||
            FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&queueFences[i].fence))))
            break;
        queueFences[i].queue.store(q, std::memory_order_release);
        found = static_cast<int>(i);
        logf("d3d12 multiview: post: our fence on queue %p (%u of %u): the heap tail's slots freed as it passes them",
             static_cast<void*>(q), i + 1, DescriptorRing::kQueues);
    }
    ReleaseSRWLockExclusive(&queueFenceLock);
    if (found < 0 && !queuesFullSaid.exchange(true))
        logf(
            "d3d12 multiview: post: work of ours submitted on a %u-th queue (or our fence refused): its heap-tail "
            "slots stay taken (passes go single as the tail fills)",
            DescriptorRing::kQueues + 1);
    return found;
}
void completed_values(uint64_t (&out)[DescriptorRing::kQueues]) {
    if (opts.ringByFrames) {
        const uint64_t now = frames.load(std::memory_order_relaxed);
        for (uint64_t& v : out) v = now > kRingFrames ? now - kRingFrames : 0;
        return;
    }
    for (uint32_t i = 0; i < DescriptorRing::kQueues; ++i) {
        ID3D12Fence* f = queueFences[i].queue.load(std::memory_order_acquire) ? queueFences[i].fence.Get() : nullptr;
        out[i] = f ? f->GetCompletedValue() : 0;
    }
}
// Heap-tail slots for this list's recording (noted in it: stamped when it is submitted). False: still in flight.
bool ring_take(ListState& s, const std::shared_ptr<HeapRec>& heap, uint32_t n, uint32_t& at) {
    uint64_t done[DescriptorRing::kQueues];
    completed_values(done);
    {
        std::lock_guard<std::mutex> lock(heap->ringLock);
        if (!heap->ring.alloc(n, done, at)) return false;
        // (no ExecuteCommandLists hook: stamped now with the frame, freed kRingFrames frames on)
        if (!opts.executeHook) heap->ring.submit(at, n, DescriptorRing::stamp_of(0, frames.load() + 1));
    }
    s.ringUses.push_back({heap, at, n});
    return true;
}

HRESULT STDMETHODCALLTYPE createListHook(ID3D12Device* d, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                         ID3D12CommandAllocator* a, ID3D12PipelineState* p, REFIID riid, void** out) {
    HookClock clock(kHookLists);
    if (ownCalls) own_passed(ownLists);
    const HRESULT hr = createListOriginal(d, mask, type, a, p, riid, out);
    if (SUCCEEDED(hr) && out && *out && !ownCalls) {
        ComPtr<List> l;  // (the state is keyed by the graphics list interface the hooks see)
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&l)))) {
            new_list(l.Get(), p);
            live_mirror_list_made(l.Get());  // (made inside a call into the runtime: never the game's)
            prof_list_open(l.Get());  // (made open: timed from here)
        }
    } else if (SUCCEEDED(hr) && out && *out && presenter_call_now()) {
        // Made by the runtime inside the paced presenter's call to it (our own scope): never the game's, also when the
        // runtime records it later on a thread of its own. Other lists of our own scope stay as they are.
        ComPtr<List> l;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&l)))) live_mirror_list_made(l.Get());
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE createList1Hook(ID3D12Device4* d, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                          D3D12_COMMAND_LIST_FLAGS f, REFIID riid, void** out) {
    HookClock clock(kHookLists);
    if (ownCalls) own_passed(ownLists);
    const HRESULT hr = createList1Original(d, mask, type, f, riid, out);
    if (SUCCEEDED(hr) && out && *out && !ownCalls) {
        ComPtr<List> l;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&l)))) {
            new_list(l.Get(), nullptr);
            live_mirror_list_made(l.Get());
        }
    } else if (SUCCEEDED(hr) && out && *out && presenter_call_now()) {  // (the paced presenter's runtime call: as above)
        ComPtr<List> l;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&l)))) live_mirror_list_made(l.Get());
    }
    return hr;
}

void STDMETHODCALLTYPE rootSigHook(List* l, ID3D12RootSignature* r) {
    HookClock clock(kHookLists);
    rootSigOriginal(l, r);
    if (ownCalls) return;
    ListState& s = state_of(l);
    grp_root(s, r);        // (before our CBV set below: logged in the order the list gets them)
    if (s.gfxRoot != r) {  // (the same one again keeps its arguments)
        std::memset(s.gfxCbv, 0, sizeof(s.gfxCbv));
        std::memset(s.gfxSrv, 0, sizeof(s.gfxSrv));
        std::memset(s.gfxUav, 0, sizeof(s.gfxUav));
        std::memset(s.gfxConstSet, 0, sizeof(s.gfxConstSet));
    }
    s.gfxRoot = r;
    s.cbvSlot = UINT32_MAX;  // (our flag-0 constants bound below)
    std::memset(s.gfxTables, 0, sizeof(s.gfxTables));
    s.gfxUavSet = 0;
    s.rootIndex = UINT32_MAX;
    s.maskIndex = UINT32_MAX;
    s.maskTable = 0;
    s.maskFor = nullptr;
    s.maskInfo.reset();
    uint32_t index;
    if (opts.screenMasks && root_mask_index(r, index)) s.maskIndex = index;
    // Our CBV bound with every root signature that has it (zero constants until a frame: flag 0), so a twin bound
    // later always reads valid memory.
    const D3D12_GPU_VIRTUAL_ADDRESS va = cbv(false);
    if (va && root_index(r, index)) {
        l->SetGraphicsRootConstantBufferView(index, va);
        s.rootIndex = index;
    }
}

// Focus screen masks (below).
bool root_mask_index(ID3D12RootSignature* r, uint32_t& index);
// (ace_multiview_mask_writers) `r`, a resolved slot's texture, written by `how` in list `l`: named once per texture,
// writer and kind (48 lines at most), unless the writer is a known producer (a per-eye producer twin's game pipeline, or
// a compute producer). Tells which pass writes a mask besides its producer when its producer stops being drawn.
void mask_writer_seen(List* l, const ListState&, ID3D12Resource* r, const char* how, const void* pso, bool compute) {
    const int slot = mask_writer_slot(r);
    if (slot < 0 || ownCalls) return;
    auto* p = static_cast<ID3D12PipelineState*>(const_cast<void*>(pso));
    if (p) {
        if (compute && ao_pipe(p)) return;
        if (!compute)
            if (const std::shared_ptr<const MaskInfo> m = per_eye_masks(p); m && m->producer) return;
    }
    static std::mutex saidLock;
    static SeenOnce<uint64_t, 256> writersSaid;
    static uint32_t lines = 0;
    constexpr uint32_t kMostLines = 48;
    {
        const uint64_t key = (reinterpret_cast<uintptr_t>(r) * 1099511628211ull) ^ reinterpret_cast<uintptr_t>(pso) ^
                             (reinterpret_cast<uintptr_t>(how) << 1);
        std::lock_guard<std::mutex> lock(saidLock);
        if (lines >= kMostLines || !writersSaid.first(key)) return;
        ++lines;
    }
    std::pair<uint64_t, uint64_t> h{};
    if (compute) {
        h.first = cs_hash(p);
    } else if (p) {
        AcquireSRWLockShared(&vsHashLock);
        if (const auto it = vsHashes.find(p); it != vsHashes.end()) h = it->second;
        ReleaseSRWLockShared(&vsHashLock);
    }
    D3D12_RESOURCE_DESC d{};
    {
        Own own;
        d = r->GetDesc();
    }
    logf(
        "d3d12 multiview: screen masks: writer: slot %d's texture %p (%llux%u fmt %d) written in frame %llu by %s: "
        "pipeline %p (%s %016llx%s%016llx) in a %s list %p (not its producer)",
        slot, static_cast<void*>(r), static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
        static_cast<unsigned long long>(frames.load(std::memory_order_relaxed) + 1), how, pso, compute ? "cs" : "vs/ps",
        static_cast<unsigned long long>(h.first), compute ? "" : " ",
        compute ? 0ull : static_cast<unsigned long long>(h.second),
        l ? (l->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT ? "direct" : "compute or copy") : "?",
        static_cast<void*>(l));
}
// A dispatch's UAVs in its tables (bounded ranges; a bindless one isn't walked) checked against the resolved masks.
void mask_writer_dispatch(List* l, const ListState& s) {
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape || !step) return;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& t = shape->params[i];
        if (!t.table || t.sampler || !s.computeTables[i]) continue;
        for (const TableShape::SrvRange& r : t.uavRanges) {
            if (r.count == UINT_MAX || r.count > 16) continue;
            for (uint32_t k = 0; k < r.count; ++k) {
                DescRecord d{};
                if (census_descriptor(s.computeTables[i] + UINT64{r.offset + k} * step, d) && d.resource)
                    mask_writer_seen(l, s, d.resource, "a dispatch's UAV", s.gamePso, true);
            }
        }
    }
}
thread_local int passing = 0;  // our focus pass in progress on this thread: a wrapping layer's hooks pass through

}  // namespace impl
}  // namespace simqvfr::mv12
