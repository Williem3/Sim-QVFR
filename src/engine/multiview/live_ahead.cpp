// [experiment] ace_multiview_live_patch_ahead (live; on by default for ACE, set by the layer; off here until it is set,
// and for other games): a live constant patch whose source is in an upload heap (its values can't change between the
// game's list's start and its call: the CPU wrote them before the submission) recorded in a list of ours run right
// before the game's list, all its patches under one barrier pair, in place of a barrier pair and a dispatch between the
// game's draws (each drains the card: live_gpu_cost_test). Everything else stays in place. A recording started with the
// key off stays in place whole; one started with it on takes our list at its first patch moved (or stays in place when
// none can be had). The key off costs the counting.
#include "engine/multiview/live_ahead.h"
#include "engine/multiview/fog_ticket.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/d3d12_multiview_live_consts.h"

#include <deque>
#include <unordered_set>

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> liveAheadOn{false};

namespace {

constexpr uint32_t kAheadConsts = 8 + 2 * kLiveMaxOps;  // (live_copy's patch constants: kLivePatchConsts)
constexpr uint64_t kAheadBytes = 4ull << 20;            // (our ring for the patches ahead: as live_copy's)
constexpr uint32_t kAheadSlotBytes = 256;
constexpr size_t kPreMax = 64;  // (our lists alive at most a device: past it, a recording stays in place)

// Lists recorded from this record generation on go ahead (the key's turning on; UINT64_MAX: off).
std::atomic<uint64_t> aheadFromGen{UINT64_MAX};

// One list of ours: its allocator and list, a fence for each queue it ran on (a game list run on two direct queues runs
// ours on both: reused only once every one passed), the device it was made on (identity only).
constexpr size_t kPreQueues = 4;  // (more queues than this: not run there, counted)
struct Pre {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    struct OnQueue {
        const ID3D12CommandQueue* queue = nullptr;  // (identity only)
        ComPtr<ID3D12Fence> fence;
        uint64_t value = 0;
    };
    std::vector<OnQueue> ran;  // (under aheadPoolLock)
    const ID3D12Device* dev = nullptr;
};
// (aheadPoolLock held) Every queue it ran on has passed it.
bool pre_done(const Pre& p) {
    for (const auto& r : p.ran)
        if (r.fence->GetCompletedValue() < r.value) return false;
    return true;
}
// A device's: our ring, our lists not in use (oldest first: the first few looked at).
struct Ahead {
    ComPtr<ID3D12Device> dev;
    bool tried = false, ready = false;
    ComPtr<ID3D12Resource> ring;
    std::shared_ptr<HeapRec> ringRec;
    std::deque<std::shared_ptr<Pre>> idle;
    size_t made = 0;
};
std::mutex aheadPoolLock;
Ahead cur;
std::vector<std::shared_ptr<Pre>> retired;  // (another device's, let go once their fence passed: once a second)
std::vector<ComPtr<ID3D12Resource>> retiredRings;

// One recording of a game's list moved ahead: our list (state 1 open, 2 closed, -1 none could be had: in place), its
// ring, the default-heap ranges a copy in it wrote (the sources' line).
struct Rec {
    uint64_t gen = 0;
    int state = 0;
    std::shared_ptr<Pre> pre;
    ComPtr<ID3D12Resource> ring;
    std::shared_ptr<HeapRec> ringRec;
    std::vector<std::pair<D3D12_GPU_VIRTUAL_ADDRESS, D3D12_GPU_VIRTUAL_ADDRESS>> written;
};
std::mutex recLock;
std::unordered_map<const ListState*, Rec> recs;
std::atomic<size_t> recsWithLists{0};  // (none: the game's submissions pass straight on)

std::atomic<uint64_t> bySource[4] = {}, aheadN{0}, inPlaceN{0}, preLists{0}, preNotHad{0}, preNotClosed{0};
std::atomic<bool> afterForTests{false};  // (the tests' control: our list after the game's)

bool for_this(const ListState& s) {  // (the key on when this recording started)
    return liveAheadOn.load(std::memory_order_relaxed) && s.recordGen > aheadFromGen.load(std::memory_order_relaxed);
}
// (aheadPoolLock held) Ours let go: back to its device's idle ones, or retired (another device's), closed first.
void pre_give(std::shared_ptr<Pre> p, bool open) {
    if (!p) return;
    Own own;
    if (open) p->list->Close();
    if (p->dev == cur.dev.Get())
        cur.idle.push_back(std::move(p));
    else
        retired.push_back(std::move(p));
}
// (recLock held) A rec's list let go (its recording replaced or gone).
void rec_let_go(Rec& r) {
    if (r.pre) {
        std::lock_guard<std::mutex> pg(aheadPoolLock);
        pre_give(std::move(r.pre), r.state == 1);
        recsWithLists.fetch_sub(1, std::memory_order_relaxed);
    }
    r.pre.reset();
}
Rec& rec_of(const ListState& s) {  // (recLock held)
    Rec& r = recs[&s];
    if (r.gen != s.recordGen) rec_let_go(r), r = Rec{}, r.gen = s.recordGen;
    return r;
}
// (aheadPoolLock held) This device's ring and lists: a new device lets the old one's go (the ring buried, our lists
// retired once their fence passed), made again for it.
bool ahead_ready(ID3D12Device* d) {
    if (cur.dev.Get() != d) {
        if (cur.ring) retiredRings.push_back(std::move(cur.ring));
        for (auto& p : cur.idle) retired.push_back(std::move(p));
        const bool had = cur.dev != nullptr;
        cur = Ahead{};
        cur.dev = d;
        if (had)
            log_line("d3d12 multiview: live eyes: patch ahead: another device: our ring and lists made again for it");
    }
    if (cur.tried) return cur.ready;
    cur.tried = true;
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
    cur.ready = livePatchPso && livePatchRoot &&
                SUCCEEDED(d->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON,
                                                     nullptr, IID_PPV_ARGS(&cur.ring)));
    if (cur.ready) {
        cur.ringRec = std::make_shared<HeapRec>();
        cur.ringRec->ring.reset(static_cast<uint32_t>(kAheadBytes / kAheadSlotBytes));
    }
    logf("d3d12 multiview: live eyes: patch ahead: %s",
         cur.ready ? "ready (our 4 MB ring and lists of ours run before the game's lists)"
                   : "our ring couldn't be made (or the patch pipeline isn't): every patch in place");
    return cur.ready;
}
// (aheadPoolLock held) One of ours to record: the oldest idle one once its fence passed, else a new one (kPreMax).
std::shared_ptr<Pre> pre_take(ID3D12Device* d) {
    for (size_t i = 0; i < cur.idle.size() && i < 4; ++i)  // (past a front still on the GPU, a few more looked at)
        if (pre_done(*cur.idle[i])) {
            std::shared_ptr<Pre> p = std::move(cur.idle[i]);
            cur.idle.erase(cur.idle.begin() + static_cast<std::ptrdiff_t>(i));
            return p;
        }
    if (cur.made >= kPreMax) return nullptr;
    auto p = std::make_shared<Pre>();
    p->dev = d;
    Own own;
    if (FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&p->alloc))) ||
        FAILED(
            d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p->alloc.Get(), nullptr, IID_PPV_ARGS(&p->list))) ||
        FAILED(p->list->Close()))
        return nullptr;
    ++cur.made;
    return p;
}

}  // namespace

void live_ahead_written(const ListState& s, ID3D12Resource* dst, UINT64 offset, UINT64 bytes) {
    if (!opts.liveEyes || !dst || !for_this(s)) return;  // (the key off: nothing kept)
    const D3D12_GPU_VIRTUAL_ADDRESS va = dst->GetGPUVirtualAddress();
    if (!va) return;
    if (bytes == UINT64_MAX) bytes = dst->GetDesc().Width - std::min<UINT64>(offset, dst->GetDesc().Width);
    std::lock_guard<std::mutex> guard(recLock);
    Rec& r = rec_of(s);
    if (r.written.size() < 256) r.written.emplace_back(va + offset, va + offset + bytes);
}
bool live_ahead_patch(List* l, ListState& s, D3D12_GPU_VIRTUAL_ADDRESS src, uint8_t heap, uint32_t rows,
                      const uint32_t* c, uint32_t slots, D3D12_GPU_VIRTUAL_ADDRESS& dst) {
    // (heap: from live_buffer_left, known only for a range wholly inside a buffer seen made and not released since)
    int source = heap == D3D12_HEAP_TYPE_UPLOAD ? 0 : heap ? 1 : 3;
    const bool on = for_this(s);
    if (!on || source != 0 || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !opts.executeHook) {
        if (on && source == 1) {  // (the key on: a default source told apart by the copies in its list)
            std::lock_guard<std::mutex> guard(recLock);
            for (const auto& [lo, hi] : rec_of(s).written)
                if (src < hi && src + uint64_t{rows} * 16 > lo) source = 2;
        }
        bySource[source].fetch_add(1, std::memory_order_relaxed);
        inPlaceN.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    bySource[0].fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> guard(recLock);
    Rec& r = rec_of(s);
    if (r.state == 0) {  // (the first patch moved: our list taken and opened now, or the recording stays in place)
        ComPtr<ID3D12Device> d;
        std::shared_ptr<Pre> p;
        {
            Own own;
            std::lock_guard<std::mutex> pg(aheadPoolLock);
            if (SUCCEEDED(l->GetDevice(IID_PPV_ARGS(&d))) && ahead_ready(d.Get())) p = pre_take(d.Get());
            if (p && (FAILED(p->alloc->Reset()) || FAILED(p->list->Reset(p->alloc.Get(), livePatchPso.Get())))) {
                cur.idle.push_front(std::move(p));  // (closed still: taken again later)
                p.reset();
            }
            if (p) r.ring = cur.ring, r.ringRec = cur.ringRec;
        }
        if (!p) {
            r.state = -1;
            if (preNotHad.fetch_add(1, std::memory_order_relaxed) < 4)
                log_line(
                    "d3d12 multiview: live eyes: patch ahead: no list of ours to be had (made, or reset): this "
                    "recording's patches stay in place");
        } else {
            Own own;
            ID3D12GraphicsCommandList* ol = p->list.Get();
            ol->SetComputeRootSignature(livePatchRoot.Get());
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {r.ring.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            ol->ResourceBarrier(1, &b);
            r.pre = std::move(p), r.state = 1;
            recsWithLists.fetch_add(1, std::memory_order_relaxed);
        }
    }
    uint32_t at = 0;
    if (r.state != 1 || !ring_take(s, r.ringRec, slots, at)) {
        inPlaceN.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    dst = r.ring->GetGPUVirtualAddress() + uint64_t{at} * kAheadSlotBytes;
    {  // (recorded now, on the game's recording thread: nothing left to record at its submission)
        Own own;
        ID3D12GraphicsCommandList* ol = r.pre->list.Get();
        ol->SetComputeRootConstantBufferView(0, src);
        ol->SetComputeRoot32BitConstants(1, kAheadConsts, c, 0);
        ol->SetComputeRootUnorderedAccessView(2, dst);
        ol->Dispatch((rows + 63) / 64, 1, 1);
    }
    aheadN.fetch_add(1, std::memory_order_relaxed);
    return true;
}
bool live_ahead_submit(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds, UINT beforeWriter) {
    if (!recsWithLists.load(std::memory_order_relaxed)) return false;  // (none of ours: as given, nothing taken)
    // (which lists of the batch have a list of ours: closed now if still open, under the lists' lock as the hook
    // reads their states)
    std::vector<std::shared_ptr<Pre>> ours(n);
    bool any = false;
    {
        std::lock_guard<std::mutex> guard(recLock);
        AcquireSRWLockShared(&listLock);
        for (UINT i = 0; i < n; ++i) {
            if (fog_ticket::private_barrier(i, beforeWriter)) continue;
            const auto it = lists.find(reinterpret_cast<List*>(cmds[i]));
            if (it == lists.end() || !it->second) continue;
            const auto r = recs.find(it->second.get());
            if (r == recs.end() || r->second.gen != it->second->recordGen || !r->second.pre) continue;
            Rec& x = r->second;
            if (x.state == 1) {
                Own own;
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {x.ring.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON};
                x.pre->list->ResourceBarrier(1, &b);
                x.state = SUCCEEDED(x.pre->list->Close()) ? 2 : -2;
                if (x.state == -2 && preNotClosed.fetch_add(1, std::memory_order_relaxed) < 4)
                    log_line(
                        "d3d12 multiview: live eyes: patch ahead: our list couldn't be closed: a list's patched copies "
                        "unwritten this submission");
            }
            if (x.state == 2) ours[i] = x.pre, any = true;  // (kept for an execution again without a reset)
        }
        ReleaseSRWLockShared(&listLock);
    }
    if (!any) return false;
    const bool after = afterForTests.load(std::memory_order_relaxed);
    UINT start = 0;
    Own own;
    for (UINT i = 0; i < n; ++i) {
        if (!ours[i]) continue;
        const UINT upTo = after ? i + 1 : i;  // (the control: the game's list first)
        const UINT prefix = fog_ticket::take_prefix(start, upTo);
        if (prefix) executeOriginal(q, prefix, cmds + upTo - prefix);
        // (its fence on this queue, made at its first run here: none can be had, or too many queues: not run, the
        // game's list reads its slots unwritten: counted as not closed)
        ID3D12Fence* fence = nullptr;
        uint64_t value = 0;
        {
            std::lock_guard<std::mutex> pg(aheadPoolLock);
            Pre& p = *ours[i];
            auto at = std::find_if(p.ran.begin(), p.ran.end(), [&](const Pre::OnQueue& r) { return r.queue == q; });
            if (at == p.ran.end() && p.ran.size() < kPreQueues) {
                ComPtr<ID3D12Device> d;
                Pre::OnQueue r;
                r.queue = q;
                if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&d))) &&
                    SUCCEEDED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&r.fence))))
                    at = p.ran.insert(p.ran.end(), std::move(r));
            }
            if (at != p.ran.end()) fence = at->fence.Get(), value = ++at->value;
        }
        if (!fence) {
            preNotClosed.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        ID3D12CommandList* one[] = {ours[i]->list.Get()};
        executeOriginal(q, 1, one);
        q->Signal(fence, value);
        preLists.fetch_add(1, std::memory_order_relaxed);
    }
    if (n > start) executeOriginal(q, n - start, cmds + start);
    return true;
}
void live_ahead_second() {
    static uint64_t last[9] = {};
    const uint64_t now[9] = {bySource[0].load(), bySource[1].load(), bySource[2].load(),
                             bySource[3].load(), aheadN.load(),      inPlaceN.load(),
                             preLists.load(),    preNotHad.load(),   preNotClosed.load()};
    if (std::memcmp(now, last, sizeof(now)) != 0) {
        const auto dv = [&](int i) { return static_cast<unsigned long long>(now[i] - last[i]); };
        logf(
            "d3d12 multiview: live eyes: patches by source last second: upload %llu, default unwritten in its list "
            "%llu, default written in its list %llu (told apart with the key on), not known %llu; ahead %llu (in %llu "
            "list(s) of ours), in place %llu; no list of ours to be had %llu, ours not closed or not run %llu "
            "(ace_multiview_live_patch_ahead=%d)",
            dv(0), dv(1), dv(2), dv(3), dv(4), dv(6), dv(5), dv(7), dv(8),
            liveAheadOn.load(std::memory_order_relaxed) ? 1 : 0);
        std::memcpy(last, now, sizeof(now));
    }
    // (the recordings gone or recorded again let go; another device's lists once their fence passed)
    std::lock_guard<std::mutex> guard(recLock);
    if (!recs.empty()) {
        std::unordered_map<const ListState*, uint64_t> alive;
        AcquireSRWLockShared(&listLock);
        for (const auto& [l, st] : lists)
            if (st) alive.emplace(st.get(), st->recordGen);
        ReleaseSRWLockShared(&listLock);
        for (auto it = recs.begin(); it != recs.end();) {
            const auto a = alive.find(it->first);
            if (a != alive.end() && a->second == it->second.gen) {
                ++it;
                continue;
            }
            rec_let_go(it->second);
            it = recs.erase(it);
        }
    }
    std::lock_guard<std::mutex> pg(aheadPoolLock);
    retired.erase(
        std::remove_if(retired.begin(), retired.end(), [](const std::shared_ptr<Pre>& p) { return pre_done(*p); }),
        retired.end());
    for (auto& r : retiredRings) bury(std::move(r));
    retiredRings.clear();
}

}  // namespace impl

void set_live_patch_ahead(bool on) {
    if (impl::liveAheadOn.load(std::memory_order_relaxed) == on) return;
    // (turned on: lists recorded from here go ahead, not one whose recording began before)
    if (on) impl::aheadFromGen.store(impl::recordGenNext.load(std::memory_order_relaxed), std::memory_order_relaxed);
    impl::liveAheadOn.store(on, std::memory_order_relaxed);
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
