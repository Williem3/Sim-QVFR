// The D3D12 paced frame generator's presenter: the thread that begins, fills and ends the runtime's frames, one in every
// refresh, with a helper of its own in xrWaitFrame (Pimax blocks there, SteamVR in xrBeginFrame: both stay on our
// threads). It shows the newest finished frame of the game that is due; with none new, the one shown before stays, so
// once a picture was shown every refresh has one. Copies into the runtime's images go on our queue only. With
// framegen_paced_picture=paced a frame's eyes are moved on by the refreshes past its own (picture.h, moves.cpp); a
// picture that can't be made keeps the one before, or shows the new frame as the game drew it.
//
// Ported from AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include <algorithm>
#include <cmath>
#include <iterator>

#include "engine/d3d12_multiview.h"
#include "engine/multiview/framegen_lease.h"
#include "layer/framegen_paced_d3d12/frame_trace.h"
#include "layer/framegen_paced_d3d12/state.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

namespace {

constexpr double kPickShare = 0.4;  // of a refresh: how long a due frame that is not finished yet may be waited for,
                                    // less how late our queue starts its work (rules.h QueueDelay)
constexpr int kWaitBackMs = 2000;   // at the session's end: the runtime's xrWaitFrame (a refresh or two)
constexpr int kStopMs = 3000;       // ... the presenter as a whole
constexpr int kErrorLogs = 10;
constexpr double kDrawShare = 0.6;  // of a refresh after xrBeginFrame returned: no warp is started past it
constexpr double kPictureLogMs = 1000;
constexpr int kGiveUpRefreshes = 30;  // a runtime image not ready in so many refreshes in a row: only looked at then

// Why a picture was not moved on, each logged the first time in the process.
enum class NotMoved { TooLate, NotReady, EyesNotDrawn, PastLimit };
constexpr int64_t kStallLogNs = 250'000'000;  // a refresh this late after the one before: the presenter stalled
constexpr int kStallLogs = 5;

// The presenter's calls into the runtime (on its thread and the early-wait helper's): inside our own scope and marked as
// the presenter's runtime calls, so a list the runtime makes inside one is never taken for the game's.
Api below;
template <typename F, F Api::*M>
struct Mark;
template <typename... A, XrResult(XRAPI_PTR* Api::*M)(A...)>
struct Mark<XrResult(XRAPI_PTR*)(A...), M> {
    static XrResult XRAPI_CALL call(A... a) {
        const mv12::OwnScope own;
        const mv12::PresenterRuntimeCall mark;
        return (below.*M)(a...);
    }
};
Api marked(const Api& from) {
    below = from;
    Api to = from;
#define SQVFR_MARK(f) \
    if (to.f) to.f = Mark<decltype(to.f), &Api::f>::call;
    SQVFR_MARK(wait)
    SQVFR_MARK(begin)
    SQVFR_MARK(end)
    SQVFR_MARK(acquire)
    SQVFR_MARK(waitImage)
    SQVFR_MARK(release)
    SQVFR_MARK(locateViews)
    SQVFR_MARK(displayRate)
    SQVFR_MARK(destroySwapchain)
    SQVFR_MARK(destroySpace)
#undef SQVFR_MARK
    return to;
}
constexpr int64_t kMakerLogNs = 5'000'000'000;  // the warp maker this long without an answer: said once
std::atomic<unsigned> notMovedLogged{0};
void log_not_moved(NotMoved why, const char* text) {
    if (!(notMovedLogged.fetch_or(1u << (int)why) & (1u << (int)why)))
        logf("framegen paced d3d12: picture: %s (the first time; the second's 'pictures:' line counts them)", text);
}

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
std::atomic<bool> holdForTests{false};
std::atomic<uint64_t> destroyedWhileCopying{0};  // runtime swapchains destroyed while our copy into them was pending
std::atomic<uint64_t> destroysPutOff{0};         // ... put off for it
std::atomic<int> stallForTestsMs{0};

bool pick(Session& s, int64_t slot, int64_t limitNs) {
    if (holdForTests) return false;
    std::vector<FramePtr> gone;  // let go after g.m: a frame's picture lets its leases go under mv12's lock
    bool first = true;
    for (;;) {
        std::unique_lock lock(g.m);
        if (s.stopping()) return false;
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
        // A frame without layers while the runtime asked for no picture (or just after) never replaces a picture: back
        // on the head, the last one stays until the game's next frame is due, never a black refresh between. Empty on
        // purpose (loading, a blank screen) is shown empty.
        if (s.pending[take]->keepsPicture && s.current && s.current->kept.info.layerCount) {
            gone.assign(s.pending.begin(), s.pending.begin() + take + 1);
            s.pending.erase(s.pending.begin(), s.pending.begin() + take + 1);
            s.changed.notify_all();
            return false;
        }
        gone.assign(s.pending.begin(), s.pending.begin() + take);
        gone.push_back(std::move(s.current));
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
    int i = 0;  // into the frame's uses
};

// A frame's eyes moved on in this refresh (`p` null: every image as drawn), and what came of it.
struct Move {
    FramePicture* p = nullptr;
    float fraction = 0;
    bool prepare = false;       // its tone first (prepare_picture)
    int moved = 0, failed = 0;  // eyes
    bool prepared = false;
    bool asDrawn = false;  // its eyes as the game drew them, its poses the game's
    int64_t lateNs = 0;    // past this (clock_ns) no warp is recorded: the images are filled as drawn
    int64_t slot = 0;      // the refresh it is for
    bool late = false;
    bool eye(int i) const { return p && fraction != 0 && (p->eyeUse[0] == i || p->eyeUse[1] == i); }
};

// The stand-in into the runtime's image as drawn, on its own (after a warp that failed).
void copy_one(ID3D12GraphicsCommandList* list, const Chain& c, ID3D12Resource* stand, ID3D12Resource* real) {
    const D3D12_RESOURCE_BARRIER to[2] = {
        transition(stand, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, c.rest, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(real, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_COPY_DEST)};
    list->ResourceBarrier(2, to);
    for (uint32_t slice = 0; slice < c.slices; ++slice) {
        D3D12_TEXTURE_COPY_LOCATION dst{real, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            src{stand, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.SubresourceIndex = slice * c.realMips;
        src.SubresourceIndex = slice;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    const D3D12_RESOURCE_BARRIER back[2] = {
        transition(stand, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, c.rest),
        transition(real, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_RENDER_TARGET)};
    list->ResourceBarrier(2, back);
}

// A layer of the frame shows swapchain `h`.
bool layer_shows(const Kept::Layer& l, XrSwapchain h) {
    if (l.header.type == XR_TYPE_COMPOSITION_LAYER_QUAD && l.quad.subImage.swapchain == h) return true;
    if (l.header.type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR && l.cylinder.subImage.swapchain == h) return true;
    if (l.header.type == XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR && l.equirect.subImage.swapchain == h) return true;
    return std::any_of(l.views.begin(), l.views.end(), [&](const auto& v) { return v.subImage.swapchain == h; });
}

// Only picture planning and a still-unsent recording can fall back. Keep reservations outside the SEH region.
struct CopyAttempt {
    ReadBatch reads;
    bool recording = false;
    Session::CopyFault fault = Session::CopyFault::None;
};

// The stand-ins that changed since the runtime's images last got them, into those images on our queue, all of the
// frame's at once: an image whose wait times out stays acquired (OpenXR: wait for it again, never acquire twice), the
// others wait with it, and nothing is copied that refresh, so the runtime keeps showing the frame before whole, never one
// eye's new picture beside the other's old one. A runtime image not ready in kGiveUpRefreshes refreshes in a row is only
// looked at from then on (no wait), and the frame's layers that don't show it are copied without it: those that do keep
// the picture before whole. All waits of a refresh share half a refresh. With `m.fraction` the eyes' swapchain is drawn moved on instead
// (record_moved); one whose warp fails is copied whole as drawn in the same list. False: not copied this refresh.
bool copy_changed(Session& s, const Api& api, Frame& f, const Faults& faults, int64_t periodNs, int64_t& cpuNs, Move& m,
                  CopyAttempt& attempt) {
    const int64_t from = clock_ns();
    std::vector<Copy> copies;
    bool ready = true;
    if (s.stopping() || s.gameFence.done() < f.done) {
        cpuNs = 0;
        return false;
    }
    const int64_t waitUntil = from + std::max<int64_t>(1'000'000, periodNs / 2);
    std::vector<XrSwapchain> notReady;
    bool allGivenUp = true;  // every image not ready is one given up on
    for (int i = 0; i < (int)f.uses.size(); ++i) {
        const Frame::Use& u = f.uses[i];
        Chain& c = *u.chain;
        // The frame's own content, once: a stand-in let go after its copy (memory short) is the game's again, and what
        // it draws there now is no fence of this frame's.
        uint64_t now = 0;
        {
            std::lock_guard lock(g.m);  // (the game's release writes it)
            now = c.images[u.image].content;
        }
        const uint64_t content = faults.copyRedrawn ? now : u.content;
        if (!m.eye(i) && c.filled && c.shown == content && !c.moved && c.heldIndex < 0) continue;
        if (now != content) {
            static std::atomic<int> logs{0};
            if (logs++ < 5)
                logf(
                    "framegen paced d3d12: a frame's stand-in was drawn again before the frame was copied out of it: not "
                    "copied, the picture before stays");
            std::lock_guard lock(g.m);
            ++g.stats.wentBack;
            ready = allGivenUp = false;
            continue;
        }
        if (c.heldIndex < 0) {
            const XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            uint32_t index = 0;
            if (s.stopping()) return false;
            if (XR_FAILED(api.acquire(c.h, &ai, &index)) || index >= c.real.size()) {
                ready = false;
                allGivenUp = false;
                continue;
            }
            std::lock_guard lock(g.m);  // the game's side reads it (stand_ins)
            c.heldIndex = (int)index;
            c.heldWaited = false;
        }
        if (!c.heldWaited) {
            XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            // What is left of half a refresh; one given up on is only looked at. Tried again in the next refresh.
            wi.timeout = c.givenUp && !faults.neverGiveUp ? 0 : std::max<int64_t>(0, waitUntil - clock_ns());
            if (faults.neverGiveUp) wi.timeout = std::max<int64_t>(1'000'000, periodNs / 2);
            if (s.stopping()) return false;
            const XrResult w = api.waitImage(c.h, &wi);
            c.heldWaited = w == XR_SUCCESS;
            if (s.stopping()) return false;
            if (c.heldWaited && std::exchange(c.givenUp, false))
                logf("framegen paced d3d12: swapchain %p's runtime image is ready again: its layers are shown new again",
                     (void*)c.h);
            if (c.heldWaited) c.notReadyRow = 0;
            if (!c.heldWaited && ++c.notReadyRow >= kGiveUpRefreshes && !c.givenUp && !faults.neverGiveUp) {
                c.givenUp = true;
                logf(
                    "framegen paced d3d12: swapchain %p's runtime image was not ready in %d refreshes in a row: no "
                    "longer waited for; the layers that show it keep the picture before, the others are shown new",
                    (void*)c.h, c.notReadyRow);
            }
            if (!c.heldWaited && faults.releaseOnTimeout) {  // the planted defect: dropped while still acquired
                std::lock_guard lock(g.m);
                c.heldIndex = -1;
            }
        }
        if (c.heldWaited) {
            copies.push_back({u, (uint32_t)c.heldIndex, i});
            copies.back().use.content = content;  // even the redrawn control must reserve this exact generation
        } else {
            ready = false;
            notReady.push_back(c.h);
            allGivenUp &= c.givenUp;
        }
    }
    // Only images given up on not ready: the copies that a layer showing one of them needs wait (theirs stay acquired
    // and waited for the next refresh); the rest go on.
    if (!ready && allGivenUp && !notReady.empty() && !faults.releaseOnTimeout) {
        std::vector<XrSwapchain> held = notReady;
        for (const Kept::Layer& l : f.kept.layers)
            if (std::any_of(notReady.begin(), notReady.end(), [&](XrSwapchain h) { return layer_shows(l, h); }))
                for (const Frame::Use& u : f.uses)
                    if (layer_shows(l, u.chain->h)) held.push_back(u.chain->h);
        std::erase_if(copies, [&](const Copy& k) {
            return std::find(held.begin(), held.end(), k.use.chain->h) != held.end();
        });
        ready = true;
        std::lock_guard lock(g.m);
        ++g.stats.heldBack;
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
    if (copies.empty() && !m.prepare) {
        cpuNs = clock_ns() - from;
        return ready;
    }
    // Too late again after the image waits: the images acquired for the warp are filled as drawn instead.
    if (m.fraction && m.lateNs && clock_ns() > m.lateNs) {
        m.fraction = 0;
        m.asDrawn = m.late = true;
    }
    uint64_t value = 0;
    std::vector<bool> moved(copies.size());
    // The tone pass may read both stand-ins even when the runtime already has one of their copies.
    auto& reads = attempt.reads;
    for (const Copy& k : copies) reads.sources.push_back(k.use);
    if (m.prepare || m.fraction) {
        for (int eye : m.p->eyeUse) {
            if (eye < 0) continue;
            const auto& u = f.uses[eye];
            if (std::none_of(copies.begin(), copies.end(), [&](const Copy& k) { return k.i == eye; })) {
                if (m.fraction) {  // a held runtime eye cannot be paired with one moved eye
                    cpuNs = clock_ns() - from;
                    return false;
                }
                reads.sources.push_back(u);
            }
        }
    }
    bool recorded = false;
    if (s.stopping()) return false;
    if (ID3D12GraphicsCommandList* list = s.ours.begin()) {
        // Revalidate after both the runtime and allocator waits. Reserve all or none. Keep already-waited
        // runtime indices for the next plan as on a peer timeout: releasing one unwritten would display it.
        bool valid;
        {
            std::lock_guard lock(g.m);
            valid = g.s.get() == &s && !s.stopping() && !s.ours.failed() && reads.reserve();
        }
        if (!valid) {
            s.ours.discard();
            cpuNs = clock_ns() - from;
            return false;
        }
        recorded = attempt.recording = true;
        if (attempt.fault == Session::CopyFault::Recording) RaiseException(0xE0000001, 0, 0, nullptr);
        if (m.prepare) m.prepared = prepare_picture(s.picture, list, s.device.Get(), *m.p, f.pictureUses);
        std::vector<D3D12_RESOURCE_BARRIER> to, back;
        for (const Copy& k : copies) {
            if (m.eye(k.i)) continue;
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
        if (!to.empty()) list->ResourceBarrier((UINT)to.size(), to.data());
        for (const Copy& k : copies) {
            const Chain& c = *k.use.chain;
            if (m.eye(k.i)) continue;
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
        if (!back.empty()) list->ResourceBarrier((UINT)back.size(), back.data());
        // The eyes' swapchain moved on; with an eye not drawn, the whole of it as drawn over it (never one eye moved
        // beside the other as drawn), so the frame's poses stay the game's.
        for (size_t i = 0; i < copies.size(); ++i) {
            const Copy& k = copies[i];
            if (!m.eye(k.i)) continue;
            const Chain& c = *k.use.chain;
            const int eyes = (m.p->eyeUse[0] == k.i) + (m.p->eyeUse[1] == k.i);
            const int drawn =
                record_moved(s.picture, list, s.ours.get(), *m.p, f.pictureUses, k.i, c.real[k.index], c.realMips,
                             m.fraction);
            moved[i] = drawn == eyes;
            m.moved += drawn;
            m.failed += eyes - drawn;
            if (!moved[i]) copy_one(list, c, c.images[k.use.image].res.Get(), c.real[k.index]);
        }
        if (m.failed) {
            for (size_t i = 0; i < copies.size(); ++i)
                if (moved[i]) {
                    const Copy& k = copies[i];
                    const Chain& c = *k.use.chain;
                    copy_one(list, c, c.images[k.use.image].res.Get(), c.real[k.index]);
                }
            m.moved = 0;
            std::fill(moved.begin(), moved.end(), false);
        }
        attempt.recording = false;
        if (attempt.fault == Session::CopyFault::Submission) RaiseException(0xE0000001, 0, 0, nullptr);
        if (s.stopping())
            s.ours.discard();
        else
            value = s.ours.submit(&s.quit);
        {
            std::lock_guard lock(g.m);
            // A failed Signal after Execute has no provable retirement. Pin the reads even if release fails.
            const uint64_t read = s.ours.failed() ? UINT64_MAX : value;
            reads.publish(read);
        }
        s.changed.notify_all();
    }
    if (!value) {
        if (recorded && m.p && !s.ours.failed())
            picture_submitted(s.picture, *m.p, s.ours.fence(), 0, m.moved, m.failed, m.fraction, m.slot);
        m.prepared = false;
        cpuNs = clock_ns() - from;
        return false;
    }
    // Released after the copy is submitted: OpenXR wants the work on the binding's queue (ours) by then.
    const XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    XrResult release = XR_SUCCESS;
    size_t released = 0;
    for (const Copy& copy : copies) {
        if (s.stopping()) break;
        release = api.release(copy.use.chain->h, &ri);
        if (XR_FAILED(release)) break;
        ++released;
    }
    if (XR_FAILED(release))
        logf("framegen paced d3d12: runtime release failed (%d), ownership uncertain: session stopped", (int)release);
    {
        std::lock_guard lock(g.m);  // the game's side reads these (stand_ins)
        if (XR_FAILED(release)) s.fail_session(release);
        for (size_t i = 0; i < copies.size(); ++i) {
            Chain& c = *copies[i].use.chain;
            if (i < released || XR_FAILED(release)) {
                c.heldIndex = -1;
                c.heldWaited = false;
            }
            c.filled = released == copies.size();  // no partial pair
            if (!c.filled) continue;
            c.shown = copies[i].use.content;
            c.moved = moved[i];
        }
    }
    if (m.p && recorded) {  // once per list, with its value (0: not sent)
        picture_submitted(s.picture, *m.p, s.ours.fence(), value, m.moved, m.failed, m.fraction, m.slot);
        if (m.moved && value) s.warped.push_back(value);
        if (value) s.lastWarpValue = value;
        s.warpHeld = true;
    }
    s.changed.notify_all();  // a stand-in may be free again (memory short)
    cpuNs = clock_ns() - from;
    return released == copies.size() && ready;
}

// The frame's layers as the runtime's images now hold them: a layer whose swapchains all hold this frame's content
// goes with this frame's poses; one that doesn't (its copy not made, its image given up on) goes as it was last shown,
// poses, field of view and picture together, or not at all. Into `next` (the presenter's).
void layers_to_show(const Session& s, const Frame& f, Kept& next) {
    next.info = f.kept.info;
    next.layers.clear();
    for (const Kept::Layer& l : f.kept.layers) {
        bool fresh = true;
        for (const Frame::Use& u : f.uses)
            if (layer_shows(l, u.chain->h)) fresh &= u.chain->filled && u.chain->shown == u.content;
        if (fresh) {
            next.layers.push_back(l);
            continue;
        }
        XrSwapchain first = XR_NULL_HANDLE;
        for (const Frame::Use& u : f.uses)
            if (!first && layer_shows(l, u.chain->h)) first = u.chain->h;
        for (const Kept::Layer& was : s.onShow.layers)
            if (was.header.type == l.header.type && first && layer_shows(was, first)) {
                next.layers.push_back(was);
                break;
            }
    }
    next.relink();
}

// Every use of the frame is in the runtime's images as its stand-in has it (moved on or not).
bool shown_already(const Frame& f) {
    return std::all_of(f.uses.begin(), f.uses.end(), [](const Frame::Use& u) {
        return u.chain->filled && u.chain->shown == u.content && u.chain->heldIndex < 0;
    });
}

// What the slot shows of frame `f` (moved on by the slots past its own, or as drawn) into `m`. False: nothing to copy,
// the picture given before stays.
bool plan_slot(Session& s, const Api& api, Frame& f, int64_t slot, int64_t period, XrTime time, int64_t begunNs,
               Move& m) {
    FramePicture* p = f.picture.get();
    bool memory = true, ownContent = true;  // the stand-ins still hold this frame's content (written under g.m)
    {
        std::lock_guard lock(g.m);
        memory = g.memory;
        ownContent = std::all_of(f.uses.begin(), f.uses.end(),
                                 [](const Frame::Use& u) { return u.chain->images[u.image].readable(u.content); });
    }
    // Memory short: no frame is moved on (its stand-in may be the game's again once copied).
    Faults faults;
    {
        std::lock_guard lock(g.m);
        faults = g.faults;
    }
    if (!p || !p->moves || !picture_settings().warps || p->layer < 0 || (s.pictureBroken && !faults.ignoreBroken) ||
        (!memory && !faults.moveWhenShort))
        return true;  // as drawn, what changed
    const XrSpace space = f.kept.layers[p->layer].projection.space;
    if (s.stopping()) return false;
    locate_eyes(s.picture, api.locateViews, s.h, space, slot, time);
    if (s.stopping()) return false;
    // The warp is made on a thread of its own the first time a picture is wanted; until it is, frames as drawn.
    if (s.warpBuilt.load() != 2) {
        int none = 0;
        const SessionPtr held = own(s.h);  // (the maker holds the session while it runs)
        if (held.get() == &s && s.warpBuilt.compare_exchange_strong(none, 1)) {
            s.makerStartNs = clock_ns();
            s.makerLogged = false;
            std::thread([held] {
                Session& session = *held;
                SetThreadDescription(GetCurrentThread(), L"Sim-QVFR paced frame generation (D3D12) warp maker");
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);  // never ahead of the game's
                const mv12::OwnScope own;
                const int64_t from = clock_ns();
                int hangMs = 0;
                bool fail = false;
                {
                    std::lock_guard lock(g.m);
                    hangMs = g.faults.makerHangMs;
                    fail = std::exchange(g.faults.makerFailsOnce, false);
                }
                if (hangMs) Sleep((DWORD)hangMs);  // (the planted defects: a hanging driver, a failed try)
                const bool ok = !fail && session.picture.warp.ready(session.device.Get());
                if (ok) {  // (live eyes: new sizes made here too; the flow's pipeline, session and maps as well)
                    session.picture.warp.set_sizes_by_worker(true);
                    session.picture.flow.set_made_by_worker(true);
                }
                session.warpBuilt = ok ? 2 : 3;
                logf("framegen paced d3d12: picture: the warp %s on a thread of its own in %.0f ms (frames shown as "
                     "drawn meanwhile)",
                     ok ? "made" : "could not be made", ms_of(clock_ns() - from));
            }).detach();
        } else if (s.warpBuilt.load() == 1 && !s.makerLogged && clock_ns() - s.makerStartNs > kMakerLogNs) {
            s.makerLogged = true;
            logf("framegen paced d3d12: picture: warp maker still running after %.0f s (frames shown as drawn)",
                 ms_of(clock_ns() - s.makerStartNs) / 1000);
        }
        {
            std::lock_guard lock(g.m);
            ++g.stats.warpNotReady;
        }
        log_not_moved(NotMoved::NotReady,
                      "the warp is not ready (its shaders or pipeline): the picture before stays (a new frame: as "
                      "drawn)");
        return true;
    }
    m.p = p;
    m.slot = slot;
    // The tone reads the eyes' stand-ins: only while they hold this frame's content.
    m.prepare = !f.prepared && ownContent;
    m.asDrawn = true;
    const int64_t past = slot - f.at.due;
    if (!past) return true;  // its own slot: as drawn, with the game's poses
    if (!may_move(past) && !faults.moveAnyLate) {  // too far past it: as drawn (a moved image copied back)
        {
            std::lock_guard lock(g.m);
            ++g.stats.pastLimit;
        }
        log_not_moved(NotMoved::PastLimit,
                      "a frame shown 5 or more slots past its due one: as drawn, its vectors no longer tell where things "
                      "are");
        m.prepare = false;
        return true;
    }
    bool draw = false;
    const float fraction = picture_fraction(s.picture, *p, slot, f.at.due, f.at.before, period, f.stepNs, draw);
    if (settings().trace)
        logf(
            "framegen paced d3d12: picture trace: refresh for %lld, slot %lld: the frame due %lld (before %lld, first "
            "shown %lld), step %.2f ms, period %.2f ms: fraction %.3f, moved before %.3f, draw %d, %.2f ms after "
            "xrBeginFrame",
            (long long)time, (long long)slot, (long long)f.at.due, (long long)f.at.before, (long long)f.at.first(),
            ms_of(f.stepNs), ms_of(period), fraction, p->moved, (int)draw, ms_of(clock_ns() - begunNs));
    if (!draw) {  // moved as far as it goes: the picture before stays
        m.prepare = false;
        return !shown_already(f);
    }
    m.lateNs = begunNs + (int64_t)(kDrawShare * (double)period);
    const bool late = clock_ns() > m.lateNs;
    bool ready = false;
    if (!late) {
        const mv12::OwnScope own;
        ready = s.picture.warp.ready(s.device.Get());
    }
    if (late || !ready) {
        {
            std::lock_guard lock(g.m);
            ++(late ? g.stats.tooLate : g.stats.warpNotReady);
        }
        if (late)
            log_not_moved(NotMoved::TooLate,
                          "too late in the refresh for a warp: the picture before stays (a new frame: as drawn)");
        else
            log_not_moved(NotMoved::NotReady,
                          "the warp is not ready (its shaders or pipeline): the picture before stays (a new frame: as "
                          "drawn)");
        m.prepare = false;
        return !shown_already(f);
    }
    if (s.stopping()) return false;
    if (past < 0) locate_eyes(s.picture, api.locateViews, s.h, space, f.at.due, time - past * period);  // ahead
    if (s.stopping()) return false;
    drift_eyes(s.picture, *p, f.at.due, slot);
    m.fraction = faults.fractionTwice ? std::clamp(2 * fraction, -1.0f, 1.0f) : fraction;
    m.asDrawn = false;
    return true;
}

// After the slot's copies (`copied`: all made; false also when none were planned): the poses that go with what the
// runtime's images now hold, the counts. True: a generated picture was given to the runtime.
bool after_slot(Frame& f, const Move& m, bool copied) {
    if (!m.p) return false;
    if (m.prepared) f.prepared = true;
    if (m.late) {
        {
            std::lock_guard lock(g.m);
            ++g.stats.tooLate;
        }
        log_not_moved(NotMoved::TooLate,
                      "too late in the refresh for a warp: the picture before stays (a new frame: as drawn)");
    }
    if (settings().trace)
        logf("framegen paced d3d12: picture trace: slot %lld: copied %d, as drawn %d, late %d, eyes moved %d, not %d, "
             "fraction %.3f",
             (long long)m.slot, (int)copied, (int)m.asDrawn, (int)m.late, m.moved, m.failed, m.fraction);
    if (!copied) return false;  // the images as they were: their poses too
    const bool moved = !m.asDrawn && m.moved && !m.failed;
    if (!moved) m.p->moved = 0;
    place_eyes(*m.p, f.kept, moved);
    if (m.asDrawn) return false;
    std::lock_guard lock(g.m);
    if (moved) {
        ++g.stats.moved;
        g.stats.movedBack += m.fraction < 0;
    } else if (m.failed) {
        ++g.stats.eyesNotDrawn;
        log_not_moved(NotMoved::EyesNotDrawn,
                      "an eye could not be warped: the frame shown as the game drew it, its poses the game's");
    }
    return moved;
}

// One refresh: the frame begun for `state`, up to its xrEndFrame.
void refresh(Session& s, const Api& api, const XrFrameState& state, int64_t begunNs, int64_t beginNs) {
    int64_t slot, period, shift = 0, lasting = 0;
    bool render;
    Faults faults;
    {
        std::lock_guard lock(g.m);
        if (s.stopping()) return;
        const Pace::Slot& now = s.pace.tick(state.predictedDisplayTime, state.predictedDisplayPeriod);
        // A lasting change of the headset's refresh (refresh_watch.h): pace.h would keep the shorter period before it.
        const int64_t step = s.lastDisplayTime > 0 ? state.predictedDisplayTime - s.lastDisplayTime : 0;
        s.lastDisplayTime = state.predictedDisplayTime;
        if (!s.watch.refresh(state.predictedDisplayPeriod, step, s.pace.period(), lasting) || g.faults.noRefreshRestart)
            lasting = 0;
        slot = now.index;
        period = s.pace.period();
        render = s.shouldRender = state.shouldRender == XR_TRUE;
        faults = g.faults;
        if (period > 0 && now.spanned * period > kStallLogNs && s.stallLogs < kStallLogs) {
            ++s.stallLogs;
            logf(
                "framegen paced d3d12: a refresh came %.0f ms after the one before (%lld slots): the presenter or the "
                "runtime stalled (at most %d such lines a session)",
                ms_of(now.spanned * period), (long long)now.spanned, kStallLogs);
        }
        if (now.spanned > Pace::kStallSlots) {
            ++g.stats.gaps;
        } else {
            g.stats.refreshes += (uint64_t)now.spanned;
            g.stats.lost += (uint64_t)(now.spanned - 1);
        }
        g.stats.begin.add(beginNs);
        s.changed.notify_all();  // the game may start its next frame
    }
    // A lasting new period: a whole multiple of the pace's only with the runtime's word for it (refresh_watch.h), asked
    // with no lock held.
    if (lasting) {
        PFN_xrGetDisplayRefreshRateFB rate = nullptr;  // (as set now: the presenter's copy of the calls is older)
        {
            std::lock_guard lock(g.m);
            rate = g.faults.rateFromCopy ? api.displayRate : g.api.displayRate;  // (the planted defect: the copy's)
        }
        float hz = 0;
        if (rate) {  // (marked as the presenter's call into the runtime, as its copy's calls are)
            const mv12::OwnScope own;
            const mv12::PresenterRuntimeCall mark;
            if (s.stopping()) return;
            if (XR_FAILED(rate(s.h, &hz))) hz = 0;
            if (s.stopping()) return;
        }
        std::lock_guard lock(g.m);
        const int64_t before = s.watch.steady() ? s.watch.steady() : s.pace.period();
        const RefreshChange change = judge_refresh(lasting, before, hz);
        if (change == RefreshChange::Restart || g.faults.wholeRestarts) {
            if (refresh_changed(s, state.predictedDisplayTime, lasting, shift)) {
                slot = s.pace.now().index;
                period = s.pace.period();
            }
        } else {
            refresh_unconfirmed(lasting, before, hz);
        }
    }
    // The picture's own slots (its eyes' places, a pause of the warp) carried over too. The eyes' places are found by
    // slot % 8: each moved to its new slot's place (one shift for all: no two meet), so frames in flight keep their
    // head drift.
    if (shift && !s.pictureBroken) {
        std::lock_guard lock(s.picture.m);
        if (s.picture.backoffUntil) s.picture.backoffUntil += shift;
        decltype(s.picture.eyes) moved = {};  // (the ring's own size)
        for (SessionPicture::Eyes& e : s.picture.eyes) {
            if (!e.slot || e.slot + shift <= 0) continue;
            e.slot += shift;
            moved[e.slot % std::size(moved)] = e;
        }
        std::copy(std::begin(moved), std::end(moved), std::begin(s.picture.eyes));
    }
    const int64_t pickFrom = clock_ns();
    const bool taken = pick(s, slot, s.delay.pick_limit(begunNs, period, kPickShare));
    const int64_t picked = clock_ns() - pickFrom;
    if (s.stopping()) return;
    if (const int ms = stallForTestsMs.exchange(0)) Sleep((DWORD)ms);  // (the tests: as a long compile here once was)
    FramePtr f;
    {
        std::lock_guard lock(g.m);
        if (s.stopping()) return;
        f = s.current;
    }
    int64_t copyCpu = 0;
    bool copied = true, generated = false;
    if (f && render) {
        Move m;
        CopyAttempt attempt;
        attempt.fault = s.copyFaultForTests.exchange(Session::CopyFault::None);
        bool copies = false;
        const bool planned = protect("picture plan", [&] {
            if (attempt.fault == Session::CopyFault::Planning) RaiseException(0xE0000001, 0, 0, nullptr);
            copies = plan_slot(s, api, *f, slot, period, state.predictedDisplayTime, begunNs, m);
        });
        const bool fine = planned && protect("copy", [&] {
                              if (copies) copied = copy_changed(s, api, *f, faults, period, copyCpu, m, attempt);
                              if (!s.stopping()) {
                                  generated = after_slot(*f, m, copies && copied);
                                  if (s.pictureBroken && copies && copied && f->picture)
                                      place_eyes(*f->picture, f->kept, false);
                              }
                          });
        if (!fine && (!planned || attempt.recording)) {
            s.pictureBroken = true;  // a picture lock might still be held
            log_line("framegen paced d3d12: exception before submission: picture disabled, copying as drawn");
            if (attempt.recording) {
                s.ours.discard();
                std::lock_guard lock(g.m);
                attempt.reads.publish(0);
                s.changed.notify_all();
            }
            Move plain;
            CopyAttempt fallback;
            if (!s.stopping() && !s.ours.failed() && !protect("as-drawn copy", [&] {
                    copied = copy_changed(s, api, *f, faults, period, copyCpu, plain, fallback);
                    if (copied && f->picture) place_eyes(*f->picture, f->kept, false);
                }))
                s.ours.abandon();
        } else if (!fine) {
            s.ours.abandon();  // submission or runtime ownership cannot be proved
        }
    }
    if (s.ours.failed()) {
        log_line(
            "framegen paced d3d12: ERROR: lost copy queue, Signal failed or recording interrupted; "
            "no further stand-in writes, resources kept");
        s.pictureBroken = true;
        std::lock_guard lock(g.m);
        s.fail_session(XR_ERROR_RUNTIME_FAILURE);
    }
    if (s.stopping()) return;
    // The warp's maps of a new view size (live eyes) on the warp maker's thread, never the presenter's.
    if (s.warpBuilt.load() == 2 && !s.pictureBroken && !s.sizesMaking.load() &&
        (s.picture.warp.sizes_wanted() || s.picture.flow.wants_making())) {
        const SessionPtr held = own(s.h);
        if (held.get() == &s) {
            s.sizesMaking = true;
            std::thread([held] {
                SetThreadDescription(GetCurrentThread(), L"Sim-QVFR paced frame generation (D3D12) warp maker");
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                {
                    const mv12::OwnScope own;
                    held->picture.warp.make_sizes();
                    held->picture.flow.make_on_worker();
                }
                held->sizesMaking = false;
            }).detach();
        }
    }
    // The picture turned off live: the warp's textures go once our queue is past its last list, and never while the
    // maker makes maps (release() waits for it without a limit).
    if (s.warpHeld && !s.pictureBroken && !picture_settings().warps && s.ours.done() >= s.lastWarpValue &&
        !faults.keepWarpWhenOff && s.warpBuilt.load() == 2 && !s.sizesMaking.load()) {
        const uint64_t bytes = s.picture.warp.stats().bytes;
        {
            const mv12::OwnScope own;
            s.picture.warp.release();
        }
        s.warpHeld = false;
        s.warpBuilt = 0;  // (made again, on its thread, when the picture is back)
        logf("framegen paced d3d12: picture: the warp's textures let go (%.1f MB): the picture is turned off",
             (double)bytes / 1e6);
    }
    int failed = 3;  // a maker that failed is tried again once the picture was turned off and on
    if (!picture_settings().warps && !faults.noMakerRetry && s.warpBuilt.compare_exchange_strong(failed, 0))
        log_line("framegen paced d3d12: picture: the warp is made again when the picture is turned on again");

    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    const bool picture =
        f && std::all_of(f->uses.begin(), f->uses.end(), [](const Frame::Use& u) { return u.chain->filled; });
    if (picture && !(faults.blankUntilCopied && !taken)) {
        if (faults.posesOfNewFrame) {  // the planted defect: the newest frame's poses over whatever the images hold
            info = f->kept.info;
        } else {
            Kept next;
            layers_to_show(s, *f, next);
            std::lock_guard lock(g.m);
            s.onShow.info = next.info;
            s.onShow.layers = std::move(next.layers);
            s.onShow.relink();
            info = s.onShow.info;
        }
    }
    info.displayTime = state.predictedDisplayTime;
    const int64_t endNs = clock_ns();
    if (s.stopping()) return;
    const XrResult r = api.end(s.h, &info);
    const int64_t endedNs = clock_ns();
    trace::presenter_end_return();
    if (s.stopping()) return;
    if (XR_FAILED(r) && s.endLogs++ < kErrorLogs) logf("framegen paced d3d12: the runtime refused a frame: %d", (int)r);
    bury(s, api, false);
    if (s.stopping()) return;

    struct Took {
        int64_t at = 0, delay = 0, gpu = 0;
    };
    std::vector<Took> took;
    std::vector<double> warpMs;
    Took t;
    uint64_t value = 0;
    while (s.ours.take(t.at, t.delay, t.gpu, value)) {
        took.push_back(t);
        while (!s.warped.empty() && s.warped.front() < value) s.warped.pop_front();
        if (!s.warped.empty() && s.warped.front() == value) {
            s.warped.pop_front();
            warpMs.push_back(ms_of(t.gpu));
        }
    }
    // The picture's GPU time and its second's line, under no engine lock (picture.h's order).
    if (!warpMs.empty()) warpGpuNs = (int64_t)(warpMs.back() * 1e6);  // (Automatic's: the warp goes at the full rate)
    if (!s.pictureBroken)
        for (const double ms : warpMs) picture_gpu(s.picture, ms);
    if (s.pictureLogNs == 0) s.pictureLogNs = endedNs;
    if (ms_of(endedNs - s.pictureLogNs) >= kPictureLogMs && !s.pictureBroken) {
        log_picture(s.picture, ms_of(endedNs - s.pictureLogNs) / 1000.0);
        s.picture.flow.log(ms_of(endedNs - s.pictureLogNs) / 1000.0);
        s.pictureLogNs = endedNs;
    }
    std::lock_guard lock(g.m);
    for (const Took& k : took) {
        s.delay.add(k.at, k.delay);
        g.stats.queueDelay.add(k.delay);
        g.stats.copyGpu.add(k.gpu);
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
        picturesTotal += taken || generated;
    }
    if (!copied) ++g.stats.copyFailed;
    g.stats.end.add(endedNs - endNs);
    g.stats.pickWait.add(picked);
    if (copyCpu) g.stats.copyCpu.add(copyCpu);
}

}  // namespace

uint64_t destroyed_while_copying_for_tests() {
    return destroyedWhileCopying;
}
uint64_t destroys_put_off_for_tests() {
    return destroysPutOff;
}

void hold_pictures_for_tests(bool on) {
    holdForTests = on;
}

void stall_presenter_for_tests(int ms) {
    stallForTestsMs = ms;
}

uint64_t warp_bytes_for_tests() {
    const SessionPtr s = own();
    return s ? s->picture.warp.stats().bytes : 0;
}

void bury(Session& s, const Api& api, bool all, bool atEnd) {
    std::vector<ChainPtr> chains;
    std::vector<XrSpace> spaces;
    {
        std::lock_guard lock(g.m);
        if (s.goneChains.empty() && s.goneSpaces.empty()) return;
        std::erase_if(s.goneChains, [&](const ChainPtr& c) {
            if (!all && (s.uses(c.get(), -1) || s.on_show(c->h))) return false;
            chains.push_back(c);
            return true;
        });
        std::erase_if(s.goneSpaces, [&](XrSpace h) {
            if (!all && (s.any_frame([&](const Frame& f) { return f.kept.uses(h); }) || s.onShow.uses(h)))
                return false;
            spaces.push_back(h);
            return true;
        });
    }
    // A chain's runtime images may still be in our last copy out of its stand-ins.
    for (const ChainPtr& c : chains) {
        if (c->keptAtEnd && atEnd) {  // (kept already: neither waited for again nor destroyed)
            std::lock_guard lock(g.m);
            s.goneChains.push_back(c);
            continue;
        }
        uint64_t read = 0;
        bool reserved = false;
        {
            std::lock_guard lock(g.m);
            for (const auto& image : c->images) {
                read = std::max(read, image.read);
                reserved |= image.reserved;
            }
        }
        // (the presenter's own call each refresh only looks: one put off is destroyed in a later refresh)
        const DWORD limit = atEnd ? end_left(s, kStopMs) : all ? (DWORD)kStopMs : 0;
        const bool done = !reserved && s.ours.wait(read, limit);
        bool afterTimeout = false;
        {
            std::lock_guard lock(g.m);
            afterTimeout = g.faults.destroyAfterTimeout && !reserved && !s.ours.failed();
        }
        if (!done && !atEnd && !afterTimeout) {  // never destroyed below while our queue may still copy into it
            ++destroysPutOff;
            if (!std::exchange(c->putOffSaid, true))
                logf(
                    "framegen paced d3d12: swapchain %p's destroy put off: our queue still copies into its images (it "
                    "goes in a later refresh, once our queue is past them)",
                    (void*)c->h);
            std::lock_guard lock(g.m);
            s.goneChains.push_back(c);
            continue;
        }
        if (!done && atEnd) {  // still copied into: kept with the session, the runtime's chain too
            c->keptAtEnd = true;
            logf(
                "framegen paced d3d12: the session's end: swapchain %p kept, not destroyed (our queue still copies into "
                "its images), %.0f ms before the end's limit",
                (void*)c->h, ms_of(std::max<int64_t>(0, s.endUntilNs.load() - clock_ns())));
            std::lock_guard lock(g.m);
            s.goneChains.push_back(c);
            s.endKeep = true;
            continue;
        }
        if (!all && s.stopping()) {
            std::lock_guard lock(g.m);
            s.goneChains.push_back(c);
            continue;
        }
        destroyedWhileCopying += !done;  // (only the planted defect gets here with our copy still pending)
        api.destroySwapchain(c->h);
    }
    for (const XrSpace h : spaces) {
        if (!all && s.stopping()) {
            std::lock_guard lock(g.m);
            s.goneSpaces.push_back(h);
        } else {
            api.destroySpace(h);
        }
    }
}

void present(SessionPtr held) {
    Session& s = *held;
    SetThreadDescription(GetCurrentThread(), L"Sim-QVFR paced frame generation (D3D12)");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const mv12::OwnScope own;  // our lists, objects and runtime calls on this thread: never taken for the game's
    Api api;
    Faults faults;
    {
        std::lock_guard lock(g.m);
        api = g.faults.unmarkedCalls ? g.api : marked(g.api);
        faults = g.faults;
    }
    XrResult r = XR_SUCCESS;
    // Check on the wait thread too. Its request can be scheduled before stop and run after it.
    s.earlyCall = api.wait;
    const auto start_wait = [&] {
        s.early.start(
            [](XrSession context, const XrFrameWaitInfo* info, XrFrameState* state) -> XrResult {
                Session& session = *reinterpret_cast<Session*>(context);
                if (session.stopping()) return XR_ERROR_SESSION_NOT_RUNNING;
                return session.earlyCall.load()(session.h, info, state);
            },
            reinterpret_cast<XrSession>(&s));
    };
    if (s.stopping()) return;
    start_wait();
    for (;;) {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        const XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
        if (faults.beginBeforeWait && !s.stopping()) api.begin(s.h, &bi);  // the planted defect
        for (int waitedMs = 0; !s.early.join(state, r, 100);)
            if (s.stopping() && !faults.joinForever && (waitedMs += 100) >= kWaitBackMs) {
                s.stuck = true;
                return;
            }
        if (XR_FAILED(r) || s.stopping()) break;
        const int64_t beginFrom = clock_ns();
        r = api.begin(s.h, &bi);
        const int64_t begunNs = clock_ns();
        if (XR_FAILED(r) || s.stopping()) break;
        if (r == XR_FRAME_DISCARDED) {
            std::lock_guard lock(g.m);
            ++g.stats.discarded;
        }
        if (s.stopping()) break;
        start_wait();
        refresh(s, api, state, begunNs, begunNs - beginFrom);
    }
    // Current and pending frames still own their leases. They return them with actual read values.
    std::lock_guard lock(g.m);
    if (XR_FAILED(r) && !s.stopping()) {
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
    const bool ended = WaitForSingleObject((HANDLE)s->thread.native_handle(),
                                           forever ? INFINITE : end_left(*s, (DWORD)kStopMs)) == WAIT_OBJECT_0;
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
