// The focus views' deferred redraw: what a final pass read is captured, and lists' closed states are kept.
#include "engine/multiview/deferred_capture.h"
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
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/instance_doubling.h"
#include "engine/multiview/live_gpu_time.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- focus_aa's deferred redraw ----
//
// With focus_aa's triggers on, the final pass isn't drawn again in the game's list: what our redraw needs is captured
// there (the game's pipeline, root signature and every root argument by its parameter's type, heaps, input
// assembler, draw; our texture, its viewport and the tables plan.swaps remade, whose ring slots live until the
// queue's fence after the game's submission) with the textures it reads. Right after the game's whole
// ExecuteCommandLists that holds that list (aa_deferred), one list of ours on that queue runs the focus AA queued for
// it, hands back into slice 1, draws the final pass again into our texture and copies the focus image: everything
// the game wrote is finished, nothing of its batch split, every state the explicit barriers of the submitted lists
// left (the queue's book; book_refusal's rules).
// A texture the final pass reads, for a refusal line: where it is bound, what it is, how it was made.
std::string describe_read(ID3D12Resource* r, uint32_t where) {
    const D3D12_RESOURCE_DESC d = real_desc(r);
    char name[96] = {};
    {
        wchar_t w[64] = {};
        UINT size = sizeof(w) - sizeof(wchar_t);
        Own own;
        if (SUCCEEDED(r->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, w)))
            WideCharToMultiByte(CP_UTF8, 0, w, -1, name, sizeof(name) - 1, nullptr, nullptr);
    }
    Created c;
    bool enhanced = false;
    const bool seen = created_of(r, c, enhanced);
    char made[64];
    if (seen)
        std::snprintf(made, sizeof(made), "in state 0x%x%s", c.state, c.simultaneous ? " (simultaneous access)" : "");
    else
        std::snprintf(made, sizeof(made), "where the core didn't see it");
    char t[360];
    std::snprintf(t, sizeof(t),
                  "texture %p (root parameter %u slot %u) %llux%u x%u fmt %d mips %u flags 0x%x, name '%s', made %s%s",
                  static_cast<void*>(r), where >> 16, where & 0xFFFF, static_cast<unsigned long long>(d.Width),
                  d.Height, d.DepthOrArraySize, static_cast<int>(d.Format), d.MipLevels, static_cast<unsigned>(d.Flags),
                  name, made, enhanced ? ", named by an enhanced barrier" : "");
    return t;
}
const char* aa_fill_capture(List* l, ListState& s, const std::shared_ptr<const RootShape>& shape, const PostPlan& plan,
                            FinalCapture& c);
// A list reset before its capture was submitted: the capture goes (its ring slots go with the list's).
// (captures are destroyed after aaJobLock is let go: their last reference may free a room texture, whose release
// drops the jobs that use it under that lock)
void aa_drop_finals(const void* list) {
    std::vector<FinalCapture> gone;
    {
        std::lock_guard<std::mutex> lock(aaJobLock);
        for (auto it = aaFinals.begin(); it != aaFinals.end();)
            if (it->gameList == list && !it->submitted) {
                aa_count("a final pass capture dropped: its list was reset before it was submitted");
                gone.push_back(std::move(*it));
                it = aaFinals.erase(it);
            } else {
                ++it;
            }
    }
}
// The work already submitted for the frame whose capture was refused: never redrawn, dropped now.
void aa_drop_submitted_jobs() {
    if (!aaJobCount.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (auto it = aaJobs.begin(); it != aaJobs.end();)
        if (it->submitted) {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("focus work dropped: the final pass capture it was for was refused");
            it = aaJobs.erase(it);
        } else {
            ++it;
        }
    aaJobCount.store(static_cast<uint32_t>(aaJobs.size()), std::memory_order_relaxed);
}

// The textures the tables at `tables` read, as their descriptors are recorded now (null), or why they can't be listed.
const char* aa_table_reads(const RootShape& shape, const UINT64 (&tables)[64], std::vector<ID3D12Resource*>& reads,
                           std::vector<uint32_t>* where) {
    for (UINT i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& ts = shape.params[i];
        if (!ts.table || ts.sampler || !tables[i]) continue;
        if (ts.unbounded) return "an unbounded descriptor table (its reads can't be listed)";
        UINT base = 0;
        const std::shared_ptr<HeapRec> heap = heap_at_gpu(tables[i], base);
        for (uint32_t k = 0; k < ts.count; ++k) {
            if (!(ts.used >> k & 1)) continue;
            ViewRec rec;
            if (!heap || base + k >= heap->count || !rec_of(heap->ids[base + k].load(std::memory_order_relaxed), rec))
                return "a descriptor of its tables not recorded (its resource not known)";
            if (rec.kind == 2) return "it writes a UAV";
            if (rec.kind == 1 && rec.resource && rec.dim != D3D12_RESOURCE_DIMENSION_BUFFER &&
                std::find(reads.begin(), reads.end(), rec.resource) == reads.end()) {
                reads.push_back(rec.resource);
                if (where) where->push_back(i << 16 | k);  // (root parameter, slot in its table)
            }
        }
    }
    return nullptr;
}
const char* aa_capture_refusal(const ListState& s, const RootShape& shape, std::vector<ID3D12Resource*>& reads,
                               std::vector<uint32_t>* where) {
    for (UINT i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& ts = shape.params[i];
        if (ts.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && ts.constants &&
            (ts.constants > 64 || (s.gfxConstSet[i] & (ts.constants >= 64 ? ~0ull : (1ull << ts.constants) - 1)) !=
                                      (ts.constants >= 64 ? ~0ull : (1ull << ts.constants) - 1)))
            return "a root constants parameter not all set (or past 64 values)";
        if (ts.type == D3D12_ROOT_PARAMETER_TYPE_UAV && s.gfxUav[i]) return "a root UAV (it may write anything)";
    }
    return aa_table_reads(shape, s.gfxTables, reads, where);
}
bool aa_capture_final(List* l, ListState& s, const PostPlan& plan) {
    const auto refuse = [&](const char* why) {
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        aa_count(why);
        aa_drop_jobs(l);
        aa_drop_submitted_jobs();
        aa_shown(false, false);
        if (plan.upTex) up_hold(kUpHoldCapture);
        if (say(kSayFocusAaCapture, 8))
            logf("d3d12 multiview: focus aa: the final pass not deferred (%s): %s, no focus AA this frame", why,
                 aa_redraw_stands(plan));
        return false;
    };
    if (prof::phase_no_deferred(s.profPhase)) return refuse("the GPU profile's phase without focus AA");
    if (plan.upTex && upCaptureSkipForTests.load(std::memory_order_relaxed))
        return refuse("the tests' control: the capture skipped below DLAA");
    if (s.renderPass) return refuse("inside a render pass");
    if (!s.gfxRoot || !s.gamePso || !plan.ours) return refuse("its pipeline or root signature not known");
    const std::shared_ptr<const RootShape> shape = shape_of(s.gfxRoot);
    if (!shape) return refuse("its root signature's shape not known");
    {  // (once per root signature: its parameters, so a run tells which kinds the final pass binds)
        std::lock_guard<std::mutex> lock(aaRootSaidLock);
        if (std::find(aaRootSaid.begin(), aaRootSaid.end(), s.gfxRoot) == aaRootSaid.end() && aaRootSaid.size() < 16) {
            aaRootSaid.push_back(s.gfxRoot);
            std::string t;
            for (UINT i = 0; i < shape->params.size(); ++i) {
                const TableShape& ts = shape->params[i];
                char one[80];
                std::snprintf(one, sizeof(one), "%s%u:%s", t.empty() ? "" : " ", i,
                              ts.type == 0   ? (ts.sampler     ? "samplers"
                                                : ts.unbounded ? "table(unbounded)"
                                                               : "table")
                              : ts.type == 1 ? "constants"
                              : ts.type == 2 ? "CBV"
                              : ts.type == 3 ? "SRV"
                                             : "UAV");
                t += one;
                if (ts.type == 1) t += "(" + std::to_string(ts.constants) + ")";
                if (ts.type == 0 && !ts.sampler && !ts.unbounded) t += "(" + std::to_string(ts.count) + ")";
            }
            logf(
                "d3d12 multiview: focus aa: final pass root signature %p: %zu parameter(s): %s; topology %d, vertex "
                "buffers 0x%x, index buffer %s",
                static_cast<void*>(s.gfxRoot), shape->params.size(), t.c_str(), static_cast<int>(s.topology), s.vbMask,
                s.hasIb ? "yes" : "no");
        }
    }
    FinalCapture c;
    if (const char* why = aa_fill_capture(l, s, shape, plan, c)) return refuse(why);
    c.finalTarget = s.finalTarget.resource;
    // (its display tail's passes recorded before it in this list this frame: drawn again before it, the focus AA into
    // the scene copy the first of them reads; none or a part: the final pass alone, no focus AA)
    if (plan.tailLive) {
        std::vector<FinalCapture> parts;
        {
            std::lock_guard<std::mutex> lock(aaJobLock);
            for (auto it = aaTails.begin(); it != aaTails.end();)
                if (it->gameList == l && it->gen == s.recordGen && it->frame == c.frame) {
                    parts.push_back(std::move(*it));
                    it = aaTails.erase(it);
                } else {
                    ++it;
                }
        }
        size_t covered = 0;
        ID3D12Resource* scene = nullptr;
        {
            std::lock_guard<std::mutex> lock(post.tailLock);
            for (const void* r : post.tailRooms)
                covered += std::any_of(parts.begin(), parts.end(),
                                       [&](const FinalCapture& p) {
                                           return std::find(p.tailTargets.begin(), p.tailTargets.end(), r) !=
                                                  p.tailTargets.end();
                                       })
                               ? 1
                               : 0;
            covered = covered == post.tailRooms.size() ? covered : 0;
        }
        for (const FinalCapture& p : parts)
            if (p.plan.sceneTex) scene = p.plan.sceneTex;
        if (covered && scene) {
            c.tail = std::move(parts);
            c.plan.sceneTex = scene;
            c.sceneRef = scene;
        } else {
            aa_count("a display tail not captured whole in the final pass's list (its passes drawn once, no focus AA)");
        }
    }
    std::vector<FinalCapture> gone;  // (destroyed after the lock: see aa_drop_finals)
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (auto it = aaFinals.begin(); it != aaFinals.end();)  // (one per list; never submitted within 8 frames: gone)
        if ((it->gameList == l && !it->submitted) || it->frame + 8 < c.frame) {
            gone.push_back(std::move(*it));
            it = aaFinals.erase(it);
        } else {
            ++it;
        }
    aaFinals.push_back(std::move(c));
    return true;
}
// A display tail's pass made again in the game's list (plan.tail), captured for the final pass's (aa_capture_final).
std::atomic<bool> deferredTailOff{false};  // (the tests' control: no display tail in the deferred list)
void aa_capture_tail(List* l, ListState& s, const PostPlan& plan) {
    if (deferredTailOff.load(std::memory_order_relaxed)) return;
    if (s.comp) return comp_skip(kCompSkipFinal);
    const std::shared_ptr<const RootShape> shape = s.gfxRoot ? shape_of(s.gfxRoot) : nullptr;
    FinalCapture c;
    if (prof::phase_no_deferred(s.profPhase))
        return aa_count("a display tail pass not captured (the GPU profile's phase)");
    if (!shape || !s.gamePso || s.renderPass) return aa_count("a display tail pass not captured (no state to draw it)");
    if (const char* why = aa_fill_capture(l, s, shape, plan, c)) return aa_count(why);
    if (plan.tailOurs) {  // (its target the game's texture outside the room: ours drawn into)
        c.tailRtN = 1;
        c.tailRtvs[0] = plan.tailOursRtv;
        c.tailTargets.push_back(plan.tailNode);
        c.tailTargetRefs.emplace_back(plan.tailNode);
        c.tailOurs = plan.tailOurs;
    } else {
        c.tailRtN = s.rtN;
        std::memcpy(c.tailRtvs, s.rtSecond, sizeof(c.tailRtvs[0]) * s.rtN);
        for (uint32_t i = 0; i < s.targetRoomsN; ++i) {
            c.tailTargets.push_back(s.targetRooms[i]);
            c.tailTargetRefs.emplace_back(s.targetRooms[i]);
        }
    }
    std::vector<FinalCapture> gone;
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (auto it = aaTails.begin(); it != aaTails.end();)
        if (it->frame + 8 < c.frame || (it->gameList == l && it->gen != s.recordGen)) {
            gone.push_back(std::move(*it));
            it = aaTails.erase(it);
        } else {
            ++it;
        }
    if (aaTails.size() < 64) aaTails.push_back(std::move(c));
}
// The draw state focus_aa's deferred list draws a pass again with (the final pass, a display tail's), or why not.
const char* aa_fill_capture(List* l, ListState& s, const std::shared_ptr<const RootShape>& shape, const PostPlan& plan,
                            FinalCapture& c) {
    if (const char* why = aa_capture_refusal(s, *shape, c.reads, &c.readWhere)) return why;
    if (s.topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) return "its primitive topology not seen";
    if (s.predicated) return "it is predicated";
    if (s.shadingRateImage) return "a shading rate image is bound";
    if (s.roomWritesFull) return "its list's room writes overflowed";
    if (s.allWritesFull) return "its list's writes overflowed (later writes can't be checked)";
    c.gameList = l;
    c.comp = plan.comp ? s.comp : nullptr;  // (its focus textures read again in our deferred list: kept alive)
    c.compEpoch = plan.comp ? s.compEpoch : 0;
    c.gen = s.recordGen;
    c.frame = frames.load(std::memory_order_relaxed) + 1;
    c.writesMark = s.allWrites.size();
    c.pso = s.gamePso;
    c.root = s.gfxRoot;
    c.shape = shape;
    c.heapN = s.heapN;
    c.heaps[0] = s.heaps[0], c.heaps[1] = s.heaps[1];
    c.heapRefs[0] = s.heaps[0], c.heapRefs[1] = s.heaps[1];
    for (ID3D12Resource* rr : c.reads) c.readRefs.emplace_back(rr);
    std::memcpy(c.blend, s.blend, sizeof(c.blend));
    c.stencilRef = s.stencilRef;
    c.viewMask = s.viewMask, c.viewMaskSet = s.viewMaskSet;
    c.shadingRate = s.shadingRate, c.shadingRateSet = s.shadingRateSet;
    c.combiners[0] = s.combiners[0], c.combiners[1] = s.combiners[1];
    std::memcpy(c.tables, s.gfxTables, sizeof(c.tables));
    std::memcpy(c.gameTables, s.gfxTables, sizeof(c.gameTables));
    for (uint32_t i = 0; i < plan.nSwaps; ++i) c.tables[plan.swaps[i].param] = plan.swaps[i].gpu;
    std::memcpy(c.cbv, s.gfxCbv, sizeof(c.cbv));
    std::memcpy(c.srv, s.gfxSrv, sizeof(c.srv));
    std::memcpy(c.uav, s.gfxUav, sizeof(c.uav));
    if (s.gfxConsts) c.consts.assign(s.gfxConsts.get(), s.gfxConsts.get() + 64 * 64);
    c.topology = s.topology;
    std::memcpy(c.vbs, s.vbs, sizeof(c.vbs));
    c.vbMask = s.vbMask;
    c.ib = s.ib;
    c.hasIb = s.hasIb;
    c.draw = s.lastDraw;
    c.plan = plan;
    c.sceneRef = plan.sceneTex;
    std::memcpy(c.upTables, c.tables, sizeof(c.upTables));
    for (uint32_t i = 0; i < plan.nUpSwaps; ++i) c.upTables[plan.upSwaps[i].param] = plan.upSwaps[i].gpu;
    c.upRef = plan.upTex;
    return nullptr;
}

// A copy or resolve of a room texture into a submitted swap chain image (the game's last write a copy, e.g. after an
// MSAA resolve or an upscaler's output): its slice 1's focus views are the focus image.
void final_from_copy(List* l, ID3D12Resource* dst, ID3D12Resource* src, D3D12_RESOURCE_STATES srcState,
                     const char* what) {
    Room room;
    SubmittedLayout lay;
    if (!(opts.stages & kStagePost) || !is_active() || opts.debugImage || !room_of(src, &room) ||
        !submitted_layout(dst, lay))
        return;
    Geometry g;
    if (!geometry_now(g)) return;
    // (the chain off: only the scene colour's slice 1 is drawn; another room's is the eye's steps the focus skipped)
    if (!opts.postChain && src != post.sceneRoom.load(std::memory_order_relaxed)) {
        if (say(kSayFinal, 8))
            logf(
                "d3d12 multiview: post: final pass: a %s of room %p (fmt %d) into the submitted image: not the scene "
                "colour (post chain off: its slice 1 isn't drawn): no focus image from it",
                what, static_cast<void*>(src), static_cast<int>(room.format));
        return;
    }
    if (post_fallback()) {  // (seen: the post source is back from the next frame on)
        post.finalThis.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint64_t before = debug.copies.load();
    debug_copy(l, src, room, srcState, frameSlot.load(std::memory_order_acquire));
    if (debug.copies.load() == before) return;
    bump(kFinalCopies);
    post.finalThis.fetch_add(1, std::memory_order_relaxed);
    post.finalImage.store(dst, std::memory_order_relaxed);
    if (say(kSayFinal, 8))
        logf(
            "d3d12 multiview: post: final pass: a %s of room %p (fmt %d) into the submitted image %p: its slice 1 is "
            "the focus image",
            what, static_cast<void*>(src), static_cast<int>(room.format), static_cast<void*>(dst));
}

// Stage 3: each room texture's subresource states as the lists closed last left them (a list that doesn't move one
// itself starts it in the state an earlier one left: focus_source's carried state).
SRWLOCK closedLock = SRWLOCK_INIT;
std::atomic<uint64_t> aaSubmitSeq{0};
uint64_t roomWritesLostSeq = 0;  // the last submission with a list whose room writes overflowed (closedLock)
thread_local const StateBook* submitBook = nullptr;
thread_local const void* submitQueue = nullptr;  // (aa_deferred: the queue our list goes on)
thread_local const std::unordered_map<const void*, const void*>* submitLastQueue = nullptr;
// A room's state from the book our spliced list is recorded against, when book_refusal takes it (`why` otherwise).
bool book_state(ID3D12Resource* r, uint32_t sub, D3D12_RESOURCE_STATES& out, const char*& why) {
    uint32_t v = 0;
    const bool found = submitBook && submitBook->get(r, sub, v);
    bool other = false;
    if (submitLastQueue)
        if (const auto it = submitLastQueue->find(r); it != submitLastQueue->end()) other = it->second != submitQueue;
    const bool simultaneous = (real_desc(r).Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
    // No followed list on any queue ever moved it: its initial state, when that is exact (initial_state_refusal).
    if (!found && submitLastQueue && !submitLastQueue->count(r)) {
        Created c;
        bool enhanced = false;
        const bool seen = created_of(r, c, enhanced);
        const uint64_t unfollowed = aaUnfollowedSeq.load(std::memory_order_relaxed);
        if (const char* no = initial_state_refusal(seen, c.state, c.simultaneous || simultaneous, enhanced,
                                                   seen && unfollowed > c.seq)) {
            why = no;
            return false;
        }
        why = nullptr;
        out = static_cast<D3D12_RESOURCE_STATES>(c.state);
        return true;
    }
    why = book_refusal((opts.stages & kStagePost) != 0, found, v, simultaneous, other);
    if (why) return false;
    out = static_cast<D3D12_RESOURCE_STATES>(v);
    return true;
}
thread_local const void* spliceGameList = nullptr;  // (aa_deferred: the game's list the final pass was in)
void forget_book_entry(const void* r) {
    if (!aa_auto()) return;
    AcquireSRWLockExclusive(&closedLock);
    for (auto& [q, book] : queueBooks) book.forget(r);
    roomLastQueue.erase(r);
    roomWriteSeq.erase(r);
    roomStateSeq.erase(r);
    ReleaseSRWLockExclusive(&closedLock);
}
void forget_closed(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&closedLock);
    closedStates.erase(closedStates.lower_bound({r, 0}), closedStates.upper_bound({r, UINT_MAX}));
    for (auto& [q, book] : queueBooks) book.forget(r);
    roomLastQueue.erase(r);
    roomWriteSeq.erase(r);
    roomStateSeq.erase(r);
    ReleaseSRWLockExclusive(&closedLock);
    aa_forget_jobs(r);  // (work queued with it: dropped, never run on a freed room)
    forget_stage(r);
}
void note_closed(List* l, const ListState& s) {
    if (s.states.empty() && s.splitOpen.empty()) return;
    std::vector<std::pair<std::pair<ID3D12Resource*, UINT>, D3D12_RESOURCE_STATES>> rooms1;
    for (const auto& e : s.states)
        if (room_of(e.first.first)) rooms1.push_back(e);
    if (rooms1.empty() && s.splitOpen.empty()) return;
    AcquireSRWLockExclusive(&closedLock);
    // (all-subresources states first, then the per-subresource ones after them; a split barrier left open: dropped)
    closed_apply(closedStates, rooms1, s.splitOpen,
                 [&](D3D12_RESOURCE_STATES st) { return ClosedState{st, l, false, nullptr}; });
    ReleaseSRWLockExclusive(&closedLock);
}
void note_submitted_body(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    // Each list's state read in place (not copied): the submitting thread owns its lists for this call, so none is
    // reset while it runs; ListState objects live as long as their list.
    std::vector<const ListState*> st(n, nullptr);
    std::vector<uint64_t> gens(n, 0);
    AcquireSRWLockShared(&listLock);
    for (UINT i = 0; i < n; ++i)  // (each list's explicit end states, in submission order; the rooms it wrote)
        if (const auto it = lists.find(reinterpret_cast<List*>(cmds[i])); it != lists.end() && it->second) {
            st[i] = it->second.get();
            gens[i] = it->second->recordGen;
        }
    ReleaseSRWLockShared(&listLock);
    std::vector<uint64_t> seqs(n);
    for (UINT i = 0; i < n; ++i) {
        seqs[i] = aaSubmitSeq.fetch_add(1, std::memory_order_relaxed) + 1;
        if (!st[i]) aaUnfollowedSeq.store(seqs[i], std::memory_order_relaxed);
    }
    aaSubmitSeqNow.store(seqs.empty() ? 0 : seqs.back(), std::memory_order_relaxed);
    {  // focus_aa's work queued in these lists: submitted, with the rooms each list wrote after its trigger
        std::lock_guard<std::mutex> lock(aaJobLock);
        for (AaJob& j : aaJobs)
            for (UINT i = 0; i < n; ++i)
                if (!j.submitted && st[i] && j.gameList == cmds[i] && gens[i] == j.gen) {
                    j.submitted = true;
                    j.submitSeq = seqs[i];
                    const std::vector<ID3D12Resource*>& w = st[i]->roomWrites;
                    if (j.writeMark < w.size()) {
                        j.writtenAfter.assign(w.begin() + static_cast<std::ptrdiff_t>(j.writeMark), w.end());
                        const auto& info = st[i]->roomWriteInfo;
                        if (j.writeMark < info.size())
                            j.writtenAfterInfo.assign(info.begin() + static_cast<std::ptrdiff_t>(j.writeMark),
                                                      info.end());
                    }
                }
        for (FinalCapture& f : aaFinals)
            for (UINT i = 0; i < n; ++i)
                if (f.gameList == cmds[i] && gens[i] == f.gen) f.submitted = true;
        // Focus quality's jitter: the slots each list drew with, in submission order; a trigger's image takes the
        // lists submitted before it and its own list's slots before the trigger.
        std::lock_guard<std::mutex> watch(shiftWatchLock);
        for (UINT i = 0; i < n; ++i) {
            if (!st[i]) continue;
            for (AaJob& j : aaJobs)
                if (j.shiftFollowed && j.submitted && j.submitSeq == seqs[i]) {
                    uint32_t used = 0, latest = UINT32_MAX;
                    shiftSubmitted.take(j.shiftListSlots, j.shiftListLast, used, latest);
                    j.shiftSlot = shift_slot_resolve(used, latest);
                    j.shiftFollowed = false;
                }
            shiftSubmitted.add(st[i]->shiftSlots, st[i]->shiftLast);
        }
    }
    AcquireSRWLockExclusive(&closedLock);
    StateBook& book = queueBooks[q];
    for (UINT i = 0; i < n; ++i) {
        listQueue[cmds[i]] = q;
        if (!st[i]) {  // (a list whose barriers we didn't follow may have moved any room: the book starts over)
            if (mvv_on()) mvv_book_cleared(q, cmds[i]);
            book.s.clear();
            continue;
        }
        book.apply(st[i]->states);
        for (const auto& open : st[i]->splitOpen) book.forget(open.first);  // (a split barrier left open: unknown)
        const void* prev = nullptr;
        for (const auto& e : st[i]->states)
            if (e.first.first != prev) roomLastQueue[prev = e.first.first] = q, roomStateSeq[prev] = seqs[i];
        for (ID3D12Resource* w : st[i]->roomWrites) roomWriteSeq[w] = seqs[i];
        if (st[i]->roomWritesFull) roomWritesLostSeq = seqs[i];  // (its later writes not kept: any room may be one)
    }
    ReleaseSRWLockExclusive(&closedLock);
}
void comp_forget_book(const void* t) {
    AcquireSRWLockExclusive(&closedLock);
    for (auto& [q, book] : queueBooks) book.forget(t);
    roomLastQueue.erase(t);
    roomWriteSeq.erase(t);
    roomStateSeq.erase(t);
    ReleaseSRWLockExclusive(&closedLock);
}
// As closed_state, and whether that state is exact for `ours` (the list we record into): `why` null when it is
// (d3d12_multiview_logic.h carried_state_refusal), else why not.
bool closed_state_exact(ID3D12Resource* r, UINT sub, const void* ours, D3D12_RESOURCE_STATES& out, const char*& why) {
    CarriedRecord rec;
    rec.explicitBarrier = true;  // (only barriers are recorded)
    const D3D12_RESOURCE_DESC d = real_desc(r);
    rec.buffer = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    rec.simultaneous = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
    const void* ourQueue = nullptr;
    AcquireSRWLockShared(&closedLock);
    const ClosedState* c = nullptr;
    if (const auto it = closedStates.find({r, sub}); it != closedStates.end())
        c = &it->second;
    else if (const auto all = closedStates.find({r, UINT_MAX}); all != closedStates.end())
        c = &all->second;
    if (c) out = c->state, rec.submitted = c->submitted, rec.queue = c->queue;
    if (const auto q = listQueue.find(ours); q != listQueue.end()) ourQueue = q->second;
    ReleaseSRWLockShared(&closedLock);
    why = c ? carried_state_refusal(rec, ourQueue) : "no closed list left it a state";
    return c != nullptr;
}

// A room's state on `q` from that queue's book (framegen_msaa_vectors' list, run there after the game's submitted
// lists): ClosedState's `submitted` is never set by a submission, so a closed list's state can't say it ran first.
bool queue_book_state(ID3D12Resource* r, UINT sub, const void* q, D3D12_RESOURCE_STATES& out, const char*& why,
                      uint64_t& lastWrite, uint64_t& setSeq) {
    const bool simultaneous = (real_desc(r).Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
    uint32_t v = 0;
    bool found = false, other = false;
    AcquireSRWLockShared(&closedLock);
    if (const auto b = queueBooks.find(q); b != queueBooks.end()) found = b->second.get(r, sub, v);
    if (const auto it = roomLastQueue.find(r); it != roomLastQueue.end()) other = it->second != q;
    const auto w = roomWriteSeq.find(r);
    lastWrite = std::max(w == roomWriteSeq.end() ? 0 : w->second, roomWritesLostSeq);
    const auto m = roomStateSeq.find(r);
    setSeq = m == roomStateSeq.end() ? 0 : m->second;
    ReleaseSRWLockShared(&closedLock);
    why = book_refusal((opts.stages & kStagePost) != 0, found, v, simultaneous, other);
    out = static_cast<D3D12_RESOURCE_STATES>(v);
    return why == nullptr;
}

HRESULT STDMETHODCALLTYPE closeHook(List* l) {
    if (!ownCalls) aa_close(l);  // (an eye still armed with no draw after its trigger: declined, never run here)
    HookClock clock(kHookLists);
    std::shared_ptr<const CompSet> unused;  // (let go after the game's Close)
    if (!ownCalls) {
        ListState& s = state_of(l);
        if (s.grp.draws) group_flush(l, s, kGrpClose);
        if (s.liveK) live_close(l, s);  // (live eyes' constants: our buffer back to common)
        finish_pass(l, s);
        flush_writes(s);
        comp_close(l, s);  // (focus textures: each one this list moved back to kCompRest)
        if (s.comp && !comp_used(s) && !compKeepListSets.load(std::memory_order_relaxed))
            unused = comp_let_go(s);  // (none of it used: nothing to keep for its execution)
        if (opts.stages & (kStageDlss | kStagePost)) note_closed(l, s);  // (stage 1: a slice fill's source state)
        s.eiBatch.open = false;
        arg_ring_close(l, s);
        prof_list_close(l, s);
        lg_list_close(l);  // (live gpu time: the list's whole pair and its queries resolved)
    }
    return closeOriginal(l);
}
ExecuteFn executeOriginal;
std::atomic<bool> ringByFramesSaid{false};
// Each list's slots are stamped (and marked submitted) before the lists go to the queue: a list the game resets on
// another thread as soon as ExecuteCommandLists returns can then neither give back slots still in flight nor race
// with us on them. Our fence's value is taken first and signalled right after the game's lists, under one lock.
void stamp_lists(const std::vector<ListState*>& ours, int qi, uint64_t value) {
    for (ListState* s : ours) {
        s->submitted = true;  // (its slots are never given back at its reset: stamped, or held for good)
        if (qi < 0) continue;
        const uint64_t stamp = DescriptorRing::stamp_of(static_cast<uint32_t>(qi), value);
        for (const ListState::RingUse& u : s->ringUses) {
            std::lock_guard<std::mutex> lock(u.heap->ringLock);
            u.heap->ring.submit(u.at, u.n, stamp);
        }
        for (const std::shared_ptr<Probe>& p : s->probes) {
            p->value.store(value, std::memory_order_release);
            p->queue.store(qi, std::memory_order_release);
        }
    }
}

}  // namespace impl
}  // namespace simqvfr::mv12
