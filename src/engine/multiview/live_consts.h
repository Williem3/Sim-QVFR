// What other files use from live_consts.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"

namespace simqvfr::mv12 {
namespace impl {

extern SRWLOCK liveRulesLock;
extern std::shared_ptr<const std::vector<LiveRule>> liveRules;
extern std::atomic<uint64_t> liveRulesGen;
// Each pipeline's shaders as made (hash, stage, the CBVs they bind), and its plan for the root signature last bound.
struct LivePipe {
    LiveShader sh[2];
    uint32_t n = 0;
    ID3D12RootSignature* planRoot = nullptr;
    uint64_t planGen = 0;
    std::shared_ptr<const LivePlan> plan;
    // (a compute shader a DIVISOR rule names) its bytecode, and the eyes' twins made from it at the first live dispatch
    // with each root signature (tried once each, null kept for a refusal; a few roots at most)
    std::shared_ptr<const std::vector<uint8_t>> cs;
    std::vector<std::pair<ID3D12RootSignature*, ComPtr<ID3D12PipelineState>>> twins;
    uint64_t generation = 0;  // (its release sentinel's: a record made again at the address isn't dropped by the old)
};
extern SRWLOCK livePipesLock;
extern std::unordered_map<const void*, LivePipe> livePipes;
extern std::atomic<uint64_t> livePipeGeneration, livePipesDropped;
extern std::mutex liveGpuLock;
extern ComPtr<ID3D12Resource> livePatchBuf[2];
extern ComPtr<ID3D12RootSignature> livePatchRoot;
extern ComPtr<ID3D12PipelineState> livePatchPso;
extern std::shared_ptr<HeapRec> livePatchRing[2];
extern std::atomic<uint64_t> liveCopies, liveCopyBytes, liveBoundCalls, liveConstWords, liveRoomShort;
extern std::atomic<int> liveSticky;
extern std::atomic<uint64_t> liveStickyShader;
extern std::atomic<bool> liveControl;

// A pass the region can't serve: the launch size from the next frame on, until the periphery is asked again (logged
// once, naming the shader).
// `still`: a cause that holds while what it depends on stays (a shader with no rule): live_ask tries it again only once
// the rooms, the post path or the rules change, not at each new share (no focus textures made for a try that holds).
extern std::atomic<uint64_t> liveStillAt, livePathChanges;
uint64_t live_context_now();
extern std::atomic<bool> liveSlice1Key, liveSlice1Now, liveStickyOneCall;
extern std::atomic<uint64_t> liveSlice1OneCallAt;
// ([experiment] ace_multiview_live_holds_off, 0 unless 1) a pass's hold logged in full, once a kind, and not applied:
// the eyes stay live (a hold never changes the frame it is found in: what follows draws as the game gave it, within
// its own targets), the picture possibly wrong.
extern std::atomic<bool> liveHoldsOff;
void live_hold_not_applied(LiveHold why, uint64_t shader, const char* detail);
// The census's line for a hold it found at the launch size (judged as a live region would): once a reason and shader.
void live_census_say(uint64_t shader, const char* stage, const void* pipeline, const char* why, const char* objects);
inline void live_hold_pass(LiveHold why, uint64_t shader, const char* detail, bool still) {
    if (why == LiveHold::kPass && liveHoldsOff.load(std::memory_order_relaxed))
        return live_hold_not_applied(why, shader, detail);
    int none = 0;
    if (!liveSticky.compare_exchange_strong(none, static_cast<int>(why))) return;
    liveStickyShader.store(shader, std::memory_order_relaxed);
    liveStillAt.store(still ? live_context_now() : 0, std::memory_order_relaxed);
    logf("d3d12 multiview: live eyes: shader %016llx: %s: the launch size held from the next frame on (%s)",
         static_cast<unsigned long long>(shader), detail, live_hold_name(why));
}
extern std::mutex liveCodeLock;
extern std::unordered_map<uint64_t, std::shared_ptr<const std::vector<uint8_t>>> liveCode;
extern std::mutex liveDeclaredLock;
extern std::unordered_map<uint64_t, uint32_t> liveDeclared;
extern std::atomic<uint64_t> liveDeclaredOnWorker, liveDeclaredOnRender;
extern std::atomic<bool> liveDeclaredWorkerOff;
struct LiveDeclWork {
    uint64_t hash = 0;
    std::shared_ptr<const std::vector<uint8_t>> code;
    std::vector<uint32_t> keys;
};
extern std::mutex liveDeclQueueLock;
extern std::condition_variable liveDeclWake;
extern std::deque<LiveDeclWork> liveDeclQueue;
void live_declared_queue(uint64_t hash, std::shared_ptr<const std::vector<uint8_t>> code, std::vector<uint32_t> keys);
uint32_t live_declared_rows(const LiveShader& sh, uint32_t space, uint32_t reg);
std::shared_ptr<const RootShape> shape_of(ID3D12RootSignature* r);  // (below)
const LivePlan* live_plan_of(ListState& s, bool compute);

void restore_compute(List* l, const ListState& s);  // (below)
bool ring_take(ListState& s, const std::shared_ptr<HeapRec>& heap, uint32_t n, uint32_t& at);  // (below)
extern std::atomic<uint64_t> liveCopiesStale;
void live_written(ListState& s, ID3D12Resource* dst, UINT64 offset, UINT64 bytes);

// The game's buffers as made while live eyes are on (committed and placed): start -> end of each GPU range, forgotten
// when the buffer is released (its sentinel), a new one taking the place of any it overlaps (an aliased placed one).
// How many bytes lie from `va` to its buffer's end; 0: not known.
struct LiveBuf {
    D3D12_GPU_VIRTUAL_ADDRESS end = 0;
    const void* buffer = nullptr;
};
extern std::map<D3D12_GPU_VIRTUAL_ADDRESS, LiveBuf> liveBufs;
extern std::atomic<uint64_t> liveTwinDispatches;

// What live_bind changed, put back after the eyes' call.
struct LiveBound {
    struct Param {
        uint32_t index = 0;
        uint8_t kind = 0;
        D3D12_GPU_VIRTUAL_ADDRESS va = 0;
        uint32_t at = 0, n = 0;  // (root constants: the words set)
        uint32_t words[kLiveMaxOps * 4] = {};
    };
    Param p[8];
    uint32_t n = 0;
    ID3D12PipelineState* twin = nullptr;  // (DIVISOR edits) the eyes' twin bound for the call
};
void grp_param(ListState& s, UINT index, uint8_t kind, UINT64 v);  // (focus groups' record of root arguments: below)
void live_unknown_draw(ListState& s);                              // (below)
extern std::atomic<bool> liveCensusOn;
extern std::atomic<uint64_t> liveCensusNamed;
void live_census_draw(ListState& s);  // (live_passes.cpp)
void live_bind(List* l, ListState& s, bool compute, const LiveEyes& le, LiveBound& b);
void live_unbind(List* l, bool compute, const LiveBound& b);
// An eye call: drawn or dispatched with the live constants (graphics: only into room targets, the passes the region
// draws; compute: every dispatch a rule names). At the launch size, or with no rules, nothing more than the call.
void live_census_bind(List* l, ListState& s, bool compute);  // (live_consts.cpp)
template <class F>
void live_call(List* l, ListState& s, bool compute, F&& f) {
    if (liveCensusOn.load(std::memory_order_relaxed)) {
        if (!compute) live_census_draw(s);
        live_census_bind(l, s, compute);  // (what binding the eyes' constants would meet: render passes, buffers)
    }
    LiveEyes le;
    if (!opts.liveEyes || ownCalls || !liveRulesGen.load(std::memory_order_relaxed) || (!compute && !s.roomTargets) ||
        !live_list(s, le)) {
        f();
        if (compute && opts.liveEyes && !ownCalls) live_note_compute(s);  // (the share its list's passes ran at)
        return;
    }
    if (compute) live_note_compute(s);
    LiveBound b;
    live_bind(l, s, compute, le, b);
    if (b.twin) {  // (after the copies: live_copy puts the game's pipeline back)
        Own own;
        psoOriginal(l, b.twin);
        liveTwinDispatches.fetch_add(1, std::memory_order_relaxed);
    }
    f();
    if (b.twin) {
        Own own;
        psoOriginal(l, s.gamePso);
    }
    live_unbind(l, compute, b);
}
// Live and a plan that patches: why its eyes can't get their own constants here (the launch size from the next frame).
// `census`: not live, the census on: the caller names what would hold instead of holding.
inline bool live_patching(ListState& s, bool compute, const LivePlan*& plan, bool& census) {
    LiveEyes le;
    plan = nullptr;
    census = false;
    if (!opts.liveEyes || !liveRulesGen.load(std::memory_order_relaxed) || (!compute && !s.roomTargets)) return false;
    if (!live_list(s, le)) {
        if (!liveCensusOn.load(std::memory_order_relaxed)) return false;
        census = true;
    }
    plan = live_plan_of(s, compute);
    return plan && plan->known && !plan->params.empty();
}
// A stereo draw drawn as one call for the eyes and focus views (focus textures off for its pass): one set of
// constants for both.
// In slice-1 mode (no focus textures for the region): the focus textures from the next frame on instead, kept until
// the rooms, the post path or the rules change (live_ask).
inline void live_shared(ListState& s) {
    if (liveCensusOn.load(std::memory_order_relaxed)) live_census_draw(s);  // (the census: one call isn't live_call)
    const LivePlan* plan = nullptr;
    bool census = false;
    if (!live_patching(s, false, plan, census)) return;
    if (census)
        return live_census_say(plan->shader, "ps", s.gamePso,
                               "its eyes and focus views are drawn in one call (one constant buffer for both: in "
                               "slice-1 mode the focus textures instead)",
                               "a stereo draw doubled in one call");
    const bool slice1 = !s.comp && liveSlice1Now.load(std::memory_order_relaxed);
    if (slice1 && !liveSlice1OneCallAt.exchange(live_context_now(), std::memory_order_relaxed))
        logf(
            "d3d12 multiview: live eyes: slice 1: a stereo draw (shader %016llx) drawn as one call for the eyes and "
            "the focus views: the focus textures for the live region from the next frame on, until the rooms, the "
            "post path or the rules change",
            static_cast<unsigned long long>(plan->shader));
    int none = 0;
    if (slice1 && liveSticky.load(std::memory_order_relaxed) == none)
        liveStickyOneCall.store(true, std::memory_order_relaxed);  // (its hold lifted once the set path is asked)
    live_hold_pass(LiveHold::kPass, plan->shader,
                   "its eyes and focus views are drawn in one call (one constant buffer for both)");
}
// An ExecuteIndirect whose commands set a root argument the plan patches (each command's own value: not ours).
inline void live_signature_sets(ListState& s, bool compute, const IndirectLayout& lay) {
    const LivePlan* plan = nullptr;
    bool census = false;
    if (!live_patching(s, compute, plan, census)) return;
    for (uint8_t i = 0; i < lay.setN && i < kIndirectMostSets; ++i)
        for (const LiveParam& p : plan->params)
            if ((lay.sets[i].what == kSetConsts || lay.sets[i].what == kSetCbv) && lay.sets[i].index == p.index) {
                char objects[96];
                std::snprintf(objects, sizeof(objects), "root parameter %u set by its commands", p.index);
                if (census)
                    return live_census_say(plan->shader, compute ? "cs" : "ps", s.gamePso,
                                           "an ExecuteIndirect's commands set a root argument its rules patch",
                                           objects);
                return live_hold_pass(LiveHold::kPass, plan->shader,
                                      "an ExecuteIndirect's commands set a root argument its rules patch");
            }
}

}  // namespace impl
}  // namespace simqvfr::mv12
