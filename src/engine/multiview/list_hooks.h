// What other files use from list_hooks.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/live_mirror.h"
#include "engine/multiview/shadow_dump.h"
#include "engine/multiview/leave_out.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::atomic<bool> groupKey;
extern std::atomic<uint64_t> stateHookGen;
extern bool aaStateHooked;
extern bool groupHooksIn;
extern std::atomic<uint64_t> grpGroups, grpDraws, grpFlushes[kGrpWhys], grpKept[kKeeps];
extern std::atomic<uint64_t> grpRecordTicks, grpRecordsTimed, grpReplayTicks;
extern std::atomic<uint32_t> grpTest;
constexpr uint32_t kGrpTestNoConsts = 1u << 30, kGrpTestReversed = 1u << 31;
constexpr uint32_t kGrpTestPassStays = 1u << 28, kGrpTestNoAfterEi = 1u << 29;
constexpr uint32_t kGrpTestHooksRefused = 1u << 27, kGrpTestNoPutBack = 1u << 26;
// (a replayed ExecuteIndirect's resets not marked: constants and buffers; root views)
constexpr uint32_t kGrpTestNoEiMark = 1u << 25, kGrpTestNoEiMarkViews = 1u << 24;
extern std::atomic<uint64_t> grpViewsBack;
bool signature_layout(ID3D12CommandSignature* sig, IndirectLayout& out);  // (below)
constexpr uint32_t kGroupMostDraws = 2048;
void group_flush(List* l, ListState& s, uint8_t why);
void group_said(bool change);
// A call the recorded focus draws can't be moved across: they are drawn first.
inline void grp_flush(List* l, uint8_t why) {
    if (ownCalls || !opts.focusTextures) return;
    ListState& s = state_of(l);
    if (s.grp.draws) group_flush(l, s, why);
}
inline void grp_param(ListState& s, UINT index, uint8_t kind, UINT64 v) {
    if (!s.grp.on || index >= 64) return;
    s.grp.kind[index] = kind;
    s.grp.val[index] = v;
    s.grp.set |= 1ull << index;
    if (s.grp.draws) s.grp.ops.push_back({kGopParam, static_cast<uint8_t>(index), kind, 0, v});
}
inline void grp_consts(ListState& s, UINT index, UINT n, const void* data, UINT offset) {
    if (!s.grp.on || index >= 64 || !data || !n) return;
    s.grp.kind[index] = kParamConsts;
    s.grp.set |= 1ull << index;
    if (!s.grp.draws) return;
    const size_t at = s.grp.words.size();
    s.grp.words.resize(at + n);
    std::memcpy(&s.grp.words[at], data, size_t{n} * 4);
    s.grp.ops.push_back({kGopConsts, static_cast<uint8_t>(index), static_cast<uint16_t>(n), offset, at});
}
inline void grp_topology(ListState& s, D3D12_PRIMITIVE_TOPOLOGY t) {
    if (!s.grp.on) return;
    s.grp.topologySet = true;
    if (s.grp.draws) s.grp.ops.push_back({kGopTopology, 0, 0, static_cast<uint32_t>(t), 0});
}
inline void grp_vbs(ListState& s, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    if (!s.grp.on || start >= 16) return;
    n = std::min<UINT>(n, 16 - start);
    s.grp.vbSet |= ((n >= 32 ? ~0u : (1u << n) - 1) << start) & 0xffffu;
    if (!s.grp.draws) return;
    uint64_t at = UINT64_MAX;
    if (v) {
        at = s.grp.vbViews.size();
        s.grp.vbViews.insert(s.grp.vbViews.end(), v, v + n);
    }
    s.grp.ops.push_back({kGopVb, static_cast<uint8_t>(start), static_cast<uint16_t>(n), 0, at});
}
inline void grp_ib(ListState& s, const D3D12_INDEX_BUFFER_VIEW* v) {
    if (!s.grp.on) return;
    s.grp.ibSet = true;
    if (!s.grp.draws) return;
    uint64_t at = UINT64_MAX;
    if (v) {
        at = s.grp.ibViews.size();
        s.grp.ibViews.push_back(*v);
    }
    s.grp.ops.push_back({kGopIb, 0, 0, 0, at});
}
inline void grp_blend(ListState& s, const FLOAT f[4]) {
    if (!s.grp.on) return;
    s.grp.blendSet = true;
    if (!s.grp.draws) return;
    const size_t at = s.grp.words.size();
    s.grp.words.resize(at + 4);
    const float one[4] = {1, 1, 1, 1};  // (null: D3D12's {1, 1, 1, 1})
    std::memcpy(&s.grp.words[at], f ? f : one, 16);
    s.grp.ops.push_back({kGopBlend, 0, 0, 0, at});
}
inline void grp_stencil(ListState& s, UINT ref) {
    if (!s.grp.on) return;
    s.grp.stencilSet = true;
    if (s.grp.draws) s.grp.ops.push_back({kGopStencil, 0, 0, ref, 0});
}
void ei_after(ListState& s, const IndirectLayout& lay);
void group_snapshot(ListState& s);
// A focus draw recorded (the snapshot first when it opens the group).
inline void group_record(List* l, ListState& s, const GroupDraw& d) {
    FocusGroup& g = s.grp;
    if (!g.draws) group_snapshot(s);
    g.ops.push_back({kGopDraw, 0, 0, 0, g.recs.size()});
    g.recs.push_back(d);
    if (++g.draws >= kGroupMostDraws) group_flush(l, s, kGrpFull);
}
void new_list(List* l, ID3D12PipelineState* initial);
// The list's run of batched ExecuteIndirects ends: the next doubled one opens a new run (its own dispatch, recorded
// after whatever the game does here). `why` counted (EiCut).
inline void ei_cut(ListState& s, int why) {
    if (!s.eiBatch.open) return;
    if (!eiBatchCuts && why != kEiCutBuffers && why != kEiCutFull) return;
    s.eiBatch.open = false;
    argCuts[why].fetch_add(1, std::memory_order_relaxed);
}

struct QueueFence {
    std::atomic<ID3D12CommandQueue*> queue{nullptr};  // (identity only)
    ComPtr<ID3D12Fence> fence;
    std::atomic<uint64_t> value{0};
    SRWLOCK signalLock = SRWLOCK_INIT;  // value taken and signalled as one: the fence only ever rises
};
// Options::ringByFrames: no fence of ours; a submission's slots free kRingFrames frames (xrEndFrame) after it.
constexpr uint64_t kRingFrames = 8;
extern QueueFence queueFences[DescriptorRing::kQueues];
int queue_index(ID3D12CommandQueue* q);
void completed_values(uint64_t (&out)[DescriptorRing::kQueues]);
bool ring_take(ListState& s, const std::shared_ptr<HeapRec>& heap, uint32_t n, uint32_t& at);

// The GPU profile: a game's direct list timed (and its statistics begun) from its reset to its close.
inline void prof_list_open(List* l) {
    if (!prof::on()) return;
    ListState& s = state_of(l);
    s.profList = prof::begin(l);
    s.profStats = prof::stats_begin(l);
}
inline void prof_list_close(List* l, ListState& s) {
    if (!s.profList && !s.profStats) return;
    prof::stats_end(l, s.profStats);
    prof::end(l, s.profList, prof::kGameLists);
    s.profList = s.profStats = 0;
}
// A pair around a piece of our work on a game's list: none inside a render pass (the caller's state).
inline uint64_t prof_begin(List* l, const ListState& s) {
    return prof::on() && !s.renderPass ? prof::begin(l) : 0;
}
HRESULT STDMETHODCALLTYPE createListHook(ID3D12Device* d, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                         ID3D12CommandAllocator* a, ID3D12PipelineState* p, REFIID riid, void** out);
HRESULT STDMETHODCALLTYPE createList1Hook(ID3D12Device4* d, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                          D3D12_COMMAND_LIST_FLAGS f, REFIID riid, void** out);
inline HRESULT STDMETHODCALLTYPE resetHook(List* l, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
    HookClock clock(kHookLists);
    // A rejected reset leaves a closed list replayable with its original private rows.
    const bool participant = !ownCalls && state_of(l).fogParticipant;
    if (!ownCalls && !participant) new_list(l, p);  // (the game's own pipeline: a twin is chosen at a draw)
    const HRESULT hr = resetOriginal(l, a, p);
    if (SUCCEEDED(hr) && participant) new_list(l, p);
    if (SUCCEEDED(hr) && !ownCalls) prof_list_open(l);
    return hr;
}

inline void STDMETHODCALLTYPE psoHook(List* l, ID3D12PipelineState* p) {
    HookClock clock(kHookLists);
    if (!ownCalls) {
        ListState& s = state_of(l);
        s.gamePso = p;
        s.boundTwin = nullptr;
    }
    psoOriginal(l, p);
}
void STDMETHODCALLTYPE rootSigHook(List* l, ID3D12RootSignature* r);
bool mask_producer_divert(ListState& s);
void mask_producer_missed(const ListState& s, const char* why, const Geometry& g);
bool geometry_now(Geometry& g);
std::shared_ptr<const MaskInfo> per_eye_masks(ID3D12PipelineState* game);
unsigned long long cs_hash(const void* pso);  // (below)
void mask_writer_seen(List* l, const ListState&, ID3D12Resource* r, const char* how, const void* pso, bool compute);
void mask_writer_dispatch(List* l, const ListState& s);
// The resource a render target or depth view names (a room's, or one recorded for masks or the post); null: none.
inline ID3D12Resource* mask_writer_view(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    View v;
    if (view_of(h, v)) return v.resource;
    PlainRtv p;
    if (mask_rtv(h, p) || any_rtv(h, p)) return p.resource;
    return aa_target_of(h);
}
std::shared_ptr<const MaskInfo> twin_masks(ID3D12PipelineState* game);
struct MaskSwaps {  // a mask producer's tables remade for its focus draw
    UINT param[8] = {};
    UINT64 gpu[8] = {};
    uint32_t n = 0;
    uint32_t unmapped = 0;  // its mapped bindings (by place) read at the eye-atlas UV: not room textures we remake
};
bool mask_producer_begin(List* l, ListState& s, const MaskInfo& m, MaskSwaps& sw, const char*& why);
void mask_producer_end(List* l, ListState& s, const MaskSwaps& sw);
int mask_bind(List* l, ListState& s, const MaskInfo& m, uint32_t slot, UINT64* recordTable = nullptr);
void mask_refused(ListState& s, bool counted = true);
void mask_phase_skip(ListState& s);  // (the GPU profile's P6: a producer not made again, as refused)

// F1b stage 1 (post): a pass's focus pass, planned (post_prepare) after the game's own call, made between post_begin and
// post_end (the game's targets, viewports, scissors and tables put back).
struct PostPlan {
    struct Swap {
        UINT param = 0;
        UINT64 gpu = 0;
    } swaps[8];
    uint32_t nSwaps = 0;
    D3D12_VIEWPORT vp{};
    D3D12_RECT sc{};
    uint32_t groups[3] = {};
    ID3D12Resource* output = nullptr;
    UINT outputMip = 0;      // the output view's mip (a dispatch's UAV; the slice probe reads mip 0 only)
    bool perEyeMay = false;  // kept single as a scene draw, not a post: stage 2 may take it
    uint32_t slot = 0;
    // The final pass: drawn again into our texture (its RTV ours), never into the game's target; the room it reads
    // (the most colour-like: the tonemap input, for the check).
    ID3D12Resource* ours = nullptr;
    ID3D12Resource* input = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE oursRtv{};
    ID3D12Resource* sceneTex = nullptr;  // (the chain off) our scene copy, which it reads in place of the scene colour
    bool tail = false;      // a display tail's pass made again (final_tail): focus_aa's deferred list draws it again
    bool composite = false;  // the scene colour's composite made again with the chain off: the scene copy taken after
    bool tailLive = false;  // the final pass reads its display tail's slice 1 (not the scene copy)
    // A display tail's pass into a texture that isn't a room (`tailNode`): made again into ours (`tailOurs`), through
    // our RTV (a draw) or our UAV (a dispatch, `tailOursUav`).
    ID3D12Resource* tailNode = nullptr;
    ID3D12Resource* tailOurs = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE tailOursRtv{};
    bool tailOursUav = false;
    // Focus textures: the final pass drawn over the list's set's size; the focus textures its remade tables read (each
    // moved to a shader-read state before the draw: final_begin, the deferred redraw).
    bool comp = false;
    uint64_t compEpoch = 0;
    Companion* compReads[8] = {};
    uint32_t nCompReads = 0;
    // Focus quality (below DLAA): our texture of focus AA's output at the output's size (the scene copy stays the drawn
    // size), and the tables remade again reading it in the scene copy's place: the deferred redraw's.
    ID3D12Resource* upTex = nullptr;
    Swap upSwaps[8];
    uint32_t nUpSwaps = 0;
};
// What became of a draw or dispatch at stage 1.
enum class PostOutcome {
    kNotPost,     // not post territory (a scene draw, or the stage off): stage 2 may take it
    kDoubled,     // made again on slice 1
    kKeptSingle,  // post territory kept single (the log names why): never made again by stage 2
};
bool post_prepare(List* l, ListState& s, bool dispatch, uint32_t vertices, uint32_t instances, const UINT (&groups)[3],
                  PostPlan& plan, bool finalPass = false);
void final_begin(List* l, const PostPlan& plan);
void final_end(List* l, ListState& s, const PostPlan& plan);
void final_publish(List* l, const PostPlan& plan, ID3D12Resource* finalTarget, DXGI_FORMAT copyFormat,
                   bool again = false);
void post_begin(List* l, ListState& s, bool dispatch, const PostPlan& plan);
void post_end(List* l, ListState& s, bool dispatch, const PostPlan& plan);
void probe_before(List* l, ListState& s, const PostPlan& plan, std::shared_ptr<Probe>& probe);
void probe_after(List* l, ListState& s, const PostPlan& plan, std::shared_ptr<Probe>& probe);
void note_lineage(ID3D12Resource* made, ID3D12Resource* room, int how);
void hand_back_from(List* l, ID3D12Resource* const* reads, uint32_t n, ID3D12Resource* room,
                    D3D12_RESOURCE_STATES roomState, bool afterPass);
void hand_back_after(List* l, ListState& s);
void final_from_copy(List* l, ID3D12Resource* dst, ID3D12Resource* src, D3D12_RESOURCE_STATES srcState,
                     const char* what);
extern thread_local int passing;
struct Passing {
    Passing() { ++passing; }
    ~Passing() { --passing; }
};
// After the game's own call: its focus pass on slice 1 when post_prepare plans one (`again` repeats the call).
void aa_final_site(List* l, ListState& s, ID3D12Resource* colour);  // (focus_aa's final-pass trigger, below)
bool up_final_skip(List* l, ListState& s, const PostPlan& plan, bool captured);  // (focus quality, below)
bool aa_capture_final(List* l, ListState& s, const PostPlan& plan);  // (focus_aa's deferred redraw, below)
void aa_capture_tail(List* l, ListState& s, const PostPlan& plan);   // (... and the display tail's passes)
template <typename Again>
bool per_eye_after(List* l, ListState& s, Again again);  // (stage 2: below)
template <typename Again>
bool mask_plain_producer(List* l, ListState& s, Again again);  // (focus screen masks: below)
// Live eyes: a mask producer's focus redraw as drawn while the eyes are live, said once a session (live_passes.cpp).
void live_producer_redraw_said(const ListState& s, const Geometry& g, const D3D12_VIEWPORT (&v)[2],
                               const D3D12_RECT (&r)[2]);
template <typename Again>
PostOutcome post_after(List* l, ListState& s, bool dispatch, uint32_t vertices, uint32_t instances,
                       const UINT (&groups)[3], Again again) {
    if (passing || ownCalls) return PostOutcome::kNotPost;
    s.postWhy = nullptr;  // (set when stage 1 keeps this one single: its write is slice 0's only)
    s.postFrom = nullptr;
    s.writesKnown = false;  // (set when its tables were read whole: every room texture it writes known)
    s.liveWroteN = 0;
    s.liveReadN = 0;
    s.liveReadRoom = s.liveReadsKnown = false;
    // The final pass: a full-screen draw into one plain display-format target (the swap chain image), no room bound.
    const bool finalPass =
        !dispatch && !s.stereo && !s.roomTargets && s.finalTarget.resource && full_screen_draw(vertices, instances);
    // Focus screen masks: a mask producer over one eye goes to stage 2 (its per-eye twin draws its focus view); noted
    // as slice 0's write unless that draws it.
    if (!dispatch && !finalPass && !s.stereo && s.roomTargets && full_screen_draw(vertices, instances) &&
        mask_producer_divert(s)) {
        // (drawn by its per-eye twin into the focus view; refused, it goes on to stage 1 as without the masks)
        if (per_eye_after(l, s, [&] {
                PostPlan none;
                again(none);
            }))
            return PostOutcome::kDoubled;
    }
    // ... and one over one eye of a mask that isn't a room (drawn at its own scale): its focus view into our texture.
    if (!dispatch && !finalPass && !s.stereo && !s.roomTargets && s.maskRt.resource &&
        full_screen_draw(vertices, instances) && mask_plain_producer(l, s, [&] {
            PostPlan none;
            again(none);
        }))
        return PostOutcome::kNotPost;  // (the game's target isn't a room: nothing more to note)
    if (!dispatch && !finalPass && !s.stereo && !s.roomTargets && opts.screenMasks && s.gamePso &&
        full_screen_draw(vertices, instances)) {  // (a mask producer's shaders into neither: said once, why)
        Geometry g;
        geometry_now(g);
        mask_producer_missed(s,
                             s.maskRt.resource ? "its target isn't a room texture and its plain-mask path declined"
                                               : "its target isn't a room texture, nor a plain target of one eye's "
                                                 "scale (no render target view of ours recorded for it)",
                             g);
    }
    // (the chain off: a full-screen draw into one target that isn't a room, no depth: a display tail's candidate, its
    // reads and write recorded in the pass graph)
    const bool plainTarget = !dispatch && !finalPass && !s.stereo && !s.roomTargets && s.plainRt.resource &&
                             !opts.postChain && full_screen_draw(vertices, instances);
    if (!dispatch && !finalPass && !plainTarget &&
        (s.stereo || !s.roomTargets || !full_screen_draw(vertices, instances)))
        return PostOutcome::kNotPost;  // (a scene draw: per-eye territory; the cheap test first, every draw comes here)
    if (!(opts.stages & kStagePost)) return PostOutcome::kNotPost;
    if (finalPass) live_final_tag(s);  // (before post_prepare: a final pass it refuses is still drawn at this size)
    if (prof::phase_no_post(s.profPhase)) {  // (the GPU profile's P2/P3: post and the final pass not made again)
        s.postWhy = "the GPU profile's phase without post (mv12_gpu_profile)";
        return plainTarget ? PostOutcome::kNotPost : PostOutcome::kKeptSingle;
    }
    Passing p;
    PostPlan plan;
    const uint64_t timed = prof_begin(l, s);  // (post_prepare's own GPU work, veils and slice fills, counted in)
    if (!post_prepare(l, s, dispatch, vertices, instances, groups, plan, finalPass))
        return (plan.perEyeMay && !finalPass) || plainTarget ? PostOutcome::kNotPost : PostOutcome::kKeptSingle;
    if (finalPass) {
        live_final_note(s);  // (live eyes: the final pass unscaled, the region carried through)
        // (FSR mode: the focus views anti-aliased into slice 1 before it is read; not into a display tail's room)
        if (!plan.tailLive) aa_final_site(l, s, plan.input);
        // The final pass drawn again here as before (the focus image always exists); with focus_aa's triggers also
        // captured for our deferred list, which draws it again over our texture after the game's whole submission
        // (with the focus AA in slice 1) when every state is exact; a frame it refuses keeps this one.
        const bool captured = aa_auto() && aa_capture_final(l, s, plan);
        if (up_final_skip(l, s, plan, captured)) {  // (below DLAA: only the deferred redraw's image is published)
            prof::end(l, timed, prof::kFinalInList);
            return PostOutcome::kDoubled;
        }
        final_begin(l, plan);
        if (!leave_out_post(l, s, false, true, plan)) again(plan);  // ([experiment] ace_multiview_leave_out)
        final_end(l, s, plan);
        prof::end(l, timed, prof::kFinalInList);
        return PostOutcome::kDoubled;
    }
    std::shared_ptr<Probe> probe;
    if (dispatch) probe_before(l, s, plan, probe);
    if (plan.tail && !dispatch && aa_auto()) aa_capture_tail(l, s, plan);
    post_begin(l, s, dispatch, plan);
    // ([experiment] ace_multiview_leave_out: the call alone not made, everything around it as if it had been)
    if (!leave_out_post(l, s, dispatch, false, plan)) again(plan);
    post_end(l, s, dispatch, plan);
    if (probe) probe_after(l, s, plan, probe);
    prof::end(l, timed, prof::kPost);
    return PostOutcome::kDoubled;
}

// F1b stage 2: a draw outside a stereo pass into room targets over exactly one eye, made again into that eye's focus
// view by its per-eye twin (two viewports: the eye, its focus view; the eye's own constants, flag 1). The game's
// pipeline, viewports, scissors and flag-0 constants put back after. Never a draw that may write a UAV (its shaders
// declare one, or, not known, its root signature binds one: an OIT list, a counter written twice is wrong).
int per_eye_twin(ID3D12PipelineState* pso, ID3D12PipelineState*& twin, bool& refused, int& writesUav);
bool geometry_now(Geometry& g);
bool per_eye_switch();  // (the spray ghost's bisect: false in its per-eye phase)
void per_eye_said(ID3D12PipelineState* pso, int eye, const char* what);
std::shared_ptr<const RootShape> shape_of(ID3D12RootSignature* r);
template <typename Again>
bool per_eye_after(List* l, ListState& s, Again again) {
    if (passing || ownCalls || !(opts.stages & kStagePerEye) || s.stereo || !s.roomTargets || !s.gamePso) return false;
    const bool ghostOff = !per_eye_switch();  // (the ghost bisect's phase: per-eye focus redraws off)
    if (s.vpN != 1 || s.rootIndex == UINT32_MAX || !is_active() || !opts.secondDraw ||
        prof::phase_eyes_only(s.profPhase) || ghostOff) {
        if (opts.screenMasks) {  // (a mask producer's shaders: which, once each; any other draw says nothing)
            Geometry g;
            geometry_now(g);
            mask_producer_missed(s,
                                 s.vpN != 1                  ? "per eye: not one viewport"
                                 : s.rootIndex == UINT32_MAX ? "per eye: its root signature has no parameter of "
                                                               "ours (left as made: its 64-DWORD budget full, or "
                                                               "not seen made)"
                                 : !is_active()              ? "per eye: the focus views not active"
                                 : !opts.secondDraw          ? "per eye: the second draw off"
                                 : ghostOff ? "per eye: the ghost bisect's phase (per-eye focus redraws off)"
                                            : "per eye: the GPU profile's eyes-only phase",
                                 g);
        }
        return false;
    }
    Geometry g;
    int eye = 0;
    if (!list_geometry(s, g) || !eye_of_viewport(g, s.vps[0], eye)) return false;
    ID3D12PipelineState* twin = nullptr;
    bool refused = false;
    int writesUav = -1;
    const int k = per_eye_twin(s.gamePso, twin, refused, writesUav);
    if (writesUav == 1) {
        bump(kPerEyeUavKept);
        {
            per_eye_said(s.gamePso, eye, "its shaders declare a UAV (written twice would be wrong): eye only");
            return false;
        }
    }
    if (writesUav < 0) {  // (not known from its shaders: its root signature and what is bound)
        const std::shared_ptr<const RootShape> shape = s.gfxRoot ? shape_of(s.gfxRoot) : nullptr;
        if (!shape || draw_may_write_uav(*shape, s.gfxTables, s.gfxUavSet)) {
            bump(kPerEyeUavKept);
            {
                per_eye_said(s.gamePso, eye,
                             shape ? "its root signature binds a UAV (or the heap) and its shaders don't say: eye only"
                                   : "its root signature wasn't seen made: eye only");
                return false;
            }
        }
    }
    if (k != 2) {
        if (k == 1) bump(kPerEyeWaiting);
        per_eye_said(s.gamePso, eye,
                     k == 0    ? "no per-eye twin kept (not a VS/PS pipeline, its root signature without "
                                 "our parameter, or past the memory cap): eye only"
                     : refused ? "its per-eye twin refused (the line above says why): eye only"
                               : "its per-eye twin queued: eye only until it lands");
        return false;
    }
    if (opts.screenMasks && prof::phase_no_masks(s.profPhase))  // (the GPU profile's P6: no producer made again)
        if (const std::shared_ptr<const MaskInfo> m = per_eye_masks(s.gamePso); m && m->producer)
            return mask_phase_skip(s), false;
    // ([experiment] ace_multiview_leave_out: its focus redraw not made, nothing changed yet; with a fill, a clear
    // in its place below)
    const bool leftOut = leave_out_per_eye(l, s, g, eye);
    if (leftOut && !leave_out_fills()) return false;
    // (focus textures: its focus view drawn into its pass's texture, or not at all; list_geometry vouched its slot)
    if (s.comp && !comp_bind(l, s)) return false;
    Passing p;
    const uint64_t timed = prof_begin(l, s);
    const uint32_t slot = opts.focusTextures ? list_slot(s) : frameSlot.load(std::memory_order_acquire);
    shift_slot_used(s, slot);
    if (opts.liveEyes) live_mixed_check(s, slot);  // (a resize's mixed frame: counted, told by frame())
    // Focus screen masks: a mask producer's tables with slice-1 views (put back after); a twin reading masks with our
    // table (its indices copied first: a dispatch, before the twin is bound).
    const std::shared_ptr<const MaskInfo> masks = opts.screenMasks ? per_eye_masks(s.gamePso) : nullptr;
    MaskSwaps swapsAt;
    MaskSwaps* swaps = nullptr;
    // (no table of ours in the bound heap, or no slot resolvable now: the eye masks, through the no-mask constants)
    const bool masksOn = !(masks && !masks->reads.empty()) || mask_bind(l, s, *masks, slot) == 2;
    if (masks && masks->producer) {
        swaps = &swapsAt;
        const char* why = nullptr;
        if (!mask_producer_begin(l, s, *masks, *swaps, why)) {
            if (shadowDumpOn.load(std::memory_order_relaxed)) shadow_dump_eye_only(l, s, g);  // (its eye draw's)
            mask_refused(s);
            per_eye_said(s.gamePso, eye, why);
            if (say(kSayMaskRefused, 32))
                logf(
                    "d3d12 multiview: screen masks: pipeline %p, a mask producer, not made again into the %s eye's "
                    "focus view: %s",
                    static_cast<void*>(s.gamePso), eye ? "right" : "left", why);
            return false;
        }
        if (say(kSayMaskProducer, 4))
            logf(
                "d3d12 multiview: screen masks: pipeline %p, a mask producer, made again into the %s eye's focus view "
                "(its eye-atlas reads from slice 1 at the focus view's UV)",
                static_cast<void*>(s.gamePso), eye ? "right" : "left");
    }
    const D3D12_VIEWPORT v[2] = {live_vp(s, s.vps[0]),  // (live eyes: the eye's view in the region)
                                 focus_viewport(g, eye, s.vps[0].MinDepth, s.vps[0].MaxDepth)};
    const D3D12_RECT eyeRect =
        s.scN ? s.scs[0]
              : D3D12_RECT{static_cast<LONG>(s.vps[0].TopLeftX), 0,
                           static_cast<LONG>(s.vps[0].TopLeftX + s.vps[0].Width), static_cast<LONG>(s.vps[0].Height)};
    const D3D12_RECT r[2] = {live_rc(s, eyeRect),
                             {static_cast<LONG>(v[1].TopLeftX), 0, static_cast<LONG>(v[1].TopLeftX + v[1].Width),
                              static_cast<LONG>(v[1].Height)}};
    psoOriginal(l, twin);
    viewportsOriginal(l, 2, v);
    scissorsOriginal(l, 2, r);
    if (swaps) live_producer_redraw_said(s, g, v, r);  // (live eyes: the redraw as drawn, once a session)
    l->SetGraphicsRootConstantBufferView(
        s.rootIndex, swaps ? per_eye_producer_cbv(slot, eye, swaps->unmapped) : per_eye_cbv(slot, eye, masksOn));
    if (leftOut)
        leave_out_fill_per_eye(l, s, r[1]);
    else
        again();
    if (swaps) mask_producer_end(l, s, *swaps);
    if (swaps && shadowDumpOn.load(std::memory_order_relaxed))
        shadow_dump_producer(l, s, eye, g);  // ([experiment] ace_multiview_shadow_dump)
    prof::end(l, timed, swaps ? prof::kMaskProducer : prof::kPerEye);
    l->SetGraphicsRootConstantBufferView(s.rootIndex, cbv(false));
    s.cbvSlot = UINT32_MAX;
    psoOriginal(l, s.gamePso);
    put_viewports(l, s, s.vpN, s.vps);
    put_scissors(l, s, s.scN ? s.scN : 1, s.scN ? s.scs : &eyeRect);
    s.focusSlot = slot;
    ++s.passFocusDraws;
    if (s.comp) compDraws.fetch_add(1, std::memory_order_relaxed);
    bump(kPerEyeDoubled);
    per_eye_said(s.gamePso, eye, "made again into its eye's focus view");
    return true;
}

}  // namespace impl
}  // namespace simqvfr::mv12
