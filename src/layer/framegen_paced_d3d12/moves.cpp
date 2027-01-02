// The D3D12 paced frame generator's generated pictures, the presenter's part: how far a frame is moved in a refresh,
// the eyes' own move, and the warp recorded into the runtime's images on our queue. See picture.h. The D3D11 presenter's
// draw_slot, show_moved and draw_eyes (layer/framegen_paced/presenter.cpp), on a list of our queue.
//
// Ported from AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <memory>
#include <string>

#include "engine/d3d12_multiview.h"
#include "engine/multiview/framegen_lease.h"
#include "layer/framegen_paced/pace.h"
#include "layer/framegen_paced_d3d12/dump.h"
#include "layer/framegen_paced_d3d12/picture.h"
#include "layer/framegen_paced_d3d12/state.h"
#include "log.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

namespace {

constexpr int kDrawFailLimit = 3;      // generated frames in a row that could not be drawn
constexpr int64_t kBackoffSlots = 90;  // refreshes shown as the game drew them after a passing cause, then tried again
constexpr int kBackoffLogs = 5;
constexpr DWORD kCopyWaitMs =
    2000;  // the session's end: the game queue's copies, at most (then kept, as the engine does)
constexpr float kDriftM = 0.1f;    // the eye moves on by less in a few refreshes; more is another space

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

// The stand-in's slices whole into the runtime's image (another layer shows a part of it too).
void copy_whole(ID3D12GraphicsCommandList* list, const Chain& c, ID3D12Resource* from, ID3D12Resource* real,
                uint32_t realMips) {
    const D3D12_RESOURCE_BARRIER to[2] = {
        transition(from, c.rest, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(real, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST)};
    list->ResourceBarrier(2, to);
    for (uint32_t slice = 0; slice < c.slices; ++slice) {
        D3D12_TEXTURE_COPY_LOCATION dst{real, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            src{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.SubresourceIndex = slice * realMips;
        src.SubresourceIndex = slice;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    const D3D12_RESOURCE_BARRIER back[2] = {
        transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, c.rest),
        transition(real, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET)};
    list->ResourceBarrier(2, back);
}

// An eye that could not be warped: its region as the game drew it.
void copy_eye(ID3D12GraphicsCommandList* list, const Chain& c, ID3D12Resource* from, ID3D12Resource* real,
              uint32_t realMips, const warp12::EyeSource& eye) {
    const D3D12_RESOURCE_BARRIER to[2] = {
        transition(from, c.rest, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(real, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST)};
    list->ResourceBarrier(2, to);
    D3D12_TEXTURE_COPY_LOCATION dst{real, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.SubresourceIndex = eye.slice * realMips;
    src.SubresourceIndex = eye.slice;
    const D3D12_BOX box{eye.x, eye.y, 0, eye.x + eye.w, eye.y + eye.h, 1};
    list->CopyTextureRegion(&dst, eye.x, eye.y, 0, &src, &box);
    const D3D12_RESOURCE_BARRIER back[2] = {
        transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, c.rest),
        transition(real, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET)};
    list->ResourceBarrier(2, back);
}

}  // namespace

SessionPicture::SessionPicture() = default;
SessionPicture::~SessionPicture() = default;

float picture_fraction(const SessionPicture& sp, const FramePicture& p, int64_t slot, int64_t due, int64_t before,
                       int64_t periodNs, int64_t stepNs, bool& draw) {
    draw = false;
    const int64_t past = slot - due;
    if (!p.moves || sp.broken || past == 0 || slot < sp.backoffUntil) return 0;
    // Past its slot: moved on. Before it (Picture Perfect): moved back, to between the frame before and this one.
    float fraction = framegen_paced::move_on(std::abs(past), due - before, periodNs, stepNs);
    if (past < 0) fraction = -fraction;
    draw = fraction > p.moved || past < 0;
    return fraction;
}

bool prepare_picture(SessionPicture& sp, ID3D12GraphicsCommandList* list, ID3D12Device* device, FramePicture& p,
                     const std::vector<PictureUse>& uses) {
    const mv12::OwnScope own;  // our objects and our list: not the game's
    if (!sp.warp.ready(device)) return false;
    const PictureSettings settings = picture_settings();
    sp.warp.use_sharp(settings.sharp);
    sp.warp.keep_before(settings.warps && settings.interpolate && settings.fromBefore);
    for (int e = 0; e < 2; ++e)
        if (p.eyeUse[e] >= 0) sp.warp.prepare(list, e, p.eye[e], uses[p.eyeUse[e]].chain->format);
    sp.flow.set_wanted(settings.flow && settings.warps);
    for (int e = 0; e < 2; ++e)
        if (p.eyeUse[e] >= 0) sp.flow.record(list, e, p.eye[e], uses[p.eyeUse[e]].chain->format);
    sp.flow.close_list(list);
    // (dumps written are let go; at most 4 at once: a request asked again before they are out waits for them)
    sp.dumps.erase(std::remove_if(sp.dumps.begin(), sp.dumps.end(), [](const auto& d) { return d->written(); }),
                   sp.dumps.end());
    if (p.dump && sp.dumps.size() < 4 && (sp.dumps.empty() || sp.dumps.back()->frame() != p.dumpAt)) {
        sp.dumps.push_back(std::make_unique<Dump>());
        if (sp.dumps.back()->record(device, list, p, p.dumpAt)) {
            // (what the replay needs beyond the inputs: the mode, the step's share, the switches, the eye's view)
            char t[300];
            const int e = p.eyeUse[0] >= 0 ? 0 : 1;
            std::snprintf(t, sizeof(t),
                          "mode %s\nfraction %.9g\nthin %d\nsharp %d\nview %d\nreactive %d\nfrom_before %d\ndark %d\n",
                          settings.interpolate ? "interpolate" : "extrapolate", (double)framegen_paced::warp::kFraction,
                          warp12::thin_parts(), settings.sharp ? 1 : 0,
                          p.eyeUse[e] >= 0 ? (int)uses[p.eyeUse[e]].chain->format : 0, settings.reactive ? 1 : 0,
                          settings.fromBefore ? 1 : 0, settings.dark ? 1 : 0);
            sp.dumps.back()->note(t);
        }
    }
    return true;
}

void picture_prepared(SessionPicture& sp, ID3D12Fence* ours, uint64_t value) {
    const mv12::OwnScope own;
    sp.warp.submitted(ours, value);
    sp.flow.sent(ours, value);
}

int record_moved(SessionPicture& sp, ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue, FramePicture& p,
                 const std::vector<PictureUse>& uses, int use, ID3D12Resource* real, uint32_t realMips,
                 float fraction) {
    const mv12::OwnScope own;
    const Chain& c = *uses[use].chain;
    ID3D12Resource* from = c.images[uses[use].image].res.Get();
    const int eyes = (p.eyeUse[0] == use) + (p.eyeUse[1] == use);
    if (use < (int)p.useViews.size() && p.useViews[use] > eyes) copy_whole(list, c, from, real, realMips);
    int drawn = 0;
    for (int e = 0; e < 2; ++e) {
        if (p.eyeUse[e] != use) continue;
        // The flow only once it is through (checked on the CPU): then our queue's Wait for it can't hold a frame up.
        const flow12::FlowInput* flow = fraction != 0 && sp.flow.gate(queue, e, p.eye[e].time)
                                            ? sp.flow.record_map(list, e, p.eye[e])
                                            : nullptr;
        if (sp.warp.draw(list, e, p.eye[e], real, c.format, fraction, flow)) {
            ++drawn;
            continue;
        }
        if (sp.warp.last_failure() >= sp.frameFailure) {  // (a fault outweighs a passing cause)
            sp.frameFailure = sp.warp.last_failure();
            sp.frameFailWhy = sp.warp.last_reason();
        }
        copy_eye(list, c, from, real, realMips, p.eye[e]);
    }
    sp.flow.close_list(list);
    return drawn;
}

void locate_eyes(SessionPicture& sp, PFN_xrLocateViews locate, XrSession session, XrSpace space, int64_t slot,
                 XrTime time) {
    SessionPicture::Eyes& to = sp.eyes[slot % std::size(sp.eyes)];
    to = {};
    if (!locate || space == XR_NULL_HANDLE) return;
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = time;
    li.space = space;
    XrViewState state{XR_TYPE_VIEW_STATE};
    XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    if (XR_SUCCEEDED(locate(session, &li, &state, 2, &n, v)) && n == 2 &&
        (state.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT))
        to = {slot, space, {v[0].pose.position, v[1].pose.position}};
}

// How far the eyes moved from the frame's own slot to this one. What the game predicted for its slot may be off; that
// stays as it is, so it does not come and go with every other frame.
float drift_eyes(SessionPicture& sp, FramePicture& p, int64_t due, int64_t slot) {
    XrVector3f drift[2] = {};
    const SessionPicture::Eyes &now = sp.eyes[slot % std::size(sp.eyes)], &then = sp.eyes[due % std::size(sp.eyes)];
    if (picture_settings().head && now.slot && now.slot == slot && then.slot == due && now.space == then.space)
        for (int e = 0; e < 2; ++e) {
            const XrVector3f d{now.at[e].x - then.at[e].x, now.at[e].y - then.at[e].y, now.at[e].z - then.at[e].z};
            if (d.x * d.x + d.y * d.y + d.z * d.z < kDriftM * kDriftM) drift[e] = d;
        }
    for (int e = 0; e < 2; ++e) {
        float m[9];
        framegen_paced::warp::pose_matrix(p.eye[e].pose, m);
        for (int k = 0; k < 3; ++k)
            p.eye[e].drift[k] = m[k] * drift[e].x + m[3 + k] * drift[e].y + m[6 + k] * drift[e].z;
        p.drawnDrift[e] = drift[e];
    }
    return std::hypot(drift[0].x, drift[0].y, drift[0].z);
}

void place_eyes(FramePicture& p, Kept& kept, bool moved) {
    if (p.layer < 0 || p.layer >= (int)kept.layers.size() || kept.layers[p.layer].views.size() < 2) return;
    for (int e = 0; e < 2; ++e) {
        const XrVector3f d = moved ? p.drawnDrift[e] : XrVector3f{};
        kept.layers[p.layer].views[e].pose.position = {p.place[e].x + d.x, p.place[e].y + d.y, p.place[e].z + d.z};
    }
}

void picture_submitted(SessionPicture& sp, FramePicture& p, ID3D12Fence* ours, uint64_t value, int moved, int failed,
                       float fraction, int64_t slot) {
    sp.warp.submitted(ours, value);
    sp.flow.sent(ours, value);
    if (value) p.read = value;
    if (moved && !failed) p.moved = fraction;
    for (auto& d : sp.dumps) {
        d->submitted(value);
        const uint64_t done = ours ? ours->GetCompletedValue() : 0;
        if (done != UINT64_MAX) d->write_when_done(done);
    }
    std::lock_guard lock(sp.m);
    sp.counts.drawn += (uint64_t)moved;
    sp.counts.failed += (uint64_t)failed;
    const warp12::Failure kind = std::exchange(sp.frameFailure, warp12::Failure::None);
    const char* why = std::exchange(sp.frameFailWhy, "");
    if (!moved && !failed) return;
    if (!failed) {
        sp.faultsRow = sp.passingRow = 0;
        ++sp.counts.generated;
        sp.counts.back += p.moved < 0;
        return;
    }
    // A fault (no shaders, a format the warp can't use) stays; a passing cause (a ring in use, memory, inputs) may not.
    if (kind == warp12::Failure::Fault) {
        sp.passingRow = 0;
        if (++sp.faultsRow >= kDrawFailLimit && !sp.broken) {
            sp.broken = true;
            logf(
                "framegen paced d3d12: ERROR: %d generated frames in a row could not be drawn (%s); the game at its "
                "own rate until the game restarts",
                sp.faultsRow, why);
        }
        return;
    }
    sp.faultsRow = 0;
    if (++sp.passingRow < kDrawFailLimit) return;
    sp.backoffUntil = slot + kBackoffSlots;
    ++sp.counts.backoffs;
    if (sp.backoffLogs++ < kBackoffLogs)
        logf(
            "framegen paced d3d12: picture: %d generated frames in a row not drawn (%s): each frame shown twice for "
            "the next %lld refreshes, then generated frames tried again",
            sp.passingRow, why, (long long)kBackoffSlots);
    sp.passingRow = 0;
}

void picture_gpu(SessionPicture& sp, double gpuMs) {
    std::lock_guard lock(sp.m);
    sp.counts.warpGpuMs += gpuMs;
    ++sp.counts.warpSubmissions;
}

void log_picture(SessionPicture& sp, double seconds) {
    const mv12::FgLeaseCounts lease = mv12::framegen_lease_counts();
    std::lock_guard lock(sp.m);
    const PictureCounts n = sp.counts, b = std::exchange(sp.logged, sp.counts);
    // The core's rings: 3 entries a view (one shown, one pending, one being written; Picture Perfect holds two of
    // them). Counted, not guessed, before a fourth costs memory.
    const uint64_t noneFree = lease.noneFree - std::exchange(sp.noneFreeLogged, lease.noneFree);
    const uint64_t skipped = lease.skipped - std::exchange(sp.skippedLogged, lease.skipped);
    const uint64_t rewritten = lease.rewritten - std::exchange(sp.rewrittenLogged, lease.rewritten);
    if (n.frames == b.frames && n.drawn == b.drawn) return;
    const warp12::Stats w = sp.warp.stats();
    using U = unsigned long long;
    std::string whys;  // the frames whose inputs weren't complete, by their reason
    for (int i = 1; i < (int)Why::kCount; ++i)
        if (const uint64_t k = n.whys[i] - b.whys[i])
            whys += (whys.empty() ? "" : ", ") + std::to_string(k) + " " + why_text((Why)i);
    const uint64_t subs = n.warpSubmissions - b.warpSubmissions;
    logf(
        "framegen paced d3d12: picture, %.1f s: game frames %llu, inputs complete %llu (leased %llu, copied %llu, "
        "copies not made %llu); ring entries (3 a view%s): none free %llu, past a leased one %llu, written again "
        "before the lease %llu; generated %llu (%llu moved back), eyes drawn %llu, not "
        "drawn %llu, backed off %llu; copy slots lost to a fault %llu; warp %.2f ms GPU a submission (%llu); %s (last "
        "frame: %s); not complete: %s; "
        "%.1f MB",
        seconds, (U)(n.frames - b.frames), (U)(n.ready - b.ready), (U)(n.leased - b.leased), (U)(n.copied - b.copied),
        (U)(n.copyFailed - b.copyFailed), picture_settings().interpolate ? ", Picture Perfect holds two" : "",
        (U)noneFree, (U)skipped, (U)rewritten, (U)(n.generated - b.generated), (U)(n.back - b.back),
        (U)(n.drawn - b.drawn), (U)(n.failed - b.failed), (U)(n.backoffs - b.backoffs), (U)n.lostToFault,
        subs ? (n.warpGpuMs - b.warpGpuMs) / (double)subs : 0.0, (U)subs, sp.ready ? "armed" : input_text(sp.missing),
        why_text(sp.why), whys.empty() ? "none" : whys.c_str(), (double)(w.bytes + sp.flow.counts().bytes) / 1e6);
}

// What a release that couldn't wait for the game queue's copies keeps: never freed under a copy that may still run.
struct Abandoned {
    std::array<std::shared_ptr<CopySlot>, kCopySlots> slots;
    SessionPicture::GameList lists[kCopySlots];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    std::vector<SessionPicture::Retired> retired;
};
std::vector<std::unique_ptr<Abandoned>>& abandoned_copies() {
    static auto* kept = new std::vector<std::unique_ptr<Abandoned>>;  // (never destroyed: a copy may outlive the DLL's
                                                                      // statics)
    return *kept;
}

void release_picture(SessionPicture& sp) {
    {
        const mv12::OwnScope own;
        sp.flow.release();
        sp.warp.release();
    }
    mv12::framegen_leases_end();
    std::lock_guard lock(sp.m);
    // The copies on the game's queue done first, by their own fence (not by the engine's wait for the game's fence):
    // the last one signalled, never a reserved value no Signal followed (a fault, a refused list): that one never comes.
    const uint64_t sent = sp.copySent.load();
    const auto retired = [&] {
        return !sp.copyUntracked &&
               (!sp.copyFence || mv12::fg_lease_retired(0, sent, sp.copyFence->GetCompletedValue()));
    };
    bool done = retired();
    if (!done && !sp.copyUntracked && sp.copyFence->GetCompletedValue() != UINT64_MAX) {
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (event && SUCCEEDED(sp.copyFence->SetEventOnCompletion(sent, event)))
            WaitForSingleObject(event, kCopyWaitMs);
        if (event) CloseHandle(event);
        done = retired();
    }
    if (!done) {
        const uint64_t reached = sp.copyFence->GetCompletedValue();
        auto keep = std::make_unique<Abandoned>();
        keep->slots = sp.slots;
        for (int i = 0; i < kCopySlots; ++i) keep->lists[i] = std::move(sp.gameLists[i]);
        keep->list = std::move(sp.gameList);
        keep->fence = std::move(sp.copyFence);
        keep->retired = std::move(sp.retired);
        abandoned_copies().push_back(std::move(keep));
        logf(
            "framegen paced d3d12: picture: the game queue's copies not done in %lu ms at the session's end (fence "
            "%llu "
            "of %llu): their textures, lists and fence kept for the process",
            (unsigned long)kCopyWaitMs, (unsigned long long)reached, (unsigned long long)sent);
    }
    for (std::shared_ptr<CopySlot>& s : sp.slots) s.reset();
    for (SessionPicture::GameList& l : sp.gameLists) l = {};
    sp.gameList.Reset();
    sp.retired.clear();  // (our queue and the game's are idle at the session's end)
    sp.copyFence.Reset();
    sp.copyValue = 0;
    sp.copySent = 0;
    sp.copyUntracked = false;  // untracked copies, if any, now belong to abandoned_copies()
    // (a dump still writing its files isn't joined here, under the picture's lock, within the session's end: kept for
    // the process, its writer finishes on its own)
    for (auto& d : sp.dumps)
        if (d && d->writing()) {
            static auto* writing = new std::vector<std::unique_ptr<Dump>>;  // (never destroyed, as abandoned_copies)
            writing->push_back(std::move(d));
        }
    sp.dumps.clear();
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
