// [experiment] ace_multiview_live_gpu_time (a diagnostic, 0 by default, read at launch): the GPU time of the live eyes'
// own work in the game's direct lists, from timestamps of ours written into those lists, and each direct list's whole
// time sorted by how many patches it holds. Resolved into our readback at the list's close, read four frames after its
// submission (a pair not written by then is counted as not ready, never waited for), logged once a second.
// A timestamp waits for the work before it in the list, so a pair around a patch spans from the end of the call
// before it: what the patch's barriers drain shows there. Lists with many patches against lists with none tell the
// same from the whole lists, without a timestamp between the calls.
#include "engine/multiview/live_gpu_time.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/d3d12_multiview_live_gpu_time.h"

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> liveGpuTimeOn{false};

namespace {

constexpr uint32_t kBlocks = 128, kPerBlock = 128, kQueries = kBlocks * kPerBlock;
constexpr uint64_t kReadAfterFrames = 4;  // (a list's pairs read this many frames after its submission)
constexpr uint32_t kBuckets = 4;          // (the lists by their patches: none, 1-9, 10-49, 50 and more)
constexpr const char* kKindNames[kLgKinds] = {"patches",
                                              "a patch's end to its call's end",
                                              "target clears",
                                              "compute room clears",
                                              "eye texture clears",
                                              "moved copies",
                                              "cut dispatches",
                                              "twin dispatches"};

struct Pair {
    uint16_t a, b;
    uint8_t kind;
};
// One recording of a game's direct list: its block of queries, the pairs in it, its whole-list pair.
struct Rec {
    int block = -1;
    uint32_t used = 0;
    std::vector<Pair> pairs;
    int whole = -1, wholeEnd = -1, pendingAfter = -1;
    uint32_t patches = 0;
    uint64_t gen = 0;  // (the list's recording: ListState::recordGen)
    bool open = false;
};
struct Pending {
    Rec rec;
    uint64_t frame = 0;
};
struct Lg {
    std::mutex lock;
    bool tried = false, ready = false;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> readback;
    uint64_t* mapped = nullptr;
    double msPerTick = 0;
    std::vector<int> freeBlocks;
    std::unordered_map<const void*, Rec> lists;
    std::vector<Pending> pending;
    // (this second's sums)
    uint64_t n[kLgKinds] = {};
    double ms[kLgKinds] = {};
    uint64_t listsN[kBuckets] = {}, patchesIn[kBuckets] = {};
    double listsMs[kBuckets] = {};
    uint64_t notReady = 0, full = 0;
    uint64_t lastLogMs = 0;
} lg;
std::atomic<uint64_t> pairsReadN{0}, notReadyN{0}, listsReadN{0}, linesN{0}, fullN{0};

// Our query heap and readback on the list's device (lg.lock held), once.
bool lg_ready(List* l) {
    if (lg.tried) return lg.ready;
    lg.tried = true;
    Own own;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&lg.device)))) return false;
    const D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kQueries, 0};
    const D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 uint64_t{kQueries} * 8,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    UINT64 freq = 0;
    lg.ready =
        SUCCEEDED(lg.device->CreateQueryHeap(&qd, IID_PPV_ARGS(&lg.heap))) &&
        SUCCEEDED(lg.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     nullptr, IID_PPV_ARGS(&lg.readback))) &&
        SUCCEEDED(lg.readback->Map(0, nullptr, reinterpret_cast<void**>(&lg.mapped))) && queue &&
        SUCCEEDED(queue->GetTimestampFrequency(&freq)) && freq;
    if (lg.ready) {
        lg.msPerTick = 1000.0 / static_cast<double>(freq);
        for (int b = kBlocks - 1; b >= 0; --b) lg.freeBlocks.push_back(b);
    }
    logf("d3d12 multiview: live gpu time: %s",
         lg.ready ? "ready: our timestamps (16384, 128 a list) in the game's direct lists, read four frames on"
                  : "our query heap, readback or the session queue's timestamp frequency refused: no times");
    return lg.ready;
}
// A query of the list's block written now (lg.lock held): its index in the block, or -1 (the block full).
int lg_write(List* l, Rec& r) {
    if (r.block < 0 || r.used >= kPerBlock) {
        ++lg.full, fullN.fetch_add(1, std::memory_order_relaxed);
        return -1;
    }
    const int at = static_cast<int>(r.used++);
    Own own;
    l->EndQuery(lg.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(r.block) * kPerBlock + at);
    return at;
}
Rec* lg_open_rec(List* l) {
    const auto it = lg.lists.find(l);
    return it != lg.lists.end() && it->second.open ? &it->second : nullptr;
}
void lg_free(Rec& r) {
    if (r.block >= 0) lg.freeBlocks.push_back(r.block);
    r.block = -1;
}
uint32_t lg_bucket(uint32_t patches) {
    return patches == 0 ? 0 : patches < 10 ? 1 : patches < 50 ? 2 : 3;
}

}  // namespace

void lg_list_open(List* l, uint64_t recordGen) {
    if (!liveGpuTimeOn.load(std::memory_order_relaxed) || ownCalls) return;
    std::lock_guard<std::mutex> guard(lg.lock);
    if (const auto it = lg.lists.find(l); it != lg.lists.end() && it->second.gen == recordGen) return;  // (timed)
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !lg_ready(l)) return;
    if (ComPtr<ID3D12Device> d; FAILED(l->GetDevice(IID_PPV_ARGS(&d))) || d.Get() != lg.device.Get()) return;
    Rec& r = lg.lists[l];
    lg_free(r);  // (a recording reset unsubmitted: its block back)
    r = Rec{};
    r.gen = recordGen;  // (also when no block is left: not tried again in this recording)
    if (lg.freeBlocks.empty()) {
        ++lg.full, fullN.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    r.block = lg.freeBlocks.back();
    lg.freeBlocks.pop_back();
    std::memset(lg.mapped + static_cast<size_t>(r.block) * kPerBlock, 0, kPerBlock * 8);  // (0: not written yet)
    r.open = true;
    r.gen = recordGen;
    r.whole = lg_write(l, r);
}
uint32_t lg_begin(List* l) {
    if (!liveGpuTimeOn.load(std::memory_order_relaxed)) return 0;
    std::lock_guard<std::mutex> guard(lg.lock);
    Rec* r = lg_open_rec(l);
    const int at = r ? lg_write(l, *r) : -1;
    return at < 0 ? 0 : static_cast<uint32_t>(at) + 1;
}
namespace {
int lg_end_at(List* l, uint32_t token, LiveGpuKind kind) {
    Rec* r = lg_open_rec(l);
    if (!r) return -1;
    const int at = lg_write(l, *r);
    if (at < 0) return -1;
    r->pairs.push_back({static_cast<uint16_t>(token - 1), static_cast<uint16_t>(at), kind});
    if (kind == kLgPatch) ++r->patches;
    return at;
}
}  // namespace
void lg_end(List* l, uint32_t token, LiveGpuKind kind) {
    if (!token || !liveGpuTimeOn.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> guard(lg.lock);
    lg_end_at(l, token, kind);
}
void lg_patch_end(List* l, uint32_t token) {
    if (!token || !liveGpuTimeOn.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> guard(lg.lock);
    const int at = lg_end_at(l, token, kLgPatch);
    if (Rec* r = lg_open_rec(l); r && at >= 0) r->pendingAfter = at;
}
void lg_call_done(List* l) {
    if (!liveGpuTimeOn.load(std::memory_order_relaxed) || ownCalls) return;
    std::lock_guard<std::mutex> guard(lg.lock);
    Rec* r = lg_open_rec(l);
    if (!r || r->pendingAfter < 0) return;
    lg_end_at(l, static_cast<uint32_t>(r->pendingAfter) + 1, kLgAfterPatch);
    r->pendingAfter = -1;
}
void lg_list_close(List* l) {
    if (!liveGpuTimeOn.load(std::memory_order_relaxed) || ownCalls) return;
    std::lock_guard<std::mutex> guard(lg.lock);
    Rec* r = lg_open_rec(l);
    if (!r) return;
    r->wholeEnd = lg_write(l, *r);
    r->open = false;
    if (!r->used) return;
    Own own;
    const UINT base = static_cast<UINT>(r->block) * kPerBlock;
    l->ResolveQueryData(lg.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base, r->used, lg.readback.Get(),
                        uint64_t{base} * 8);
}
void lg_submitted(UINT n, ID3D12CommandList* const* cmds) {
    if (!liveGpuTimeOn.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> guard(lg.lock);
    for (UINT i = 0; i < n; ++i) {
        const auto it = lg.lists.find(cmds[i]);
        if (it == lg.lists.end() || it->second.open || it->second.block < 0) continue;
        lg.pending.push_back({std::move(it->second), frames.load(std::memory_order_relaxed)});
        lg.lists.erase(it);  // (executed again without a reset: not timed again)
    }
}
void lg_frame() {
    if (!liveGpuTimeOn.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> guard(lg.lock);
    if (!lg.ready) return;
    const uint64_t now = frames.load(std::memory_order_relaxed);
    for (size_t i = 0; i < lg.pending.size();) {
        Pending& p = lg.pending[i];
        if (p.frame + kReadAfterFrames > now) {
            ++i;
            continue;
        }
        const uint64_t* t = lg.mapped + static_cast<size_t>(p.rec.block) * kPerBlock;
        auto span = [&](int a, int b, double& ms) {
            if (a < 0 || b < 0 || !t[a] || !t[b] || t[b] < t[a]) return false;
            ms = static_cast<double>(t[b] - t[a]) * lg.msPerTick;
            return true;
        };
        for (const Pair& q : p.rec.pairs) {
            double ms = 0;
            if (!span(q.a, q.b, ms)) {
                ++lg.notReady, notReadyN.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            ++lg.n[q.kind], lg.ms[q.kind] += ms;
            pairsReadN.fetch_add(1, std::memory_order_relaxed);
        }
        if (double ms = 0; span(p.rec.whole, p.rec.wholeEnd, ms)) {
            const uint32_t b = lg_bucket(p.rec.patches);
            ++lg.listsN[b], lg.listsMs[b] += ms, lg.patchesIn[b] += p.rec.patches;
            listsReadN.fetch_add(1, std::memory_order_relaxed);
        } else {
            ++lg.notReady, notReadyN.fetch_add(1, std::memory_order_relaxed);
        }
        lg_free(p.rec);
        lg.pending[i] = std::move(lg.pending.back());
        lg.pending.pop_back();
    }
    const uint64_t ms = GetTickCount64();
    if (!lg.lastLogMs) lg.lastLogMs = ms;
    if (ms - lg.lastLogMs < 1000) return;
    lg.lastLogMs = ms;
    std::string kinds, byPatches;
    char one[160];
    for (uint32_t k = 0; k < kLgKinds; ++k) {
        std::snprintf(one, sizeof(one), "%s%s %llu %.3f ms", k ? ", " : "", kKindNames[k],
                      static_cast<unsigned long long>(lg.n[k]), lg.ms[k]);
        kinds += one;
    }
    constexpr const char* kBucketNames[kBuckets] = {"none", "1-9", "10-49", "50+"};
    for (uint32_t b = 0; b < kBuckets; ++b) {
        std::snprintf(one, sizeof(one), "%s%s: %llu list(s), %.3f ms in all, %.3f ms a list, %.1f patches a list",
                      b ? "; " : "", kBucketNames[b], static_cast<unsigned long long>(lg.listsN[b]), lg.listsMs[b],
                      lg.listsN[b] ? lg.listsMs[b] / static_cast<double>(lg.listsN[b]) : 0.0,
                      lg.listsN[b] ? static_cast<double>(lg.patchesIn[b]) / static_cast<double>(lg.listsN[b]) : 0.0);
        byPatches += one;
    }
    logf(
        "d3d12 multiview: live gpu time last second: %s; the game's direct lists by their patches: %s; not ready %llu, "
        "no query left %llu (a pair spans from the end of the work before it: a drain shows in it)",
        kinds.c_str(), byPatches.c_str(), static_cast<unsigned long long>(lg.notReady),
        static_cast<unsigned long long>(lg.full));
    linesN.fetch_add(1, std::memory_order_relaxed);
    std::memset(lg.n, 0, sizeof(lg.n)), std::memset(lg.ms, 0, sizeof(lg.ms));
    std::memset(lg.listsN, 0, sizeof(lg.listsN)), std::memset(lg.listsMs, 0, sizeof(lg.listsMs));
    std::memset(lg.patchesIn, 0, sizeof(lg.patchesIn));
    lg.notReady = lg.full = 0;
}

}  // namespace impl

void set_live_gpu_time(bool on) {
    impl::liveGpuTimeOn.store(on, std::memory_order_relaxed);
    if (on)
        log_line(
            "d3d12 multiview: live gpu time: on (ace_multiview_live_gpu_time=1, a diagnostic): the live eyes' own work "
            "timed in the game's direct lists, a line a second");
}
LiveGpuTimeCounts live_gpu_time_counts() {
    LiveGpuTimeCounts c;
    c.pairsRead = impl::pairsReadN.load(std::memory_order_relaxed);
    c.notReady = impl::notReadyN.load(std::memory_order_relaxed);
    c.listsRead = impl::listsReadN.load(std::memory_order_relaxed);
    c.lines = impl::linesN.load(std::memory_order_relaxed);
    c.full = impl::fullN.load(std::memory_order_relaxed);
    return c;
}

}  // namespace simqvfr::mv12
