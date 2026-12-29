// The public calls: the focus views handed to the compositor, switches and counters.
#include "engine/multiview/api_focus.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/ghost_audit.h"
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/mask_scaled.h"
#include "engine/multiview/slice1_fresh.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/deferred_submit.h"
#include "engine/multiview/start.h"
#include "engine/multiview/focus_frame.h"
#include "engine/multiview/api_debug.h"

namespace simqvfr::mv12 {

int focus_copy(ID3D12GraphicsCommandList* l, const FocusSource& src, int eye, ID3D12Resource* ours,
               D3D12_RESOURCE_STATES oursState) {
    Room r{};
    if (!l || !ours || !src.room || eye < 0 || eye > 1 || !(opts.stages & kStageDlss) || !is_active() || post_blocked())
        return 0;
    grp_flush(l, kGrpOurs);
    ListState& ls = state_of(l);
    // Focus textures: a source names the list's set's texture; a room (slice 1) or another set's is refused.
    Companion* comp = comp_by_tex(ls, src.room);
    if (ls.comp && !comp) {
        if (say(kSayCopyOut, 8))
            logf(
                "d3d12 multiview: dlss: source %p isn't a focus texture of this list's set (slice 1 or another set's): "
                "focus view %d not copied out",
                static_cast<void*>(src.room), eye);
        return comp_skip(kCompSkipUpscaler), 0;
    }
    auto* room = comp ? comp->room : static_cast<ID3D12Resource*>(src.room);  // (the key: stages, logs)
    if (!room_of(room, &r) || r.samples != 1) return 0;
    ID3D12Resource* const from_res = comp ? comp->tex.Get() : room;
    if (!comp && !src.stateFrom) {
        if (say(kSayCopyOut, 8))
            logf(
                "d3d12 multiview: dlss: room texture %p's slice 1 state not known in this list (nor carried from a "
                "closed one): focus view %d not copied out (no focus upscale this frame)",
                static_cast<void*>(room), eye);
        return 0;
    }
    const D3D12_RESOURCE_DESC rd = comp ? comp->tex->GetDesc() : real_desc(room), od = ours->GetDesc();
    if (!copy_compatible(od.Format, rd.Format) || planar_format(od.Format)) {
        if (comp) comp_refuse("the upscaler's input texture can't take a focus texture's format", ls.comp.get());
        if (say(kSayCopyOut, 8))
            logf(
                "d3d12 multiview: dlss: room texture %p fmt %d can't be copied into a texture of fmt %d: focus view "
                "not copied out",
                static_cast<void*>(room), static_cast<int>(rd.Format), static_cast<int>(od.Format));
        return 0;
    }
    const uint32_t* rect = src.rect[eye];
    const UINT w = std::min<UINT>(rect[2], static_cast<UINT>(od.Width)), h = std::min<UINT>(rect[3], od.Height);
    const bool depth = (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    ComPtr<ID3D12Resource> stage;
    if (depth) {
        D3D12_RESOURCE_DESC sd = rd;
        sd.DepthOrArraySize = 1;
        sd.MipLevels = 1;
        sd.Format = format_family(rd.Format);
        sd.Flags = D3D12_RESOURCE_FLAG_NONE;
        sd.Alignment = 0;
        AcquireSRWLockExclusive(&copyStageLock);
        auto& slot = copyStages[room];
        if (slot.first &&
            (slot.second.Width != sd.Width || slot.second.Height != sd.Height || slot.second.Format != sd.Format)) {
            bury(std::move(slot.first));
            slot.first.Reset();
        }
        if (!slot.first) {
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            Own own;
            if (vram_room_for(device.Get(), alloc_bytes(device.Get(), sd), kVramDepthStage) &&
                SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd,
                                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(&slot.first)))) {
                slot.second = sd;
                logf(
                    "d3d12 multiview: dlss: room texture %p is a depth-stencil one (fmt %d): its slice 1 copied whole "
                    "into a stage of ours (fmt %d) before each focus view is copied out",
                    static_cast<void*>(room), static_cast<int>(rd.Format), static_cast<int>(sd.Format));
            }
        }
        stage = slot.first;
        ReleaseSRWLockExclusive(&copyStageLock);
        if (!stage) {
            if (say(kSayCopyOut, 8))
                log_line("d3d12 multiview: dlss: our depth stage refused: focus view not copied out");
            return 0;
        }
    }
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    auto move = [&](ID3D12Resource* res, UINT sub, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES into) {
        if (from == into) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {res, sub, from, into};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    };
    if (!comp) move(room, src.subresource, src.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    move(ours, 0, oursState, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{ours, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        from{from_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    from.SubresourceIndex = comp ? 0 : src.subresource;
    const D3D12_BOX box{rect[0], rect[1], 0, rect[0] + w, rect[1] + h, 1};
    {
        const D3D12_TEXTURE_COPY_LOCATION staged{stage.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        if (!safe_barriers(kSiteFocusCopy, to.data(), to.size()) ||
            !(depth ? safe_copy(kSiteFocusCopy, staged, 0, 0, 0, from, nullptr) &&
                          safe_copy(kSiteFocusCopy, dst, 0, 0, 0, staged, &box)
                    : safe_copy(kSiteFocusCopy, dst, 0, 0, 0, from, &box)))
            return 0;
    }
    Own own;
    if (comp) comp_need(l, ls, *comp, D3D12_RESOURCE_STATE_COPY_SOURCE);  // (back to kCompRest at the list's close)
    if (!to.empty()) barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
    if (!depth) {
        copyRegionOriginal(l, &dst, 0, 0, 0, &from, &box);
    } else {
        D3D12_TEXTURE_COPY_LOCATION whole{stage.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        copyRegionOriginal(l, &whole, 0, 0, 0, &from, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {stage.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        barrierOriginal(l, 1, &b);
        copyRegionOriginal(l, &dst, 0, 0, 0, &whole, &box);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        barrierOriginal(l, 1, &b);
    }
    if (!back.empty()) barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
    bump(kFocusCopies);
    return depth ? 2 : 1;
}

int focus_hand_back(ID3D12GraphicsCommandList* list, ID3D12Resource* gameOutput, int eye, ID3D12Resource* ours,
                    D3D12_RESOURCE_STATES oursState) {
    if (!list || !gameOutput || !ours || eye < 0 || eye > 1 || !(opts.stages & kStageDlss) || !is_active() ||
        post_blocked())
        return 0;
    return hand_back_as(list, gameOutput, eye, ours, oursState, -1);
}
// (`known`: the state the caller knows the room texture is in now, -1: as this list's barriers left it; neither known:
// refused, never a guessed state)
int hand_back_as(ID3D12GraphicsCommandList* list, ID3D12Resource* gameOutput, int eye, ID3D12Resource* ours,
                 D3D12_RESOURCE_STATES oursState, int32_t known) {
    if (list) grp_flush(list, kGrpOurs);               // (focus groups: a write into the focus views after their draws)
    if (room_of(gameOutput) && state_of(list).comp) {  // (focus textures: the room's state isn't needed)
        if (write_focus(list, gameOutput, D3D12_RESOURCE_STATE_COMMON, eye, ours, oursState)) return 1;
        bump(kHandBacksDropped);
        return 0;
    }
    if (room_of(gameOutput)) {
        D3D12_RESOURCE_STATES st{};
        const char* bookWhy = "";
        if (!state_in_list(state_of(list), gameOutput, 0, st) && submitBook && book_state(gameOutput, 0, st, bookWhy))
            known = static_cast<int32_t>(st);
        if (!state_in_list(state_of(list), gameOutput, 0, st)) {
            if (known < 0) {
                if (say(kSayHandBack, 8))
                    logf(
                        "d3d12 multiview: dlss: focus view %d not handed back: room texture %p's state not known in "
                        "this list",
                        eye, static_cast<void*>(gameOutput));
                bump(kHandBacksDropped);
                return 0;
            }
            st = static_cast<D3D12_RESOURCE_STATES>(known);
        }
        if (write_focus(list, gameOutput, st, eye, ours, oursState)) return 1;
        bump(kHandBacksDropped);
        return 0;
    }
    std::lock_guard<std::mutex> lock(handLock);
    for (auto it = pendingHands.begin(); it != pendingHands.end();)  // (one per output and eye: the latest)
        it = it->gameOutput == gameOutput && it->eye == eye ? pendingHands.erase(it) : std::next(it);
    pendingHands.push_back({gameOutput, eye, ours, oursState, frames.load()});
    pendingCount.store(static_cast<uint32_t>(pendingHands.size()));
    if (say(kSayHandBack, 8))
        logf(
            "d3d12 multiview: dlss: focus view %d's upscaled image waits for the game to move its output %p into a "
            "room texture",
            eye, static_cast<void*>(gameOutput));
    return 2;
}

void swapchain_images(const void* chain, ID3D12Resource* const* images, uint32_t n) {
    std::vector<const void*> gone;
    AcquireSRWLockExclusive(&chainLock);
    for (auto it = chainOf.begin(); it != chainOf.end();)
        if (it->second == chain)
            gone.push_back(it->first), it = chainOf.erase(it);
        else
            ++it;
    for (uint32_t i = 0; i < n; ++i)
        if (images[i]) chainOf[images[i]] = chain;
    ReleaseSRWLockExclusive(&chainLock);
    for (const void* g : gone) live_tags_forget(g);  // (a chain made again, maybe at the same addresses: untagged)
    for (uint32_t i = 0; i < n; ++i) live_tags_forget(images[i]);
    DXGI_FORMAT image, write;  // (a colour chain's: a depth chain's format is no focus image family)
    if (n && images[0] && focus_image_formats(real_desc(images[0]).Format, image, write))
        post.chainFormat.store(static_cast<int>(real_desc(images[0]).Format));
    logf(
        "d3d12 multiview: post: swap chain %p's %u image(s) known (the final pass is the draw, copy or resolve that "
        "writes one submitted as a projection view)",
        chain, n);
}
void swapchain_gone(const void* chain) {
    std::vector<const void*> gone;
    AcquireSRWLockExclusive(&chainLock);
    for (auto it = chainOf.begin(); it != chainOf.end();)
        if (it->second == chain)
            gone.push_back(it->first), it = chainOf.erase(it);
        else
            ++it;
    submittedNow.erase(chain);
    ReleaseSRWLockExclusive(&chainLock);
    for (const void* g : gone) live_tags_forget(g);  // (its images' tags: an address taken again starts untagged)
}
void submitted(const SubmittedView* subs, uint32_t n) {
    std::unordered_map<const void*, SubmittedLayout> now;
    for (uint32_t v = 0; v < n && v < 2; ++v) {
        SubmittedLayout& lay = now[subs[v].chain];
        lay.on[v] = true;
        lay.x[v] = subs[v].x;
        lay.y[v] = subs[v].y;
        lay.w[v] = subs[v].w;
        lay.h[v] = subs[v].h;
    }
    AcquireSRWLockExclusive(&chainLock);
    const bool changed =
        now.size() != submittedNow.size() || std::any_of(now.begin(), now.end(), [](const auto& e) {
            const auto it = submittedNow.find(e.first);
            return it == submittedNow.end() || std::memcmp(&it->second, &e.second, sizeof(SubmittedLayout)) != 0;
        });
    submittedNow = std::move(now);
    ReleaseSRWLockExclusive(&chainLock);
    if (changed && n)
        logf(
            "d3d12 multiview: post: submitted projection views: view 0 on %p at %d,%d %dx%d, view 1 on %p at %d,%d "
            "%dx%d",
            subs[0].chain, subs[0].x, subs[0].y, subs[0].w, subs[0].h, n > 1 ? subs[1].chain : nullptr,
            n > 1 ? subs[1].x : 0, n > 1 ? subs[1].y : 0, n > 1 ? subs[1].w : 0, n > 1 ? subs[1].h : 0);
}
void set_source_hold(uint32_t ms) {
    sourceHoldMs.store(ms);
}
void set_post_chain(bool on) {
    opts.postChain = on;
}
const void* scene_room() {
    return post.sceneRoom.load();
}
int post_source() {
    return post.from.load();
}
uint64_t final_passes() {
    return post.finalPasses.load();
}
void set_stages(uint32_t stages, bool debugImage) {
    const uint32_t now = recording.load() ? stages : 0;
    if (opts.stages != now || opts.debugImage != debugImage)
        logf("d3d12 multiview: stages now %u%s, debug image %s", now,
             now != stages ? (" (" + std::to_string(stages) + " asked: no stage without the table hooks)").c_str() : "",
             debugImage ? "on" : "off");
    opts.stages = now;
    opts.debugImage = debugImage;
}
void post_any_adapter(bool any) {
    post.anyAdapter.store(any);
    int was = 1;
    if (any) post.block.compare_exchange_strong(was, 0);
}
bool post_on() {
    return !post_blocked();
}
void validate_counts(uint64_t& checked, uint64_t& refusedCalls) {
    checked = validated.load();
    refusedCalls = validateRefused.load();
}
void set_check(bool on) {
    opts.check = on;
    post.checkDue.store(on);
}
bool check_last(double& focus, double& eye, double& ratio, bool& held) {
    std::lock_guard<std::mutex> lock(post.lock);
    focus = post.lastFocus;
    eye = post.lastEye;
    ratio = post.lastRatio;
    held = post.checkHold.load();
    return post.checksDone > 0;
}
uint32_t check_count(int& lastSource) {
    std::lock_guard<std::mutex> lock(post.lock);
    lastSource = post.lastCheckSource;
    return post.checksDone;
}
void set_validate(bool on) {
    opts.validate = on;
}
void probe_last(uint32_t& done, uint32_t& slice0Changed, uint32_t& slice1Differs) {
    done = post.probesDone.load();
    slice0Changed = post.lastChanged.load();
    slice1Differs = post.lastDiffers.load();
}
void probe_now() {
    post.nextProbe.store(0);
}
uint32_t heap_tail(ID3D12DescriptorHeap* heap) {
    AcquireSRWLockShared(&grownLock);
    const auto it = grownHeaps.find(heap);
    const UINT tail = it != grownHeaps.end() ? it->second : 0;
    ReleaseSRWLockShared(&grownLock);
    return tail;
}

void own_begin() {
    ++ownCalls;
    if (externalOwn++ == 0) ownScopes.fetch_add(1, std::memory_order_relaxed);
}
void own_end() {
    --ownCalls;
    --externalOwn;
}
bool running() {
    return hooked.load();
}
bool focus_ready() {
    return focusOn.load(std::memory_order_acquire) && !msaaFocusOff.load(std::memory_order_acquire);
}
void twin_queue(uint64_t& cachedHits, uint64_t& misses) {
    cachedHits = queuedHits.load();
    misses = queuedMisses.load();
}
void coverage_gate(double share, uint32_t inARow) {
    gate.share = share;
    gate.frames = inARow;
}
void final_input_rooms_only(bool on) {
    finalRoomsOnly.store(on);
}
void tail_ours_off(bool on) {
    tailOursOff.store(on);
}
void deferred_tail_off(bool on) {
    deferredTailOff.store(on);
}
bool is_room(const void* texture) {
    return room_of(static_cast<ID3D12Resource*>(const_cast<void*>(texture)));
}
void display_tail_off(bool on) {
    tailOff.store(on);
    std::lock_guard<std::mutex> lock(post.tailLock);
    post.tailRooms.clear();
    post.tailDrawn.clear();
}
void doubling_frames(uint32_t n) {
    doublingFrames.store(n);
}
bool doubling_on() {
    return doublingOn.load(std::memory_order_acquire);
}
DoublingCounts doubling_counts() {
    DoublingCounts c;
    c.blockers = blockers.load();
    c.mixed = mixedDraws.load();
    c.twinWaits = twinWaits.load();
    c.stereoDraws = stereoRoomDraws.load();
    c.doubled = doubledAll.load();
    c.pending = stereoPending.load();
    c.sessionOff = refusedDrawn.load();
    return c;
}
EiCounts ei_counts() {
    EiCounts c;
    c.doubled = counts[kDoubledIndirect].load();
    c.batches = argBatches.load();
    c.dispatches = argDispatches.load();
    c.barriers = argBarriers.load();
    return c;
}
void set_ei_batch(bool on, bool cuts) {
    opts.eiBatch = on;
    eiBatchCuts = cuts;
}
void set_focus_cull(uint32_t cullMode, uint32_t proof, const FocusCullTest& test) {
    focusCullMode.store(cullMode);
    focusCullProofMode.store(proof);
    fc.test = test;
    fc.off.store(false);  // (the tests: a control that turned it off)

    if (cullMode == 1) aa_state_hooks(true);  // (the vertex buffers bound: stage 3's focus draws)
    splitNoFocus.store(test.noFocusDraw);
    splitMasksBlock.store(test.masksBlock);
    fc.barrierIndex.store(0);
    fc.lastSampleTick = 0;
    if (test.traceIn) {  // (the trace: that many frames on)
        cullTraceFrame.store(frames.load() + test.traceIn);
        logf(
            "d3d12 multiview: focus cull trace: frame %llu traced (%u frames on): each list's events on the followed "
            "buffers, logged at its submission",
            static_cast<unsigned long long>(frames.load() + test.traceIn), test.traceIn);
    }
}
FlagsCounts flags_counts() {
    return {flagsSplitDraws.load(), flagsRectClears.load(), plainWidenedPairs.load()};
}
void set_quarter_widen_test(bool on) {
    opts.widenQuarterStereo = on;
}
void set_flags_test_all(bool on) {
    flagsTestAll.store(on);
}
void set_flags_rect_clear(bool whole) {
    flagsRectWhole.store(whole);
}
void set_ghost_probe(bool on) {
    if (ghostProbeOn.exchange(on) == on) return;
    if (on && aaListVtable) aa_state_hooks(true);  // (the UAV clears seen: the clears log names them)
    logf(
        "d3d12 multiview: ghost probe: %s (ace_multiview_ghost_probe=%d)%s", on ? "ON" : "off", on ? 1 : 0,
        on ? ": each flags room's clears and our writes to slice 0 of any room once a second; every 60 frames a window "
             "of 4 frames copied on the GPU (the flags at their last draw and at their reader, the scene depth at its "
             "passes' ends and at the reader, the depth fade, the AA's depth, ACE's eye velocity and the packing "
             "rows), each copy tagged with ACE's frame by GPU submission order, compared 8 frames later on a thread "
             "of its own (only copies of one ACE frame paired)"
           : "");
}
void set_ghost_bisect(bool on) {
    if (ghostBisectOn.exchange(on) == on) return;
    if (!on) ghostPhase.store(-1);
    logf("d3d12 multiview: ghost bisect: %s (ace_multiview_ghost_bisect=%d)",
         on ? "asked for: it starts at the first flags pass" : "off", on ? 1 : 0);
}
void set_flags_fixes(bool wholeClear, bool twoViewports) {
    const bool a = wholeClearKey.exchange(wholeClear), b = twoVpKey.exchange(twoViewports);
    if (a != wholeClear || b != twoViewports)
        logf(
            "d3d12 multiview: flags fixes: whole clear %s (ace_multiview_flags_whole_clear), two viewports %s "
            "(ace_multiview_flags_two_viewports)",
            wholeClear ? "on" : "off", twoViewports ? "on" : "off");
}
void set_focus_group(bool on) {
    if (groupKey.exchange(on) != on) group_said(true);
}
void focus_upscale_texture_size(uint32_t& w, uint32_t& h) {
    std::lock_guard<std::mutex> lock(post.sceneLock);
    w = post.upTex ? static_cast<uint32_t>(post.upMade.Width) : 0;
    h = post.upTex ? post.upMade.Height : 0;
}
void focus_upscale_scene_for_tests(bool on) {
    upSceneForTests.store(on);
}
void focus_upscale_hold_rules_for_tests(bool holdForever, bool idleRuleOff, bool staleGate) {
    upHoldForeverForTests.store(holdForever);
    upIdleRuleOffForTests.store(idleRuleOff);
    upStaleGateForTests.store(staleGate);
    std::lock_guard<std::mutex> lock(upLookLock);
    upFallback = {};
}
uint64_t focus_upscale_current_images() {
    return upCurrent.load();
}
void focus_aa_close_fail_for_tests(bool fail, bool ranAtRecord) {
    aaCloseFailForTests.store(fail);
    aaRanAtRecordForTests.store(ranAtRecord);
}
void focus_upscale_game_publish_for_tests(bool on) {
    upGameForTests.store(on);
}
void focus_upscale_msaa_check_off_for_tests(bool on) {
    upMsaaCheckOffForTests.store(on);
}
uint64_t focus_upscale_final_skipped() {
    return upFinalSkipped.load();
}
uint64_t focus_upscale_held(int why) {
    return why >= 0 && why < kUpHolds ? upHeld[why].load() : 0;
}
void focus_upscale_game_final_for_tests(bool on) {
    upGameFinalForTests.store(on);
}
void focus_upscale_capture_skip_for_tests(bool on) {
    upCaptureSkipForTests.store(on);
}
void focus_upscale_gate_open_for_tests(bool on) {
    upGateOpenForTests.store(on);
}
UpscaleState focus_upscale_state() {
    UpscaleState u;
    u.seen = upStateSeen.load(std::memory_order_relaxed);
    u.asked = upStateAsked.load(std::memory_order_relaxed);
    u.off = static_cast<UpscaleOff>(upStateOff.load(std::memory_order_relaxed));
    const uint32_t d = upStateDrawn.load(std::memory_order_relaxed), o = upStateOut.load(std::memory_order_relaxed);
    u.drawnW = d >> 16, u.drawnH = d & 0xFFFF, u.outW = o >> 16, u.outH = o & 0xFFFF;
    const uint32_t a = upStateAskedSize.load(std::memory_order_relaxed);
    u.capped = a != 0, u.askedW = a >> 16, u.askedH = a & 0xFFFF;
    u.msaa = upStateMsaa.load(std::memory_order_relaxed);
    return u;
}
void focus_upscale_said_reset_for_tests() {
    said[kSayCompFinal].store(0);
    said[kSayFocusUpscale].store(0);
}
bool slot_rows(uint32_t view, float (&rows)[kRows * 4]) {
    if (!constantsMapped || !geometryKnown.load(std::memory_order_acquire) || view >= kViewsPerFrame) return false;
    const uint32_t slot = frameSlot.load(std::memory_order_acquire);
    std::memcpy(rows, constantsMapped + (slot * kViewsPerFrame + view) * kCbvBytes, sizeof(rows));
    return true;
}
void jitter_sequence_for_tests(uint64_t first, const float (*xy)[2], size_t period, size_t n) {
    std::lock_guard<std::mutex> lock(proj.seqLock);
    for (int e = 0; e < 2; ++e) {
        proj.seq[e].v.clear();
        for (size_t i = 0; i < n && period; ++i) proj.seq[e].add(first + i, xy[i % period][0], xy[i % period][1]);
    }
    proj.nonZero = n > 0;
}
void focus_shift_watch(uint64_t& mixed, bool& fallback, bool reset) {
    std::lock_guard<std::mutex> lock(shiftWatchLock);
    if (reset) {
        shiftWatch = FocusShiftWatch{};
        shiftFallback.store(false);
        jitterDisagreed.store(false);
        jitterWatch = FocusJitterWatch{};  // (the tests': nothing in focus_aa then)
        shiftSubmitted = ShiftSlotsSubmitted{};
    }
    mixed = shiftWatch.mixed;
    fallback = shiftWatch.fallback;
}
void set_focus_quality_keys(bool upscale, bool jitter, bool mip) {
    const bool a = focusUpscaleKey.exchange(upscale) != upscale, b = focusJitterKey.exchange(jitter) != jitter,
               c = focusMipKey.exchange(mip) != mip;
    if (a || b || c)
        logf(
            "d3d12 multiview: focus upscale: keys ace_multiview_focus_upscale=%d ace_multiview_focus_jitter=%d "
            "ace_multiview_focus_mip=%d",
            upscale ? 1 : 0, jitter ? 1 : 0, mip ? 1 : 0);
}
FocusGroupCounts focus_group_counts() {
    static_assert(std::size(FocusGroupCounts{}.flushes) == kGrpWhys && std::size(FocusGroupCounts{}.kept) == kKeeps);
    FocusGroupCounts c;
    c.groups = grpGroups.load();
    c.draws = grpDraws.load();
    c.binds = compBinds.load();
    for (int i = 0; i < kGrpWhys; ++i) c.flushes[i] = grpFlushes[i].load();
    for (int i = 0; i < kKeeps; ++i) c.kept[i] = grpKept[i].load();
    c.viewsBack = grpViewsBack.load();
    return c;
}
void focus_group_test(uint32_t bits) {
    grpTest.store(bits);
}
bool focus_group_rehook(bool refuse) {
    aa_state_hooks(false);
    const uint32_t was = grpTest.load();
    grpTest.store(refuse ? was | kGrpTestHooksRefused : was & ~kGrpTestHooksRefused);
    const bool ok = aa_state_hooks(true);
    grpTest.store(was);
    return ok;
}
bool state_hooks_for_tests(bool on) {
    return aa_state_hooks(on);
}
void focus_group_refuse_slot(int index) {
    grpRefuseSlotForTests.store(index);
}
void focus_group_null_left_rule(bool on) {
    nullLeftRuleForTests.store(on);
}
bool focus_group_hooks_in() {
    return groupHooksIn;
}
int focus_group_slots_ours(int& total) {
    group_walk(2);
    total = grpWalkTotal;
    return grpWalkOurs;
}
bool focus_group_end_pass_refused(bool refused) {
    if (!endPassVtable || !endPassOriginal) return false;
    const size_t slot = simqvfr_slot_EndRenderPass();
    void* dummy = nullptr;
    if (refused && endPassVtable[slot] == reinterpret_cast<void*>(&endPassHook))
        vtable_patch(endPassVtable, slot, reinterpret_cast<void*>(endPassOriginal), &dummy);  // (as never hooked)
    if (!refused) vtable_hook(endPassVtable, slot, &endPassHook, &endPassOriginal);
    endPassIn = !refused;
    focus_group_rehook(false);
    return groupHooksIn;
}
void set_ghost_phase_test(int phase) {
    ghostPhase.store(phase);
}
void set_four_around_test(bool off) {
    fourAroundOff.store(off);
}
GhostCounts ghost_counts() {
    GhostCounts c;
    c.wholeClears = ghostWholeClears.load();
    c.dsvWhole = ghostDsvWhole.load();
    c.uavWhole = ghostUavWhole.load();
    c.twoVpPasses = ghostTwoVpPasses.load();
    c.probes = ghostProbes.load();
    c.shots = ghostShotsTaken.load();
    c.slice0Ours = ghostSlice0Ours.load();
    c.slice0Game = ghostSlice0Game.load();
    return c;
}
void ghost_audit_test(ID3D12Resource* room, uint32_t sub) {
    if (ghostProbeOn.load()) slice0_audit(kSiteSliceCopy, room, sub);
}
void set_flags_eyes_game(bool on) {
    if (flagsEyesGame.exchange(on) != on)
        logf("d3d12 multiview: flags eyes: a widened flags pass's stereo draws %s (ace_multiview_flags_eyes_game=%d)",
             on ? "split: the eyes by the game's pipeline, the focus views by its flag twin"
                : "doubled by its twin as before",
             on ? 1 : 0);
}
void set_live_slice1(bool on) {
    if (liveSlice1Key.exchange(on) != on)
        logf("d3d12 multiview: live eyes: slice 1 %s (ace_multiview_live_slice1=%d)",
             on ? "on: a live periphery keeps the focus views in slice 1 where every stereo draw is split"
                : "off: the focus textures for a live region, as before",
             on ? 1 : 0);
}
void set_live_census(bool on) {
    if (liveCensusOn.exchange(on) != on)
        logf("d3d12 multiview: live eyes: census %s (ace_multiview_live_census=%d)",
             on ? "on: each shader that would hold live periphery named once a session, nothing drawn changed" : "off",
             on ? 1 : 0);
}
void set_live_holds_off(bool on) {
    if (liveHoldsOff.exchange(on) != on)
        logf("d3d12 multiview: live eyes: holds %s (ace_multiview_live_holds_off=%d)",
             on ? "not applied (a diagnostic: each hold logged once, the eyes stay live, the picture may be wrong; "
                  "the hold of frame generation, MSAA rooms, the mod and the key still apply)"
                : "applied",
             on ? 1 : 0);
}
void set_live_compute_pass(bool on) {
    if (liveComputePassOn.exchange(on) != on)
        logf("d3d12 multiview: live eyes: compute pass %s (ace_multiview_live_compute_pass=%d)",
             on ? "on: a dispatch with no rule that its tables prove touches no eye's image is let through"
                : "off: every dispatch with no rule holds, as before",
             on ? 1 : 0);
}
void set_rain_switches(bool flagsWidth, bool oitComposite) {
    const bool a = flagsWidthOn.exchange(flagsWidth), b = oitCompositeOn.exchange(oitComposite);
    if (a != flagsWidth || b != oitComposite)
        logf(
            "d3d12 multiview: rain switches: quarter-width stereo pairs widened %s (ace_multiview_flags_width), the "
            "scene "
            "colour's composite made again for the focus views %s (ace_multiview_oit_composite)",
            flagsWidth ? "on" : "off", oitComposite ? "on" : "off");
}
void set_periphery_mip(float eyeLevels) {
    const float v = periphery_mip_clamp(eyeLevels);
    const float was = mipEyes.exchange(v, std::memory_order_relaxed);
    if (was == v) return;
    logf(
        "d3d12 multiview: periphery texture detail: eyes %+.2f mip level(s), focus views +0 (from the next frame's "
        "constants)%s; twins so far %llu with the bias (%llu samples), %llu without",
        v,
        !mipTwins.load() ? " - NOT applied: the twins carry no bias (no mod opt-in)"
        : v == 0         ? " - off: the game's detail"
                         : "",
        static_cast<unsigned long long>(mipTwinsMade.load()), static_cast<unsigned long long>(mipSamples.load()),
        static_cast<unsigned long long>(mipWithout.load()));
}
void set_periphery_mip_twins(bool on) {
    mipTwins.store(on);
}
void set_focus_mip_twins(bool on) {
    mipFocusTwins.store(on);
}
PeripheryMipCounts periphery_mip_counts() {
    PeripheryMipCounts c;
    c.on = mipTwins.load();
    c.levels = mipEyes.load();
    c.twins = mipTwinsMade.load();
    c.samples = mipSamples.load();
    c.without = mipWithout.load();
    c.eyeDraws = mipEyeDraws.load();
    c.retried = biasRetried.load();
    c.retryFailed = biasRetryFailed.load();
    c.skipped = biasSkipped.load();
    return c;
}
void twin_bias_refusal_for_tests(bool refuse, bool retry) {
    biasRefuseForTests.store(refuse);
    biasRetryOn.store(retry);
}

FocusCullCounts focus_cull_counts(bool readNow) {
    if (readNow) cull_read(true);
    FocusCullCounts c;
    c.cullPipes = fc.cullPipes.load();
    c.finalizePipes = fc.finalizePipes.load();
    c.dispatches = fc.dispatches.load();
    c.dual = fc.dual.load();
    c.finalizes = fc.finalizes.load();
    c.barriers = fc.barriers.load();
    c.copies = fc.copies.load();
    c.skipped = fc.skipped.load();
    c.samples = fc.samples.load();
    c.proofPass = fc.proofPass.load();
    c.proofCheck = fc.proofCheck.load();
    c.off = fc.off.load();
    c.splitDraws = splitDraws.load();
    c.splitIndirect = splitIndirect.load();
    c.splitCulled = splitCulled.load();
    c.splitBlocked = splitBlocked.load();
    c.splitEyeMasks = splitEyeMasks.load();
    c.flagTwins = flagTwinsMade.load();
    c.dropped = fc.dropped.load();
    AcquireSRWLockShared(&fc.lock);
    c.commands = fc.last.commands;
    c.equal = fc.last.equal;
    c.greater = fc.last.greater;
    c.culled = fc.last.culled;
    c.gameInstances = fc.last.gameInstances;
    c.ourInstances = fc.last.ourInstances;
    c.gameCounts = fc.lastGame;
    c.ourCounts = fc.lastOurs;
    c.refollows = fc.refollows.load();
    c.setups = fc.setups.size();
    c.setupsRefused = fc.setupsRefused.load();
    c.setupsLetGo = fc.setupsLetGo.load();
    c.notCulled = fc.notCulled.load();
    for (int i = 0; i < kLefts; ++i) c.left[i] = cullDrawsLeft[i].load();
    c.orderViolations = cullOrderViolations.load();
    c.uavsKnown = fc.uavsKnown.load();
    c.reflectedInline = fc.reflectedInline.load();
    c.fixedViews = fc.fixedHits.load();
    c.ringViews = fc.ringViews.load();
    c.eyesFrustums = fc.eyesFrustums.load();
    c.geometryMismatches = cullGeometryMismatch.load();
    c.oursBytes = fc.oursBytes;
    c.vramCull = vramMade[kVramCull].load();
    c.shed = cullShed.load();
    c.guardRuns = fc.guardRuns.load();
    c.guardTrips = fc.guardTrips.load();
    c.guardRefused = fc.guardRefused.load();
    c.argsRefused = fc.argsRefused.load();
    AcquireSRWLockShared(&fc.lock);
    for (const auto& [r, set] : fc.setups) c.suspendedNow += set->suspended.load() ? 1 : 0;
    ReleaseSRWLockShared(&fc.lock);
    ReleaseSRWLockShared(&fc.lock);
    return c;
}
void set_records_forget(bool on) {
    recordsForget.store(on);
}
uint64_t mask_records_forgotten() {
    return maskForgotten.load();
}
void mask_test_name(ID3D12Resource* r) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(maskLock);
    maskNamed.insert(r);
    mask_note_named(r);
}
void mask_test_hold(ID3D12Resource* r) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(maskLock);
    Produced& p = maskProduced[r];
    p.ref = r;
    p.frame = p.held = frames.load(std::memory_order_relaxed) + 1;
}
bool mask_test_named(ID3D12Resource* r) {
    std::lock_guard<std::mutex> lock(maskLock);
    mask_forget_drain();
    bool named = maskNamed.count(r) != 0;
    for (const auto& [slot, k] : maskKeys)
        for (const auto& [value, val] : k.values) named = named || val.named == r;
    return named;
}
uint64_t count(Count which) {
    return which < kCounts ? counts[which].load(std::memory_order_relaxed) : 0;
}

HookTime hook_time(HookKind kind) {
    HookTime t;
    if (kind >= kHookKinds) return t;
    const HookStats& s = hookStats[kind];
    t.calls = s.calls.load(std::memory_order_relaxed);
    t.threads = s.threads.load(std::memory_order_relaxed);
    t.oursMs = ms(s.ours.load(std::memory_order_relaxed));
    t.d3d12Ms = ms(s.d3d12.load(std::memory_order_relaxed));
    t.slowestMs = ms(s.slowest.load(std::memory_order_relaxed));
    return t;
}
void hook_timing(bool always) {
    timingAlways.store(always);
}

}  // namespace simqvfr::mv12
