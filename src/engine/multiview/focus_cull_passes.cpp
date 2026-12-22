// Focus culling: the culling dispatches made again for the focus views, and the pass's end.
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull.h"

namespace simqvfr::mv12 {
namespace impl {

// Our view `kind` (1 SRV, 2 UAV) of `ours`, as the game's `rec` describes its own, for this dispatch: in a fixed slot of
// `heap` (written once, shared by every dispatch with the same view) when it has them, else in a ring slot of this
// list's. False: neither (the fixed slots taken and the ring full).
bool cull_view_slot(ListState& s, const std::shared_ptr<HeapRec>& heap, ID3D12Resource* ours, uint8_t kind,
                    const ViewRec& rec, UINT64& gpu) {
    const auto write = [&](SIZE_T cpu) {
        Own own;
        if (kind == 1)
            srvOriginal(device.Get(), ours, rec.hasDesc ? &rec.srv : nullptr, {cpu});
        else
            uavOriginal(device.Get(), ours, nullptr, rec.hasDesc ? &rec.uav : nullptr, {cpu});
    };
    if (heap->cullN && !fc.test.ringSlots) {
        FocusCull::FixedView want;
        want.ours = ours;
        want.kind = kind;
        want.hasDesc = rec.hasDesc;
        if (rec.hasDesc)
            std::memcpy(want.desc, kind == 1 ? static_cast<const void*>(&rec.srv) : &rec.uav,
                        kind == 1 ? sizeof(rec.srv) : sizeof(rec.uav));
        const uint64_t now = frames.load(std::memory_order_relaxed);
        AcquireSRWLockExclusive(&fc.lock);
        uint64_t taken = 0;  // (this heap's fixed slots in use: live, or let go and maybe still read)
        const FocusCull::FixedView* hit = nullptr;
        for (auto it = fc.fixedViews.begin(); it != fc.fixedViews.end();) {
            const std::shared_ptr<HeapRec> h = it->heap.lock();
            if (!h || (!it->live && it->freeAfter <= now)) {
                it = fc.fixedViews.erase(it);
                continue;
            }
            if (h == heap) {
                taken |= 1ull << (it->slot - heap->cullAt);
                if (it->live && it->ours == ours && it->kind == kind && it->hasDesc == want.hasDesc &&
                    !std::memcmp(it->desc, want.desc, sizeof(want.desc)))
                    hit = &*it;
            }
            ++it;
        }
        uint32_t slot = UINT32_MAX;
        if (hit) {
            slot = hit->slot;
        } else {
            for (uint32_t i = 0; i < heap->cullN && i < 64 && slot == UINT32_MAX; ++i)
                if (!(taken >> i & 1)) slot = heap->cullAt + i;
            if (slot != UINT32_MAX) {
                want.heap = heap;
                want.live = true;
                want.slot = slot;
                write(heap->cpu + static_cast<SIZE_T>(slot) * heap->step);
                fc.fixedViews.push_back(want);
            }
        }
        ReleaseSRWLockExclusive(&fc.lock);
        if (slot != UINT32_MAX) {
            gpu = heap->gpu + static_cast<UINT64>(slot) * heap->step;
            fc.fixedHits.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        static std::atomic<bool> fullSaid{false};
        if (!fullSaid.exchange(true))
            logf(
                "d3d12 multiview: focus cull: the %u fixed slots of a heap all hold views of ours: further views in "
                "ring slots each dispatch",
                heap->cullN);
    }
    uint32_t at = 0;
    if (!ring_take(s, heap, 1, at)) return false;
    write(heap->cpu + static_cast<SIZE_T>(heap->count + at) * heap->step);
    gpu = heap->gpu + static_cast<UINT64>(heap->count + at) * heap->step;
    fc.ringViews.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// A setup not culled from here (its focus draws read the game's commands), said once.
void cull_refuse(const std::shared_ptr<CullSetup>& set, const std::string& why) {
    if (!set->refused.exchange(true)) fc.setupsRefused.fetch_add(1);
    AcquireSRWLockExclusive(&fc.lock);
    const bool say = !set->refusedSaid;
    set->refusedSaid = true;
    ReleaseSRWLockExclusive(&fc.lock);
    if (say)
        logf("d3d12 multiview: focus cull: setup %u NOT culled (%s); its focus draws read the game's commands", set->id,
             why.c_str());
}

// A write to a followed buffer that ours can't follow (another pipeline's dispatch, a UAV clear, an immediate write):
// counts, the setup's culling since its counts' copy isn't whole; instances or commands, our last finalize into them
// isn't (the focus draws read the game's until our next whole one).
void cull_written(ListState& s, const std::shared_ptr<CullSetup>& set, uint32_t at, const char* what, const void* by,
                  int kind) {
    cull_trace(s, "write: setup %u's %s by %s (pipeline %p, CS %016llx)", set->id, kCullBufNames[at], what, by,
               by ? cs_hash(by) : 0ull);
    bool was = false;
    if (at == kCullCounts) {
        was = set->cullOk.exchange(false);
        set->notWholeWhy = what;
    }
    for (uint8_t slot = 0; slot < 2; ++slot) {
        if (at >= kCullCommands0 && slot != at - kCullCommands0) continue;
        if (at == kCullCounts) continue;
        cull_event(s, set, slot, kEvNotWhole, what, nullptr, by);
        was = set->recordedWhole[slot].exchange(0) == 1 || was;
    }
    static std::atomic<int> staleSaid[3] = {};  // (a pipeline's, a UAV clear's, an immediate write's: 8 each)
    if (was && staleSaid[kind].fetch_add(1) < 8) {
        char who[80] = "";
        if (by) std::snprintf(who, sizeof(who), " (pipeline %p, CS %016llx)", by, cs_hash(by));
        logf("d3d12 multiview: focus cull: %s%s writes setup %u's %s buffer: %s", what, who, set->id, kCullBufNames[at],
             at == kCullCounts ? "the finalize after it isn't whole"
                               : "the focus draws read the game's commands until our next whole finalize");
    }
}

// The guard's pipeline and counters, made once (said once when not).
bool cull_guard_ready() {
    if (fc.guardReady.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(fc.guardMakeLock);
    if (fc.guardReady.load() || fc.guardTried || !device) return fc.guardReady.load();
    fc.guardTried = true;
    Own own;
    const auto fail = [](const char* why) {
        logf(
            "d3d12 multiview: focus cull: the guard on our culled commands not made (%s): no focus draw reads our "
            "culled commands (the game's instead)",
            why);
        return false;
    };
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(cull::kGuardCs, sizeof(cull::kGuardCs) - 1, "mv12_cull_guard", nullptr, nullptr, "main",
                          "cs_5_0", 0, 0, &code, &errors)))
        return fail("its shader didn't compile");
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[1].Descriptor = {1, 0};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[2].Constants = {0, 0, 6};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                            IID_PPV_ARGS(&fc.guardRoot))))
        return fail("its root signature");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = fc.guardRoot.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&fc.guardPso)))) return fail("its pipeline");
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 256,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&fc.guard))))
        return fail("its counters");
    fc.guard->SetName(L"sim-qvfr focus cull guard");
    fc.guardReady.store(true, std::memory_order_release);
    return true;
}
// After our finalize into `ours` (buffer `which` of `set`): the guard (cull::kGuardCs) checks every command's
// instanceCount against the visible instances' capacity and zeroes them all when one is past it. False: not run (the
// caller takes that finalize as not whole: the focus draws read the game's commands).
bool cull_guard(List* l, ListState& s, const CullSetup& set, uint32_t which, const CullPipe& p, ID3D12Resource* ours) {
    if (!cull_guard_ready()) return false;
    const uint64_t bytes = set.bufs[which].bytes, va = set.bufs[which].oursVa;
    if (!p.fin.stride || p.fin.instanceCount < 0 || !va || bytes / p.fin.stride > (1u << 20)) return false;
    const uint64_t bound = cull::instance_bound(set.bufs[kCullInstances].bytes);
    const UINT k[6] = {static_cast<UINT>(bytes / p.fin.stride),
                       p.fin.stride,
                       static_cast<UINT>(p.fin.instanceCount),
                       fc.test.noGuard ? UINT32_MAX : static_cast<UINT>(std::min<uint64_t>(bound, UINT32_MAX)),
                       set.id % 64,
                       fc.test.guardPoison};
    Own own;
    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b[0].UAV.pResource = ours;
    b[1].UAV.pResource = fc.guard.Get();
    barrierOriginal(l, 1, b);  // (our finalize's writes before the guard reads them)
    psoOriginal(l, fc.guardPso.Get());
    computeRootSigOriginal(l, fc.guardRoot.Get());
    computeUavOriginal(l, 0, va);
    computeUavOriginal(l, 1, fc.guard->GetGPUVirtualAddress());
    computeConstsOriginal(l, 2, 6, k, 0);
    dispatchOriginal(l, 1, 1, 1);
    barrierOriginal(l, 2, b);
    restore_compute(l, s);
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
    fc.guardRuns.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<bool> firstSaid{false};
    if (!firstSaid.exchange(true))
        logf(
            "d3d12 multiview: focus cull: the guard on our culled commands runs after each finalize of ours (setup "
            "%u's %s: %u commands, an instanceCount past %llu (the visible instances' %llu B at 4 B each) zeroes them "
            "all and refuses the setup)",
            set.id, kCullBufNames[which], k[0], static_cast<unsigned long long>(bound),
            static_cast<unsigned long long>(set.bufs[kCullInstances].bytes));
    return true;
}
// After the game's dispatch: the culling or its finalize again into ours.
void cull_after_dispatch(List* l, ListState& s, UINT x, UINT y, UINT z) {
    if (!cull_on() || !s.gamePso || !s.computeRoot || s.renderPass) return;
    std::shared_ptr<const CullPipe> p = cull_pipe(s.gamePso);
    // (its reflection not read yet: now, so neither a culling nor a pass that can't write a buffer is misjudged)
    if (!p && !cull_uavs(s.gamePso) && cull_reflect_now(s.gamePso)) p = cull_pipe(s.gamePso);
    const std::shared_ptr<const RootShape> shape = shape_of(s.computeRoot);
    if (!p) {  // (a dispatch of another pipeline writing a followed buffer: ours are stale for it)
        if (shape && fc.followedN.load(std::memory_order_relaxed)) cull_unclassified(s, *shape, nullptr);
        return;
    }
    // (stage 3: a culling dispatch not made again leaves this frame's culling of the list's setup incomplete; a
    // finalize not made again, its commands stale: the focus draws then read the game's)
    cullSkipped = false;
    std::shared_ptr<CullSetup> setup;  // (once known: the dispatch's own)
    struct Outcome {
        ListState& s;
        std::shared_ptr<CullSetup>& setup;
        bool finalize;
        UINT x, y, z;
        const void* pso;
        ~Outcome() {
            if (!cullSkipped) return;
            const std::shared_ptr<CullSetup>& of = setup ? setup : s.cullSetup;
            cull_trace(s, "%s: setup %u, CS %016llx, %ux%ux%u groups: NOT made again (%s)",
                       finalize ? "finalize" : "culling dispatch", of ? of->id : 0u, cs_hash(pso), x, y, z,
                       cullSkipWhy ? cullSkipWhy : "?");
            if (!of) return;
            if (!finalize) of->cullOk.store(false), of->notWholeWhy = cullSkipWhy;
            if (finalize)  // (the game's finalize ran into commands of this setup that ours now differ from)
                for (uint8_t k = 0; k < 2; ++k) {
                    of->recordedWhole[k].store(0);
                    cull_event(s, of, k, kEvNotWhole, "its finalize not made again", cullSkipWhy, pso);
                }
        }
    } outcome{s, setup, p->finalize, x, y, z, s.gamePso};
    if (!shape) return cull_skip("its root signature's shape not recorded");
    // (our views go into the heap of the table they replace)
    const auto heap_of = [&](int param) {
        UINT index = 0;
        return param >= 0 && s.computeTables[param] ? heap_at_gpu(s.computeTables[param], index)
                                                    : std::shared_ptr<HeapRec>();
    };
    if (!p->finalize) {
        const cull::CullShape& c = p->cull;
        const uint32_t n = c.cbBytes / 4;
        const int pc = cull_param(*shape, c.cb, true, n);
        const int pi = cull_param(*shape, c.instances, false, 0), pn = cull_param(*shape, c.counts, false, 0),
                  ps = cull_param(*shape, c.stats, false, 0);
        if (pc < 0 || pi < 0 || pn < 0 || ps < 0)
            return cull_skip("its constants or UAVs aren't root constants and tables of one descriptor");
        const std::shared_ptr<HeapRec> heap = heap_of(pi);
        if (!heap || !heap->tail || heap != heap_of(pn) || heap != heap_of(ps))
            return cull_skip("its UAV tables aren't in one heap with our tail");
        const uint64_t all = n >= 64 ? ~0ull : (1ull << n) - 1;
        if (!s.consts || (s.constSet[pc] & all) != all) return cull_skip("not all of its constants set in this list");
        const uint32_t* game = &s.consts[pc * 64];
        const bool dual = cull::dual_of(game, c);
        ViewRec ri, rn, rs;
        if (!cull_view(s, pi, 2, ri) || !cull_view(s, pn, 2, rn) || !cull_view(s, ps, 2, rs))
            return cull_skip("a UAV of it not recorded (or with a counter)");
        setup = cull_setup_of(ri.resource, rn.resource, dual, c.hiZ);
        if (!setup) return;
        if (setup->refused.load()) return cull_skip("its setup isn't culled (the caps, or Hi-Z with two frustums)");
        if (fc.test.skipCulling) return cull_skip("the tests' control: the culling not made again");
        ID3D12Resource* oi = setup->bufs[kCullInstances].oursRaw.load(std::memory_order_acquire);
        ID3D12Resource* on = setup->bufs[kCullCounts].oursRaw.load(std::memory_order_acquire);
        if (!oi || !on)
            return cull_skip("our buffers not made yet (the game's next barrier or copy on them makes them)");
        ID3D12Resource* os = cull_stats(rs.resource);
        if (!os) return cull_skip("our stats buffer not made");
        float left[4] = {}, right[4] = {};
        uint32_t geom = UINT32_MAX;
        // (no focus geometry yet: the eyes' own frustums, a superset of the focus boxes', so the culling stays whole)
        const bool eyes = dual && !cull_remap(left, right, geom);
        if (eyes && fc.test.noGeometryFallback) return cull_skip("no focus geometry yet");
        if (eyes && fc.eyesFrustums.fetch_add(1) == 0)
            logf(
                "d3d12 multiview: focus cull: a dual-frustum culling before any focus geometry (setup %u): made again "
                "with the eyes' frustums (whole; its focus draws read the eyes' culling, a superset of theirs)",
                setup->id);
        UINT64 gi = 0, gn = 0, gs = 0;
        if (!cull_view_slot(s, heap, oi, 2, ri, gi) || !cull_view_slot(s, heap, on, 2, rn, gn) ||
            !cull_view_slot(s, heap, os, 2, rs, gs))
            return cull_skip("our heap tail is full (slots in flight)");
        uint32_t mine[64] = {};
        const float margin = fc.test.margin > 0 ? fc.test.margin : opts.focusCullMarginPercent / 100.0f;
        const bool identity = focusCullProofMode.load(std::memory_order_relaxed) == 1;
        if (dual)
            cull::cull_constants(game, n, c, left, right, margin, identity || eyes, mine);
        else
            std::memcpy(mine, game, n * 4);
        if (fc.test.constants && fc.test.constants < n)  // (the tests' control: the rest left 0, the replay's bug)
            std::memset(mine + fc.test.constants, 0, (n - fc.test.constants) * 4);
        Own own;
        computeConstsOriginal(l, static_cast<UINT>(pc), n, mine, 0);
        computeTableOriginal(l, static_cast<UINT>(pi), {gi});
        computeTableOriginal(l, static_cast<UINT>(pn), {gn});
        computeTableOriginal(l, static_cast<UINT>(ps), {gs});
        dispatchOriginal(l, x, y, z);
        computeConstsOriginal(l, static_cast<UINT>(pc), n, game, 0);  // (the game's bindings back)
        computeTableOriginal(l, static_cast<UINT>(pi), {s.computeTables[pi]});
        computeTableOriginal(l, static_cast<UINT>(pn), {s.computeTables[pn]});
        computeTableOriginal(l, static_cast<UINT>(ps), {s.computeTables[ps]});
        if (dual && !eyes) setup->cullGeom.store(geom, std::memory_order_relaxed);
        fc.dispatches.fetch_add(1, std::memory_order_relaxed);
        if (dual) fc.dual.fetch_add(1, std::memory_order_relaxed);
        cull_trace(s, "culling dispatch: setup %u, CS %016llx, %ux%ux%u groups, %s: made again%s", setup->id,
                   cs_hash(s.gamePso), x, y, z, dual ? "two frustums" : "one frustum",
                   eyes ? " (the eyes' frustums: no focus geometry)" : "");
        static std::atomic<bool> firstSaid{false};
        if (dual && !eyes && !firstSaid.exchange(true))
            logf(
                "d3d12 multiview: focus cull: the first dual-frustum culling made again (setup %u, %ux%ux%u groups; "
                "%s, margin x%.2f; left remap %.3f %.3f %.3f %.3f, right %.3f %.3f %.3f %.3f)",
                setup->id, x, y, z,
                identity ? "frustums as the game's (proof 1)" : "frustums remapped to the focus boxes", margin, left[0],
                left[1], left[2], left[3], right[0], right[1], right[2], right[3]);
        return;
    }
    const cull::FinalizeShape& f = p->fin;
    const int pn = cull_param(*shape, f.counts, false, 0), pm = cull_param(*shape, f.commands, false, 0);
    if (pn < 0 || pm < 0) return cull_skip("the finalize's counts or commands aren't tables of one descriptor");
    const std::shared_ptr<HeapRec> heap = heap_of(pm);
    if (!heap || !heap->tail || heap != heap_of(pn)) return cull_skip("its tables aren't in one heap with our tail");
    ViewRec rn, rm;
    if (!cull_view(s, pn, 1, rn) || !cull_view(s, pm, 2, rm)) return cull_skip("a view of the finalize not recorded");
    uint32_t countsAt = 0;
    if (!cull_find(rn.resource, setup, countsAt) || countsAt != kCullCounts)
        return setup = nullptr, cull_skip("a finalize reading counts no culling of a setup wrote");
    setup->lastFrame.store(frames.load(std::memory_order_relaxed));
    if (setup->refused.load()) return cull_skip("its setup isn't culled (the caps, or Hi-Z with two frustums)");
    const uint64_t wm = cull_width(rm.resource);
    uint32_t which = kCullCommands0;
    {
        AcquireSRWLockExclusive(&fc.lock);
        if (setup->bufs[kCullCommands0].game && setup->bufs[kCullCommands0].game != rm.resource) which = kCullCommands1;
        const bool third = which == kCullCommands1 && setup->bufs[kCullCommands1].game &&
                           setup->bufs[kCullCommands1].game != rm.resource;
        const bool ok = !third && wm && cull_follow(setup, which, rm.resource, wm);
        ReleaseSRWLockExclusive(&fc.lock);
        if (third) return cull_skip("a third commands buffer of one setup (two are followed)");
        if (!ok) return cull_skip("a commands buffer another setup follows, or not a buffer");
    }
    ID3D12Resource* on = setup->bufs[kCullCounts].oursRaw.load(std::memory_order_acquire);
    ID3D12Resource* om = setup->bufs[which].oursRaw.load(std::memory_order_acquire);
    if (!on || !om) return cull_skip("our buffers not made yet (the game's next barrier or copy on them makes them)");
    UINT64 gn = 0, gm = 0;
    if (!cull_view_slot(s, heap, on, 1, rn, gn) || !cull_view_slot(s, heap, om, 2, rm, gm))
        return cull_skip("our heap tail is full (slots in flight)");
    {
        Own own;
        computeTableOriginal(l, static_cast<UINT>(pn), {gn});
        computeTableOriginal(l, static_cast<UINT>(pm), {gm});
        dispatchOriginal(l, x, y, z);
        computeTableOriginal(l, static_cast<UINT>(pn), {s.computeTables[pn]});
        computeTableOriginal(l, static_cast<UINT>(pm), {s.computeTables[pm]});
    }
    fc.finalizes.fetch_add(1, std::memory_order_relaxed);
    const bool guarded = cull_guard(l, s, *setup, which, *p, om);
    // (stage 3: whole when every culling of the setup since its counts' copy was made again and the guard checked
    // ours; checked again in submission order)
    const bool whole = setup->cullOk.load() && guarded;
    const uint8_t slot = static_cast<uint8_t>(which - kCullCommands0);
    setup->recordedWhole[slot].store(whole ? 1 : 0);
    cull_event(s, setup, slot, whole ? kEvWhole : kEvNotWhole,
               whole      ? nullptr
               : !guarded ? "the guard on our culled commands not run"
                          : "a culling dispatch of it since its counts' copy not made again (or none copied)",
               whole ? nullptr : setup->notWholeWhy, s.gamePso, setup->cullGeom.load(std::memory_order_relaxed));
    cull_trace(s, "finalize: setup %u's %s, CS %016llx, %ux%ux%u groups: made again, %s%s%s", setup->id,
               kCullBufNames[which], cs_hash(s.gamePso), x, y, z, whole ? "whole" : "NOT whole (",
               whole ? "" : (setup->notWholeWhy ? setup->notWholeWhy : "no counts' copy seen"), whole ? "" : ")");
    cull_sample(l, s, *p, *setup, rm.resource, om, which, guarded);
    cullSkipped = false;  // (a sample not taken isn't a dispatch left out)
}

// A dispatch (direct, or indirect: cull_indirect) of a pipeline that isn't the culling or its finalize, that may write
// followed buffers: its buffer UAVs by its reflection (a table's, a bindless range's first few; no reflection: every
// UAV), or a root UAV by address. Ours are stale for what it writes (cull_written). A culling-chain pipeline (UAVs
// named as the chain's: ACE's GPU actor culling), or `refuse` given: the setups it writes aren't culled at all.
void cull_unclassified(ListState& s, const RootShape& shape, const char* refuse) {
    const std::shared_ptr<const FocusCull::Uavs> uavs = cull_uavs(s.gamePso);
    std::string chainWhy;
    if (!refuse && uavs && !uavs->chain.empty()) {
        char line[160];
        std::snprintf(line, sizeof(line), "pipeline %p (CS %016llx; not the culling or its finalize) writes it with ",
                      s.gamePso, static_cast<unsigned long long>(uavs->hash));
        chainWhy = line + ("the culling chain's UAVs " + uavs->chain + ": ours can't follow that");
        refuse = chainWhy.c_str();
    }
    const auto hit = [&](ID3D12Resource* r) {
        std::shared_ptr<CullSetup> set;
        uint32_t at = 0;
        if (!cull_find(r, set, at)) return;
        if (refuse) {
            cull_trace(s, "refused: setup %u's %s (%s)", set->id, kCullBufNames[at], refuse);
            return cull_refuse(set, std::string(refuse) + "; its " + kCullBufNames[at] + " buffer");
        }
        cull_written(s, set, at, "another pipeline (not the culling's)", s.gamePso, 0);
    };
    for (uint32_t p = 0; p < shape.params.size() && p < 64; ++p) {
        const TableShape& t = shape.params[p];
        if (t.rootUav && s.computeVa[p]) {  // (a root UAV: by address, against every followed buffer)
            std::vector<ID3D12Resource*> hits;
            AcquireSRWLockShared(&fc.lock);
            for (const auto& [r, f] : fc.followed) {
                const CullBuffer& b = f.setup->bufs[f.at];
                if (s.computeVa[p] >= b.gameVa && s.computeVa[p] < b.gameVa + b.bytes) hits.push_back(r);
            }
            ReleaseSRWLockShared(&fc.lock);
            for (ID3D12Resource* r : hits) hit(r);
            continue;
        }
        if (!t.table || !s.computeTables[p]) continue;
        for (const TableShape::SrvRange& r : t.uavRanges) {
            const uint32_t k = std::min<uint32_t>(r.count, 16);  // (a bindless range: its first few)
            for (uint32_t d = 0; d < k; ++d) {
                // (a register the shader declares only as a texture UAV, as ACE's bindless post passes do, can't
                // write a buffer: by its reflection; a shader without one is taken as possibly writing)
                if (uavs && !fc.test.allUavs && !cull::buffer_uav_at(uavs->uavs, r.space, r.base + d)) continue;
                ViewRec rec;
                const UINT64 step = viewStep.load(std::memory_order_relaxed);
                if (census_descriptor(s.computeTables[p] + (r.offset + d) * step, rec) && rec.resource)
                    hit(rec.resource);
            }
        }
    }
}
// An ExecuteIndirect while a compute pipeline is bound (a dispatch on the GPU's own group counts): the culling or its
// finalize can't be made again for it (its setups aren't culled); another pipeline, as a direct dispatch of it.
void cull_indirect(ListState& s) {
    if (!cull_on() || !s.gamePso || !s.computeRoot || !fc.followedN.load(std::memory_order_relaxed)) return;
    std::shared_ptr<const CullPipe> p = cull_pipe(s.gamePso);
    if (!p && !cull_uavs(s.gamePso) && cull_reflect_now(s.gamePso)) p = cull_pipe(s.gamePso);
    if (!p && !cull_uavs(s.gamePso)) return;  // (a graphics pipeline: a draw)
    const std::shared_ptr<const RootShape> shape = shape_of(s.computeRoot);
    if (!shape) return;
    cull_unclassified(s, *shape,
                      p ? (p->finalize ? "an indirect dispatch of the culling's finalize: ours can't run it again"
                                       : "an indirect dispatch of the culling: ours can't run it again")
                        : nullptr);
}
// A UAV clear or an immediate write into a followed buffer: ours can't follow it (cull_written).
void cull_clear(ListState& s, ID3D12Resource* r, const char* what) {
    if (!cull_on() || !r) return;
    std::shared_ptr<CullSetup> set;
    uint32_t at = 0;
    if (cull_find(r, set, at)) cull_written(s, set, at, what, nullptr, 1);
}
void cull_immediate(ListState& s, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!cull_on() || !fc.followedN.load(std::memory_order_relaxed)) return;
    std::shared_ptr<CullSetup> set;
    uint32_t at = 0;
    AcquireSRWLockShared(&fc.lock);
    for (const auto& [r, f] : fc.followed) {
        const CullBuffer& b = f.setup->bufs[f.at];
        if (va >= b.gameVa && va < b.gameVa + b.bytes) set = f.setup, at = f.at;
    }
    ReleaseSRWLockShared(&fc.lock);
    if (set) cull_written(s, set, at, "an immediate write (WriteBufferImmediate)", nullptr, 2);
}

// Stage 3: a split ExecuteIndirect's focus call from our culled commands: the same offset in our commands buffer (its
// counts from our culling for the focus boxes), the per-instance vertex buffers bound at the game's visible instances
// of the same setup moved to ours (the same offsets: the commands' StartInstanceLocation), put back after. False: the
// game's call is made instead, counted by why (CullLeft).
const char* const kLeftNames[kLefts] = {"ours missing (or the list's events full)",
                                        "no finalize of ours recorded",
                                        "our last recorded finalize not whole",
                                        "no vertex buffer at its visible instances",
                                        "setup not culled",
                                        "setup suspended",
                                        "no finalize of ours submitted yet",
                                        "our last submitted finalize not whole",
                                        "not a culling's commands",
                                        "focus culling off",
                                        "the focus call not made"};
bool cull_focus_ei(List* l, ListState& s, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args, UINT64 argOffset,
                   ID3D12Resource* count, UINT64 countOffset, CullEiPlan* plan) {
    std::shared_ptr<CullSetup> set;
    uint32_t at = 0;
    // (the first focus draw of each commands buffer in this list, traced with its decision)
    const auto traced = [&](const char* how) {
        if (!set || !cull_tracing()) return;
        const std::pair<const void*, uint8_t> key{set.get(), static_cast<uint8_t>(at)};
        for (const auto& k : s.cullTraceEi)
            if (k == key) return;
        s.cullTraceEi.push_back(key);
        cull_trace(s, "first focus ExecuteIndirect on setup %u's %s at +%llu: %s", set->id, kCullBufNames[at],
                   static_cast<unsigned long long>(argOffset), how);
    };
    const auto left = [&](int why) {
        cullDrawsLeft[why].fetch_add(1, std::memory_order_relaxed);
        if (why == kLeftNotCulled) fc.notCulled.fetch_add(1, std::memory_order_relaxed);
        traced(kLeftNames[why]);
        return false;
    };
    if (!cull_on()) return left(kLeftOff);
    if (!cull_find(args, set, at) || at < kCullCommands0) return set = nullptr, left(kLeftNotCulling);
    if (set->refused.load(std::memory_order_relaxed)) return left(kLeftNotCulled);
    set->lastFrame.store(frames.load(std::memory_order_relaxed));
    // (addresses cached when followed and made: a buffer the game let go is never asked for its address here)
    AcquireSRWLockShared(&fc.lock);
    ID3D12Resource* commands = set->bufs[at].oursRaw.load(std::memory_order_acquire);
    const uint64_t commandsBytes = set->bufs[at].oursBytes;
    const bool instancesReady = set->bufs[kCullInstances].oursRaw.load(std::memory_order_acquire) != nullptr;
    const D3D12_GPU_VIRTUAL_ADDRESS from = set->bufs[kCullInstances].gameVa, to = set->bufs[kCullInstances].oursVa;
    const uint64_t bytes = set->bufs[kCullInstances].bytes;
    ReleaseSRWLockShared(&fc.lock);
    const uint8_t slot = static_cast<uint8_t>(at - kCullCommands0);
    if (!commands || !instancesReady || !from || !to || s.cullEvents.size() >= kCullMostEvents)
        return left(kLeftMissing);
    IndirectLayout lay;
    signature_layout(sig, lay);
    {  // (our commands are the game's size: a call reading past them is not one of this culling's)
        if (!cull::args_fit(argOffset, max, lay.stride, lay.commandBytes, commandsBytes)) {
            fc.argsRefused.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<int> argsSaid{0};
            if (argsSaid.fetch_add(1) < 8)
                logf(
                    "d3d12 multiview: focus cull: a focus ExecuteIndirect on setup %u's %s reads past our commands "
                    "(offset %llu, %u commands of %u B, ours %llu B): drawn from the game's commands",
                    set->id, kCullBufNames[at], static_cast<unsigned long long>(argOffset), max, lay.stride,
                    static_cast<unsigned long long>(commandsBytes));
            return left(kLeftMissing);
        }
    }
    if (set->suspended.load(std::memory_order_relaxed)) return left(kLeftSuspended);
    if (const int whole = set->recordedWhole[slot].load(std::memory_order_acquire); whole != 1)
        return left(whole < 0 ? kLeftNoFinalize : kLeftIncomplete);
    // (never before a whole finalize of ours was submitted for them: a list recorded now may go first)
    if (const int whole = set->submittedWhole[slot].load(std::memory_order_acquire);
        !fc.test.recordedOnly && whole != 1)
        return left(whole < 0 ? kLeftNotSubmitted : kLeftSubmittedNotWhole);
    uint32_t moved = 0, sigVbs = 0;  // (a slot its commands set: theirs per command, reset after it, never moved)
    for (uint8_t k = 0; k < lay.setN; ++k)
        if (lay.sets[k].what == kSetVb && lay.sets[k].index < 16) sigVbs |= 1u << lay.sets[k].index;
    for (uint32_t i = 0; i < 16; ++i)
        if ((s.vbMask >> i & 1) && !(sigVbs >> i & 1) && s.vbs[i].BufferLocation >= from &&
            s.vbs[i].BufferLocation < from + bytes)
            moved |= 1u << i;
    if (!moved) return left(kLeftNoVb);
    if (plan) {  // (focus groups: drawn at the group's flush from what this says)
        *plan = {commands, moved, from, to};
    } else {
        Own own;
        for (uint32_t i = 0; i < 16; ++i)
            if (moved >> i & 1) {
                D3D12_VERTEX_BUFFER_VIEW v = s.vbs[i];
                v.BufferLocation = to + (v.BufferLocation - from);
                l->IASetVertexBuffers(i, 1, &v);
            }
        indirectOriginal(l, sig, max, commands, argOffset, count, countOffset);
        for (uint32_t i = 0; i < 16; ++i)
            if (moved >> i & 1) l->IASetVertexBuffers(i, 1, &s.vbs[i]);
    }
    // (checked at its submission: a whole finalize submitted before it, culled with this draw's focus geometry)
    cull_event(s, set, slot, kEvUse, nullptr, nullptr, nullptr, s.focusSlot);
    traced("from our culled commands");
    static std::atomic<bool> firstSaid{false};
    if (!firstSaid.exchange(true))
        logf(
            "d3d12 multiview: focus cull: the first focus ExecuteIndirect drawn from our culled commands (setup %u's "
            "%s at +%llu; vertex buffer slot(s) 0x%x moved from the game's visible instances to ours)",
            set->id, kCullBufNames[at], static_cast<unsigned long long>(argOffset), moved);
    splitCulled.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// A sampled readback of the game's commands and ours (the proofs and the per-second line): both from
// UNORDERED_ACCESS (the state their finalize wrote them in, as this list's barriers say) and back.
void cull_sample(List* l, ListState& s, const CullPipe& p, const CullSetup& set, ID3D12Resource* game,
                 ID3D12Resource* ours, uint32_t at, bool guardRan) {
    const uint64_t now = GetTickCount64();
    if (!fc.test.sampleEach && now - fc.lastSampleTick < 1000) return;
    if (cull_state(s, game) != static_cast<int32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
        return cull_skip("the commands' state in this list isn't known as UNORDERED_ACCESS (no sample)");
    AcquireSRWLockExclusive(&fc.lock);
    CullSample* slot = nullptr;
    for (uint32_t k = 0; k < kCullSamples && !slot; ++k) {
        CullSample& c = fc.sample[(fc.sampleNext + k) % kCullSamples];
        if (!c.pending) slot = &c, fc.sampleNext = (fc.sampleNext + k + 1) % kCullSamples;
    }
    if (slot && !slot->readback) {
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,
                                    0,
                                    kCullSampleGuardAt + 256,
                                    1,
                                    1,
                                    1,
                                    DXGI_FORMAT_UNKNOWN,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                    D3D12_RESOURCE_FLAG_NONE};
        Own own;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&slot->readback))))
            slot = nullptr;
    }
    if (!slot) {
        ReleaseSRWLockExclusive(&fc.lock);
        return;
    }
    const uint64_t bytes = std::min<uint64_t>(set.bufs[at].bytes, kCullSampleBytes);
    slot->pending = true;
    slot->frame = frames.load();
    slot->bytes = bytes;
    slot->stride = p.fin.stride;
    slot->at = p.fin.instanceCount;
    slot->setup = set.id;
    slot->identity = focusCullProofMode.load() == 1;
    slot->guard = guardRan;
    ID3D12Resource* rb = slot->readback.Get();
    fc.lastSampleTick = now;
    ReleaseSRWLockExclusive(&fc.lock);
    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Transition = {game, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[1].Transition = {ours, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    Own own;
    barrierOriginal(l, 2, b);
    copyBufferOriginal(l, rb, 0, game, 0, bytes);
    copyBufferOriginal(l, rb, kCullSampleBytes, ours, 0, bytes);
    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    barrierOriginal(l, 2, b);
    if (guardRan) {  // (the guard's counters: UNORDERED_ACCESS since the guard ran in this list)
        D3D12_RESOURCE_BARRIER g{};
        g.Transition = {fc.guard.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        barrierOriginal(l, 1, &g);
        copyBufferOriginal(l, rb, kCullSampleGuardAt, fc.guard.Get(), 0, 256);
        std::swap(g.Transition.StateBefore, g.Transition.StateAfter);
        barrierOriginal(l, 1, &g);
    }
}
// The samples whose lists have run (`all`: every pending one, the tests after the GPU is idle): compared, logged.
void cull_read(bool all) {
    const uint64_t now = frames.load();
    std::vector<std::pair<uint32_t, uint32_t>> tripped;  // (setup id, trips: refused once fc.lock is let go)
    AcquireSRWLockExclusive(&fc.lock);
    for (CullSample& c : fc.sample) {
        if (!c.pending || (!all && c.frame + kRingFrames > now)) continue;
        c.pending = false;
        void* p = nullptr;
        const D3D12_RANGE range{0, static_cast<SIZE_T>(kCullSampleGuardAt + 256)};
        if (FAILED(c.readback->Map(0, &range, &p)) || !p) continue;
        const auto* bytes = static_cast<const uint8_t*>(p);
        if (c.guard) {  // (the guard's counter for this sample's setup: a rise is a finalize of ours it zeroed)
            uint32_t n = 0;
            std::memcpy(&n, bytes + kCullSampleGuardAt + (c.setup % 64) * 4, 4);
            uint32_t& seen = fc.guardSeen[c.setup % 64];
            if (n != seen) {
                fc.guardTrips.fetch_add(n - seen, std::memory_order_relaxed);
                tripped.emplace_back(c.setup, n - seen);
                seen = n;
            }
        }
        const cull::Compare cmp = cull::compare(bytes, bytes + kCullSampleBytes, c.bytes, c.stride, c.at);
        fc.lastGame.clear();
        fc.lastOurs.clear();
        for (uint64_t o = 0; c.stride && o + c.stride <= c.bytes; o += c.stride) {
            uint32_t g = 0, m = 0;
            std::memcpy(&g, bytes + o + c.at, 4);
            std::memcpy(&m, bytes + kCullSampleBytes + o + c.at, 4);
            fc.lastGame.push_back(g);
            fc.lastOurs.push_back(m);
        }
        const D3D12_RANGE none{0, 0};
        c.readback->Unmap(0, &none);
        fc.last = cmp;
        const uint64_t k = fc.samples.fetch_add(1);
        const uint32_t proof = focusCullProofMode.load();
        if (!proof) continue;
        const bool pass = c.identity ? cull::identity_pass(cmp) : cull::focus_pass(cmp);
        (pass ? fc.proofPass : fc.proofCheck).fetch_add(1);
        if (k < 8 || k % 10 == 0 || !pass)
            logf(
                "d3d12 multiview: focus cull proof %s: setup %u commands=%u equal=%u greater=%u culled=%u instances "
                "ours=%llu game=%llu first_differ=%d -> %s",
                c.identity ? "identity" : "focus", c.setup, cmp.commands, cmp.equal, cmp.greater, cmp.culled,
                static_cast<unsigned long long>(cmp.ourInstances), static_cast<unsigned long long>(cmp.gameInstances),
                cmp.firstDiffer,
                pass         ? "PASS"
                : c.identity ? "CHECK (with the game's frustums our commands must equal the game's byte for byte)"
                             : "CHECK (a focus command holds more instances than the eyes')");
    }
    std::vector<std::shared_ptr<CullSetup>> refuse;
    for (const auto& [id, trips] : tripped)
        for (const auto& [instances, set] : fc.setups)
            if (set->id == id) refuse.push_back(set);
    ReleaseSRWLockExclusive(&fc.lock);
    for (const auto& [id, trips] : tripped)
        logf(
            "d3d12 multiview: focus cull: the guard found an instanceCount past setup %u's visible instances in our "
            "culled commands (%u finalize(s) of ours since the last sample): their counts zeroed on the GPU (no focus "
            "draw of theirs ran long), the setup refused",
            id, trips);
    for (const auto& set : refuse) {
        if (!set->refused.load()) fc.guardRefused.fetch_add(1, std::memory_order_relaxed);
        cull_refuse(set, "the guard found an instanceCount in our culled commands past its visible instances");
    }
}
// Each second: what focus culling did, and its last sample.
void cull_second() {
    if (!focusCullMode.load()) return;
    {  // the split (both modes): stereo draws and ExecuteIndirects split, culled (stage 3), left to the eyes
        static uint64_t lastSplit[4] = {};
        const uint64_t nowSplit[4] = {splitDraws.load(), splitIndirect.load(), splitCulled.load(), splitBlocked.load()};
        uint64_t ds[4];
        for (int i = 0; i < 4; ++i) ds[i] = nowSplit[i] - lastSplit[i], lastSplit[i] = nowSplit[i];
        static uint64_t lastLeft[kLefts] = {}, lastViolations = 0;
        uint64_t dl[kLefts];
        for (int i = 0; i < kLefts; ++i) {
            const uint64_t v = cullDrawsLeft[i].load();
            dl[i] = v - lastLeft[i], lastLeft[i] = v;
        }
        const uint64_t violations = cullOrderViolations.load(), dv = violations - lastViolations;
        lastViolations = violations;
        static uint64_t lastMismatch = 0;
        const uint64_t mismatch = cullGeometryMismatch.load(), dm = mismatch - lastMismatch;
        lastMismatch = mismatch;
        // (every split ExecuteIndirect is drawn from ours or counted by why: "unaccounted" 0 when the split is whole)
        uint64_t sum = ds[2];
        std::string why;
        for (int i = 0; i < kLefts; ++i) {
            sum += dl[i];
            why += (i ? ", " : "") + std::to_string(dl[i]) + " " + kLeftNames[i];
        }
        // (left to the eyes, and drawn with the eye masks, each by cause)
        static uint64_t lastFlag = 0, lastNoTable = 0, lastBy[kMaskOffs] = {};
        const uint64_t flag = splitBlockedFlag.load(), noTable = splitBlockedNoTable.load();
        std::string masks;
        uint64_t masksAll = 0;
        for (int i = 0; i < kMaskOffs; ++i) {
            const uint64_t v = splitEyeMasksBy[i].load(), d = v - lastBy[i];
            lastBy[i] = v;
            masksAll += d;
            masks += (i ? ", " : "") + std::to_string(d) + " " + kMaskOffNames[i];
        }
        char left[160];
        std::snprintf(left, sizeof(left), "%llu focus-flag twin not ready, %llu no mask table bound",
                      static_cast<unsigned long long>(flag - lastFlag),
                      static_cast<unsigned long long>(noTable - lastNoTable));
        lastFlag = flag;
        lastNoTable = noTable;
        logf(
            "d3d12 multiview: focus cull split %s: last second %llu stereo draws + %llu ExecuteIndirects split (eyes "
            "by the game's pipeline, focus views by its flag twin), %llu of those from our culled commands, %llu left "
            "to the eyes (%s), %llu with the focus views reading the eye masks (%s); flag twins %llu made, %llu "
            "refused; of the split ExecuteIndirects drawn from "
            "the game's commands: %s; %llu unaccounted; %llu order violation(s) at submission; %llu focus draw(s) "
            "from ours with another frame's focus geometry than their culling's",
            splitOff.load() ? "OFF" : "on", static_cast<unsigned long long>(ds[0]),
            static_cast<unsigned long long>(ds[1]), static_cast<unsigned long long>(ds[2]),
            static_cast<unsigned long long>(ds[3]), left, static_cast<unsigned long long>(masksAll), masks.c_str(),
            static_cast<unsigned long long>(flagTwinsMade.load()),
            static_cast<unsigned long long>(flagTwinsRefused.load()), why.c_str(),
            static_cast<unsigned long long>(ds[1] > sum ? ds[1] - sum : 0), static_cast<unsigned long long>(dv),
            static_cast<unsigned long long>(dm));
    }
    if (focusCullMode.load() != 1) return;
    static uint64_t last[10] = {};
    const uint64_t now[10] = {fc.dispatches.load(),     fc.dual.load(),      fc.finalizes.load(),
                              fc.barriers.load(),       fc.copies.load(),    fc.skipped.load(),
                              fc.fixedHits.load(),      fc.ringViews.load(), fc.eyesFrustums.load(),
                              fc.reflectedInline.load()};
    uint64_t d[10];
    for (int i = 0; i < 10; ++i) d[i] = now[i] - last[i], last[i] = now[i];
    std::string why;
    {
        std::lock_guard<std::mutex> lock(fc.whyLock);
        why = fc.lastWhy.empty() ? "none" : fc.lastWhy;
    }
    AcquireSRWLockShared(&fc.lock);
    const cull::Compare c = fc.last;
    const size_t setups = fc.setups.size();
    const uint64_t ours = fc.oursBytes;
    ReleaseSRWLockShared(&fc.lock);
    auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    logf(
        "d3d12 multiview: focus cull %s: last second %llu culling dispatches made again (%llu with two frustums), %llu "
        "finalize(s), %llu barriers and %llu copies mirrored, %llu skipped (last why: %s); setups %zu followed (%llu "
        "made, %llu not culled, %llu let go in all; ours %llu MB); pipelines %llu culling, %llu finalize; last "
        "sample: focus instances %llu of the eyes' %llu (%.1f%% culled), %u of %u commands at 0 where the eyes' "
        "aren't; our views %llu in fixed slots, %llu in ring slots; %llu dual cullings with the eyes' frustums (no "
        "focus geometry); %llu reflections read at a dispatch",
        fc.off.load() ? "OFF" : "on", u(d[0]), u(d[1]), u(d[2]), u(d[3]), u(d[4]), u(d[5]), why.c_str(), setups,
        u(fc.setupsMade.load()), u(fc.setupsRefused.load()), u(fc.setupsLetGo.load()), u(ours >> 20),
        u(fc.cullPipes.load()), u(fc.finalizePipes.load()), u(c.ourInstances), u(c.gameInstances),
        c.gameInstances ? 100.0 * (1.0 - double(c.ourInstances) / double(c.gameInstances)) : 0.0, c.culled, c.commands,
        u(d[6]), u(d[7]), u(d[8]), u(d[9]));
}

// The debug source: the room texture that got the most focus passes as a first render target last frame (the scene
// colour, in ACE: its opaque and transparent passes); this frame's tallies.
std::atomic<ID3D12Resource*> debugSource{nullptr};
SRWLOCK tallyLock = SRWLOCK_INIT;
std::atomic<uint64_t> debugSkipped[4] = {};  // not the source, multisampled, no geometry, not active / off
void finish_pass(List* l, ListState& s) {
    if (s.ghostPassDraws) ghost_pass_end(l, s);
    if (s.passFocusDraws && s.targetRoomsN) {
        AcquireSRWLockExclusive(&tallyLock);
        slice1Drawn.pass(reinterpret_cast<const void* const*>(s.targetRooms), s.targetRoomsN, s.passFocusDraws);
        ReleaseSRWLockExclusive(&tallyLock);
    }
    if (s.passFocusDraws && !prof::phase_no_deferred(s.profPhase)) {  // (the GPU profile's P1-P3: no focus AA)
        const uint64_t timed = prof_begin(l, s);
        role_copies(l, s);
        prof::end(l, timed, prof::kAaInputs);
    }
    if (!s.debugTarget || !s.passFocusDraws) return;
    ID3D12Resource* target = s.debugTarget;
    const uint32_t drawn = s.passFocusDraws;
    s.passFocusDraws = 0;
    AcquireSRWLockExclusive(&tallyLock);
    tallies[target] += drawn;
    ReleaseSRWLockExclusive(&tallyLock);
    if (!prof::phase_no_post(s.profPhase)) {  // (the GPU profile's P2/P3: no final pass made again to read it)
        const uint64_t timed = prof_begin(l, s);
        scene_copy(l, s, target);  // (the post chain off: the scene colour's slice 1 kept for the final pass)
        prof::end(l, timed, prof::kSceneCopy);
    }
    if (!(opts.debugImage || post_fallback()) || !is_active()) {
        debugSkipped[kSkipOff].fetch_add(1);
        return;
    }
    ID3D12Resource* source = debugSource.load();
    if (source && source != target) {
        debugSkipped[kSkipNotSource].fetch_add(1);
        return;
    }
    Room room;
    Geometry g;
    if (!room_of(target, &room) || (room.samples > 1 && is_typeless(readable(room.format)))) {
        debugSkipped[kSkipMsaa].fetch_add(1);  // (a multisampled target is resolved: only a typeless one can't be)
        return;
    }
    if (!geometry_now(g)) {
        debugSkipped[kSkipGeometry].fetch_add(1);
        return;
    }
    debug_copy(l, target, room, s.debugState, s.focusSlot);
    bump(kDebugPassesEnded);
}

}  // namespace impl
}  // namespace simqvfr::mv12
