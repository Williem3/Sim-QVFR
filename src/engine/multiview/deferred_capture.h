// What other files use from deferred_capture.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/slice1_fresh.h"
#include "engine/multiview/msaa_vectors.h"

namespace simqvfr::mv12 {
namespace impl {

struct FinalCapture {
    const void* gameList = nullptr;  // (identity only)
    uint64_t gen = 0;                // the list's recording it was made in (ListState::recordGen)
    uint64_t frame = 0;
    bool submitted = false;
    size_t writesMark = 0;            // the list's writes before the final pass (ListState::allWrites)
    ComPtr<ID3D12PipelineState> pso;  // (held until our deferred list's fence passed: see DeferredRing::held)
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const RootShape> shape;
    ID3D12DescriptorHeap* heaps[2] = {};
    ComPtr<ID3D12DescriptorHeap> heapRefs[2];
    UINT heapN = 0;
    float blend[4] = {1, 1, 1, 1};
    UINT stencilRef = 0;
    UINT viewMask = 0;
    bool viewMaskSet = false;
    D3D12_SHADING_RATE shadingRate = D3D12_SHADING_RATE_1X1;
    D3D12_SHADING_RATE_COMBINER combiners[2] = {};
    bool shadingRateSet = false;
    UINT64 tables[64] = {}, cbv[64] = {}, srv[64] = {}, uav[64] = {};
    UINT64 gameTables[64] = {};    // (the game's own, before our slice-1 swaps: its reads looked up again at submit)
    std::vector<uint32_t> consts;  // 64 x 64
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_VERTEX_BUFFER_VIEW vbs[16] = {};
    uint32_t vbMask = 0;
    D3D12_INDEX_BUFFER_VIEW ib{};
    bool hasIb = false;
    ListState::DrawArgs draw;
    PostPlan plan;
    ID3D12Resource* finalTarget = nullptr;
    std::vector<ID3D12Resource*> reads;  // the textures its tables read (rooms through slice-1 views)
    std::vector<ComPtr<ID3D12Resource>> readRefs;  // (held, as the pipeline)
    std::vector<uint32_t> readWhere;               // each read's root parameter << 16 | slot in its table
    ComPtr<ID3D12Resource> sceneRef;               // our scene copy it reads (plan.sceneTex), held
    std::shared_ptr<const CompSet> comp;           // (focus textures: the set its plan.compReads are of, held)
    uint64_t compEpoch = 0;
    // A display tail's pass (the chain off, final_tail): drawn again before the final pass in our deferred list into
    // its target rooms' slice 1; the final pass's capture holds them, in recording order.
    D3D12_CPU_DESCRIPTOR_HANDLE tailRtvs[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    UINT tailRtN = 0;
    std::vector<ID3D12Resource*> tailTargets;
    std::vector<ComPtr<ID3D12Resource>> tailTargetRefs;
    ComPtr<ID3D12Resource> tailOurs;  // (a tail pass into a texture outside the room: ours, drawn into at rest state)
    std::vector<FinalCapture> tail;
    // Focus quality: the tables with our output texture in the scene copy's place (plan.upSwaps), drawn with in our
    // deferred list; that texture held.
    UINT64 upTables[64] = {};
    ComPtr<ID3D12Resource> upRef;
};
std::string describe_read(ID3D12Resource* r, uint32_t where);
extern std::vector<FinalCapture> aaFinals;
extern std::vector<FinalCapture> aaTails;
extern std::mutex aaRootSaidLock;
extern std::vector<const void*> aaRootSaid;
const char* aa_table_reads(const RootShape& shape, const UINT64 (&tables)[64], std::vector<ID3D12Resource*>& reads,
                           std::vector<uint32_t>* where = nullptr);

// What stands when our deferred list doesn't draw the final pass again: the game list's redraw, except below DLAA
// (focus quality), where that one is never published: the last image held (counted by why, up_second_log).
inline const char* aa_redraw_stands(const PostPlan& plan) {
    return plan.upTex ? "below DLAA the game list's redraw isn't published either: the last image held"
                      : "its redraw in the game's list stands";
}
extern std::atomic<bool> deferredTailOff;
extern SRWLOCK closedLock;
// Each entry: the state an explicit barrier of `list` left (this list's barriers are all we record: a promotion isn't
// one), and whether that list has been submitted since it closed, on which queue (executeHook: note_submitted).
struct ClosedState {
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    const void* list = nullptr;  // (identity only)
    bool submitted = false;
    const void* queue = nullptr;
};
extern std::map<std::pair<ID3D12Resource*, UINT>, ClosedState> closedStates;
extern std::unordered_map<const void*, const void*> listQueue;
extern std::unordered_map<const void*, StateBook> queueBooks;
extern std::unordered_map<const void*, const void*> roomLastQueue;
extern std::unordered_map<const void*, uint64_t>
    roomWriteSeq;
extern std::unordered_map<const void*, uint64_t> roomStateSeq;  // a room -> the last submission whose list moved it
extern std::atomic<uint64_t> aaSubmitSeq;
extern thread_local const StateBook* submitBook;
extern thread_local const void* submitQueue;
extern thread_local const std::unordered_map<const void*, const void*>* submitLastQueue;
bool book_state(ID3D12Resource* r, uint32_t sub, D3D12_RESOURCE_STATES& out, const char*& why);
extern thread_local const void* spliceGameList;
void forget_stage(ID3D12Resource* room);
// A resource made: no state an older one at its address left in focus_aa's books (only while its triggers run).
extern std::atomic<uint64_t> aaDeferredTicks, aaBookTicks;
// ExecuteCommandLists of the game's (before it runs): each list's closed states submitted, on `q`; the queue each list
// last ran on (the one a list recorded again will most likely run on).
void note_submitted_body(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds);
inline void note_submitted(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    // (only for focus_aa's own triggers and framegen_msaa_vectors: no cost to a session without them)
    if (!(aa_auto() || mvv_on()) || !(opts.stages & kStagePost)) return;
    const int64_t t0 = ticks();
    note_submitted_body(q, n, cmds);
    const uint64_t t = static_cast<uint64_t>(ticks() - t0);
    aaDeferredTicks.fetch_add(t, std::memory_order_relaxed);
    aaBookTicks.fetch_add(t, std::memory_order_relaxed);
}
inline bool closed_state(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out) {
    AcquireSRWLockShared(&closedLock);
    bool found = false;
    if (const auto it = closedStates.find({r, sub}); it != closedStates.end())
        out = it->second.state, found = true;
    else if (const auto all = closedStates.find({r, UINT_MAX}); all != closedStates.end())
        out = all->second.state, found = true;
    ReleaseSRWLockShared(&closedLock);
    return found;
}
bool closed_state_exact(ID3D12Resource* r, UINT sub, const void* ours, D3D12_RESOURCE_STATES& out, const char*& why);
// A room's state on queue `q` as its book has it (what the lists submitted there left: book_refusal's rules), for a
// list of ours run there next; `lastWrite`, `setSeq`: the last submission that wrote it, that moved it (0: none seen).
bool queue_book_state(ID3D12Resource* r, UINT sub, const void* q, D3D12_RESOURCE_STATES& out, const char*& why,
                      uint64_t& lastWrite, uint64_t& setSeq);
HRESULT STDMETHODCALLTYPE closeHook(List* l);

// The game's submissions: lists that hold heap-tail slots or slice probes of ours get our fence's next value on that
// queue, signalled right after them (their slots come free once the GPU is past it).
using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
extern ExecuteFn executeOriginal;
extern std::atomic<bool> ringByFramesSaid;
void stamp_lists(const std::vector<ListState*>& ours, int qi, uint64_t value);

}  // namespace impl
}  // namespace simqvfr::mv12
