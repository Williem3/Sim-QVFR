// The deferred redraw's list recorded at a submission; ExecuteCommandLists and the last hooks.
#include "engine/multiview/deferred_submit.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/sky_eye.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/ghost_probe.h"
#include "engine/multiview/post_prepare.h"
#include "engine/multiview/final_pass.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/msaa_vectors.h"
#include "engine/multiview/object_volumes.h"
#include "engine/multiview/deferred_camera.h"
#include "engine/multiview/live_mirror.h"
#include "engine/multiview/live_gpu_time.h"
#include "engine/multiview/live_ahead.h"

namespace simqvfr::mv12 {
namespace impl {

void aa_deferred_body(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    aaBookStart = ticks();
    struct BookAtExit {
        ~BookAtExit() { aa_book_done(); }
    } bookAtExit;
    std::vector<FinalCapture> finals;
    std::vector<AaJob> mine;
    {
        std::lock_guard<std::mutex> lock(aaJobLock);
        for (auto it = aaFinals.begin(); it != aaFinals.end();)
            if (it->submitted && std::find(cmds, cmds + n, it->gameList) != cmds + n) {
                finals.push_back(std::move(*it));
                it = aaFinals.erase(it);
            } else {
                ++it;
            }
        if (finals.empty()) return;
        for (auto it = aaJobs.begin(); it != aaJobs.end();)  // (the work its lists queued, submitted by now)
            if (it->submitted) {
                mine.push_back(std::move(*it));
                it = aaJobs.erase(it);
            } else {
                ++it;
            }
        aaJobCount.store(static_cast<uint32_t>(aaJobs.size()), std::memory_order_relaxed);
    }
    for (size_t i = 0; i + 1 < finals.size(); ++i)
        aa_count("a final pass captured again before ours ran (the later one drawn)");
    const FinalCapture& f = finals.back();
    struct Shown {  // (each final pass counted once: per eye, its focus view AA'd or plain)
        bool aa[2] = {};
        ~Shown() { aa_shown(aa[0], aa[1]); }
    } shown;
    {  // A descriptor range the game rewrote between recording and submission (legal in a volatile range: read at
        // execution) would leave our barriers on the textures it used to name: its reads listed again now.
        bool same = true;
        auto sameReads = [&](const FinalCapture& c) {
            std::vector<ID3D12Resource*> now;
            const char* why = c.shape ? aa_table_reads(*c.shape, c.gameTables, now) : "no shape";
            bool ok = !why && now.size() == c.reads.size();
            for (size_t i = 0; ok && i < now.size(); ++i)
                ok = std::find(c.reads.begin(), c.reads.end(), now[i]) != c.reads.end();
            return ok;
        };
        same = sameReads(f);
        for (const FinalCapture& t : f.tail) same = same && sameReads(t);
        if (!same) {
            aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
            aaSpliceDropped.fetch_add(mine.size(), std::memory_order_relaxed);
            aa_count("deferred: a descriptor the final pass reads was rewritten after it was recorded");
            for (size_t i = 0; i < mine.size(); ++i) aa_count("deferred: its final pass's descriptors were rewritten");
            if (f.plan.upTex) up_hold(kUpHoldDescriptors);
            if (say(kSayFocusAaDeferred, 8))
                logf(
                    "d3d12 multiview: focus aa: deferred: the final pass's descriptors were rewritten after it was "
                    "recorded (a volatile range): not drawn again, %s",
                    aa_redraw_stands(f.plan));
            return;
        }
    }
    // (a capture from frames ago: its ring slots and the game's descriptors may have moved on)
    if (f.frame + 2 < frames.load(std::memory_order_relaxed) + 1) {
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        aaSpliceDropped.fetch_add(mine.size(), std::memory_order_relaxed);
        for (size_t i = 0; i < mine.size(); ++i) aa_count("deferred: its final pass capture is frames old");
        if (f.plan.upTex) up_hold(kUpHoldOld);
        return;
    }
    // What the game wrote after the final pass in this submission (its own list after it, the lists after that one):
    // a texture the final pass reads among them would be read as written later.
    std::vector<ID3D12Resource*> later;
    // (the submission's lists, for a read-only texture read as it is: read_as_is_refusal; the submitting thread owns
    // them for this call)
    std::vector<const ListState*> submission;
    bool allFollowed = true;
    AcquireSRWLockShared(&listLock);
    bool after = false, laterFull = false;
    for (UINT i = 0; i < n; ++i) {
        const auto it = lists.find(reinterpret_cast<List*>(cmds[i]));
        allFollowed = allFollowed && it != lists.end() && it->second;
        if (it == lists.end() || !it->second) continue;
        submission.push_back(it->second.get());
        const std::vector<ID3D12Resource*>& w = it->second->allWrites;
        if ((cmds[i] == f.gameList || after) && it->second->allWritesFull) laterFull = true;
        if (cmds[i] == f.gameList) {
            after = true;
            if (f.writesMark < w.size())
                later.insert(later.end(), w.begin() + static_cast<std::ptrdiff_t>(f.writesMark), w.end());
        } else if (after) {
            later.insert(later.end(), w.begin(), w.end());
        }
    }
    ReleaseSRWLockShared(&listLock);
    const auto dropJobs = [&](const char* why) {
        aaSpliceDropped.fetch_add(mine.size(), std::memory_order_relaxed);
        for (size_t i = 0; i < mine.size(); ++i) aa_count(why);
    };
    const std::shared_ptr<DeferredRing> r = deferred_ring(q);
    if (!r) {
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        if (f.plan.upTex) up_hold(kUpHoldNoList);
        return dropJobs("deferred: no list of ours for that queue (the focus views keep the drawn scene)");
    }
    std::vector<FinalCapture> released;  // (destroyed after the ring's lock below is let go)
    std::lock_guard<std::mutex> ringLock(r->lock);
    const uint32_t slot = static_cast<uint32_t>(r->next % DeferredRing::kSlots);
    if (r->fence->GetCompletedValue() < r->value[slot]) {
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        if (f.plan.upTex) up_hold(kUpHoldRingBusy);
        return dropJobs("deferred: our lists' ring is busy");
    }
    released.swap(r->held[slot]);
    // The queue's book after the game's whole submission, which queue moved each resource last, and which
    // submission wrote each room last.
    // (only the entries of the textures this frame's work touches: the whole book is every texture the game moves)
    StateBook book;
    std::unordered_map<const void*, const void*> lastQueue;
    std::unordered_map<const void*, uint64_t> seqOf;
    // (the final pass's reads, then its display tail's reads and targets: each moved to a read state below)
    std::vector<ID3D12Resource*> reads = f.reads;
    std::vector<uint32_t> readWhere = f.readWhere;
    for (const FinalCapture& t : f.tail) {
        for (ID3D12Resource* x : t.reads)
            if (std::find(reads.begin(), reads.end(), x) == reads.end()) reads.push_back(x);
        for (ID3D12Resource* x : t.tailTargets)
            if (std::find(reads.begin(), reads.end(), x) == reads.end()) reads.push_back(x);
    }
    std::vector<const void*> need(reads.begin(), reads.end());
    for (const AaJob& j : mine) need.insert(need.end(), {j.in[0], j.in[1], j.in[2], j.target, j.exposure});
    AcquireSRWLockShared(&closedLock);
    const auto bookIt = queueBooks.find(q);
    for (const void* res : need) {
        if (!res) continue;
        if (bookIt != queueBooks.end())
            if (const auto e = bookIt->second.s.find(res); e != bookIt->second.s.end()) book.s[res] = e->second;
        if (const auto it = roomLastQueue.find(res); it != roomLastQueue.end()) lastQueue[res] = it->second;
        if (const auto it = roomWriteSeq.find(res); it != roomWriteSeq.end()) seqOf[res] = it->second;
    }
    ReleaseSRWLockShared(&closedLock);
    submitBook = &book;
    submitQueue = q;
    submitLastQueue = &lastQueue;
    // The final pass's reads first: a frame whose redraw can't be exact runs none of its focus AA (the game list's
    // redraw stands). Each read from the state the book holds (a read state as it is; any other moved there and back).
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    const char* why = laterFull ? "a list after it wrote more textures than are tracked" : nullptr;
    size_t whyAt = SIZE_MAX, at = 0;  // (the read it is about)
    for (ID3D12Resource* res : reads) {
        if (why) break;
        whyAt = at++;
        if (std::find(later.begin(), later.end(), res) != later.end()) {
            why = "a texture it reads is written again later in the game's submission";
            break;
        }
        D3D12_RESOURCE_STATES st{};
        const char* w = "";
        if (!deferred_read_state(res, st, w)) {
            // (a read-only texture the game's pass read here with no barrier: read as it is, no barrier of ours)
            bool barrier = false, written = false;
            for (const ListState* ls : submission) {
                const auto b = ls->states.lower_bound({res, 0});
                barrier = barrier || (b != ls->states.end() && b->first.first == res);
                written = written || ls->allWritesFull ||
                          std::find(ls->allWrites.begin(), ls->allWrites.end(), res) != ls->allWrites.end();
            }
            const char* asIs =
                read_as_is_refusal(static_cast<uint32_t>(real_desc(res).Flags), allFollowed, barrier, written);
            if (asIs) {
                why = w;
                break;
            }
            static SeenOnce<const void*, 32> asIsSaid;
            static std::mutex asIsLock;
            bool tell = false;
            {
                std::lock_guard<std::mutex> lock(asIsLock);
                tell = asIsSaid.first(res);
            }
            if (tell)
                logf(
                    "d3d12 multiview: focus aa: deferred: %s read as it is (made read-only, no barrier on it or write "
                    "to it in the game's submission, which read it there: COMMON promoted implicitly, or a read "
                    "state; no barrier of ours), not refused for: %s",
                    describe_read(res, whyAt < readWhere.size() ? readWhere[whyAt] : UINT32_MAX).c_str(), w);
            continue;
        }
        if (st & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) continue;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    }
    if (why) {
        submitBook = nullptr;
        submitQueue = nullptr;
        submitLastQueue = nullptr;
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        aa_count("deferred: the final pass not drawn again (a texture it reads)");
        if (f.plan.upTex) up_hold(kUpHoldRead);
        if (say(kSayFocusAaDeferred, 8)) {
            const std::string what =
                whyAt < reads.size()
                    ? describe_read(reads[whyAt], whyAt < readWhere.size() ? readWhere[whyAt] : UINT32_MAX)
                    : std::string("(a later list)");
            logf(
                "d3d12 multiview: focus aa: the final pass not drawn again in our deferred list: %s: %s (%s, no focus "
                "AA this frame)",
                why, what.c_str(), aa_redraw_stands(f.plan));
        }
        return dropJobs("deferred: its final pass can't be drawn again exactly (the line above)");
    }
    aa_book_done();  // (from here: our list's recording, the focus AA, the submission)
    Own own;
    ID3D12GraphicsCommandList* l = r->list.Get();
    deferredRecording = l;
    struct NotRecording {
        ~NotRecording() { deferredRecording = nullptr; }
    } notRecording;
    if (FAILED(r->alloc[slot]->Reset()) || FAILED(l->Reset(r->alloc[slot].Get(), nullptr))) {
        submitBook = nullptr;
        submitQueue = nullptr;
        submitLastQueue = nullptr;
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        if (f.plan.upTex) up_hold(kUpHoldReset);
        return dropJobs("deferred: our list didn't reset");
    }
    // (focus textures: our list moves none until a job's set does; each moved back to kCompRest before its close)
    ListState& deferredState = state_of(l);
    deferredState.compStates.clear();
    deferredState.comp.reset();
    const uint64_t timedList = prof::begin(l);  // (the GPU profile: our list whole, and its parts below)
    uint64_t done = 0;
    if (f.plan.sceneTex && !mine.empty() && packingFound.load(std::memory_order_relaxed)) {
        const uint64_t timedCam = prof::begin(l);
        cam_shift_from(mine);
        const char* no = camera_motion(l, f, finals.back().readRefs);
        prof::end(l, timedCam, prof::kDeferredPrep);
        if (no) {  // (without it the ground would smear)
            if (say(kSayFocusAaCamera, 8)) logf("d3d12 multiview: focus aa: %s: no focus AA this frame", no);
            aaSpliceDropped.fetch_add(mine.size(), std::memory_order_relaxed);
            for (size_t i = 0; i < mine.size(); ++i) aa_count(no);
            mine.clear();
        }
    }
    uint64_t ranFrame[2] = {};  // (each eye's focus AA recorded here: the gate's once this list is submitted)
    for (const AaJob& j : mine) {
        if (j.frame + 1 < f.frame) {  // (queued more than a frame before this final pass: not this frame's)
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("deferred: queued more than a frame before the final pass");
            continue;
        }
        // Our list runs after the game's whole submission and the final pass we draw again reads its rooms as they
        // are then: the focus AA takes the same end-of-submission contents. A room written after the trigger is
        // named once (what wrote it, which slices), not refused.
        say_written_after(j, seqOf);
        // The chain off: the final pass reads our scene copy, so the work is "ours in, ours out" (deferred_ours).
        const bool oursPath = f.plan.sceneTex != nullptr;
        if (!oursPath && std::find(f.reads.begin(), f.reads.end(), j.target) == f.reads.end()) {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("deferred: its hand-back target isn't read by the final pass (the AA would never be seen)");
            if (say(kSayFocusAaTargetNotRead, 4))
                logf(
                    "d3d12 multiview: focus aa: eye %d's hand-back target %p isn't among the final pass's %zu reads: "
                    "not done",
                    j.eye, static_cast<void*>(j.target), f.reads.size());
            continue;
        }
        FocusAaInputs a;
        a.list = l;
        a.eye = j.eye;
        a.colour = j.in[0], a.depth = j.in[1], a.motion = j.in[2];
        a.gameOutput = j.target;
        a.gameOutputState = -1;  // (the book's)
        a.jitter[0] = j.jitter[0], a.jitter[1] = j.jitter[1];
        a.motionScale[0] = j.motionScale[0], a.motionScale[1] = j.motionScale[1];
        a.flags = j.flags;
        a.exactOnly = true;
        job_shift(j, a);  // (focus quality: the shift its image was drawn with, told the upscaler with the jitter)
        if (oursPath) {
            const char* no = deferred_ours(j, f, a, finals.back().readRefs);
            if (no) {
                aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
                aa_count(no);
                if (say(kSayFocusAaOurs, 8))
                    logf("d3d12 multiview: focus aa: deferred: eye %d not done: %s", j.eye, no);
                continue;
            }
        }
        if (j.exposure) {
            const uint64_t timedExposure = prof::begin(l);
            deferred_exposure(l, j, a);
            prof::end(l, timedExposure, prof::kDeferredPrep);
        }
        // (the job's list's set: its focus views read and handed back where that list drew them, never slice 1)
        deferredState.comp = j.comp, deferredState.compEpoch = j.compEpoch, deferredState.compSlot = j.compSlot;
        spliceGameList = j.gameList;  // (the mod's upscaler matches the trigger's list: FocusUpscale::gameList)
        const uint64_t timed = prof::begin(l);
        const int ran = focus_aa(a);
        prof::end(l, timed, prof::kUpscale);
        spliceGameList = nullptr;
        if (ran == 1) {
            if (j.comp) {  // (its output into this set's focus views or our scene copy of them: a hand-back)
                compHanded.store(true, std::memory_order_relaxed);
                compHandedEpoch.store(j.compEpoch, std::memory_order_relaxed);
            }
            if (opts.framegen) fg_focus_after(l, j.eye, j.frame);  // (its vectors and depth, ours, into the ring)
            if (opts.framegen) fg_focus_shift(j.eye, j.frame, a.coreShift);
            ++done;
            shown.aa[j.eye & 1] = true;
            aaSiteDone[j.site].fetch_add(1, std::memory_order_relaxed);
            aaRecFrame[j.eye & 1].store(j.frame, std::memory_order_relaxed);
            ranFrame[j.eye & 1] = j.frame;
            if (aaRanAtRecordForTests.load(std::memory_order_relaxed)) {
                aaRanFrame[j.eye & 1].store(j.frame, std::memory_order_relaxed);
                aaRanMs[j.eye & 1].store(GetTickCount64(), std::memory_order_relaxed);
            }
        } else {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("deferred: focus_aa refused (its line says why)");
        }
    }
    submitBook = nullptr;
    submitQueue = nullptr;
    submitLastQueue = nullptr;
    bool redrawn = false;
    // One captured pass drawn again: its state bound, into `rtvs` over its viewport.
    const auto redraw = [&](const FinalCapture& c, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, UINT nRtv) {
        l->SetDescriptorHeaps(c.heapN, c.heaps);
        l->SetGraphicsRootSignature(c.root.Get());
        l->SetPipelineState(c.pso.Get());
        for (UINT i = 0; i < c.shape->params.size() && i < 64; ++i) {
            const TableShape& ts = c.shape->params[i];
            switch (ts.type) {
                case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                    if (c.tables[i]) l->SetGraphicsRootDescriptorTable(i, {c.tables[i]});
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                    if (ts.constants && !c.consts.empty())
                        l->SetGraphicsRoot32BitConstants(i, ts.constants, &c.consts[i * 64], 0);
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_CBV:
                    if (c.cbv[i]) l->SetGraphicsRootConstantBufferView(i, c.cbv[i]);
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_SRV:
                    if (c.srv[i]) l->SetGraphicsRootShaderResourceView(i, c.srv[i]);
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_UAV:
                    if (c.uav[i]) l->SetGraphicsRootUnorderedAccessView(i, c.uav[i]);
                    break;
                default:
                    break;
            }
        }
        l->IASetPrimitiveTopology(c.topology);
        for (UINT v = 0; v < 16; ++v)
            if (c.vbMask >> v & 1) l->IASetVertexBuffers(v, 1, &c.vbs[v]);
        if (c.hasIb) l->IASetIndexBuffer(&c.ib);
        l->OMSetRenderTargets(nRtv, rtvs, FALSE, nullptr);
        l->RSSetViewports(1, &c.plan.vp);
        l->RSSetScissorRects(1, &c.plan.sc);
        l->OMSetBlendFactor(c.blend);
        l->OMSetStencilRef(c.stencilRef);
        if (c.viewMaskSet) {
            ComPtr<ID3D12GraphicsCommandList1> l1;
            if (SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l1)))) l1->SetViewInstanceMask(c.viewMask);
        }
        if (c.shadingRateSet) {
            ComPtr<ID3D12GraphicsCommandList5> l5;
            if (SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l5)))) l5->RSSetShadingRate(c.shadingRate, c.combiners);
        }
        if (c.draw.indexed)
            l->DrawIndexedInstanced(c.draw.count, c.draw.instances, c.draw.start, c.draw.baseVertex,
                                    c.draw.startInstance);
        else
            l->DrawInstanced(c.draw.count, c.draw.instances, c.draw.start, c.draw.startInstance);
    };
    {
        if (!to.empty()) {
            const uint64_t timedTo = prof::begin(l);
            barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
            prof::end(l, timedTo, prof::kDeferredPrep);
        }
        // The display tail first (the chain off): each pass into its rooms' slice 1, the first reading the scene copy
        // the focus AA just wrote; then the final pass reads them.
        const uint64_t timedTail = f.tail.empty() ? 0 : prof::begin(l);
        for (const FinalCapture& t : f.tail) {
            std::vector<D3D12_RESOURCE_BARRIER> rt, unrt;
            if (t.tailOurs) {  // (ours, at rest: drawn into, back to rest)
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {t.tailOurs.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, kTailOursRest,
                                D3D12_RESOURCE_STATE_RENDER_TARGET};
                barrierOriginal(l, 1, &b);
                redraw(t, t.tailRtvs, t.tailRtN);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                barrierOriginal(l, 1, &b);
                continue;
            }
            for (ID3D12Resource* x : t.tailTargets) {
                D3D12_RESOURCE_STATES now = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;  // (as `to` left it)
                for (const D3D12_RESOURCE_BARRIER& b : back)
                    if (b.Transition.pResource == x) now = b.Transition.StateBefore;
                if (std::none_of(to.begin(), to.end(),
                                 [&](const D3D12_RESOURCE_BARRIER& b) { return b.Transition.pResource == x; })) {
                    const char* w = "";
                    if (!deferred_read_state(x, now, w)) now = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                }
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {x, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, now, D3D12_RESOURCE_STATE_RENDER_TARGET};
                rt.push_back(b);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                unrt.push_back(b);
            }
            if (!rt.empty()) barrierOriginal(l, static_cast<UINT>(rt.size()), rt.data());
            redraw(t, t.tailRtvs, t.tailRtN);
            if (!unrt.empty()) barrierOriginal(l, static_cast<UINT>(unrt.size()), unrt.data());
        }
        if (!f.tail.empty() && say(kSayTailDeferred, 8))
            logf(
                "d3d12 multiview: post: focus aa: the display tail's %zu pass(es) drawn again in our deferred list "
                "before the final pass (the first from the scene copy with the focus AA in it)",
                f.tail.size());
        prof::end(l, timedTail, prof::kTailDeferred);
        const uint64_t timedFinal = prof::begin(l);
        if (f.plan.comp) {  // (focus textures: the final pass's set, its reads moved from kCompRest)
            deferredState.comp = f.comp, deferredState.compEpoch = f.compEpoch;
            comp_reads_ready(l, deferredState, f.plan);
        }
        // (focus quality: an eye not upscaled holds the last image a few lists, then the current frame's own views)
        const bool upLook = f.plan.upTex && f.plan.nUpSwaps;
        const UpLook look = up_look_now(upLook, shown.aa[0] && shown.aa[1]);
        if (upLook && look != UpLook::kCurrent && !upSceneForTests.load(std::memory_order_relaxed)) {
            // (focus quality: the final pass reads focus AA's output at the output's size, not the scene copy)
            FinalCapture& up = finals.back();
            std::memcpy(up.tables, up.upTables, sizeof(up.tables));
            if (say(kSayFocusUpscale, 4))
                logf(
                    "d3d12 multiview: focus upscale: deferred: the final pass drawn again at %.0fx%.0f from our "
                    "output texture %p (the focus views upscaled from the drawn size)",
                    f.plan.vp.Width, f.plan.vp.Height, static_cast<void*>(f.plan.upTex));
        }
        redraw(f, &f.plan.oursRtv, 1);
        prof::end(l, timedFinal, prof::kFinalDeferred);
        if (!back.empty()) barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
        // (no post-draw or final-pass counts: the game list's redraw of this pass counted them)
        DXGI_FORMAT copyFormat;
        {
            std::lock_guard<std::mutex> lock(post.finalLock);
            copyFormat = post.finalCopy;
        }
        const uint64_t timedPublish = prof::begin(l);
        // (focus quality: both, or the image held; the current frame's views published as both)
        deferredUpDone = look == UpLook::kCurrent ? 3 : (shown.aa[0] ? 1 : 0) | (shown.aa[1] ? 2 : 0);
        const uint64_t pub0 = upPublished.load(std::memory_order_relaxed);
        final_publish(l, f.plan, f.finalTarget, copyFormat, true);
        if (look == UpLook::kCurrent && upPublished.load(std::memory_order_relaxed) != pub0)
            upCurrent.fetch_add(1, std::memory_order_relaxed);
        deferredUpDone = -1;
        prof::end(l, timedPublish, prof::kFinalPublish);
        redrawn = true;
    }
    prof::end(l, timedList, prof::kDeferredList);
    comp_close(l, deferredState);  // (COMMON again: the next list, any thread or queue, finds them there)
    deferredState.compStates.clear();
    deferredState.comp.reset();
    if (FAILED(l->Close()) || aaCloseFailForTests.load(std::memory_order_relaxed)) {
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        aa_count("deferred: our list didn't close");
        if ((ranFrame[0] || ranFrame[1]) && say(kSayAaNotClosed, 8))
            log_line(
                "d3d12 multiview: focus aa: deferred: our list didn't close: its focus AA not counted as run (the "
                "focus quality gate sees the eyes out)");
        shown.aa[0] = shown.aa[1] = false;
        if (f.plan.upTex) up_hold(kUpHoldClose);  // (its publish recorded, never submitted)
        return;
    }
    ID3D12CommandList* ours[] = {l};
    executeOriginal(q, 1, ours);
    for (int e = 0; e < 2; ++e)  // (focus quality's gate: an eye runs once its list is submitted)
        if (ranFrame[e]) {
            aaRanFrame[e].store(ranFrame[e], std::memory_order_relaxed);
            aaRanMs[e].store(GetTickCount64(), std::memory_order_relaxed);
        }
    q->Signal(r->fence.Get(), ++r->counter);
    r->value[slot] = r->counter;
    fg_check_submitted(l, r->fence.Get(), r->counter);  // (the vector check's patches recorded in it, if any)
    ++r->next;
    {
        std::lock_guard<std::mutex> lock(deferredLastLock);
        deferredLastFence = r->fence;
        deferredLastQueue = q;
        deferredLastValue = r->counter;
        deferredLastFrame = frames.load(std::memory_order_relaxed);  // (frame() closes this frame next)
        deferredLastDevice = r->device;
    }
    r->held[slot].push_back(std::move(finals.back()));  // (until this slot's fence passed)
    aaDeferredLists.fetch_add(1, std::memory_order_relaxed);
    if (redrawn) aaFinalsDone.fetch_add(1, std::memory_order_relaxed);
    aaSpliced.fetch_add(done, std::memory_order_relaxed);
    if (say(kSayFocusAaDeferred, 8))
        logf(
            "d3d12 multiview: focus aa: deferred list submitted after the game's submission on queue %p: %llu focus "
            "view(s) anti-aliased, final pass %s",
            static_cast<void*>(q), static_cast<unsigned long long>(done), redrawn ? "drawn again" : "NOT drawn again");
}
std::recursive_mutex& submit_lock(const void* q) {
    std::lock_guard<std::mutex> lock(submitLocksLock);
    std::unique_ptr<std::recursive_mutex>& m = submitLocks[q];
    if (!m) m = std::make_unique<std::recursive_mutex>();
    return *m;
}
void STDMETHODCALLTYPE executeHook(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    if (ownCalls || !n || !cmds) {
        if (ownCalls) own_passed(ownExecutes);
        return executeOriginal(q, n, cmds);
    }
    sky_submitted(q, n, cmds);  // (the sky's own map: its lists' order, before they run)
    struct SkyBook {            // (... booked as submitted only once forwarded: a list counts as earlier only then)
        ID3D12CommandQueue* q;
        UINT n;
        ID3D12CommandList* const* cmds;
        ~SkyBook() { sky_submit_booked(q, n, cmds); }
    } skyBook{q, n, cmds};
    std::vector<std::shared_ptr<const CompSet>> letGo;  // (focus textures: released as the hook returns, last)
    // (focus_aa's triggers: the book's update, the game's call, our deferred list and our fence one step per queue,
    // so two threads submitting on one queue never leave the book ahead of what ran)
    std::unique_lock<std::recursive_mutex> ordered;
    if (aa_auto()) ordered = std::unique_lock<std::recursive_mutex>(submit_lock(q));
    note_submitted(q, n, cmds);  // (the states those lists' barriers leave: the queue's book, for our deferred list)
    live_mirror_submitted(q, n, cmds);  // (our mirror pass's textures: one queue only)
    lg_submitted(n, cmds);              // (live gpu time: their pairs read four frames on)
    if (ghostProbeOn.load(std::memory_order_relaxed)) ghost_submitted(q, n, cmds);  // (the probe's frames: GPU order)
    // The game's whole submission as it made it, then focus_aa's deferred list (before our fence's signal: the ring
    // slots our redraw's tables use stay ours until it ran).
    const auto run = [&] {
        // ([experiment] ace_multiview_live_patch_ahead: our list of patches before each list that recorded them)
        const auto forward = [&](UINT count, ID3D12CommandList* const* batch, UINT beforeWriter) {
            if (!live_ahead_submit(q, count, batch, beforeWriter)) executeOriginal(q, count, batch);
        };
        fog_execute(q, n, cmds, forward);
        if (mvv_on()) mvv_submitted(q, n, cmds);  // ([experiment] framegen_msaa_vectors: once the call returned)
        if (vol_wanted()) vol_game_submitted(q, n, cmds);  // ([experiment] ace_object_motion: its lists' proof)
        aa_deferred(q, n, cmds);
    };
    if (focusCullMode.load(std::memory_order_relaxed) == 1) cull_submitted(n, cmds);  // (stage 3's order check)
    if (compSetsAlive.load(std::memory_order_relaxed)) comp_submitted(n, cmds, letGo);
    std::vector<ListState*> ours;
    AcquireSRWLockShared(&listLock);
    for (UINT i = 0; i < n; ++i) {
        // (a graphics list's ID3D12CommandList is the same object: the key the hooks keep its state by)
        const auto it = lists.find(reinterpret_cast<List*>(cmds[i]));
        if (it != lists.end() && it->second && (!it->second->ringUses.empty() || !it->second->probes.empty()))
            ours.push_back(it->second.get());
    }
    ReleaseSRWLockShared(&listLock);
    if (ours.empty()) return run();
    if (opts.ringByFrames) {  // (stamped with the frame: free kRingFrames frames on, completed_values)
        if (!ringByFramesSaid.exchange(true))
            logf(
                "d3d12 multiview: our ring slots (heap tail, argument ring) freed %llu frames after their submission "
                "(no fence of ours on the game's queues: ace_multiview_ring_by_frames=1, or the hook refused)",
                static_cast<unsigned long long>(kRingFrames));
        stamp_lists(ours, 0, frames.load(std::memory_order_relaxed) + 1);
        return run();
    }
    const int qi = queue_index(q);
    if (qi < 0) {
        stamp_lists(ours, -1, 0);
        return run();
    }
    QueueFence& f = queueFences[qi];
    AcquireSRWLockExclusive(&f.signalLock);  // (two threads submitting on one queue: signalled in value order)
    const uint64_t value = f.value.fetch_add(1) + 1;
    stamp_lists(ours, qi, value);
    run();
    {
        Own own;
        q->Signal(f.fence.Get(), value);
    }
    ReleaseSRWLockExclusive(&f.signalLock);
}

// Enhanced barriers and render passes: slice 1's states can't be followed through them (the game names its own
// subresource ranges and layouts). On a room texture: off for the session, as the game asks from here on.
void STDMETHODCALLTYPE enhancedBarrierHook(ID3D12GraphicsCommandList7* l, UINT32 n, const D3D12_BARRIER_GROUP* groups) {
    HookClock clock(kHookLists);
    grp_flush(l, kGrpBarrier);
    if (!ownCalls) ei_cut(state_of(l), kEiCutBarrier);  // (its buffer barriers' states aren't followed)
    if (!ownCalls && groups && aa_auto()) {  // (a texture an enhanced barrier names: its state isn't followed)
        AcquireSRWLockExclusive(&createdLock);
        for (UINT32 g = 0; g < n; ++g)
            if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE)
                for (UINT32 i = 0; i < groups[g].NumBarriers; ++i)
                    enhancedNamed.insert(groups[g].pTextureBarriers[i].pResource);
        ReleaseSRWLockExclusive(&createdLock);
    }
    if (!ownCalls && groups) sky_note_enhanced(n, groups);  // (the sky state log: an enhanced barrier on its maps)
    if (!ownCalls && groups && cull_on())  // (focus culling: a culling buffer's enhanced barrier isn't mirrored)
        for (UINT32 g = 0; g < n; ++g)
            if (groups[g].Type == D3D12_BARRIER_TYPE_BUFFER)
                for (UINT32 i = 0; i < groups[g].NumBarriers; ++i)
                    if (cull_followed(groups[g].pBufferBarriers[i].pResource))
                        cull_off(
                            "the game used an enhanced barrier on a culling buffer (only legacy barriers are "
                            "mirrored onto ours)");
    if (!ownCalls && groups && !failed.load(std::memory_order_relaxed))
        for (UINT32 g = 0; g < n; ++g)
            if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE)
                for (UINT32 i = 0; i < groups[g].NumBarriers; ++i)
                    if (room_of(groups[g].pTextureBarriers[i].pResource)) {
                        fail_safe(
                            "the game used enhanced barriers on a room texture (slice 1's layout can't be followed)");
                        break;
                    }
    enhancedBarrierOriginal(l, n, groups);
}
void STDMETHODCALLTYPE renderPassHook(ID3D12GraphicsCommandList4* l, UINT n,
                                      const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts,
                                      const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS flags) {
    HookClock clock(kHookLists);
    grp_flush(l, kGrpTargets);
    if (!ownCalls) state_of(l).renderPass = true;
    if (!ownCalls && !failed.load(std::memory_order_relaxed)) {
        View v;
        bool room = ds && view_of(ds->cpuDescriptor, v);
        for (UINT i = 0; i < n && rts && !room; ++i) room = view_of(rts[i].cpuDescriptor, v);
        if (room)
            fail_safe("the game began a render pass on a room texture (its targets can't be bound through our views)");
    }
    renderPassOriginal(l, n, rts, ds, flags);
}
EndPassFn endPassOriginal;
void STDMETHODCALLTYPE endPassHook(ID3D12GraphicsCommandList4* l) {
    if (!ownCalls && !(grpTest.load(std::memory_order_relaxed) & kGrpTestPassStays)) {
        static std::atomic<bool> passSaid{false};
        ListState& s = state_of(l);
        if (s.renderPass && s.grp.on && !passSaid.exchange(true))
            logf(
                "d3d12 multiview: focus groups: a render pass ended in a list that records groups: its stereo draws "
                "after it are grouped again (inside one they stay per draw)");
        s.renderPass = false;
    }
    endPassOriginal(l);
}

constexpr char kTonemap[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
cbuffer M : register(b0) { uint passThrough; };
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {
    float3 c = max(src[p].rgb, 0);
    // The game's final output as it is (F1b post); the debug view: Reinhard, then about gamma 2 (no post run).
    dst[p] = passThrough ? float4(saturate(src[p].rgb), 1) : float4(sqrt(c / (1 + c)), 1);
})";

bool debug_setup() {
    if (debug.pso) return true;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kTonemap, sizeof(kTonemap) - 1, "mv12_tonemap", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &code, &errors)))
        return false;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, ranges};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 1};
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(
            rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&debug.root))))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = debug.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&debug.pso))) ||
        FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&debug.heap))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&debug.fence))))
        return false;
    for (auto& a : debug.allocators)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, debug.allocators[0].Get(), nullptr,
                                         IID_PPV_ARGS(&debug.list))))
        return false;
    debug.list->Close();
    debug.list->SetName(L"sim-qvfr focus image list");
    debug.heap->SetName(L"sim-qvfr focus image heap");
    debug.pso->SetName(L"sim-qvfr focus image tonemap");
    return true;
}
// Written whole or not at all: a temporary file, then renamed over the name (a reader never sees half a file).
bool write_file(const std::filesystem::path& f, const std::vector<uint8_t>& data) {
    const std::filesystem::path tmp = f.wstring() + L".tmp" + std::to_wstring(GetCurrentThreadId());
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!out) return false;
    }
    if (!MoveFileExW(tmp.c_str(), f.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

}  // namespace impl
}  // namespace simqvfr::mv12
