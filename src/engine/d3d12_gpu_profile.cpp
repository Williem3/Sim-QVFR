// The D3D12 multi-view service's GPU profile (d3d12_gpu_profile.h).
#include "d3d12_gpu_profile.h"

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "d3d12_multiview.h"
#include "log.h"

namespace simqvfr::mv12::prof {
namespace {

using Microsoft::WRL::ComPtr;

// 16 frames' slots: a slot is written in frame F, resolved at F+3 and read at F+6 (our fence passed), then free until
// F+16. A value resolved before its list ran is the query's earlier use: older than the marker our list wrote after the
// slot's previous resolve (every valid pair of the slot ran after it), so it is read as stale. Every query is
// performed once at the start (a resolve of one never performed is an error to D3D12's debug layer).
constexpr uint32_t kSlots = 16, kPerSlot = 4096, kStatsPerSlot = 512;
constexpr uint32_t kMarkers = kSlots * kPerSlot;      // a slot's marker (after its resolve), then the start's
constexpr uint32_t kQueries = kMarkers + kSlots + 1;  // the timestamp heap and its readback
constexpr uint32_t kResolveLag = 3, kReadLag = 6;
constexpr double kStaleMs = 50, kMostMs = 200;

struct Meta {
    std::atomic<uint32_t> gen{0};
    std::atomic<uint8_t> section{kNoSection};
};
Meta meta[kSlots * kPerSlot / 2];
std::atomic<uint32_t> statsMeta[kSlots * kStatsPerSlot];  // the frame (gen) a statistics query was ended in
std::atomic<uint32_t> used[kSlots], statsUsed[kSlots];
std::atomic<uint32_t> resolvedAt[kSlots];  // the frame (gen) each slot was last resolved for: an end after it is late
std::atomic<bool> running{false}, statsOn{false};
std::atomic<uint32_t> curGen{0};
std::atomic<uint8_t> curPhase{kP0};
std::atomic<ID3D12QueryHeap*> heapRaw{nullptr}, statsHeapRaw{nullptr};
std::atomic<uint64_t> fullN{0}, droppedEndsN{0};

struct StatSums {
    double vs = 0, iaPrims = 0, cIn = 0, cOut = 0, ps = 0;
    uint32_t slots = 0;
};

struct State {
    std::mutex lock;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12QueryHeap> heap, statsHeap;
    ComPtr<ID3D12Resource> readback, statsReadback;
    const uint64_t* ts = nullptr;
    const D3D12_QUERY_DATA_PIPELINE_STATISTICS* st = nullptr;
    ComPtr<ID3D12CommandAllocator> alloc[kSlots];
    uint64_t allocValue[kSlots] = {};
    uint64_t fenceNext = 0, resolvedValue[kSlots] = {};
    uint64_t prevMarker[kSlots] = {};  // the marker of the slot's last resolve read (0: the start's)
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    double msPerTick = 0;
    Config cfg;
    PhaseCycle cycle;
    uint32_t resolvedGen[kSlots] = {}, resolvedN[kSlots] = {}, resolvedStatsN[kSlots] = {};
    int32_t slotIndex[kSlots] = {};  // the cycle's phase slot the frame was measured in (-1: not measured)
    uint8_t slotPhase[kSlots] = {};
    uint64_t floorTicks = 0;
    // The second being summed, and the phases.
    Sums second;
    StatSums secondStats;
    uint64_t secondFrames = 0, secondStart = 0, lastNow = 0;
    Extras secondExtras;
    std::vector<PhaseAgg> byIndex;  // cycles x kPhases
    Counts counts;
};
State st;

const char* one_of(bool b, const char* yes, const char* no) {
    return b ? yes : no;
}

void release_all() {  // (under st.lock)
    running.store(false, std::memory_order_release);
    heapRaw.store(nullptr);
    statsHeapRaw.store(nullptr);
    if (st.readback) st.readback->Unmap(0, nullptr);
    if (st.statsReadback) st.statsReadback->Unmap(0, nullptr);
    st.ts = nullptr;
    st.st = nullptr;
    st.list.Reset();
    for (auto& a : st.alloc) a.Reset();
    st.fence.Reset();
    st.heap.Reset();
    st.statsHeap.Reset();
    st.readback.Reset();
    st.statsReadback.Reset();
    st.queue.Reset();
    st.device.Reset();
}

bool refuse(const char* why) {  // (under st.lock)
    release_all();
    logf("d3d12 multiview: gpu profile: off: %s", why);
    return false;
}

ComPtr<ID3D12Resource> readback_buffer(ID3D12Device* d, uint64_t bytes) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> r;
    if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}

// Frame `gen`'s slot resolved into the readbacks by our list (after the lists submitted so far on the queue); false
// when the slot's allocator is still in flight (counted late: never a wait).
bool resolve(uint32_t gen) {  // (under st.lock)
    const uint32_t s = gen % kSlots;
    if (st.fence->GetCompletedValue() < st.allocValue[s]) return false;  // (its last resolve still in flight)
    const uint32_t n = std::min(used[s].load(), kPerSlot) & ~1u;
    const uint32_t m = statsOn.load() ? std::min(statsUsed[s].load(), kStatsPerSlot) : 0;
    OwnScope own;  // (our list: the service's hooks pass it through)
    if (FAILED(st.alloc[s]->Reset()) || FAILED(st.list->Reset(st.alloc[s].Get(), nullptr))) return false;
    if (n)
        st.list->ResolveQueryData(st.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, s * kPerSlot, n, st.readback.Get(),
                                  uint64_t(s) * kPerSlot * sizeof(uint64_t));
    if (m)
        st.list->ResolveQueryData(st.statsHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, s * kStatsPerSlot, m,
                                  st.statsReadback.Get(),
                                  uint64_t(s) * kStatsPerSlot * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
    st.list->EndQuery(st.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, kMarkers + s);  // (after the resolve: the floor)
    st.list->ResolveQueryData(st.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, kMarkers + s, 1, st.readback.Get(),
                              uint64_t(kMarkers + s) * sizeof(uint64_t));
    if (FAILED(st.list->Close())) return false;
    ID3D12CommandList* lists[] = {st.list.Get()};
    st.queue->ExecuteCommandLists(1, lists);
    const uint64_t value = ++st.fenceNext;
    st.queue->Signal(st.fence.Get(), value);
    st.allocValue[s] = value;
    st.resolvedValue[s] = value;
    st.resolvedGen[s] = gen;
    resolvedAt[s].store(gen, std::memory_order_release);
    st.resolvedN[s] = n;
    st.resolvedStatsN[s] = m;
    return true;
}

// Frame `gen`'s slot read (its resolve done): its pairs summed by section.
bool read(uint32_t gen) {  // (under st.lock)
    const uint32_t s = gen % kSlots;
    if (st.resolvedGen[s] != gen || st.fence->GetCompletedValue() < st.resolvedValue[s]) return false;
    const uint64_t floor = std::max(st.floorTicks, st.prevMarker[s] ? st.prevMarker[s] : st.ts[kMarkers + kSlots]);
    Sums one;
    one.slots = 1;
    uint64_t first = UINT64_MAX, last = 0, newest = 0;
    for (uint32_t i = 0; i + 1 < st.resolvedN[s]; i += 2) {
        const uint32_t idx = s * kPerSlot + i;
        const Meta& m = meta[idx / 2];
        if (m.gen.load(std::memory_order_acquire) != gen) continue;
        const uint8_t sec = m.section.load(std::memory_order_acquire);
        if (sec >= kSections) continue;
        const uint64_t b = st.ts[idx], e = st.ts[idx + 1];
        double ms = 0;
        if (!pair_ms(b, e, st.msPerTick, floor, kMostMs, ms)) {
            ++st.counts.stale;
            continue;
        }
        one.ms[sec] += ms;
        ++one.n[sec];
        ++st.counts.pairsRead;
        newest = std::max(newest, e);
        if (sec == kGameLists) first = std::min(first, b), last = std::max(last, e);
    }
    if (last > first) one.spanMs = (last - first) * st.msPerTick;
    const uint64_t window = static_cast<uint64_t>(kStaleMs / st.msPerTick);
    if (newest > window) st.floorTicks = std::max(st.floorTicks, newest - window);
    st.prevMarker[s] = st.ts[kMarkers + s];
    st.second.add(one);
    for (uint32_t k = 0; k < kSections; ++k) st.counts.sectionMs[k] += one.ms[k], st.counts.sectionN[k] += one.n[k];
    const int32_t at = st.slotIndex[s];
    if (at >= 0 && at < static_cast<int32_t>(st.byIndex.size())) st.byIndex[at].gpu.add(one);
    if (st.st) {
        StatSums x;
        for (uint32_t j = 0; j < st.resolvedStatsN[s]; ++j) {
            const uint32_t idx = s * kStatsPerSlot + j;
            if (statsMeta[idx].load(std::memory_order_acquire) != gen) continue;
            const D3D12_QUERY_DATA_PIPELINE_STATISTICS& q = st.st[idx];
            x.vs += static_cast<double>(q.VSInvocations);
            x.iaPrims += static_cast<double>(q.IAPrimitives);
            x.cIn += static_cast<double>(q.CInvocations);
            x.cOut += static_cast<double>(q.CPrimitives);
            x.ps += static_cast<double>(q.PSInvocations);
            ++st.counts.statsRead;
        }
        st.secondStats.vs += x.vs, st.secondStats.iaPrims += x.iaPrims, st.secondStats.cIn += x.cIn;
        st.secondStats.cOut += x.cOut, st.secondStats.ps += x.ps;
        ++st.secondStats.slots;
    }
    ++st.counts.slotsRead;
    return true;
}

std::string sections_text(const Sums& g) {
    char t[1400];
    auto c = [&](Section s) { return static_cast<unsigned long long>(g.slots ? g.n[s] / g.slots : 0); };
    // (deferred: upscale = copy in + vectors + evaluate + hand back, and the barriers between them)
    std::snprintf(t, sizeof(t),
                  "GPU busy %.2f (game lists %.2f + deferred list %.2f; game lists' span %.2f); deferred: prep %.2f, "
                  "upscale %.2f (copy in %.2f, vectors %.2f, evaluate %.2f (%llu), hand back %.2f), tail %.2f, final "
                  "%.2f, publish %.2f; in the game's lists: final %.2f, post %.2f (%llu), per eye %.2f (%llu), mask "
                  "producers %.2f (%llu, eye and focus in one draw), mask plain %.2f (%llu, focus only), EI copies "
                  "%.2f (%llu), slice copies %.2f (%llu), scene copies %.2f (%llu), AA copies %.2f (%llu)",
                  g.busy(), g.per(kGameLists), g.per(kDeferredList), g.span(), g.per(kDeferredPrep), g.per(kUpscale),
                  g.per(kAaCopyIn), g.per(kAaVectors), g.per(kAaEvaluate), c(kAaEvaluate), g.per(kAaHandBack),
                  g.per(kTailDeferred), g.per(kFinalDeferred), g.per(kFinalPublish), g.per(kFinalInList), g.per(kPost),
                  c(kPost), g.per(kPerEye), c(kPerEye), g.per(kMaskProducer), c(kMaskProducer), g.per(kMaskPlain),
                  c(kMaskPlain), g.per(kArgCopy), c(kArgCopy), g.per(kSliceCopy), c(kSliceCopy), g.per(kSceneCopy),
                  c(kSceneCopy), g.per(kAaInputs), c(kAaInputs));
    return t;
}

void second_log(const Extras& e, uint64_t now, uint32_t phaseNow) {  // (under st.lock)
    if (!st.secondStart) {
        st.secondStart = now;
        st.secondExtras = e;
        return;
    }
    if (now - st.secondStart < 1000) return;
    const double secs = (now - st.secondStart) / 1000.0, frames = static_cast<double>(st.secondFrames);
    auto per = [&](uint64_t a, uint64_t b) { return frames > 0 ? (a - b) / frames : 0.0; };
    std::string stats;
    if (statsOn.load() && st.secondStats.slots) {
        const double k = 1e6 * st.secondStats.slots;
        char t[256];
        std::snprintf(t, sizeof(t),
                      "; pipeline statistics a frame (M): VS %.2f, IA primitives %.2f, clipper in %.2f, out %.2f "
                      "(%.1f%% culled or clipped away), PS %.2f",
                      st.secondStats.vs / k, st.secondStats.iaPrims / k, st.secondStats.cIn / k,
                      st.secondStats.cOut / k,
                      st.secondStats.cIn > 0 ? 100.0 * (1.0 - st.secondStats.cOut / st.secondStats.cIn) : 0.0,
                      st.secondStats.ps / k);
        stats = t;
    }
    if (st.second.slots) {
        logf(
            "d3d12 multiview: gpu profile: %s, %.1f fps, %u frame(s) read (%llu late, %llu stale, %llu full, %llu "
            "ends dropped so far): ms a frame: %s; doubled a frame: %.0f draws + %.0f ExecuteIndirect, per-eye %.0f%s",
            phase_name(phaseNow), frames / secs, st.second.slots, static_cast<unsigned long long>(st.counts.late),
            static_cast<unsigned long long>(st.counts.stale), static_cast<unsigned long long>(fullN.load()),
            static_cast<unsigned long long>(droppedEndsN.load()), sections_text(st.second).c_str(),
            per(e.doubled, st.secondExtras.doubled), per(e.doubledIndirect, st.secondExtras.doubledIndirect),
            per(e.perEye, st.secondExtras.perEye), stats.c_str());
        ++st.counts.lines;
    }
    st.second = Sums{};
    st.secondStats = StatSums{};
    st.secondFrames = 0;
    st.secondStart = now;
    st.secondExtras = e;
}

void phase_log(const PhaseCycle::Step& s, int32_t was) {  // (under st.lock)
    const int32_t total = static_cast<int32_t>(st.byIndex.size());
    std::string measured = "nothing measured before";
    if (was >= 0 && was < total) {
        const PhaseAgg& a = st.byIndex[was];
        char t[1700];
        std::snprintf(t, sizeof(t), "%s, cycle %d, measured %.1f s: %.1f fps, ms a frame: %s",
                      phase_name(st.cycle.order[was % st.cycle.phases]), was / st.cycle.phases + 1, a.ms / 1000.0,
                      a.fps(), sections_text(a.gpu).c_str());
        measured = t;
    }
    ++st.counts.switches;
    if (!s.done) {
        logf(
            "d3d12 multiview: gpu profile: phase %s begins (cycle %u of %u, %llu s; the first %llu s not measured); %s",
            phase_name(s.phase), s.cycle + 1, st.cfg.cycles, static_cast<unsigned long long>(st.cycle.phaseMs / 1000),
            static_cast<unsigned long long>(st.cycle.settleMs / 1000), measured.c_str());
        return;
    }
    logf("d3d12 multiview: gpu profile: the cycle ends (all as configured from here); %s", measured.c_str());
    // (the slots of its last phase still in flight are left out of the summary: a few frames of many)
    PhaseAgg p[kPhases];
    for (int32_t i = 0; i < total; ++i) {
        PhaseAgg& a = p[st.cycle.order[i % st.cycle.phases]];
        a.gpu.add(st.byIndex[i].gpu);
        a.frames += st.byIndex[i].frames;
        a.ms += st.byIndex[i].ms;
    }
    const Verdict v = verdict(p);
    logf(
        "d3d12 multiview: gpu profile: summary over %u cycle(s): GPU busy ms a frame P0 %.2f (%.1f fps), P1 %.2f "
        "(%.1f fps), P2 %.2f (%.1f fps), P3 %.2f (%.1f fps); focus AA (P0-P1) %.2f, post and final redraw (P1-P3) "
        "%.2f, doubling and per-eye (P3-P2) %.2f, all of ours (P0-P2) %.2f ms; P4 %.2f (%.1f fps), P5 %.2f "
        "(%.1f fps): of the doubling, stereo ExecuteIndirects (P3-P4) %.2f, stereo direct draws (P3-P5) %.2f ms; P6 "
        "%.2f (%.1f fps): focus screen masks (P0-P6) %.2f ms%s%s%s",
        st.cfg.cycles, v.busy[kP0], p[kP0].fps(), v.busy[kP1], p[kP1].fps(), v.busy[kP2], p[kP2].fps(), v.busy[kP3],
        p[kP3].fps(), v.aa, v.post, v.doubling, v.all, v.busy[kP4], p[kP4].fps(), v.busy[kP5], p[kP5].fps(),
        v.eiDoubling, v.drawDoubling, v.busy[kP6], p[kP6].fps(), v.masks,
        v.whole ? "" : " (a phase without GPU data: its differences left at 0)",
        v.split ? "" : " (P4, P5 not run: mv12_gpu_profile_split_phases=0)",
        v.maskRun ? "" : " (P6 not run: mv12_gpu_profile_mask_phase=0, or no data)");
    for (uint32_t k = 0; k < st.cycle.phases; ++k) {
        const uint8_t ph = st.cycle.order[k];
        logf("d3d12 multiview: gpu profile: summary %s: %.1f s, %.1f fps, ms a frame: %s", phase_name(ph),
             p[ph].ms / 1000.0, p[ph].fps(), sections_text(p[ph].gpu).c_str());
    }
    st.counts.summary = true;
}

}  // namespace

bool start(ID3D12Device* d, ID3D12CommandQueue* q, const Config& config) {
    std::lock_guard<std::mutex> lock(st.lock);
    release_all();
    if (!d || !q) return refuse("no device or queue at the session");
    if (q->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return refuse("the session's queue isn't a direct queue (timestamps are read on it)");
    UINT64 hz = 0;
    if (FAILED(q->GetTimestampFrequency(&hz)) || !hz) return refuse("the queue gives no timestamp frequency");
    OwnScope own;
    st.device = d;
    st.queue = q;
    st.msPerTick = 1000.0 / static_cast<double>(hz);
    D3D12_QUERY_HEAP_DESC qd{};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = kQueries;
    if (FAILED(d->CreateQueryHeap(&qd, IID_PPV_ARGS(&st.heap)))) return refuse("the timestamp query heap refused");
    st.readback = readback_buffer(d, uint64_t(kQueries) * sizeof(uint64_t));
    if (!st.readback) return refuse("the timestamps' readback buffer refused");
    void* p = nullptr;
    const D3D12_RANGE whole{0, static_cast<SIZE_T>(uint64_t(kQueries) * sizeof(uint64_t))};
    if (FAILED(st.readback->Map(0, &whole, &p)) || !p) return refuse("the timestamps' readback doesn't map");
    st.ts = static_cast<const uint64_t*>(p);
    if (config.stats) {
        qd.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
        qd.Count = kSlots * kStatsPerSlot;
        const uint64_t bytes = uint64_t(kSlots) * kStatsPerSlot * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        st.statsReadback =
            SUCCEEDED(d->CreateQueryHeap(&qd, IID_PPV_ARGS(&st.statsHeap))) ? readback_buffer(d, bytes) : nullptr;
        void* sp = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(bytes)};
        if (st.statsReadback && SUCCEEDED(st.statsReadback->Map(0, &all, &sp)) && sp)
            st.st = static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS*>(sp);
        else
            logf("d3d12 multiview: gpu profile: pipeline statistics refused (their heap or readback): timestamps only");
    }
    for (auto& a : st.alloc)
        if (FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
            return refuse("a command allocator of ours refused");
    if (FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, st.alloc[0].Get(), nullptr,
                                    IID_PPV_ARGS(&st.list))) ||
        FAILED(st.list->Close()))
        return refuse("our resolve list refused");
    if (FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&st.fence)))) return refuse("our fence refused");
    // Every query performed once (the start's marker last, resolved: the first floor of each slot), on the queue now.
    if (FAILED(st.alloc[0]->Reset()) || FAILED(st.list->Reset(st.alloc[0].Get(), nullptr)))
        return refuse("our resolve list didn't reset");
    for (uint32_t i = 0; i < kQueries; ++i) st.list->EndQuery(st.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i);
    st.list->ResolveQueryData(st.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, kMarkers + kSlots, 1, st.readback.Get(),
                              uint64_t(kMarkers + kSlots) * sizeof(uint64_t));
    if (st.st)
        for (uint32_t j = 0; j < kSlots * kStatsPerSlot; ++j) {
            st.list->BeginQuery(st.statsHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, j);
            st.list->EndQuery(st.statsHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, j);
        }
    if (FAILED(st.list->Close())) return refuse("our resolve list didn't close");
    {
        ID3D12CommandList* lists[] = {st.list.Get()};
        q->ExecuteCommandLists(1, lists);
    }
    st.fenceNext = 1;
    q->Signal(st.fence.Get(), st.fenceNext);
    st.cfg = config;
    st.cfg.cycles = std::clamp<uint32_t>(config.cycles, 1, 8);
    st.cycle = PhaseCycle{};
    st.cycle.startAfterMs = uint64_t(config.startAfterS) * 1000;
    st.cycle.phaseMs = uint64_t(std::max<uint32_t>(config.phaseS, 2)) * 1000;
    st.cycle.settleMs = std::min<uint64_t>(uint64_t(config.settleS) * 1000, st.cycle.phaseMs / 2);
    st.cycle.cycles = st.cfg.cycles;
    // (P4, P5 only on request: they mix the eyes; P6 only on request: the masks off for its span)
    st.cycle.phases = phase_order(config.splitPhases, config.maskPhase, st.cycle.order);
    st.byIndex.assign(st.cfg.cycles * st.cycle.phases, PhaseAgg{});
    for (uint32_t s = 0; s < kSlots; ++s) {
        st.allocValue[s] = s == 0 ? st.fenceNext : 0;  // (the start's list used slot 0's allocator)
        st.resolvedValue[s] = st.prevMarker[s] = 0;
        st.resolvedGen[s] = st.resolvedN[s] = st.resolvedStatsN[s] = 0;
        st.slotIndex[s] = -1;
        st.slotPhase[s] = kP0;
        used[s].store(0);
        statsUsed[s].store(0);
        resolvedAt[s].store(0);
    }
    st.floorTicks = 0;
    st.second = Sums{};
    st.secondStats = StatSums{};
    st.secondFrames = st.secondStart = st.lastNow = 0;
    st.counts = Counts{};
    fullN.store(0);
    droppedEndsN.store(0);
    curPhase.store(kP0);
    curGen.store(1);
    statsOn.store(st.st != nullptr);
    statsHeapRaw.store(st.st ? st.statsHeap.Get() : nullptr);
    heapRaw.store(st.heap.Get());
    running.store(true, std::memory_order_release);
    logf(
        "d3d12 multiview: gpu profile: on (mv12_gpu_profile=1): timestamps around our work and each game direct list "
        "(%u frames of %u queries, resolved %u frames late on the session's queue, read %u frames late when our fence "
        "passed: never a wait), %.3f MHz; pipeline statistics %s; A/B phases: %u cycle(s) of P0-P%u, %u s each (the "
        "first %llu s not measured), from %u s after the focus views are on%s%s",
        kSlots, kPerSlot, kResolveLag, kReadLag, static_cast<double>(hz) / 1e6,
        one_of(st.st != nullptr, "on (mv12_gpu_profile_stats=1)", "off"), st.cfg.cycles, kBasePhases - 1,
        static_cast<unsigned>(st.cycle.phaseMs / 1000), static_cast<unsigned long long>(st.cycle.settleMs / 1000),
        config.startAfterS, one_of(config.splitPhases, ", then P4, P5 (mv12_gpu_profile_split_phases=1)", ""),
        one_of(config.maskPhase, ", then P6 (mv12_gpu_profile_mask_phase=1: the focus screen masks off)", ""));
    return true;
}

void stop() {
    std::lock_guard<std::mutex> lock(st.lock);
    if (st.fence && st.queue) {  // (the tests: our resolves done before their lists go)
        OwnScope own;
        st.queue->Signal(st.fence.Get(), UINT64_MAX - 1);
        const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (e && SUCCEEDED(st.fence->SetEventOnCompletion(UINT64_MAX - 1, e))) WaitForSingleObject(e, 5000);
        if (e) CloseHandle(e);
    }
    release_all();
}

bool on() {
    return running.load(std::memory_order_acquire);
}

uint64_t begin(ID3D12GraphicsCommandList* l) {
    if (!l || !running.load(std::memory_order_acquire)) return 0;
    ID3D12QueryHeap* h = heapRaw.load(std::memory_order_acquire);
    if (!h || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return 0;
    const uint32_t gen = curGen.load(std::memory_order_acquire);
    const uint32_t s = gen % kSlots;
    const uint32_t i = used[s].fetch_add(2, std::memory_order_relaxed);
    if (i + 2 > kPerSlot) {
        fullN.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const uint32_t idx = s * kPerSlot + i;
    Meta& m = meta[idx / 2];
    m.section.store(kNoSection, std::memory_order_relaxed);
    m.gen.store(gen, std::memory_order_release);
    // (the end's query written now too: a pair never ended still resolves, its section none)
    l->EndQuery(h, D3D12_QUERY_TYPE_TIMESTAMP, idx);
    l->EndQuery(h, D3D12_QUERY_TYPE_TIMESTAMP, idx + 1);
    return (uint64_t(gen) << 32) | idx;
}

void end(ID3D12GraphicsCommandList* l, uint64_t token, Section section) {
    if (!token || !l || section >= kSections) return;
    ID3D12QueryHeap* h = heapRaw.load(std::memory_order_acquire);
    if (!h) return;
    const uint32_t idx = static_cast<uint32_t>(token), gen = static_cast<uint32_t>(token >> 32);
    if (idx + 1 >= kMarkers) return;
    Meta& m = meta[idx / 2];
    // (its slot reused, or resolved already: a list closed frames after its reset)
    if (m.gen.load(std::memory_order_acquire) != gen ||
        resolvedAt[idx / kPerSlot].load(std::memory_order_acquire) == gen) {
        droppedEndsN.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    l->EndQuery(h, D3D12_QUERY_TYPE_TIMESTAMP, idx + 1);
    m.section.store(section, std::memory_order_release);
}

uint64_t stats_begin(ID3D12GraphicsCommandList* l) {
    if (!l || !statsOn.load(std::memory_order_acquire)) return 0;
    ID3D12QueryHeap* h = statsHeapRaw.load(std::memory_order_acquire);
    if (!h || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return 0;
    const uint32_t gen = curGen.load(std::memory_order_acquire);
    const uint32_t s = gen % kSlots;
    const uint32_t j = statsUsed[s].fetch_add(1, std::memory_order_relaxed);
    if (j >= kStatsPerSlot) {
        fullN.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const uint32_t idx = s * kStatsPerSlot + j;
    statsMeta[idx].store(0, std::memory_order_relaxed);
    l->BeginQuery(h, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, idx);
    return (uint64_t(gen) << 32) | idx;
}

void stats_end(ID3D12GraphicsCommandList* l, uint64_t token) {
    if (!token || !l) return;
    ID3D12QueryHeap* h = statsHeapRaw.load(std::memory_order_acquire);
    if (!h) return;
    const uint32_t idx = static_cast<uint32_t>(token), gen = static_cast<uint32_t>(token >> 32);
    l->EndQuery(h, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, idx);  // (always: a begun query ends in its list)
    if (resolvedAt[idx / kStatsPerSlot].load(std::memory_order_acquire) != gen)  // (else resolved before it ended)
        statsMeta[idx].store(gen, std::memory_order_release);
}

Phase frame(const Extras& e, uint64_t now) {
    if (!running.load(std::memory_order_acquire)) return kP0;
    std::lock_guard<std::mutex> lock(st.lock);
    if (!running.load()) return kP0;
    ++st.counts.frames;
    const int32_t was = st.cycle.index;
    const PhaseCycle::Step s = st.cycle.step(now, e.focusOn);
    if (s.changed && (s.index >= 0 || was >= 0)) phase_log(s, was);
    const uint32_t ph = s.index >= 0 && !s.done ? s.phase : kP0;
    curPhase.store(static_cast<uint8_t>(ph), std::memory_order_release);
    const int32_t measured = s.settled && s.index >= 0 && !s.done ? s.index : -1;
    if (measured >= 0 && st.lastNow && !s.changed) {
        st.byIndex[measured].frames += 1;
        st.byIndex[measured].ms += static_cast<double>(now - st.lastNow);
    }
    st.lastNow = now;
    ++st.secondFrames;
    // The next frame's slot (free since its read), then this frame's resolve and read.
    const uint32_t gen = curGen.load() + 1, slot = gen % kSlots;
    used[slot].store(0);
    statsUsed[slot].store(0);
    st.slotIndex[slot] = measured;
    st.slotPhase[slot] = static_cast<uint8_t>(ph);
    curGen.store(gen, std::memory_order_release);
    if (gen > kResolveLag && !resolve(gen - kResolveLag)) ++st.counts.late;
    if (gen > kReadLag && !read(gen - kReadLag)) ++st.counts.late;
    second_log(e, now, ph);
    return static_cast<Phase>(ph);
}

std::atomic<int> testPhase{-1};
Phase phase() {
    if (const int t = testPhase.load(std::memory_order_acquire); t >= 0) return static_cast<Phase>(t);
    return running.load(std::memory_order_acquire) ? static_cast<Phase>(curPhase.load(std::memory_order_acquire)) : kP0;
}
void test_phase(int p) {
    testPhase.store(p >= 0 && p < kPhases ? p : -1, std::memory_order_release);
}

Counts counts() {
    std::lock_guard<std::mutex> lock(st.lock);
    Counts c = st.counts;
    c.full = fullN.load();
    c.droppedEnds = droppedEndsN.load();
    return c;
}

}  // namespace simqvfr::mv12::prof
