// What other files use from focus_cull.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/list_hooks.h"

namespace simqvfr::mv12 {
namespace impl {

enum CullBuf : uint32_t { kCullInstances, kCullCounts, kCullCommands0, kCullCommands1, kCullBufs };
const char* const kCullBufNames[kCullBufs] = {"visible instances", "counts", "commands", "commands (second)"};

struct CullPipe {
    bool finalize = false;
    cull::CullShape cull;
    cull::FinalizeShape fin;
};
struct CullBuffer {
    // The game's, held while followed (a reference of ours: its address can't come back as another buffer while we
    // compare against it); its address and size as they were then. (under fc.lock)
    ID3D12Resource* game = nullptr;
    ComPtr<ID3D12Resource> gameRef;
    D3D12_GPU_VIRTUAL_ADDRESS gameVa = 0;
    ComPtr<ID3D12Resource> ours;  // made at the game's first barrier or copy on it after it was followed, in COMMON
    std::atomic<ID3D12Resource*> oursRaw{nullptr};
    D3D12_GPU_VIRTUAL_ADDRESS oursVa = 0;
    uint64_t bytes = 0;  // the game's
    uint64_t oursBytes = 0;
};
struct CullSetup {
    uint32_t id = 0;
    CullBuffer bufs[kCullBufs];
    std::atomic<uint64_t> lastFrame{0};
    std::atomic<bool> refused{false};  // past the cap, or a Hi-Z culling with two frustums: not culled
    std::atomic<bool> cullOk{false};   // its culling since the counts' template copy all made again
    // (stage 3, per commands buffer) whether our last finalize into it was whole (a whole culling before it, no other
    // writer since): as recorded (-1 none yet, 0 no, 1 yes; the focus draws recorded now read ours only on 1), and as
    // submitted (the same, in submission order: a list drawing from ours submitted on anything but 1 is a violation).
    // Ours are written right after the game's in its own list, so on the GPU they hold the same finalize's commands.
    std::atomic<int> recordedWhole[2] = {-1, -1};
    std::atomic<int> submittedWhole[2] = {-1, -1};  // (written under fc.lock)
    // After an order violation: suspended until kCullResumeAfter whole finalizes in a row are submitted, then resumed;
    // past kCullMostResumes resumes a minute, not culled for the session. (under fc.lock)
    std::atomic<bool> suspended{false};
    uint32_t wholeRun = 0, resumes = 0;
    uint64_t resumeWindow = 0;
    const char* notWholeWhy = nullptr;  // (the culling dispatch skipped since the counts' copy: its why)
    ListState::CullEvent lastNotWhole;  // (the last not-whole finalize or write submitted)
    bool violationSaid = false;
    std::atomic<bool> dualSeen{false};
    // The frame slot of the focus geometry its last dual culling used (finalize: carried into its event), and the one
    // of the last whole finalize submitted per commands buffer (a focus draw's own compared at its submission).
    std::atomic<uint32_t> cullGeom{UINT32_MAX};
    uint32_t submittedGeom[2] = {UINT32_MAX, UINT32_MAX};  // (under fc.lock)
    uint8_t firstSaid = 0;  // (under fc.lock) a bit per event kind whose first submission was logged
    bool refusedSaid = false;
};
struct CullSample {
    ComPtr<ID3D12Resource> readback;  // the game's commands, then ours (kCullSampleBytes each)
    uint64_t frame = 0, bytes = 0;
    uint32_t stride = 0, setup = 0;
    int at = -1;
    bool pending = false, identity = false;
    bool guard = false;  // the guard's counters copied after the commands (kCullSampleGuardAt)
};
constexpr uint64_t kCullSampleBytes = 64 * 1024;
constexpr uint64_t kCullSampleGuardAt = 2 * kCullSampleBytes;  // (the guard's 64 counters, after both copies)
constexpr uint32_t kCullSamples = 8;
struct FocusCull {
    SRWLOCK lock = SRWLOCK_INIT;  // pipes, setups and their buffers, samples, stats
    std::unordered_map<const void*, std::shared_ptr<const CullPipe>> pipes;
    std::unordered_map<uint64_t, std::shared_ptr<const CullPipe>> byHash;  // (null: not one)
    // Every compute pipeline's UAV bindings and the culling chain's names among them (its reflection; none: not read,
    // a write anywhere taken as possible); those whose reflection is pending (queued for the worker: a dispatch of one
    // reads it at once instead), by a sequence number.
    struct Uavs {
        std::vector<cull::UavBinding> uavs;
        std::string chain;
        uint64_t hash = 0;  // (its CS's FNV-1a: the lines name it)
    };
    std::unordered_map<const void*, std::shared_ptr<const Uavs>> uavsOf;
    std::unordered_map<uint64_t, std::shared_ptr<const Uavs>> uavsByHash;
    std::atomic<uint64_t> uavsKnown{0}, reflectedInline{0};
    struct Pending {
        std::shared_ptr<const std::vector<uint8_t>> cs;
        uint64_t seq = 0;
    };
    std::unordered_map<const void*, Pending> pending;
    uint64_t pendingSeq = 0;
    // Our views in fixed slots at the end of a heap's tail (HeapRec::cullAt): one per view of ours (resource, kind,
    // desc), written once; let go with its buffer, its slot free again after the frames that may read it.
    struct FixedView {
        std::weak_ptr<HeapRec> heap;
        ID3D12Resource* ours = nullptr;
        uint8_t kind = 0;  // 1 SRV, 2 UAV
        uint8_t desc[sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) > sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)
                         ? sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC)
                         : sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)] = {};
        bool hasDesc = false, live = false;
        uint32_t slot = 0;       // (from the heap's start)
        uint64_t freeAfter = 0;  // (a let-go one: its frame)
    };
    std::vector<FixedView> fixedViews;
    std::atomic<uint64_t> fixedHits{0}, ringViews{0}, eyesFrustums{0};
    std::unordered_map<ID3D12Resource*, std::shared_ptr<CullSetup>> setups;  // by the game's visible instances
    struct Followed {
        std::shared_ptr<CullSetup> setup;
        uint32_t at = 0;
    };
    std::unordered_map<ID3D12Resource*, Followed> followed;  // every game buffer followed -> its setup
    std::atomic<uint32_t> followedN{0};
    uint32_t nextId = 0;
    uint64_t oursBytes = 0;
    ComPtr<ID3D12Resource> stats;  // ours, always UNORDERED_ACCESS (nothing reads it: its counters wrap)
    uint64_t statsBytes = 0;
    std::atomic<bool> off{false};
    std::atomic<uint64_t> cullPipes{0}, finalizePipes{0}, dispatches{0}, dual{0}, finalizes{0}, barriers{0}, copies{0},
        skipped{0}, samples{0}, proofPass{0}, proofCheck{0}, setupsMade{0}, setupsRefused{0}, setupsLetGo{0},
        refollows{0}, notCulled{0};
    std::mutex whyLock;
    std::string lastWhy;  // the last skip's reason (the per-second line)
    CullSample sample[kCullSamples];
    uint32_t sampleNext = 0;
    uint64_t lastSampleTick = 0;
    cull::Compare last;
    std::vector<uint32_t> lastGame, lastOurs;
    FocusCullTest test;
    std::atomic<int> barrierIndex{0};  // mirrored barriers counted since set_focus_cull (the test's control)
    std::atomic<uint64_t> dropped{0};
    // The guard on our culled commands (cull_guard): its pipeline, made once, and its counters (one a setup slot,
    // always UNORDERED_ACCESS, read back with the samples); the counts seen so far, by slot (under lock).
    std::mutex guardMakeLock;
    bool guardTried = false;
    std::atomic<bool> guardReady{false};
    ComPtr<ID3D12RootSignature> guardRoot;
    ComPtr<ID3D12PipelineState> guardPso;
    ComPtr<ID3D12Resource> guard;
    uint32_t guardSeen[64] = {};
    std::atomic<uint64_t> guardRuns{0}, guardTrips{0}, guardRefused{0}, argsRefused{0};
};
extern FocusCull fc;

// A list's event on a setup's commands (CullEvent), in its order; the same as the last one not again. At the cap a
// list draws from the game's commands (cull_focus_ei), so no event it needs is ever left out.
constexpr size_t kCullMostEvents = 16384;
void cull_event(ListState& s, const std::shared_ptr<CullSetup>& set, uint8_t slot, uint8_t kind,
                const char* what = nullptr, const char* detail = nullptr, const void* by = nullptr,
                uint32_t geom = UINT32_MAX);
extern std::atomic<bool> cullShed;
inline bool cull_on() {
    return focusCullMode.load(std::memory_order_relaxed) == 1 && !fc.off.load(std::memory_order_relaxed) &&
           !cullShed.load(std::memory_order_relaxed);
}
extern thread_local bool cullSkipped;
extern thread_local const char* cullSkipWhy;
inline void cull_off(const char* why) {
    cullSkipped = true;
    cullSkipWhy = why;
    if (fc.off.exchange(true)) return;
    logf("d3d12 multiview: focus cull: OFF for the session (%s); the focus views draw from the eyes' culling", why);
}
extern std::atomic<uint64_t> cullTraceFrame;
inline bool cull_tracing() {
    const uint64_t f = cullTraceFrame.load(std::memory_order_relaxed);
    return f && frames.load(std::memory_order_relaxed) == f;
}
inline void cull_trace(ListState& s, const char* format, ...) {
    if (!cull_tracing() || s.cullTrace.size() >= 4096) return;
    char line[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    s.cullTrace.emplace_back(line);
}
std::shared_ptr<const FocusCull::Uavs> cull_uavs(const void* pso);
// A compute pipeline's CS hash (its reflection's, else the census'), 0: not known.
inline unsigned long long cs_hash(const void* pso) {
    if (const std::shared_ptr<const FocusCull::Uavs> u = cull_uavs(pso)) return u->hash;
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(static_cast<ID3D12PipelineState*>(const_cast<void*>(pso))); it != vsHashes.end())
        h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    return h.first;
}
void cull_skip(const char* why);

inline std::shared_ptr<const CullPipe> cull_pipe(const void* pso) {
    AcquireSRWLockShared(&fc.lock);
    std::shared_ptr<const CullPipe> p;
    if (const auto it = fc.pipes.find(pso); it != fc.pipes.end()) p = it->second;
    ReleaseSRWLockShared(&fc.lock);
    return p;
}
bool cull_reflect_now(const void* pso);
inline std::shared_ptr<const FocusCull::Uavs> cull_uavs(const void* pso) {
    AcquireSRWLockShared(&fc.lock);
    std::shared_ptr<const FocusCull::Uavs> u;
    if (const auto it = fc.uavsOf.find(pso); it != fc.uavsOf.end()) u = it->second;
    ReleaseSRWLockShared(&fc.lock);
    return u;
}

// A followed game buffer: its setup and which of its buffers it is. False: not followed.
inline bool cull_find(ID3D12Resource* r, std::shared_ptr<CullSetup>& setup, uint32_t& at) {
    if (!r || !fc.followedN.load(std::memory_order_relaxed)) return false;
    AcquireSRWLockShared(&fc.lock);
    const auto it = fc.followed.find(r);
    const bool found = it != fc.followed.end();
    if (found) setup = it->second.setup, at = it->second.at;
    ReleaseSRWLockShared(&fc.lock);
    return found;
}
inline bool cull_followed(ID3D12Resource* r) {  // (any setup's)
    std::shared_ptr<CullSetup> s;
    uint32_t at = 0;
    return cull_find(r, s, at);
}
bool cull_follow(const std::shared_ptr<CullSetup>& s, uint32_t at, ID3D12Resource* r, uint64_t width);
inline uint64_t cull_width(ID3D12Resource* r) {
    D3D12_RESOURCE_DESC d{};
    {
        Own own;
        d = r->GetDesc();
    }
    return d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? d.Width : 0;
}
std::shared_ptr<CullSetup> cull_setup_of(ID3D12Resource* instances, ID3D12Resource* countsBuf, bool dual, bool hiZ);
uint64_t cull_shed(bool on);
void cull_prune();

// The state this list's barriers left a game buffer in (-1: not moved in it).
inline int32_t cull_state(const ListState& s, ID3D12Resource* r) {
    for (const auto& [res, st] : s.cullStates)
        if (res == r) return st;
    return -1;
}
// A copy into a culling buffer of the game's (its counts' and commands' templates from its upload ring), made into
// ours too (ours made in COMMON at a first copy: a buffer promotes to the copy's state).
using CopyBufferFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
extern CopyBufferFn copyBufferOriginal;
void STDMETHODCALLTYPE copyBufferHook(List* l, ID3D12Resource* dst, UINT64 dstOffset, ID3D12Resource* src,
                                      UINT64 srcOffset, UINT64 bytes);
int cull_param(const RootShape& shape, const cull::Bind& b, bool rootConstants, uint32_t dwords);
// The view a table of one descriptor holds (the game's, as recorded).
inline bool cull_view(const ListState& s, int param, uint8_t kind, ViewRec& rec) {
    return param >= 0 && s.computeTables[param] && census_descriptor(s.computeTables[param], rec) && rec.kind == kind &&
           rec.resource && !rec.counter;
}
bool cull_remap(float (&left)[4], float (&right)[4], uint32_t& slot);

void cull_sample(List* l, ListState& s, const CullPipe& p, const CullSetup& set, ID3D12Resource* game,
                 ID3D12Resource* ours, uint32_t at, bool guardRan);
void cull_unclassified(ListState& s, const RootShape& shape, const char* refuse);
void cull_submitted(UINT n, ID3D12CommandList* const* cmds);
ID3D12Resource* cull_stats(ID3D12Resource* game);

}  // namespace impl
}  // namespace simqvfr::mv12
