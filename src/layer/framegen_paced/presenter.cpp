// The paced frame generator's presenter: the thread that waits for, begins, draws and ends the runtime's frames, one in
// every refresh, on the session's own device.
//
// Ported from AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include <cmath>
#include <iterator>

#include "engine/context_hooks.h"
#include "layer/framegen_paced/state.h"

namespace simqvfr::layer::framegen_paced {

namespace {

constexpr int kDrawFailLimit = 3;   // generated frames in a row that could not be drawn
constexpr int kImageTries = 4;      // x 500 ms for a swapchain image
constexpr float kDriftM = 0.1f;     // the eye moves on by less in a few refreshes; more is another space
constexpr double kPickShare = 0.4;  // of a refresh: how long a due frame that is not finished yet is waited for
constexpr int kWaitBackMs = 2000;   // at the session's end: the runtime's xrWaitFrame (a refresh or two)
constexpr int kStopMs = 3000;       // ... the presenter as a whole
constexpr int kErrorLogs = 10;

// The next image of the runtime's swapchain, drawn by `draw`. One that was acquired always gets a picture, since the
// runtime shows the last released one.
template <class F>
bool give(const Api& api, Chain& c, F&& draw) {
    const XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t index = 0;
    if (XR_FAILED(api.acquire(c.h, &ai, &index))) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 500'000'000;
    XrResult w = XR_TIMEOUT_EXPIRED;
    for (int i = 0; i < kImageTries && w == XR_TIMEOUT_EXPIRED; ++i) w = api.waitImage(c.h, &wi);
    const bool ok = w == XR_SUCCESS && index < c.real.size();
    if (ok) draw(c.real[index]);
    const XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (XR_FAILED(api.release(c.h, &ri)) || !ok) return false;
    c.filled = true;
    return true;
}

// A whole stand-in into the runtime's image. The runtime's has the mips it chose, a stand-in one.
void copy_whole(ID3D11DeviceContext* c, const Chain& chain, ID3D11Texture2D* from, ID3D11Texture2D* to) {
    D3D11_TEXTURE2D_DESC d{};
    to->GetDesc(&d);
    for (UINT i = 0; i < chain.slices; ++i)
        c->CopySubresourceRegion(to, D3D11CalcSubresource(0, i, d.MipLevels), 0, 0, 0, from, i, nullptr);
}

void copy_as_is(Session& s, const Api& api, const Frame::Use& u) {
    Chain& c = *u.chain;
    const Chain::Image& from = c.images[u.image];
    if (c.shown == from.content) return;
    if (give(api, c, [&](ID3D11Texture2D* to) { copy_whole(s.dev.ours_context(), c, from.tex.ours.Get(), to); }))
        c.shown = from.content;
}

// The eyes stand `drift` (metres, the layers' space) past where the game drew them.
void place_eyes(Frame& f, const XrVector3f (&drift)[2]) {
    if (!f.moves || f.layer < 0) return;
    for (int e = 0; e < 2; ++e)
        f.kept.layers[f.layer].views[e].pose.position = {f.place[e].x + drift[e].x, f.place[e].y + drift[e].y,
                                                         f.place[e].z + drift[e].z};
}

// The frame as the game drew it.
void show_as_is(Session& s, const Api& api, Frame& f) {
    protect("a frame of the game", [&] {
        for (const Frame::Use& u : f.uses) copy_as_is(s, api, u);
        f.moved = 0;
        place_eyes(f, {});
    });
}

// Where the eyes are in this slot, kept for the slots after it.
void locate_eyes(Session& s, const Api& api, const Frame& f, int64_t slot, XrTime time) {
    Session::Eyes& to = s.eyes[slot % std::size(s.eyes)];
    to = {};
    if (!api.locateViews || f.layer < 0) return;
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = time;
    li.space = f.kept.layers[f.layer].projection.space;
    XrViewState state{XR_TYPE_VIEW_STATE};
    XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    if (XR_SUCCEEDED(api.locateViews(s.h, &li, &state, 2, &n, v)) && n == 2 &&
        (state.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT))
        to = {slot, li.space, {v[0].pose.position, v[1].pose.position}};
}
// How far the eyes moved from the frame's own slot to this one. What the game predicted for its slot may be off; that
// stays as it is, so it does not come and go with every other frame.
void drift_of(const Session& s, const Frame& f, int64_t slot, XrVector3f (&drift)[2]) {
    const Session::Eyes &now = s.eyes[slot % std::size(s.eyes)], &then = s.eyes[f.at.due % std::size(s.eyes)];
    if (!f.head || !now.slot || now.slot != slot || then.slot != f.at.due || now.space != then.space) return;
    for (int e = 0; e < 2; ++e) {
        const XrVector3f d{now.at[e].x - then.at[e].x, now.at[e].y - then.at[e].y, now.at[e].z - then.at[e].z};
        if (d.x * d.x + d.y * d.y + d.z * d.z < kDriftM * kDriftM) drift[e] = d;
    }
}

// The tone and the optical flow of a frame that will be moved on: the flow unit works on them beside the GPU.
void prepare_moves(Session& s, const Frame& f) {
    protect("picture", [&] {
        ID3D11DeviceContext* c = s.dev.ours_context();
        s.warpHeld = true;
        if (!warp::ready(c)) return;
        warp::use_flow(f.flow);
        warp::use_sharp(f.sharp);
        for (int e = 0; e < 2; ++e) warp::prepare(c, e, f.eye[e], f.uses[f.eyeUse[e]].chain->format);
    });
}

// The eyes of the frame that are in its swapchain `use`, moved on into `to`; one that can't be is copied. Returns how
// many were moved.
int draw_eyes(Session& s, Frame& f, int use, ID3D11Texture2D* to, float fraction) {
    ID3D11DeviceContext* c = s.dev.ours_context();
    const Frame::Use& u = f.uses[use];
    const int eyes = (f.eyeUse[0] == use) + (f.eyeUse[1] == use);
    ID3D11Texture2D* from = u.chain->images[u.image].tex.ours.Get();
    if (u.views > eyes) copy_whole(c, *u.chain, from, to);  // another layer shows a part of it too
    int drawn = 0;
    for (int e = 0; e < 2; ++e) {
        const warp::EyeSource& eye = f.eye[e];
        if (f.eyeUse[e] != use) continue;
        if (warp::draw(c, e, eye, to, u.chain->format, fraction)) {
            ++drawn;
            continue;
        }
        D3D11_TEXTURE2D_DESC d{};
        to->GetDesc(&d);
        const D3D11_BOX box{eye.x, eye.y, 0, eye.x + eye.w, eye.y + eye.h, 1};
        c->CopySubresourceRegion(to, D3D11CalcSubresource(0, eye.slice, d.MipLevels), eye.x, eye.y, 0, from, eye.slice,
                                 &box);
    }
    return drawn;
}

// The frame moved on by `fraction` of its vectors' span, the eyes by `drift`. False: shown as the game drew it.
bool show_moved(Session& s, const Api& api, Frame& f, float fraction, const XrVector3f (&drift)[2]) {
    bool ok = false;
    protect("picture", [&] {
        for (int e = 0; e < 2; ++e) {
            float m[9];
            warp::pose_matrix(f.eye[e].pose, m);
            for (int k = 0; k < 3; ++k)
                f.eye[e].drift[k] = m[k] * drift[e].x + m[3 + k] * drift[e].y + m[6 + k] * drift[e].z;
        }
        int drawn = 0;
        for (int i = 0; i < (int)f.uses.size(); ++i) {
            if (i != f.eyeUse[0] && i != f.eyeUse[1]) {
                copy_as_is(s, api, f.uses[i]);
                continue;
            }
            give(api, *f.uses[i].chain, [&](ID3D11Texture2D* to) {
                f.uses[i].chain->shown = 0;
                drawn += draw_eyes(s, f, i, to, fraction);
            });
        }
        ok = drawn == 2;
    });
    if (ok) {
        s.drawFailsRow = 0;
        f.moved = fraction;
        place_eyes(f, drift);
        return true;
    }
    if (++s.drawFailsRow >= kDrawFailLimit && !broken) {
        broken = true;
        logf("framegen paced: ERROR: %d generated frames in a row could not be drawn; off until the game restarts",
             s.drawFailsRow);
    }
    return false;
}

// Until the event, or the time `ns`; at once without a timer.
void wait_until(Session& s, int64_t ns, HANDLE event) {
    const int64_t left = ns - clock_ns();
    if (left <= 0 || !s.timer) return;
    LARGE_INTEGER due;
    due.QuadPart = -left / 100;  // relative, in 100 ns
    if (!SetWaitableTimer(s.timer, &due, 0, nullptr, nullptr, FALSE)) return;
    const HANDLE both[2] = {event, s.timer};
    WaitForMultipleObjects(2, both, FALSE, 50);
}

// The slot's frame: the newest one that is finished and due. One due now gets until `limitNs` to finish. True: another
// one than in the slot before.
bool pick(Session& s, int64_t slot, int64_t limitNs) {
    bool first = true;
    for (;;) {
        std::unique_lock lock(g.m);
        const uint64_t done = s.dev.game_done();
        int take = -1;
        uint64_t unfinished = 0;
        for (int i = 0; i < (int)s.pending.size(); ++i) {
            Frame& f = *s.pending[i];
            if (f.done > done) {
                if (f.at.first() <= slot) unfinished = f.done;
                continue;
            }
            if (first && !f.ready && f.at.first() > slot) f.ready = slot;
            if (f.at.first() <= slot) take = i;
        }
        first = false;
        if (unfinished && clock_ns() < limitNs && s.dev.game_event(unfinished, s.done)) {
            lock.unlock();
            wait_until(s, limitNs, s.done);
            continue;
        }
        if (take < 0) return false;
        s.current = s.pending[take];
        s.pending.erase(s.pending.begin(), s.pending.begin() + take + 1);
        const Frame& f = *s.current;
        s.pace.shown(f.at, f.ready ? f.ready : slot);
        g.stats.unseen += (uint64_t)take;
        g.stats.late += slot > f.at.first();
        s.changed.notify_all();  // the frame before gave its images back
        return true;
    }
}

struct Drawn {
    bool fresh = false, moved = false;
    float fraction = 0, driftM = 0;
};
// The slot's picture into the runtime's images. `taken`: the frame is another one than in the slot before.
Drawn draw_slot(Session& s, const Api& api, Frame& f, bool taken, int64_t slot, int64_t period, XrTime time) {
    Drawn d;
    ID3D11DeviceContext* c = s.dev.ours_context();
    locate_eyes(s, api, f, slot, time);
    const bool moves = f.moves && wantsInputs && !broken;
    const int64_t past = slot - f.at.due;
    if (taken && moves) prepare_moves(s, f);
    if (moves && past != 0) {
        // Past its slot: moved on. Before it (Picture Perfect): moved back, to between the frame before and this one.
        d.fraction = move_on(std::abs(past), f.at.due - f.at.before, period, f.stepNs);
        if (past < 0) d.fraction = -d.fraction;
        if (d.fraction > f.moved || past < 0) {
            s.gpu.begin(s.dev.ours(), c);
            XrVector3f drift[2] = {};
            // The eyes' place in the frame's own slot is not known yet then: asked for ahead.
            if (past < 0) locate_eyes(s, api, f, f.at.due, time - past * period);
            drift_of(s, f, slot, drift);
            d.driftM = std::hypot(drift[0].x, drift[0].y, drift[0].z);
            d.fresh = d.moved = show_moved(s, api, f, d.fraction, drift);
            s.gpu.end(c);
            if (!d.moved) show_as_is(s, api, f);
        }
    } else {
        show_as_is(s, api, f);
    }
    d.fresh |= taken;
    return d;
}

void count(const Drawn& d, XrResult r, bool render, uint32_t layers) {
    Stats& st = g.stats;
    if (XR_FAILED(r)) {
        ++st.endErrors;
    } else if (!render) {
        ++st.unseenRefreshes;
    } else if (!layers) {
        ++st.empty;
    } else if (d.moved) {
        ++st.moved;
        st.back += d.fraction < 0;
        st.fractions += d.fraction;
        st.drifts += d.driftM;
        st.driftMax = std::max(st.driftMax, d.driftM);
    } else {
        ++(d.fresh ? st.asIs : st.again);
    }
    shownTotal += d.fresh && XR_SUCCEEDED(r);
}

// One refresh: the frame begun for `state`, up to its xrEndFrame.
void refresh(Session& s, const Api& api, const XrFrameState& state, int64_t begunNs) {
    int64_t slot, period, lasting = 0;
    bool render;
    {
        std::lock_guard lock(g.m);
        const Pace::Slot& now = s.pace.tick(state.predictedDisplayTime, state.predictedDisplayPeriod);
        // A lasting change of the headset's refresh (refresh_watch.h): pace.h would keep the shorter period before it.
        const int64_t step = s.lastDisplayTime > 0 ? state.predictedDisplayTime - s.lastDisplayTime : 0;
        s.lastDisplayTime = state.predictedDisplayTime;
        if (!s.watch.refresh(state.predictedDisplayPeriod, step, s.pace.period(), lasting) || refresh_watch_off())
            lasting = 0;
        slot = now.index;
        period = s.pace.period();
        render = s.shouldRender = state.shouldRender == XR_TRUE;
        if (now.spanned > Pace::kStallSlots) {
            ++g.stats.gaps;
        } else {
            g.stats.refreshes += (uint64_t)now.spanned;
            g.stats.lost += (uint64_t)(now.spanned - 1);
        }
        s.changed.notify_all();  // the game may start its next frame
    }
    // A whole multiple of the period only with the runtime's word for it, asked with no lock held.
    if (lasting) {
        PFN_xrGetDisplayRefreshRateFB rate = nullptr;  // (as set now: the presenter's copy of the calls is older)
        {
            std::lock_guard lock(g.m);
            rate = g.api.displayRate;
        }
        float hz = 0;
        if (rate && XR_FAILED(rate(s.h, &hz))) hz = 0;
        std::lock_guard lock(g.m);
        if (int64_t shift = 0; refresh_changed(s, state.predictedDisplayTime, lasting, hz, shift)) {
            slot = s.pace.now().index;
            period = s.pace.period();
        }
    }
    const bool taken = pick(s, slot, begunNs + (int64_t)(kPickShare * (double)period));
    FramePtr f;
    {
        std::lock_guard lock(g.m);
        f = s.current;
    }
    if (s.warpHeld && !wantsInputs) {
        s.warpHeld = false;
        protect("release", [] { warp::release(); });
    }

    const int64_t from = clock_ns();
    Drawn drawn;
    if (f && render) drawn = draw_slot(s, api, *f, taken, slot, period, state.predictedDisplayTime);
    const uint64_t value = s.dev.ours_signal();
    const int64_t drawnNs = clock_ns();

    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    if (f && std::all_of(f->uses.begin(), f->uses.end(), [](const Frame::Use& u) { return u.chain->filled; }))
        info = f->kept.info;
    info.displayTime = state.predictedDisplayTime;
    const int64_t endNs = clock_ns();
    const XrResult r = api.end(s.h, &info);
    const int64_t endedNs = clock_ns();
    if (XR_FAILED(r) && s.endLogs++ < kErrorLogs) logf("framegen paced: the runtime refused a frame: %d", (int)r);

    double gpuMs = -1;
    const bool timed = s.gpu.take(s.dev.ours_context(), gpuMs) && gpuMs >= 0;
    if (timed) generatedMs = gpuMs;
    bury(s, api, false);
    std::lock_guard lock(g.m);
    if (f) {
        for (const Frame::Use& u : f->uses) u.chain->images[u.image].tex.read = value;
        if (f->views >= 0)
            for (int v = 0; v < kViews; ++v) s.views[f->views].motion[v].read = s.views[f->views].depth[v].read = value;
    }
    if (XR_FAILED(r)) s.refused = r;
    count(drawn, r, render, info.layerCount);
    g.stats.end.add(endedNs - endNs);
    if (drawn.moved) g.stats.drawCpu.add(drawnNs - from);
    if (timed) g.stats.drawGpu.add((int64_t)(gpuMs * 1e6));
    g.warp = warp::stats();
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
    if (!chains.empty()) protect("swapchain", [] { warp::forget_views(); });
    for (const ChainPtr& c : chains) api.destroySwapchain(c->h);
    for (const XrSpace h : spaces) api.destroySpace(h);
}

void present(SessionPtr held) {
    Session& s = *held;
    SetThreadDescription(GetCurrentThread(), L"Sim-QVFR paced frame generation");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const context_hooks::Bypass ours;  // the layer's observers leave this thread's drawing alone
    Api api;
    {
        std::lock_guard lock(g.m);
        api = g.api;
    }
    XrResult r = XR_SUCCESS;
    s.early.start(api.wait, s.h);
    for (;;) {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        auto quit = [&] {
            std::lock_guard lock(g.m);
            return s.quit;
        };
        for (int waitedMs = 0; !s.early.join(state, r, 100);)
            if (quit() && (waitedMs += 100) >= kWaitBackMs) {
                s.stuck = true;
                return;
            }
        if (XR_FAILED(r) || quit()) break;
        const XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
        r = api.begin(s.h, &bi);
        if (XR_FAILED(r)) break;
        const int64_t begunNs = clock_ns();
        if (r == XR_FRAME_DISCARDED) {
            std::lock_guard lock(g.m);
            ++g.stats.discarded;
        }
        s.early.start(api.wait, s.h);
        refresh(s, api, state, begunNs);
    }
    std::lock_guard lock(g.m);
    if (XR_FAILED(r)) {
        s.error = r;
        logf("framegen paced: the runtime ended the frame loop: %d", (int)r);
    }
    s.running = false;
    s.changed.notify_all();
}

// A runtime that never gives a call back must not hang the game's exit: the presenter is left behind and frame
// generation stays off.
void stop(const SessionPtr& s, const char* where) {
    if (!s) return;
    {
        std::lock_guard lock(g.m);
        s->quit = true;
        s->running = false;
        s->changed.notify_all();
    }
    if (!s->thread.joinable()) return;
    const bool ended = WaitForSingleObject((HANDLE)s->thread.native_handle(), kStopMs) == WAIT_OBJECT_0;
    if (ended)
        s->thread.join();
    else
        s->thread.detach();
    if (ended && !s->stuck) {
        s->early.stop();
        return;
    }
    abandoned = true;
    new SessionPtr(s);  // left to the threads that are still in the runtime
    logf("framegen paced: ERROR: the runtime did not give a frame call back at %s; off until the game restarts", where);
}

}  // namespace simqvfr::layer::framegen_paced
