// [experiment] ace_multiview_live_patch_ahead (0 by default, live): a live constant patch whose source is in an upload
// heap (its values can't change between the game's list's start and its call: the CPU wrote them before the
// submission) recorded in a list of ours run right before the game's list, all its patches under one barrier pair,
// in place of a barrier pair and a dispatch between the game's draws (each drains the card: live_gpu_cost_test).
// Everything else stays in place. A list latches the key at its first patch: no mix within a recording.
#include "engine/multiview/live_ahead.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/view_records.h"
#include "engine/d3d12_multiview_live_consts.h"

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> liveAheadOn{false};

namespace {

constexpr uint32_t kAheadConsts = 8 + 2 * kLiveMaxOps;  // (live_copy's patch constants: kLivePatchConsts)
constexpr uint64_t kAheadBytes = 4ull << 20;            // (our ring for the patches ahead: as live_copy's)
constexpr uint32_t kAheadSlotBytes = 256;

// Each buffer's heap type by its address range (0: not seen made).
SRWLOCK heapLock = SRWLOCK_INIT;
struct HeapOf {
    D3D12_GPU_VIRTUAL_ADDRESS end = 0;
    uint8_t type = 0;
};
std::map<D3D12_GPU_VIRTUAL_ADDRESS, HeapOf> heaps;
uint8_t heap_of(D3D12_GPU_VIRTUAL_ADDRESS va) {
    uint8_t t = 0;
    AcquireSRWLockShared(&heapLock);
    auto it = heaps.upper_bound(va);
    if (it != heaps.begin() && (--it)->second.end > va) t = it->second.type;
    ReleaseSRWLockShared(&heapLock);
    return t;
}

struct Patch {
    D3D12_GPU_VIRTUAL_ADDRESS src = 0, dst = 0;
    uint32_t rows = 0;
    uint32_t c[kAheadConsts] = {};
};
// One recording of a game's list: the key it latched (-1 not yet), its patches ahead, the default-heap ranges a copy in
// it wrote (the sources' line).
struct Rec {
    uint64_t gen = 0;
    int latched = -1;
    std::vector<Patch> patches;
    std::vector<std::pair<D3D12_GPU_VIRTUAL_ADDRESS, D3D12_GPU_VIRTUAL_ADDRESS>> written;
};
std::mutex recLock;
std::unordered_map<const ListState*, Rec> recs;
Rec& rec_of(const ListState& s) {  // (recLock held)
    Rec& r = recs[&s];
    if (r.gen != s.recordGen) r = Rec{}, r.gen = s.recordGen;
    return r;
}

// Our ring, and our lists (each with its allocator and fence: taken again once its fence passed).
std::mutex aheadPoolLock;
bool tried = false, ready = false;
ComPtr<ID3D12Resource> ring;
std::shared_ptr<HeapRec> ringRec;
struct Pre {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t value = 0;
};
std::vector<std::unique_ptr<Pre>> pool;

bool ahead_ready(ID3D12Device* d) {  // (aheadPoolLock held)
    if (tried) return ready;
    tried = true;
    Own own;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 kAheadBytes,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ready = livePatchPso && livePatchRoot &&
            SUCCEEDED(d->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&ring)));
    if (ready) {
        ringRec = std::make_shared<HeapRec>();
        ringRec->ring.reset(static_cast<uint32_t>(kAheadBytes / kAheadSlotBytes));
    }
    logf("d3d12 multiview: live eyes: patch ahead: %s",
         ready ? "ready (our 4 MB ring and lists of ours run before the game's lists)"
               : "our ring couldn't be made (or the patch pipeline isn't): every patch in place");
    return ready;
}
Pre* pre_take(ID3D12Device* d) {  // (aheadPoolLock held)
    for (auto& p : pool)
        if (p->fence->GetCompletedValue() >= p->value) return p.get();
    auto p = std::make_unique<Pre>();
    Own own;
    if (FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&p->alloc))) ||
        FAILED(
            d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p->alloc.Get(), nullptr, IID_PPV_ARGS(&p->list))) ||
        FAILED(p->list->Close()) || FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p->fence))))
        return nullptr;
    pool.push_back(std::move(p));
    return pool.back().get();
}

std::atomic<uint64_t> bySource[4] = {}, aheadN{0}, inPlaceN{0}, preLists{0}, preFailed{0};
std::atomic<bool> afterForTests{false};  // (the tests' control: our list after the game's)

}  // namespace

void live_buffer_heap(void* out, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE type) {
    if (!opts.liveEyes || !out || !desc || desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !desc->Width) return;
    ComPtr<ID3D12Resource> r;
    if (FAILED(static_cast<IUnknown*>(out)->QueryInterface(IID_PPV_ARGS(&r)))) return;
    const D3D12_GPU_VIRTUAL_ADDRESS lo = r->GetGPUVirtualAddress(), hi = lo + desc->Width;
    if (!lo) return;
    AcquireSRWLockExclusive(&heapLock);
    auto it = heaps.lower_bound(lo);
    if (it != heaps.begin() && std::prev(it)->second.end > lo) --it;
    while (it != heaps.end() && it->first < hi) it = heaps.erase(it);  // (an address taken again)
    heaps[lo] = {hi, static_cast<uint8_t>(type)};
    ReleaseSRWLockExclusive(&heapLock);
}
void live_ahead_written(const ListState& s, ID3D12Resource* dst, UINT64 offset, UINT64 bytes) {
    if (!opts.liveEyes || !dst) return;
    const D3D12_GPU_VIRTUAL_ADDRESS va = dst->GetGPUVirtualAddress();
    if (!va) return;
    if (bytes == UINT64_MAX) bytes = dst->GetDesc().Width - std::min<UINT64>(offset, dst->GetDesc().Width);
    std::lock_guard<std::mutex> guard(recLock);
    Rec& r = rec_of(s);
    if (r.written.size() < 256) r.written.emplace_back(va + offset, va + offset + bytes);
}
bool live_ahead_patch(List* l, ListState& s, D3D12_GPU_VIRTUAL_ADDRESS src, uint32_t rows, const uint32_t* c,
                      uint32_t slots, D3D12_GPU_VIRTUAL_ADDRESS& dst) {
    const uint8_t heap = heap_of(src);
    std::unique_lock<std::mutex> guard(recLock);
    Rec& r = rec_of(s);
    int source = 3;  // (not known)
    if (heap == D3D12_HEAP_TYPE_UPLOAD) {
        source = 0;
    } else if (heap) {
        source = 1;
        for (const auto& [lo, hi] : r.written)
            if (src < hi && src + uint64_t{rows} * 16 > lo) source = 2;
    }
    bySource[source].fetch_add(1, std::memory_order_relaxed);
    if (r.latched < 0) r.latched = liveAheadOn.load(std::memory_order_relaxed) ? 1 : 0;  // (one way a recording)
    if (!r.latched || source != 0 || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !opts.executeHook) {
        inPlaceN.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    guard.unlock();
    ComPtr<ID3D12Device> d;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&d)))) return false;
    {
        std::lock_guard<std::mutex> pg(aheadPoolLock);
        if (!ahead_ready(d.Get())) return inPlaceN.fetch_add(1, std::memory_order_relaxed), false;
    }
    uint32_t at = 0;
    if (!ring_take(s, ringRec, slots, at)) return inPlaceN.fetch_add(1, std::memory_order_relaxed), false;
    dst = ring->GetGPUVirtualAddress() + uint64_t{at} * kAheadSlotBytes;
    Patch p;
    p.src = src, p.dst = dst, p.rows = rows;
    std::memcpy(p.c, c, sizeof(p.c));
    guard.lock();
    rec_of(s).patches.push_back(p);
    aheadN.fetch_add(1, std::memory_order_relaxed);
    return true;
}
bool live_ahead_submit(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    // (which lists of the batch recorded patches ahead: their states, under the lists' lock as the hook reads them)
    std::vector<std::vector<Patch>> want(n);
    bool any = false;
    {
        std::lock_guard<std::mutex> guard(recLock);
        if (recs.empty()) return false;
        AcquireSRWLockShared(&listLock);
        for (UINT i = 0; i < n; ++i) {
            const auto it = lists.find(reinterpret_cast<List*>(cmds[i]));
            if (it == lists.end() || !it->second) continue;
            const auto r = recs.find(it->second.get());
            if (r == recs.end() || r->second.gen != it->second->recordGen || r->second.patches.empty()) continue;
            want[i] = r->second.patches;  // (kept for an execution again without a reset)
            any = true;
        }
        ReleaseSRWLockShared(&listLock);
    }
    if (!any) return false;
    ComPtr<ID3D12Device> d;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&d)))) return false;
    std::lock_guard<std::mutex> pg(aheadPoolLock);
    const bool after = afterForTests.load(std::memory_order_relaxed);
    UINT start = 0;
    Own own;
    for (UINT i = 0; i < n; ++i) {
        if (want[i].empty()) continue;
        Pre* p = pre_take(d.Get());
        bool recorded =
            p && SUCCEEDED(p->alloc->Reset()) && SUCCEEDED(p->list->Reset(p->alloc.Get(), livePatchPso.Get()));
        if (recorded) {
            ID3D12GraphicsCommandList* l = p->list.Get();
            l->SetComputeRootSignature(livePatchRoot.Get());
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {ring.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            l->ResourceBarrier(1, &b);
            for (const Patch& x : want[i]) {
                l->SetComputeRootConstantBufferView(0, x.src);
                l->SetComputeRoot32BitConstants(1, kAheadConsts, x.c, 0);
                l->SetComputeRootUnorderedAccessView(2, x.dst);
                l->Dispatch((x.rows + 63) / 64, 1, 1);
            }
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            l->ResourceBarrier(1, &b);
            recorded = SUCCEEDED(l->Close());
        }
        if (!recorded) {  // (the game's list reads our slots unwritten this time: said, counted)
            if (preFailed.fetch_add(1, std::memory_order_relaxed) < 4)
                log_line(
                    "d3d12 multiview: live eyes: patch ahead: our list couldn't be recorded: a list's patched copies "
                    "unwritten this submission");
            continue;
        }
        const UINT upTo = after ? i + 1 : i;  // (the control: the game's list first)
        if (upTo > start) executeOriginal(q, upTo - start, cmds + start);
        ID3D12CommandList* ours[] = {p->list.Get()};
        executeOriginal(q, 1, ours);
        q->Signal(p->fence.Get(), ++p->value);
        start = upTo;
        preLists.fetch_add(1, std::memory_order_relaxed);
    }
    if (n > start) executeOriginal(q, n - start, cmds + start);
    return true;
}
void live_ahead_second() {
    static uint64_t last[7] = {};
    const uint64_t now[7] = {bySource[0].load(), bySource[1].load(), bySource[2].load(), bySource[3].load(),
                             aheadN.load(),      inPlaceN.load(),    preLists.load()};
    if (std::memcmp(now, last, sizeof(now)) == 0) return;
    const auto dv = [&](int i) { return static_cast<unsigned long long>(now[i] - last[i]); };
    logf(
        "d3d12 multiview: live eyes: patches by source last second: upload %llu, default unwritten in its list %llu, "
        "default written in its list %llu, not known %llu; ahead %llu (in %llu list(s) of ours), in place %llu "
        "(ace_multiview_live_patch_ahead=%d)",
        dv(0), dv(1), dv(2), dv(3), dv(4), dv(6), dv(5), liveAheadOn.load(std::memory_order_relaxed) ? 1 : 0);
    std::memcpy(last, now, sizeof(now));
}

}  // namespace impl

void set_live_patch_ahead(bool on) {
    if (impl::liveAheadOn.exchange(on, std::memory_order_relaxed) != on)
        logf(
            "d3d12 multiview: live eyes: patch ahead %s (ace_multiview_live_patch_ahead=%d, lists recorded from now "
            "on)",
            on ? "on" : "off", on ? 1 : 0);
}
void live_ahead_after_for_tests(bool on) {
    impl::afterForTests.store(on, std::memory_order_relaxed);
}
void live_ahead_counts(uint64_t& ahead, uint64_t& inPlace, uint64_t& ours, uint64_t& upload) {
    ahead = impl::aheadN.load(), inPlace = impl::inPlaceN.load(), ours = impl::preLists.load();
    upload = impl::bySource[0].load();
}

}  // namespace simqvfr::mv12
