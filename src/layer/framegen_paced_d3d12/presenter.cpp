// The D3D12 paced frame generator's presenter: the thread that begins, fills and ends the runtime's frames, one in every
// refresh, with a helper of its own in xrWaitFrame (Pimax blocks there, SteamVR in xrBeginFrame: both stay on our
// threads). It shows the newest finished frame of the game that is due; with none new, the one shown before stays, so
// once a picture was shown every refresh has one. Copies into the runtime's images go on our queue only.
//
// Ported from AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include <iterator>

#include "layer/framegen_paced_d3d12/state.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

namespace {

constexpr double kPickShare = 0.4;  // of a refresh: how long a due frame that is not finished yet may be waited for,
                                    // less how late our queue starts its work (rules.h QueueDelay)
constexpr int kWaitBackMs = 2000;   // at the session's end: the runtime's xrWaitFrame (a refresh or two)
constexpr int kStopMs = 3000;       // ... the presenter as a whole
constexpr int kErrorLogs = 10;

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = sub;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

// Until the event, or the time `ns`.
void wait_until(Session& s, int64_t ns, HANDLE event) {
    const int64_t left = ns - clock_ns();
    if (left <= 0 || !s.timer) return;
    LARGE_INTEGER due;
    due.QuadPart = -left / 100;
    if (!SetWaitableTimer(s.timer, &due, 0, nullptr, nullptr, FALSE)) return;
    const HANDLE both[2] = {event, s.timer};
    WaitForMultipleObjects(2, both, FALSE, 50);
}

// The slot's frame: the newest finished one that is due, waited for until `limitNs` if a due one isn't finished yet.
// True: another one than in the slot before.
bool pick(Session& s, int64_t slot, int64_t limitNs) {
    bool first = true;
    for (;;) {
        std::unique_lock lock(g.m);
        const uint64_t done = s.gameFence.done();
        std::vector<Waiting> waiting;
        uint64_t unfinished = 0;
        for (const FramePtr& p : s.pending) {
            waiting.push_back({p->done <= done, p->at.first()});
            if (first && waiting.back().finished && !p->ready && p->at.first() > slot) p->ready = slot;
            if (!waiting.back().finished && p->at.first() <= slot && !unfinished) unfinished = p->done;
        }
        first = false;
        bool unfinishedDue = false;
        const int take = pick_newest(waiting, slot, unfinishedDue);
        if (unfinishedDue && clock_ns() < limitNs && s.gameFence.event(unfinished, s.done)) {
            lock.unlock();
            wait_until(s, limitNs, s.done);
            continue;
        }
        if (take < 0) return false;
        // A frame without layers (the game drew none: the runtime had asked for no picture) never replaces a picture:
        // back on the head, the last one stays until the game's next frame is due, never a black refresh between.
        if (!s.pending[take]->kept.info.layerCount && s.current && s.current->kept.info.layerCount) {
            s.pending.erase(s.pending.begin(), s.pending.begin() + take + 1);
            s.changed.notify_all();
            return false;
        }
        s.current = s.pending[take];
        s.pending.erase(s.pending.begin(), s.pending.begin() + take + 1);
        const Frame& f = *s.current;
        s.pace.shown(f.at, f.ready ? f.ready : slot);
        g.stats.unseen += (uint64_t)take;
        g.stats.late += slot > f.at.first();
        s.changed.notify_all();  // the frame before gave its stand-ins back
        return true;
    }
}

struct Copy {
    Frame::Use use;
    uint32_t index = 0;
};

// The stand-ins that changed since the runtime's images last got them, into those images on our queue, all of the
// frame's at once: an image whose wait times out stays acquired (OpenXR: wait for it again, never acquire twice), the
// others wait with it, and nothing is copied that refresh, so the runtime keeps showing the frame before whole, never one
// eye's new picture beside the other's old one. False: not copied this refresh.
bool copy_changed(Session& s, const Api& api, Frame& f, const Faults& faults, int64_t periodNs, int64_t& cpuNs) {
    const int64_t from = clock_ns();
    std::vector<Copy> copies;
    bool ready = true;
    for (const Frame::Use& u : f.uses) {
        Chain& c = *u.chain;
        if (c.filled && c.shown == c.images[u.image].content && c.heldIndex < 0) continue;
        if (c.heldIndex < 0) {
            const XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            uint32_t index = 0;
            if (XR_FAILED(api.acquire(c.h, &ai, &index)) || index >= c.real.size()) {
                ready = false;
                continue;
            }
            std::lock_guard lock(g.m);  // the game's side reads it (stand_ins)
            c.heldIndex = (int)index;
            c.heldWaited = false;
        }
        if (!c.heldWaited) {
            XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wi.timeout = std::max<int64_t>(1'000'000, periodNs / 2);  // half a refresh; tried again in the next one
            const XrResult w = api.waitImage(c.h, &wi);
            c.heldWaited = w == XR_SUCCESS;
            if (!c.heldWaited && faults.releaseOnTimeout) {  // the planted defect: dropped while still acquired
                std::lock_guard lock(g.m);
                c.heldIndex = -1;
            }
        }
        if (c.heldWaited)
            copies.push_back({u, (uint32_t)c.heldIndex});
        else
            ready = false;
    }
    if (!ready && !faults.releaseOnTimeout) {
        static std::atomic<int> logs{0};
        if (logs++ < 5)
            logf(
                "framegen paced d3d12: a runtime image was not ready in half a refresh: the frame before stays whole, "
                "tried again in the next refresh");
        cpuNs = clock_ns() - from;
        return false;
    }
    if (copies.empty()) {
        cpuNs = clock_ns() - from;
        return ready;
    }
    uint64_t value = 0;
    if (ID3D12GraphicsCommandList* list = s.ours.begin()) {
        std::vector<D3D12_RESOURCE_BARRIER> to, back;
        for (const Copy& k : copies) {
            const Chain& c = *k.use.chain;
            ID3D12Resource* stand = c.images[k.use.image].res.Get();
            ID3D12Resource* real = c.real[k.index];
            to.push_back(
                transition(stand, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, c.rest, D3D12_RESOURCE_STATE_COPY_SOURCE));
            to.push_back(transition(real, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    D3D12_RESOURCE_STATE_COPY_DEST));
            back.push_back(
                transition(stand, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, c.rest));
            if (!faults.skipBarrier)  // the planted defect: the runtime's image left in COPY_DEST
                back.push_back(transition(real, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET));
        }
        list->ResourceBarrier((UINT)to.size(), to.data());
        for (const Copy& k : copies) {
            const Chain& c = *k.use.chain;
            for (uint32_t slice = 0; slice < c.slices; ++slice) {
                D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
                dst.pResource = c.real[k.index];
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.SubresourceIndex = slice * c.realMips;  // mip 0 of the slice
                src.pResource = c.images[k.use.image].res.Get();
                src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                src.SubresourceIndex = slice;
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            }
        }
        list->ResourceBarrier((UINT)back.size(), back.data());
        value = s.ours.submit();
    }
    // Released after the copy is submitted: OpenXR wants the work on the binding's queue (ours) by then.
    const XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    bool ok = value != 0;
    std::vector<bool> released(copies.size());
    for (size_t i = 0; i < copies.size(); ++i) released[i] = XR_SUCCEEDED(api.release(copies[i].use.chain->h, &ri));
    {
        std::lock_guard lock(g.m);  // the game's side reads these (stand_ins)
        for (size_t i = 0; i < copies.size(); ++i) {
            Chain& c = *copies[i].use.chain;
            c.heldIndex = -1;
            c.heldWaited = false;
            if (!released[i] || !value) {
                ok = false;
                continue;
            }
            c.images[copies[i].use.image].read = value;
            c.filled = true;
            c.shown = c.images[copies[i].use.image].content;
        }
    }
    s.changed.notify_all();  // a stand-in may be free again (memory short)
    cpuNs = clock_ns() - from;
    return ok && ready;
}

// One refresh: the frame begun for `state`, up to its xrEndFrame.
void refresh(Session& s, const Api& api, const XrFrameState& state, int64_t begunNs, int64_t beginNs) {
    int64_t slot, period;
    bool render;
    Faults faults;
    {
        std::lock_guard lock(g.m);
        const Pace::Slot& now = s.pace.tick(state.predictedDisplayTime, state.predictedDisplayPeriod);
        slot = now.index;
        period = s.pace.period();
        render = s.shouldRender = state.shouldRender == XR_TRUE;
        faults = g.faults;
        if (now.spanned > Pace::kStallSlots) {
            ++g.stats.gaps;
        } else {
            g.stats.refreshes += (uint64_t)now.spanned;
            g.stats.lost += (uint64_t)(now.spanned - 1);
        }
        g.stats.begin.add(beginNs);
        s.changed.notify_all();  // the game may start its next frame
    }
    const int64_t pickFrom = clock_ns();
    const bool taken = pick(s, slot, s.delay.pick_limit(begunNs, period, kPickShare));
    const int64_t picked = clock_ns() - pickFrom;
    FramePtr f;
    {
        std::lock_guard lock(g.m);
        f = s.current;
    }
    int64_t copyCpu = 0;
    bool copied = true;
    if (f && render)
        copied = protect("copy", [&] { copied = copy_changed(s, api, *f, faults, period, copyCpu); }) && copied;

    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    const bool picture =
        f && std::all_of(f->uses.begin(), f->uses.end(), [](const Frame::Use& u) { return u.chain->filled; });
    if (picture && !(faults.blankUntilCopied && !taken)) info = f->kept.info;
    info.displayTime = state.predictedDisplayTime;
    const int64_t endNs = clock_ns();
    const XrResult r = api.end(s.h, &info);
    const int64_t endedNs = clock_ns();
    if (XR_FAILED(r) && s.endLogs++ < kErrorLogs) logf("framegen paced d3d12: the runtime refused a frame: %d", (int)r);
    bury(s, api, false);

    int64_t at = 0, delay = 0, gpu = 0;
    std::lock_guard lock(g.m);
    while (s.ours.take(at, delay, gpu)) {
        s.delay.add(at, delay);
        g.stats.queueDelay.add(delay);
        g.stats.copyGpu.add(gpu);
    }
    if (XR_FAILED(r)) {
        s.refused = r;
        ++g.stats.endErrors;
    } else if (!render) {
        ++g.stats.unseenRefreshes;
    } else if (!info.layerCount) {
        ++g.stats.empty;
    } else {
        ++(taken ? g.stats.fresh : g.stats.again);
        shownTotal += taken;
    }
    if (!copied) ++g.stats.copyFailed;
    g.stats.end.add(endedNs - endNs);
    g.stats.pickWait.add(picked);
    if (copyCpu) g.stats.copyCpu.add(copyCpu);
}

}  // namespace

void bury(Session& s, const Api& api, bool all) {
    std::vector<ChainPtr> chains;
    std::vector<XrSpace> spaces;
    {
        std::lock_guard lock(g.m);
        if (s.goneChains.empty() && s.goneSpaces.empty()) return;
        std::erase_if(s.goneChains, [&](const ChainPtr& c) {
            if (!all && s.uses(c.get(), -1)) return false;
            chains.push_back(c);
            return true;
        });
        std::erase_if(s.goneSpaces, [&](XrSpace h) {
            if (!all && s.any_frame([&](const Frame& f) { return f.kept.uses(h); })) return false;
            spaces.push_back(h);
            return true;
        });
    }
    // A chain's runtime images may still be in our last copy out of its stand-ins.
    for (const ChainPtr& c : chains) {
        for (const Chain::Image& i : c->images) s.ours.wait(i.read, kStopMs);
        api.destroySwapchain(c->h);
    }
    for (const XrSpace h : spaces) api.destroySpace(h);
}

void present(SessionPtr held) {
    Session& s = *held;
    SetThreadDescription(GetCurrentThread(), L"Sim-QVFR paced frame generation (D3D12)");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    Api api;
    Faults faults;
    {
        std::lock_guard lock(g.m);
        api = g.api;
        faults = g.faults;
    }
    XrResult r = XR_SUCCESS;
    s.early.start(api.wait, s.h);
    for (;;) {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        auto quit = [&] {
            std::lock_guard lock(g.m);
            return s.quit;
        };
        const XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
        if (faults.beginBeforeWait) api.begin(s.h, &bi);  // the planted defect: a begin before its wait returned
        for (int waitedMs = 0; !s.early.join(state, r, 100);)
            if (quit() && !faults.joinForever && (waitedMs += 100) >= kWaitBackMs) {
                s.stuck = true;
                return;
            }
        if (XR_FAILED(r) || quit()) break;
        const int64_t beginFrom = clock_ns();
        r = api.begin(s.h, &bi);
        const int64_t begunNs = clock_ns();
        if (XR_FAILED(r)) break;
        if (r == XR_FRAME_DISCARDED) {
            std::lock_guard lock(g.m);
            ++g.stats.discarded;
        }
        s.early.start(api.wait, s.h);
        refresh(s, api, state, begunNs, begunNs - beginFrom);
    }
    std::lock_guard lock(g.m);
    if (XR_FAILED(r)) {
        s.error = r;
        logf("framegen paced d3d12: the runtime ended the frame loop: %d", (int)r);
    }
    s.running = false;
    s.changed.notify_all();
}

// A runtime that never gives a call back must not hang the game's exit: the presenter is left behind and frame
// generation stays off.
void stop(const SessionPtr& s, const char* where) {
    if (!s) return;
    bool forever = false;
    {
        std::lock_guard lock(g.m);
        s->quit = true;
        s->running = false;
        forever = g.faults.joinForever;
        s->changed.notify_all();
    }
    if (!s->thread.joinable()) return;
    const bool ended =
        WaitForSingleObject((HANDLE)s->thread.native_handle(), forever ? INFINITE : (DWORD)kStopMs) == WAIT_OBJECT_0;
    if (ended)
        s->thread.join();
    else
        s->thread.detach();
    if (ended && !s->stuck) {
        s->early.stop();
        return;
    }
    abandoned = true;
    {
        std::lock_guard lock(g.m);
        s->abandoned = true;
    }
    new SessionPtr(s);  // left to the threads that are still in the runtime
    logf("framegen paced d3d12: ERROR: the runtime did not give a frame call back at %s; off until the game restarts",
         where);
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
