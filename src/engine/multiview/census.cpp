// The census: draws and passes that get no focus pass, by pipeline and by their tables; the compute and state hooks
// that feed it.
#include "engine/multiview/census.h"
#include "engine/multiview/msaa_vectors_log.h"
#include "engine/multiview/mask_producers.h"
#include "engine/multiview/msaa_vectors.h"
#include "engine/multiview/dispatch_probe.h"
#include "engine/multiview/live_specks.h"
#include "engine/multiview/tile_wipe.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/mask_scaled.h"
#include "engine/multiview/live_gpu_time.h"
#include "engine/multiview/sky_eye.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- the census: draws in a stereo pass that get no focus pass, by pipeline (options.census) ----
SRWLOCK censusLock = SRWLOCK_INIT;

void note_no_twin(ID3D12PipelineState* pso, PipeKind kind, uint32_t instances /* UINT32_MAX: indirect */) {
    switch (kind) {
        case kPipeNotStereo:
        case kPipeNotCopied:
            bump(kNoTwinNotStereoVs);
            break;
        case kPipeRootRefused:
            bump(kNoTwinRootRefused);
            break;
        case kPipeNeverSeen:
            bump(kNoTwinNeverSeen);
            break;
        case kPipeTwin:
            bump(kNoTwinPending);
            break;
        case kPipeTwinRefused:
            bump(kNoTwinRefused);
            break;
    }
    if (!opts.census || !pso) return;
    AcquireSRWLockExclusive(&censusLock);
    CensusEntry& e = census[pso];
    e.kind = kind;
    if (instances == UINT32_MAX) {
        ++e.indirect;
    } else {
        ++e.draws;
        e.instancesMin = std::min(e.instancesMin, instances);
        e.instancesMax = std::max(e.instancesMax, instances);
    }
    ReleaseSRWLockExclusive(&censusLock);
}

const char* kind_name(PipeKind k) {
    switch (k) {
        case kPipeNeverSeen:
            return "never seen made";
        case kPipeNotStereo:
            return "not a stereo vertex shader";
        case kPipeRootRefused:
            return "root signature without our parameter";
        case kPipeTwin:
            return "twin not made yet";
        case kPipeTwinRefused:
            return "twin refused";
        case kPipeNotCopied:
            return "desc not copied (an unknown subobject or other stages)";
    }
    return "?";
}

std::string pipeline_name(ID3D12PipelineState* p) {
    wchar_t name[96] = {};
    UINT size = sizeof(name) - sizeof(wchar_t);
    if (FAILED(p->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name))) return "unnamed";
    std::string out;
    for (const wchar_t* c = name; *c; ++c) out += *c < 128 ? static_cast<char>(*c) : '?';
    return out.empty() ? "unnamed" : out;
}

void census_log() {
    std::vector<std::pair<ID3D12PipelineState*, CensusEntry>> rows;
    AcquireSRWLockExclusive(&censusLock);
    rows.assign(census.begin(), census.end());
    census.clear();
    ReleaseSRWLockExclusive(&censusLock);
    if (rows.empty()) return;
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.second.draws + a.second.indirect > b.second.draws + b.second.indirect;
    });
    const size_t shown = std::min<size_t>(rows.size(), 12);
    for (size_t i = 0; i < shown; ++i) {
        const CensusEntry& e = rows[i].second;
        // (a pipeline of the last second: the game keeps those it draws with alive, so its name is still there)
        logf(
            "d3d12 multiview: census: pipeline %p '%s': %llu draw(s) (instances %u-%u) + %llu indirect in stereo "
            "passes, no focus "
            "pass: %s",
            static_cast<void*>(rows[i].first), pipeline_name(rows[i].first).c_str(),
            static_cast<unsigned long long>(e.draws), e.draws ? e.instancesMin : 0, e.instancesMax,
            static_cast<unsigned long long>(e.indirect), kind_name(e.kind));
    }
    if (rows.size() > shown) logf("d3d12 multiview: census: and %zu more pipeline(s)", rows.size() - shown);
}
SRWLOCK roomCensusLock = SRWLOCK_INIT;

void note_room_draw(const ListState& s, uint32_t instances) {
    AcquireSRWLockExclusive(&roomCensusLock);
    RoomDrawEntry& e = roomCensus[s.gamePso];
    ++e.draws;
    if (instances != UINT32_MAX) {
        e.instancesMin = std::min(e.instancesMin, instances);
        e.instancesMax = std::max(e.instancesMax, instances);
    }
    e.vpCount = s.vpCount;
    e.vp0 = s.vp0;
    e.format = s.roomFormat;
    e.rts = s.roomRts;
    e.depth = s.roomDepth;
    ReleaseSRWLockExclusive(&roomCensusLock);
}

}  // namespace impl
bool room_census_first(RoomCensusRow& out) {
    AcquireSRWLockShared(&roomCensusLock);
    bool found = false;
    for (const auto& [p, e] : roomCensus)
        if (!found || e.draws > out.draws) {
            out = {e.draws, e.vpCount, e.rts};
            found = true;
        }
    ReleaseSRWLockShared(&roomCensusLock);
    return found;
}

namespace impl {


void room_census_log() {
    std::vector<std::pair<ID3D12PipelineState*, RoomDrawEntry>> rows;
    AcquireSRWLockExclusive(&roomCensusLock);
    rows.assign(roomCensus.begin(), roomCensus.end());
    roomCensus.clear();
    ReleaseSRWLockExclusive(&roomCensusLock);
    if (rows.empty()) return;
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.draws > b.second.draws; });
    Geometry g;
    const bool known = geometry_now(g);
    const size_t shown = std::min<size_t>(rows.size(), 16);
    for (size_t i = 0; i < shown; ++i) {
        const RoomDrawEntry& e = rows[i].second;
        std::pair<uint64_t, uint64_t> h{};
        AcquireSRWLockShared(&vsHashLock);
        if (const auto it = vsHashes.find(rows[i].first); it != vsHashes.end()) h = it->second;
        ReleaseSRWLockShared(&vsHashLock);
        const char* scope = "other";
        if (known && e.vpCount == 1 && e.vp0.Width >= 2.0f * g.eyeW - 1)
            scope = "the whole atlas";
        else if (known && e.vpCount == 1 && std::fabs(e.vp0.Width - g.eyeW) < 1.0f)
            scope = e.vp0.TopLeftX < 1.0f ? "the left eye" : "the right eye";
        else if (known && e.vpCount == 1 && e.vp0.Width < g.eyeW)
            scope = "part of an eye";
        logf(
            "d3d12 multiview: room census: pipeline %p vs %016llx ps %016llx: %llu draw(s) (instances %u-%u) into %u "
            "room colour target(s)%s fmt %d, %u viewport(s), the first %.0f,%.0f %.0fx%.0f (%s): no focus pass",
            static_cast<void*>(rows[i].first), static_cast<unsigned long long>(h.first),
            static_cast<unsigned long long>(h.second), static_cast<unsigned long long>(e.draws),
            e.instancesMin == UINT32_MAX ? 0 : e.instancesMin, e.instancesMax, e.rts, e.depth ? " + room depth" : "",
            static_cast<int>(e.format), e.vpCount, e.vp0.TopLeftX, e.vp0.TopLeftY, e.vp0.Width, e.vp0.Height, scope);
    }
    if (rows.size() > shown) logf("d3d12 multiview: room census: and %zu more pipeline(s)", rows.size() - shown);
}

// ---- the table census (opts.census): passes that touch room textures outside a stereo pass, by their tables ----
double censusBudgetMs = 0.5;
std::atomic<uint64_t> censusFrame{0};   // the sample frame's number (0: none)
std::atomic<uint64_t> censusSample{0};  // each sample frame's own number (the per-thread repeat caches restart)
std::atomic<bool> censusSpent{false};   // the sample frame's budget used up
std::atomic<uint64_t> censusTicks{0};
std::atomic<uint32_t> censusScanned{0}, censusSkipped{0}, censusRepeats{0};
SRWLOCK censusSeenLock = SRWLOCK_INIT;
// The same pair as one of this thread's last calls (a pass's draws mostly are): counted, no lock, no clock.
bool census_repeat(const void* pso, const void* root) {
    thread_local uint64_t last[4] = {};  // (a few: wrapped lists, e.g. a debug layer's, alternate two pairs)
    thread_local uint32_t next = 0;
    thread_local uint64_t sample = 0;  // (each sample frame starts the cache afresh)
    const uint64_t now = censusSample.load(std::memory_order_relaxed);
    if (sample != now) {
        sample = now;
        std::memset(last, 0, sizeof(last));
    }
    const uint64_t key = reinterpret_cast<uint64_t>(pso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(root);
    for (const uint64_t k : last)
        if (k == key) {
            censusRepeats.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    last[next++ & 3] = key;
    return false;
}
SRWLOCK passCensusLock = SRWLOCK_INIT;

PassEntry scan_tables(ID3D12RootSignature* root, const UINT64* tables) {
    PassEntry e;
    const std::shared_ptr<const RootShape> shape = root ? shape_of(root) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape || !step) return e;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& t = shape->params[i];
        if (!t.table || t.sampler || !tables[i]) continue;
        if (t.unbounded) ++e.unbounded;
        for (uint32_t k = 0; k < t.count; ++k) {
            if (!(t.used >> k & 1)) continue;
            DescRecord d;
            if (!census_descriptor(tables[i] + static_cast<UINT64>(k) * step, d)) {
                ++e.unknown;
                continue;
            }
            if (d.kind == 3) continue;  // (a CBV)
            const bool room = room_of(d.resource);
            if (d.kind == 1) {
                ++(room ? e.roomSrv : e.otherSrv);
            } else if (room) {
                ++e.roomUav;
            } else {
                ++e.otherUav;
                if (static_cast<uint64_t>(d.w) * d.h > static_cast<uint64_t>(e.otherUavW) * e.otherUavH) {
                    e.otherUavW = d.w;
                    e.otherUavH = d.h;
                    e.otherUavFormat = static_cast<uint32_t>(d.format);
                }
            }
        }
    }
    return e;
}

void note_pass(ID3D12PipelineState* pso, const PassEntry& one, bool dispatch, const UINT (&groups)[3]) {
    if (!one.roomSrv && !one.roomUav && !one.roomRts && !one.roomDepth) return;  // (touches no room texture)
    AcquireSRWLockExclusive(&passCensusLock);
    PassEntry& e = passCensus[pso];
    ++(dispatch ? e.dispatches : e.draws);
    e.roomSrv = std::max(e.roomSrv, one.roomSrv);
    e.roomUav = std::max(e.roomUav, one.roomUav);
    e.otherSrv = std::max(e.otherSrv, one.otherSrv);
    e.otherUav = std::max(e.otherUav, one.otherUav);
    e.unknown = std::max(e.unknown, one.unknown);
    e.unbounded = std::max(e.unbounded, one.unbounded);
    e.roomRts = std::max(e.roomRts, one.roomRts);
    e.otherRts = std::max(e.otherRts, one.otherRts);
    e.roomDepth |= one.roomDepth;
    if (static_cast<uint64_t>(one.otherUavW) * one.otherUavH >= static_cast<uint64_t>(e.otherUavW) * e.otherUavH) {
        e.otherUavW = one.otherUavW;
        e.otherUavH = one.otherUavH;
        e.otherUavFormat = one.otherUavFormat;
    }
    if (dispatch) std::memcpy(e.groups, groups, sizeof(e.groups));
    ReleaseSRWLockExclusive(&passCensusLock);
}

void table_census_log() {
    std::vector<std::pair<ID3D12PipelineState*, PassEntry>> rows;
    AcquireSRWLockExclusive(&passCensusLock);
    rows.assign(passCensus.begin(), passCensus.end());
    passCensus.clear();
    ReleaseSRWLockExclusive(&passCensusLock);
    if (!rows.empty()) {
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.second.draws + a.second.dispatches > b.second.draws + b.second.dispatches;
        });
        const size_t shown = std::min<size_t>(rows.size(), 24);
        for (size_t i = 0; i < shown; ++i) {
            const PassEntry& e = rows[i].second;
            std::pair<uint64_t, uint64_t> h{};
            AcquireSRWLockShared(&vsHashLock);
            if (const auto it = vsHashes.find(rows[i].first); it != vsHashes.end()) h = it->second;
            ReleaseSRWLockShared(&vsHashLock);
            const bool writesRoom = e.roomUav || e.roomRts || e.roomDepth;
            const char* reading =
                e.otherUav || (e.otherRts && !e.dispatches) ? "writes a non-room output: never doubled"
                : !writesRoom                               ? "reads a room texture, writes none"
                : !e.roomSrv && e.unbounded ? "room out, its room reads may be bindless (none in its tables)"
                                            : "room in, room out: doubled on slice 1 (option A)";
            logf(
                "d3d12 multiview: table census: pipeline %p %016llx %016llx: %llu draw(s), %llu dispatch(es) (last "
                "%ux%ux%u groups); tables: room SRV %u, room UAV %u, other SRV %u, other UAV %u (largest %ux%u fmt "
                "%u), "
                "not recorded %u, unbounded %u; targets: room colour %u%s, other %u -> %s",
                static_cast<void*>(rows[i].first), static_cast<unsigned long long>(h.first),
                static_cast<unsigned long long>(h.second), static_cast<unsigned long long>(e.draws),
                static_cast<unsigned long long>(e.dispatches), e.groups[0], e.groups[1], e.groups[2], e.roomSrv,
                e.roomUav, e.otherSrv, e.otherUav, e.otherUavW, e.otherUavH, e.otherUavFormat, e.unknown, e.unbounded,
                e.roomRts, e.roomDepth ? " + depth" : "", e.otherRts, reading);
        }
        if (rows.size() > shown) logf("d3d12 multiview: table census: and %zu more pipeline(s)", rows.size() - shown);
    }
    logf("d3d12 multiview: table census: %llu descriptors followed through copies, %llu in copies too big to follow",
         static_cast<unsigned long long>(descCopied.exchange(0)),
         static_cast<unsigned long long>(descUntracked.exchange(0)));
}
SRWLOCK copyCensusLock = SRWLOCK_INIT;
// A dispatch of the packing pass: its constant buffer's root CBV (by the shader's binding) taken for this frame; one
// that isn't a root CBV, or not set, is refused (logged once).
void packing_capture(const ListState& s) {
    const std::shared_ptr<const PackingPass> pp = packing_of(s.gamePso);
    if (!pp) return;
    const char* why = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    if (!shape) {
        why = "its root signature's shape isn't known";
    } else {
        int param = -1;
        for (size_t i = 0; i < shape->params.size() && i < 64; ++i)
            if (shape->params[i].rootCbv && shape->params[i].cbvReg == pp->enc.cbReg &&
                shape->params[i].cbvSpace == pp->enc.cbSpace)
                param = static_cast<int>(i);
        if (param < 0)
            why = "its constant buffer isn't a root CBV of its root signature";
        else if (s.computeKind[param] != 3 || !s.computeVa[param])
            why = "its root CBV isn't set";
        else
            va = s.computeVa[param];
    }
    if (why) {
        if (say(kSayFocusAaCamera, 4))
            logf("d3d12 multiview: focus aa: the packing pass's dispatch (pipeline %p) not taken: %s", s.gamePso, why);
        return;
    }
    const uint64_t now = frames.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(packingCapture.lock);
    if (packingCapture.frame != now || packingCapture.pso != s.gamePso) packingCapture.n = 0;
    packingCapture.frame = now;
    packingCapture.pso = s.gamePso;
    if (packingCapture.n < 2) packingCapture.va[packingCapture.n] = va;
    ++packingCapture.n;
}
void STDMETHODCALLTYPE dispatchHook(List* l, UINT x, UINT y, UINT z) {
    HookClock clock(kHookLists);
    if (ownCalls || passing) return dispatchOriginal(l, x, y, z);
    grp_flush(l, kGrpDispatch);
    ei_cut(state_of(l), kEiCutWrite);
    if (opts.census) {
        const ListState& s = state_of(l);
        const UINT groups[3] = {x, y, z};
        if (census_sampling() && !census_repeat(s.gamePso, s.computeRoot)) {  // (the lookup counts in the budget)
            const int64_t t0 = ticks();
            if (census_take(s.gamePso, s.computeRoot)) {
                note_pass(s.gamePso, scan_tables(s.computeRoot, s.computeTables), true, groups);
                censusScanned.fetch_add(1, std::memory_order_relaxed);
            }
            census_spend(t0);
        } else if (censusSpent.load(std::memory_order_relaxed) &&
                   censusFrame.load(std::memory_order_relaxed) == frames.load(std::memory_order_relaxed)) {
            censusSkipped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ListState& s = state_of(l);
    if (liveGpuTimeOn.load(std::memory_order_relaxed)) lg_list_open(l, s.recordGen);  // (live gpu time: from here)
    if (dprobeArmed.load(std::memory_order_relaxed)) dprobe_before(l, s);  // (a mod's dispatch probes: a round open)
    {
        Passing p;  // (a wrapping layer's own hook below ours passes it through)
        UINT lx = x, ly = y;  // (live eyes: an eye's dispatch cut to the region, with its constants)
        live_dispatch_groups(s, lx, ly);
        // (live gpu time: an eye dispatch cut to the region, or run by its twin, with the patches before it)
        const uint64_t twins0 = liveTwinDispatches.load(std::memory_order_relaxed);
        const uint32_t timed = lx != x || ly != y ? lg_begin(l) : 0;
        live_call(l, s, true, [&] {
            if (lx != x || ly != y || !mirror_scatter(l, s, lx, ly, z)) dispatchOriginal(l, lx, ly, z);
        });
        lg_end(l, timed, liveTwinDispatches.load(std::memory_order_relaxed) != twins0 ? kLgTwinDispatch : kLgCutDispatch);
        lg_call_done(l);
        dprobe_after(l, s, lx, ly, z);  // (only a dispatch dprobe_before took: else nothing)
        if (lx != x || ly != y) live_tile_wipe(l, s, x, y, lx, ly);  // ([experiment] ace_multiview_live_tile_wipe)
    }
    const UINT groups[3] = {x, y, z};
    if (aa_auto() && packingFound.load(std::memory_order_relaxed)) packing_capture(s);
    s.writesKnown = false;
    const PostOutcome posted = post_after(l, s, true, 0, 0, groups, [&](const PostPlan& plan) {
        dispatchOriginal(l, plan.groups[0], plan.groups[1], plan.groups[2]);
    });
    if (posted != PostOutcome::kDoubled) leave_out_shared(s);  // ([experiment] ace_multiview_leave_out: named, shared)
    live_unknown_dispatch(s, posted != PostOutcome::kNotPost, groups);  // (live eyes: a pass with no rule: held)
    if (liveCensusOn.load(std::memory_order_relaxed)) live_census_dispatch(s, posted != PostOutcome::kNotPost, groups);
    if (liveCensusOn.load(std::memory_order_relaxed) && posted != PostOutcome::kNotPost)
        census_samples_say(s, groups);     // (its reads and writes with their sample counts, once a shader)
    if (s.liveUavN) live_uav_clear(l, s);  // (live eyes: the rooms it wrote, cleared outside the region once)
    if (mvl_on()) mvl_resolve(l, s);       // ([experiment] ace_msaa_vectors_log: at a recognised resolve)
    if (mvv_on()) mvv_resolve(l, s);  // ([experiment] framegen_msaa_vectors: our rows and depth copy after it)
    msaa_again(l, s);  // (MSAA (b): the game's own resolve again for a focus view, when it is one)
    if (depthFillOwnList.load(std::memory_order_relaxed)) depth_fill_own_list(l, s);  // (MSAA: the fill in its writer)
    live_resolve_after(l, s);  // (live eyes: the game's MSAA resolve's output cleared outside the region)
    if (ghostProbeOn.load(std::memory_order_relaxed)) ghost_dispatch(l, s);     // (the probe: the resolve, the packing)
    if (!s.writesKnown) unknownWrites.fetch_add(1, std::memory_order_relaxed);  // (it may write a room unseen)
    hand_back_after(l, s);
    cull_after_dispatch(l, s, x, y, z);  // (focus culling: the game's culling again into ours)
    if (opts.screenMasks) ao_dispatch(l, s, x, y, z);  // (focus screen masks: a compute producer's dispatch named)
    if (mask_writers_on()) mask_writer_dispatch(l, s);
    if (opts.aaTrace) aa_trace_dispatch(l, s);  // (a traced or asked-for compute pass: its shader and arguments)
    fog_observe(l, s, true);
    if (skyGridsN.load(std::memory_order_relaxed)) sky_grid_dispatch(l, s, x, y);  // (a ray grid's rows copied)
    if (skyDerivedN.load(std::memory_order_relaxed)) sky_any_dispatch(l, s, x, y);  // (a pass over the grid's maps)
}
void STDMETHODCALLTYPE computeRootSigHook(List* l, ID3D12RootSignature* r) {
    HookClock clock(kHookLists);
    if (!ownCalls) {
        ListState& s = state_of(l);
        // (the same root signature set again keeps its bindings, D3D12's rule: so do our records of them)
        if (r != s.computeRoot) {
            s.computeRoot = r;
            std::memset(s.computeTables, 0, sizeof(s.computeTables));
            std::memset(s.computeKind, 0, sizeof(s.computeKind));
            std::memset(s.constSet, 0, sizeof(s.constSet));
            s.computeUavSet = 0;
        }
    }
    computeRootSigOriginal(l, r);
}
Const1Fn computeConst1Original;
ConstsFn computeConstsOriginal;
RootVaFn computeCbvOriginal, computeSrvOriginal, computeUavOriginal, gfxUavOriginal;
HeapsFn heapsOriginal;
RootVaFn gfxCbvOriginal;
void STDMETHODCALLTYPE heapsHook(List* l, UINT n, ID3D12DescriptorHeap* const* h) {
    grp_flush(l, kGrpHeaps);
    if (!ownCalls && h) {
        ListState& s = state_of(l);
        const UINT heapN = std::min<UINT>(n, 2);
        bool changed = heapN != s.heapN;
        for (UINT i = 0; i < heapN; ++i) changed = changed || s.heaps[i] != h[i];
        if (changed) ++s.heapGen;  // (the tables set before go stale: restore_compute / restore_after_ours skip them)
        s.heapN = heapN;
        for (UINT i = 0; i < s.heapN; ++i) s.heaps[i] = h[i];
        s.maskTable = 0;  // (focus screen masks: our table set again in the heap now set)
        s.maskHeapGpu = 0;
    }
    heapsOriginal(l, n, h);
}
// focus_aa's deferred redraw: graphics root constants and SRVs, the input assembler's state (hooked only while
// focus_aa's triggers run; their own time counted for the per-second line).
std::atomic<uint64_t> aaStateCalls{0}, aaStateTicks{0};
// One call in 64 timed and counted (x64): the clock itself costs more than the hooks it measures.
thread_local uint32_t aaStateN = 0;
int64_t clock_pair_cost() {  // (one pair of clock reads, measured once: taken out of each timed call)
    static const int64_t cost = [] {
        int64_t best = INT64_MAX;
        for (int i = 0; i < 64; ++i) {
            const int64_t a = ticks();
            best = std::min(best, ticks() - a);
        }
        return best;
    }();
    return cost;
}
Const1Fn gfxConst1Original;
ConstsFn gfxConstsOriginal;
RootVaFn gfxSrvOriginal;
TopologyFn topologyOriginal;
VbFn vbOriginal;
IbFn ibOriginal;
void STDMETHODCALLTYPE vbHook(List* l, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    if (n && start + n > 16) grp_flush(l, kGrpVbHigh);  // (a recorded draw drawn with the slots it was recorded with)
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        for (UINT i = 0; i < n && start + i < 16; ++i) {
            s.vbs[start + i] = v ? v[i] : D3D12_VERTEX_BUFFER_VIEW{};
            if (v)
                s.vbMask |= 1u << (start + i);
            else
                s.vbMask &= ~(1u << (start + i));
        }
        grp_vbs(s, start, n, v);
    }
    vbOriginal(l, start, n, v);
}
BlendFn blendOriginal;
StencilFn stencilOriginal;
PredicationFn predicationOriginal;
ViewMaskFn viewMaskOriginal;
ShadingRateFn shadingRateOriginal;
ShadingImageFn shadingImageOriginal;
void STDMETHODCALLTYPE shadingRateHook(ID3D12GraphicsCommandList5* l, D3D12_SHADING_RATE rate,
                                       const D3D12_SHADING_RATE_COMBINER* c) {
    grp_flush(l, kGrpRaster);
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        s.shadingRate = rate;
        s.combiners[0] = c ? c[0] : D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
        s.combiners[1] = c ? c[1] : D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
        s.shadingRateSet = true;
    }
    shadingRateOriginal(l, rate, c);
}
ClearUavFloatFn clearUavFloatOriginal;
ClearUavUintFn clearUavUintOriginal;
void STDMETHODCALLTYPE clearUavFloatHook(List* l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
                                         ID3D12Resource* r, const FLOAT v[4], UINT n, const D3D12_RECT* rects) {
    grp_flush(l, kGrpClear);
    if (!ownCalls && r) {
        const AaStateClock clock;
        note_any_write(state_of(l), r);
        cull_clear(state_of(l), r, "a UAV clear (ClearUnorderedAccessViewFloat)");
        if (mask_writers_on()) mask_writer_seen(l, state_of(l), r, "a UAV clear", nullptr, false);
        if (flags_uav_clear(l, r, kClearUavFloat, n, rects, [&] { clearUavFloatOriginal(l, g, c, r, v, 0, nullptr); }))
            return;
    }
    clearUavFloatOriginal(l, g, c, r, v, n, rects);
}
void STDMETHODCALLTYPE clearUavUintHook(List* l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
                                        ID3D12Resource* r, const UINT v[4], UINT n, const D3D12_RECT* rects) {
    grp_flush(l, kGrpClear);
    if (!ownCalls && r) {
        const AaStateClock clock;
        note_any_write(state_of(l), r);
        cull_clear(state_of(l), r, "a UAV clear (ClearUnorderedAccessViewUint)");
        if (mask_writers_on()) mask_writer_seen(l, state_of(l), r, "a UAV clear", nullptr, false);
        if (flags_uav_clear(l, r, kClearUavUint, n, rects, [&] { clearUavUintOriginal(l, g, c, r, v, 0, nullptr); }))
            return;
    }
    clearUavUintOriginal(l, g, c, r, v, n, rects);
}
// The graphics state the deferred redraw needs, hooked as one set: at instance creation with focus_aa's triggers,
// or by the tests around their checks (aa_state_hooks(false) puts every slot back: the shipping set without them).
void** aaListVtable = nullptr;
void** aaList1Vtable = nullptr;
void** aaList2Vtable = nullptr;
void** aaList5Vtable = nullptr;
void** grpList3Vtable = nullptr;  // (focus groups' flush hooks: the later list interfaces, when the runtime has them)
void** grpList4Vtable = nullptr;
void** grpList6Vtable = nullptr;
void** grpList8Vtable = nullptr;
void** grpList9Vtable = nullptr;
void** grpList10Vtable = nullptr;
bool aaStateHooked = false;
bool groupHooksIn = false;  // focus groups' own flush hooks in (a refusal turns groups off, nothing else)
// EndRenderPass hooked (or no List4 to hook): refused, a list's render pass is never seen to end (s.renderPass stays
// set, our work after it refused as inside one) and focus groups stay off (render_pass_hooks).
bool endPassIn = true;
void** endPassVtable = nullptr;
WriteImmediateFn writeImmediateOriginal;
void STDMETHODCALLTYPE writeImmediateHook(ID3D12GraphicsCommandList2* l, UINT n,
                                          const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* p,
                                          const D3D12_WRITEBUFFERIMMEDIATE_MODE* m) {
    grp_flush(l, kGrpImmediate);
    if (!ownCalls && p) {
        ListState& s = state_of(l);
        for (UINT i = 0; i < n; ++i) cull_immediate(s, p[i].Dest);
    }
    writeImmediateOriginal(l, n, p, m);
}
SoFn soOriginal;
void STDMETHODCALLTYPE soHook(List* l, UINT start, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* v) {
    if (!ownCalls && opts.focusTextures) {
        ListState& s = state_of(l);
        if (s.grp.draws) group_flush(l, s, kGrpRaster);
        for (UINT i = 0; i < n && start + i < 4; ++i) {
            const uint8_t bit = static_cast<uint8_t>(1u << (start + i));
            s.grp.soMask = v && v[i].BufferLocation ? s.grp.soMask | bit : s.grp.soMask & ~bit;
        }
    }
    soOriginal(l, start, n, v);
}

}  // namespace impl
}  // namespace simqvfr::mv12
