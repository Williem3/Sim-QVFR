// The D3D12 paced frame generator's picture inputs, taken at the game's xrEndFrame: see picture.h. The D3D11 engine's
// take_picture (layer/framegen_paced/picture.cpp) with D3D12 inputs: the core's rings leased, a mod's own textures
// copied on the game's queue without a wait.
//
// Ported from Sim-QVFR (layer/framegen.cpp) and AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include "layer/framegen_paced_d3d12/picture.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "engine/d3d12_multiview.h"
#include "engine/multiview/framegen_lease.h"
#include "layer/framegen/state.h"
#include "layer/framegen_paced_d3d12/dump.h"
#include "layer/framegen_paced_d3d12/state.h"
#include "layer/framegen_warp.h"
#include "layer/layer.h"
#include "layer/state.h"
#include "log.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

using Microsoft::WRL::ComPtr;

namespace {

constexpr float kRecentreM = 0.5f;  // a head that moved this far in a frame: the tracking space changed
constexpr int kReadyFrames = 3;     // frames in a row with their inputs before the warp is armed
constexpr int kMissingFrames = 30;  // ... without, before it is not

std::mutex settingsMutex;
PictureSettings current;

// The record the layer's composition keeps of the output chain's image this frame submitted (views4.cpp
// framegen_record): read here without the core engine's D3D12 backend, which doesn't run beside this one.
bool composed_eyes(XrSwapchain chain, ComposedEyes& eyes) {
    std::lock_guard guard(quad.mutex);
    if (chain == XR_NULL_HANDLE || chain != quad.outChain || quad.fgSubmittedFrame != endFrames ||
        quad.fgSubmitted >= quad.fgEyes.size())
        return false;
    const Quad::FgEyes& r = quad.fgEyes[quad.fgSubmitted];
    std::memcpy(eyes.outerTan, r.outerTan, sizeof(eyes.outerTan));
    std::memcpy(eyes.focusTan, r.focusTan, sizeof(eyes.focusTan));
    std::memcpy(eyes.rotation, r.rotation, sizeof(eyes.rotation));
    eyes.feather = r.feather;
    eyes.focus = r.focus;
    return true;
}

// The layer with the composed eyes, -1 without.
int composed_layer(const Kept& kept, ComposedEyes& eyes) {
    for (int i = 0; i < (int)kept.layers.size(); ++i) {
        const auto& v = kept.layers[i].views;
        if (v.size() == 2 && v[0].subImage.swapchain == v[1].subImage.swapchain &&
            composed_eyes(v[0].subImage.swapchain, eyes))
            return i;
    }
    return -1;
}

// The eye's image in the frame's swapchains: its index in `uses`, -1 where the warp can't draw it.
int eye_use(SessionPicture& sp, const XrSwapchainSubImage& image, const std::vector<PictureUse>& uses, Why& why) {
    why = Why::EyeNotShown;  // no shown stand-in of that swapchain in the frame, until one is found
    const XrRect2Di& r = image.imageRect;
    for (size_t i = 0; i < uses.size(); ++i) {
        const Chain& c = *uses[i].chain;
        if (c.h != image.swapchain || !c.shared || uses[i].image < 0 || uses[i].image >= (int)c.images.size()) continue;
        const bool fits = r.offset.x >= 0 && r.offset.y >= 0 && r.extent.width > 0 && r.extent.height > 0 &&
                          (uint32_t)(r.offset.x + r.extent.width) <= c.width &&
                          (uint32_t)(r.offset.y + r.extent.height) <= c.height && image.imageArrayIndex < c.slices;
        if (fits) return (int)i;
        why = Why::EyeMisfit;
    }
    if (why == Why::EyeMisfit && !std::exchange(sp.misfitLogged, true))
        logf(
            "framegen paced d3d12: picture: the composed eye (%d x %d from (%d, %d), slice %u) is not inside its "
            "swapchain: no generated frames",
            r.extent.width, r.extent.height, r.offset.x, r.offset.y, image.imageArrayIndex);
    if (why == Why::EyeNotShown && !std::exchange(sp.notShownLogged, true))
        log_line(
            "framegen paced d3d12: picture: the composed eye's swapchain has no stand-in shown in the frame (a depth "
            "swapchain, or none of its images in the frame): no generated frames");
    return -1;
}

EyeRecord record_of(const XrCompositionLayerProjectionView& v, XrSpace space, const ComposedEyes& eyes, int e,
                    XrTime time) {
    EyeRecord now;
    now.time = time;
    now.space = space;
    const XrQuaternionf& q = v.pose.orientation;
    const XrVector3f& p = v.pose.position;
    now.pose = {{q.x, q.y, q.z, q.w}, {p.x, p.y, p.z}};
    now.focus = eyes.focus;
    std::memcpy(now.outerTan, eyes.outerTan[e], sizeof(now.outerTan));
    if (eyes.focus) {
        std::memcpy(now.focusTan, eyes.focusTan[e], sizeof(now.focusTan));
        std::memcpy(now.focusTurn, eyes.rotation[e], sizeof(now.focusTurn));
    }
    return now;
}

// What the mod hands for its views and what its textures are, gathered with no lock of ours held: a call into the mod
// and a touch of its textures may fault (the caller's guard catches it; a lock held then would stay held for good).
struct Handed {
    bool got = false;
    games::FramegenView v;
    D3D12_RESOURCE_DESC desc[3] = {};  // motion12's, depth12's, reactive12's
};
struct Gathered {
    int layer = -1;  // the composed eyes' layer in the frame's Kept, -1 none
    ComposedEyes eyes;
    Handed views[4];
};
bool gatherUnderLock = false;  // (the tests' control: the old way, the mod called with sp.m held)
bool retireForTests = true;    // (the tests' control off: a slot's old texture let go at once, as before)
bool faultInCopyForTests = false;  // (the tests: a fault while the copies are recorded, as a mod's texture can cause)
bool keepListForTests = false;     // (the tests' control: the list left open by a fault kept, as before)
// The control's textures "let go at once": kept here instead, so the test never reads freed memory, and counted.
std::vector<ComPtr<ID3D12Resource>> droppedForTests;

void gather(const Kept& kept, Gathered& mod) {
    mod.layer = game ? composed_layer(kept, mod.eyes) : -1;
    if (mod.layer < 0) return;
    for (int view = 0; view < (mod.eyes.focus ? 4 : 2); ++view) {
        Handed& h = mod.views[view];
        h.got = game->framegen_view(view, h.v);
        if (!h.got) continue;
        if (h.v.motion12) h.desc[0] = h.v.motion12->GetDesc();
        if (h.v.depth12) h.desc[1] = h.v.depth12->GetDesc();
        if (h.v.reactive12) h.desc[2] = h.v.reactive12->GetDesc();
    }
}

// A mod's own texture copied on the game's queue (picture.h): what and where.
struct CopyJob {
    ID3D12Resource* from = nullptr;
    D3D12_RESOURCE_DESC desc{};
    D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_COMMON;
    int view = 0, which = 0;  // which: 0 vectors, 1 depth, 2 the reactive mask
    uint32_t w = 0, h = 0;
};
struct Plan {
    CopyJob jobs[12];
    int count = 0;
    warp12::ViewSource* targets[4] = {};
};

// One input of a view: a ring entry of the core's leased and read in place, else planned for a copy. (framegen_lease
// only compares pointers and reads our fences under mv12's lock: nothing of the mod's is touched there.)
Why input_of(FramePicture& out, Plan& plan, ID3D12Fence* ours, int view, int which, ID3D12Resource* from,
             const D3D12_RESOURCE_DESC& d, int state, uint32_t w, uint32_t h, ID3D12Resource*& to,
             D3D12_RESOURCE_STATES& toState) {
    uint64_t frame = 0;
    const mv12::FgLeaseResult lease = mv12::framegen_lease(from, ours, mv12::kFgLeaseHeld, &frame);
    if (lease == mv12::FgLeaseResult::Rewritten) return Why::Rewritten;
    if (lease == mv12::FgLeaseResult::Leased) {
        if (view == 0 && which == 0) out.mvFrame = frame;  // (the picture's own frame: its first eye's vectors)
        out.leased.emplace_back(from);
        to = from;
        toState = (D3D12_RESOURCE_STATES)state;
        return Why::Complete;
    }
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || d.Width < w || d.Height < h ||
        (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || !warp12::read_format_of(d.Format) ||
        plan.count >= (int)std::size(plan.jobs))
        return Why::NotCopyable;
    plan.jobs[plan.count++] = {from, d, (D3D12_RESOURCE_STATES)state, view, which, w, h};
    to = nullptr;  // filled once the copy is made into a slot
    return Why::Complete;
}

// A view's vectors and depth for the warp.
Why view_of(SessionPicture& sp, FramePicture& out, Plan& plan, ID3D12Fence* ours, int view, const Handed& handed,
            warp12::ViewSource& to) {
    const games::FramegenView& from = handed.v;
    if (!from.motion12) return Why::NoVectors;
    if (!from.depth12) return Why::DepthUnknown;  // (the core hands none while its depth terms aren't known)
    Why why = input_of(out, plan, ours, view, 0, from.motion12, handed.desc[0], from.motionState, from.width,
                       from.height, to.motion, to.motionState);
    if (why == Why::Complete)
        why = input_of(out, plan, ours, view, 1, from.depth12, handed.desc[1], from.depthState, from.width, from.height,
                       to.depth, to.depthState);
    if (why != Why::Complete) {
        if (why == Why::NotCopyable && !std::exchange(sp.formatLogged, true))
            logf(
                "framegen paced d3d12: picture: view %d's vectors or depth (%u x %u) are neither the core's rings nor "
                "a texture the engine can copy (a depth-stencil, samples, too small): no generated frames from them",
                view, from.width, from.height);
        return why;
    }
    plan.targets[view] = &to;
    to.w = from.width;
    to.h = from.height;
    to.unit[0] = from.viewWidth ? (float)from.width / (float)from.viewWidth : 1.0f;
    to.unit[1] = from.viewHeight ? (float)from.height / (float)from.viewHeight : 1.0f;
    for (int i = 0; i < 2; ++i) {
        to.depthTerms[i] = (float)from.depthTerms[i];
        to.jitter[i] = from.jitter[i];
    }
    to.headInVectors = !from.headRemoved;
    // The reactive mask (framegen_paced_d3d12_reactive): leased or copied like the vectors; one that can't be read
    // leaves the view without it (the frame still moves on), said once.
    to.reactive = nullptr;
    to.reactiveBits = warp_reactive_bits_effective(framegen_impl::warpSettings.reactiveBits, from.reactiveBits);
    if (from.reactive12 && to.reactiveBits != 0 && picture_settings().reactive) {
        const Why mask = input_of(out, plan, ours, view, 2, from.reactive12, handed.desc[2], from.reactiveState,
                                  from.width, from.height, to.reactive, to.reactiveState);
        const DXGI_FORMAT maskFormat = handed.desc[2].Format;
        if (mask == Why::Complete && !warp12::read_format_of(maskFormat)) {  // (a leased one skips input_of's check)
            to.reactive = nullptr;
            if (!std::exchange(sp.reactiveLogged, true))
                logf(
                    "framegen paced d3d12: picture: view %d's reactive mask in a format the warp can't read (%d): its "
                    "pixels move on",
                    view, (int)maskFormat);
        } else if (mask != Why::Complete) {
            to.reactive = nullptr;
            if (!std::exchange(sp.reactiveLogged, true))
                logf("framegen paced d3d12: picture: view %d's reactive mask not read (%s): its pixels move on", view,
                     why_text(mask));
        } else if (!std::exchange(sp.reactiveSaid, true)) {
            logf("framegen paced d3d12: picture: the mod's reactive mask in (view %d, bits %d%s, threshold %.3g, %s)",
                 view, to.reactiveBits, to.reactiveBits < 0 ? " = by its value" : "",
                 framegen_impl::warpSettings.reactiveThreshold, to.reactive ? "the core's ring, leased" : "copied");
        }
    }
    return Why::Complete;
}

// One eye of the game's frame: the composed image, the views' vectors, this frame's pose and the one before's.
Why take_eye(SessionPicture& sp, PictureHistory& history, int e, const XrCompositionLayerProjection& layer,
             const Gathered& mod, const std::vector<PictureUse>& uses, XrTime time, ID3D12Fence* ours,
             FramePicture& out, Plan& plan) {
    const XrCompositionLayerProjectionView& v = layer.views[e];
    Why why = Why::Complete;
    const int use = eye_use(sp, v.subImage, uses, why);
    if (use < 0) return why;
    const EyeRecord now = record_of(v, layer.space, mod.eyes, e, time);
    const EyeRecord before = std::exchange(history.record[e], now);

    const Handed &outer = mod.views[e], &focus = mod.views[2 + e];
    if (!outer.got || !outer.v.width || !outer.v.height) return Why::NoVectors;
    if (!outer.v.fresh) return Why::NotFresh;
    // Live eyes: a size of its own since the frame before (the view's vectors, or the eye in its swapchain) means the
    // frame before's maps and tones don't fit it: this frame shown twice, the next one moves again.
    const XrRect2Di& rect = v.subImage.imageRect;
    const bool resized =
        (history.viewW[e] && (history.viewW[e] != outer.v.width || history.viewH[e] != outer.v.height)) ||
        (history.eyeW[e] &&
         (history.eyeW[e] != (uint32_t)rect.extent.width || history.eyeH[e] != (uint32_t)rect.extent.height)) ||
        (focus.got && history.viewW[2 + e] &&
         (history.viewW[2 + e] != focus.v.width || history.viewH[2 + e] != focus.v.height));
    history.viewW[e] = outer.v.width;
    history.viewH[e] = outer.v.height;
    history.eyeW[e] = (uint32_t)rect.extent.width;
    history.eyeH[e] = (uint32_t)rect.extent.height;
    if (focus.got) {
        history.viewW[2 + e] = focus.v.width;
        history.viewH[2 + e] = focus.v.height;
    }
    bool ignore = false;
    {
        std::lock_guard lock(g.m);
        ignore = g.faults.ignoreSizeChange;  // (the planted defect)
    }
    if (resized && !ignore) return Why::SizeChanged;
    if (!before.time || before.time != history.lastTime || before.space != now.space) return Why::FirstFrame;
    const float d[3] = {now.pose.p[0] - before.pose.p[0], now.pose.p[1] - before.pose.p[1],
                        now.pose.p[2] - before.pose.p[2]};
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > kRecentreM * kRecentreM) return Why::Jump;

    warp12::EyeSource& to = out.eye[e];
    const XrRect2Di& r = v.subImage.imageRect;
    const Chain& chain = *uses[use].chain;
    out.eyeUse[e] = use;
    to.colour = chain.images[uses[use].image].res.Get();
    to.colourState = chain.rest;
    to.x = (uint32_t)r.offset.x;
    to.y = (uint32_t)r.offset.y;
    to.slice = v.subImage.imageArrayIndex;
    to.w = (uint32_t)r.extent.width;
    to.h = (uint32_t)r.extent.height;
    to.tan[0] = std::tan(v.fov.angleLeft);
    to.tan[1] = std::tan(v.fov.angleRight);
    to.tan[2] = std::tan(v.fov.angleUp);
    to.tan[3] = std::tan(v.fov.angleDown);
    to.pose = now.pose;
    to.before = before.pose;
    to.time = now.time;
    to.beforeTime = before.time;
    std::memcpy(to.outer.tan, now.outerTan, sizeof(to.outer.tan));
    std::memcpy(to.outer.prevTan, before.outerTan, sizeof(to.outer.prevTan));
    if ((why = view_of(sp, out, plan, ours, e, outer, to.outer)) != Why::Complete) return why;
    to.hasFocus = now.focus && before.focus && focus.got && focus.v.fresh && focus.v.width && focus.v.height &&
                  view_of(sp, out, plan, ours, 2 + e, focus, to.focus) == Why::Complete;
    std::memcpy(to.focus.tan, now.focusTan, sizeof(to.focus.tan));
    std::memcpy(to.focus.prevTan, before.focusTan, sizeof(to.focus.prevTan));
    std::memcpy(to.focus.turn, now.focusTurn, sizeof(to.focus.turn));
    std::memcpy(to.focus.prevTurn, before.focusTurn, sizeof(to.focus.prevTurn));
    to.feather = mod.eyes.feather;
    to.reactiveThreshold = framegen_impl::warpSettings.reactiveThreshold;
    return Why::Complete;
}

// A slot's texture for a copy of `like`'s `w` x `h`; one of another size goes to `retired` (the game queue's last copy
// into it or our queue's last read may still run).
bool make_copy(ID3D12Device* device, const D3D12_RESOURCE_DESC& like, uint32_t w, uint32_t h,
               ComPtr<ID3D12Resource>& to, std::vector<ComPtr<ID3D12Resource>>& retired, bool oldInFlight,
               uint64_t& droppedInFlight) {
    if (to) {
        const D3D12_RESOURCE_DESC d = to->GetDesc();
        if (d.Width == w && d.Height == h && d.Format == warp12::read_format_of(like.Format)) return true;
        if (retireForTests) {
            retired.push_back(std::move(to));
        } else {
            droppedInFlight += oldInFlight;
            droppedForTests.push_back(std::move(to));
        }
        to.Reset();
    }
    D3D12_RESOURCE_DESC d = like;
    d.Format = warp12::read_format_of(like.Format);  // a typeless source: the copy in its family's readable format
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Alignment = 0;
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const bool made = SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, warp12::kShaderRead,
                                                                nullptr, IID_PPV_ARGS(&to)));
    if (made) to->SetName(L"Sim-QVFR paced frame generation: a copy slot of the mod's inputs");
    return made;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

// A copy's slot and list, held for one frame between reserve_copy (under sp.m) and finish_copy (under sp.m); the
// recording between them runs with no lock of ours held (it touches the mod's textures).
struct Reserved {
    std::shared_ptr<CopySlot> slot;
    int list = -1;
    uint64_t value = 0;       // the copy fence's value once this copy is done
    uint64_t slotCopied = 0;  // the slot's last copy before this one
    bool oldInFlight = false;      // ... not done yet
    uint64_t droppedInFlight = 0;  // (the tests' control: textures it would have let go while their copy ran)
    ID3D12Resource* targets[12] = {};
    std::vector<ComPtr<ID3D12Resource>> retired;
};
constexpr uint64_t kInFlight = UINT64_MAX;

// A reservation the recording faulted in (a mod's texture): its slot and list stay held for good; counted, and once
// none is left each frame is shown twice (no copies, so no generated frames), said once. The shared command list was
// left open by the fault: let go, made again at the next copy.
void lost_to_fault(SessionPicture& sp) {
    sp.slotLost[sp.reservedSlot] = true;  // (its list stays in flight: never free again)
    sp.reservedSlot = -1;
    sp.recordFaulted = false;
    if (!keepListForTests) sp.gameList.Reset();
    ++sp.counts.lostToFault;
    const int lost = (int)std::count(std::begin(sp.slotLost), std::end(sp.slotLost), true);
    logf(
        "framegen paced d3d12: picture: copy slot %d of %d lost to a fault while its copies were recorded (a mod's "
        "texture)%s",
        lost, kCopySlots,
        lost < kCopySlots ? "" : ": none left, each frame shown twice without a generated one until the game restarts");
}

// Under sp.m: a free slot and list for the frame's copies. False: none (our queue still reads them, or their copies
// still run, or another caller's copy is being made). Retired textures whose copy and read are done go here.
bool reserve_copy(SessionPicture& sp, ID3D12Device* device, ID3D12Fence* ours, Reserved& r) {
    if (sp.copyUntracked) return false;
    if (sp.reservedSlot >= 0 && sp.recordFaulted) {
        lost_to_fault(sp);
    } else if (sp.reservedSlot >= 0) {  // (not a fault: a second caller while a copy is being made)
        if (sp.secondCallerLogs++ < 3)
            log_line(
                "framegen paced d3d12: picture: a copy asked for while another is being made (a second caller of the "
                "frame's end at once): refused, the frame shown without a generated one");
        return false;
    }
    if (!device) return false;
    if (!sp.copyFence && FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&sp.copyFence))))
        return false;
    const uint64_t copied = sp.copyFence->GetCompletedValue();
    const uint64_t read = ours ? ours->GetCompletedValue() : 0;
    if (copied == UINT64_MAX || read == UINT64_MAX) return false;
    std::erase_if(sp.retired, [&](const SessionPicture::Retired& t) { return t.copied <= copied && t.read <= read; });
    int slotIndex = -1;
    for (int i = 0; i < kCopySlots; ++i) {
        std::shared_ptr<CopySlot>& s = sp.slots[i];
        if (!s) s = std::make_shared<CopySlot>();
        if (!r.slot && !sp.slotLost[i] && s->frames.load() == 0 && s->read.load() <= read) r.slot = s, slotIndex = i;
    }
    for (int i = 0; i < kCopySlots && r.list < 0; ++i)
        if (sp.gameLists[i].value <= copied) r.list = i;
    if (!r.slot || r.list < 0) {
        r = Reserved{};
        return false;
    }
    r.slot->frames.fetch_add(1);
    r.slotCopied = r.slot->copied.load();
    r.oldInFlight = copied < r.slotCopied;
    sp.reservedSlot = slotIndex;
    sp.gameLists[r.list].value = kInFlight;
    r.value = ++sp.copyValue;
    return true;
}

// With no lock of ours held: the copies into the reserved slot recorded and sent on the game's queue, then the copy
// fence signalled there (a Signal, never a Wait). False: nothing sent.
bool record_copies(SessionPicture& sp, ID3D12Device* device, ID3D12CommandQueue* gameQueue, const Plan& plan,
                   Reserved& r) {
    SessionPicture::GameList& gl = sp.gameLists[r.list];
    if (!gameQueue) return false;
    if (!gl.allocator) {
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gl.allocator))))
            return false;
        gl.allocator->SetName((L"Sim-QVFR paced frame generation: copy allocator " + std::to_wstring(r.list)).c_str());
    }
    if (FAILED(gl.allocator->Reset())) return false;
    if (!sp.gameList) {
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gl.allocator.Get(), nullptr,
                                             IID_PPV_ARGS(&sp.gameList))))
            return false;
        sp.gameList->SetName(L"Sim-QVFR paced frame generation: copy list (the game's queue)");
    } else if (FAILED(sp.gameList->Reset(gl.allocator.Get(), nullptr))) {
        return false;
    }
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    // (the tests' fault where a mod's texture would cause one: the list open, recording)
    if (faultInCopyForTests) *static_cast<volatile int*>(nullptr) = 0;
    for (int i = 0; i < plan.count; ++i) {
        const CopyJob& j = plan.jobs[i];
        ComPtr<ID3D12Resource>& t = j.which == 2 ? r.slot->views[j.view].reactive
                                    : j.which    ? r.slot->views[j.view].depth
                                                 : r.slot->views[j.view].motion;
        if (!make_copy(device, j.desc, j.w, j.h, t, r.retired, r.oldInFlight, r.droppedInFlight)) {
            sp.gameList->Close();
            return false;
        }
        r.targets[i] = t.Get();
        to.push_back(transition(t.Get(), warp12::kShaderRead, D3D12_RESOURCE_STATE_COPY_DEST));
        back.push_back(transition(t.Get(), D3D12_RESOURCE_STATE_COPY_DEST, warp12::kShaderRead));
        const bool moved = std::any_of(to.begin(), to.end(), [&](const D3D12_RESOURCE_BARRIER& b) {
            return b.Transition.pResource == j.from;  // (one texture for both eyes: moved once)
        });
        if (!(j.rest & D3D12_RESOURCE_STATE_COPY_SOURCE) && !moved) {
            to.push_back(transition(j.from, j.rest, D3D12_RESOURCE_STATE_COPY_SOURCE));
            back.push_back(transition(j.from, D3D12_RESOURCE_STATE_COPY_SOURCE, j.rest));
        }
    }
    sp.gameList->ResourceBarrier((UINT)to.size(), to.data());
    for (int i = 0; i < plan.count; ++i) {
        const CopyJob& j = plan.jobs[i];
        D3D12_TEXTURE_COPY_LOCATION dst{r.targets[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            src{j.from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        const D3D12_BOX box{0, 0, 0, j.w, j.h, 1};
        sp.gameList->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    sp.gameList->ResourceBarrier((UINT)back.size(), back.data());
    if (FAILED(sp.gameList->Close())) return false;
    ID3D12CommandList* lists[1] = {sp.gameList.Get()};
    sp.copyUntracked = true;  // also covers a fault unwinding the driver call
    gameQueue->ExecuteCommandLists(1, lists);
    if (FAILED(gameQueue->Signal(sp.copyFence.Get(), r.value))) {
        log_line("framegen paced d3d12: input copy Signal failed; no more reuse of the copy slots");
        return false;
    }
    for (uint64_t was = sp.copySent.load(); was < r.value && !sp.copySent.compare_exchange_weak(was, r.value);) {
    }
    sp.copyUntracked = false;
    return true;
}

// record_copies inside mv12's own scope (our list on the game's queue: not the game's work), ended also when a fault
// unwinds through it: the caller's __try runs no destructors (/EHsc), a __finally does.
bool record_owned(SessionPicture* sp, ID3D12Device* device, ID3D12CommandQueue* gameQueue, const Plan* plan,
                  Reserved* r) {
    bool sent = false;
    mv12::own_begin();
    __try {
        sent = record_copies(*sp, device, gameQueue, *plan, *r);
    } __finally {
        mv12::own_end();
        if (AbnormalTermination()) sp->recordFaulted = true;  // (a fault unwinding: the next reservation knows)
    }
    return sent;
}

// Under sp.m: the reservation settled. A texture made again waits for the old one's last copy and read to pass.
void finish_copy(SessionPicture& sp, const Plan& plan, Reserved& r, bool sent, FramePicture& out) {
    sp.reservedSlot = -1;  // (settled: not lost)
    sp.counts.droppedInFlight += r.droppedInFlight;
    const uint64_t read = r.slot->read.load();
    for (ComPtr<ID3D12Resource>& t : r.retired) sp.retired.push_back({std::move(t), r.slotCopied, read});
    sp.counts.retired += r.retired.size();
    if (!sent) {
        sp.gameLists[r.list].value = 0;  // (nothing sent with it)
        r.slot->frames.fetch_sub(1);
        return;
    }
    sp.gameLists[r.list].value = r.value;
    r.slot->copied = r.value;
    for (int i = 0; i < plan.count; ++i) {
        const CopyJob& j = plan.jobs[i];
        warp12::ViewSource& v = *plan.targets[j.view];
        (j.which == 2 ? v.reactive : j.which ? v.depth : v.motion) = r.targets[i];
        (j.which == 2 ? v.reactiveState : j.which ? v.depthState : v.motionState) = warp12::kShaderRead;
    }
    out.slot = std::move(r.slot);
}

}  // namespace

const char* why_text(Why w) {
    switch (w) {
        case Why::Complete:
            return "inputs complete";
        case Why::NoComposedEyes:
            return "no composed eyes (a menu, loading, or QVFR not composed by the layer)";
        case Why::EyeNotShown:
            return "the composed eye's swapchain has no stand-in shown in the frame";
        case Why::EyeMisfit:
            return "the composed eye is not inside its swapchain";
        case Why::NoVectors:
            return "the mod handed no vectors";
        case Why::NotFresh:
            return "the mod's vectors of another frame, or handed already";
        case Why::DepthUnknown:
            return "vectors without depth (its terms not known yet)";
        case Why::FirstFrame:
            return "no frame with inputs just before it";
        case Why::Jump:
            return "the tracking space changed (a jump)";
        case Why::Rewritten:
            return "a ring entry held the next frame when leased";
        case Why::NotCopyable:
            return "the mod's vectors or depth can't be copied";
        case Why::CopyNotMade:
            return "no free copy slot or list";
        case Why::SizeChanged:
            return "a view's or the eye's size changed since the frame before (live eyes): shown twice";
        case Why::kCount:
            break;
    }
    return "?";
}

Input input_of_why(Why w) {
    switch (w) {
        case Why::Complete:
            return Input::Ready;
        case Why::NoComposedEyes:
        case Why::EyeNotShown:
        case Why::EyeMisfit:
            return Input::NoImage;
        case Why::NoVectors:
        case Why::NotFresh:
        case Why::DepthUnknown:
            return Input::NoVectors;
        default:
            return Input::Skip;
    }
}

const char* input_text(Input i) {
    switch (i) {
        case Input::Ready:
            return "inputs complete";
        case Input::Skip:
            return "a frame without the frame before (the first, a jump, a copy not made)";
        case Input::NoImage:
            return "no composed eyes (a menu, loading, or QVFR not composed by the layer)";
        case Input::NoVectors:
            return "composed eyes without the mod's motion vectors";
    }
    return "?";
}

PictureSettings picture_settings_of(const wchar_t* ini, int framegenMode) {
    PictureSettings s;
    wchar_t picture[16] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_paced_picture", L"paced", picture, 16, ini);
    s.warps = _wcsicmp(picture, L"copy") != 0 && framegenMode != static_cast<int>(FramegenMode::Copy);
    s.interpolate = s.warps && framegenMode == static_cast<int>(FramegenMode::Interpolate);
    s.dumpFrame = (uint64_t)std::max(0, (int)GetPrivateProfileIntW(L"experiment", L"framegen_paced_dump", 0, ini));
    s.dumpCount =
        std::clamp<uint32_t>(GetPrivateProfileIntW(L"experiment", L"framegen_paced_dump_count", 1, ini), 1, 4);
    s.flow = flow12::flow_setting_of(ini);
    s.thin = GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_thin", 1, ini) != 0;
    s.reactive = GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_reactive", 1, ini) != 0;
    s.fromBefore = GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_from_before", 1, ini) != 0;
    s.dark = GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_dark", 0, ini) != 0;
    return s;
}

void set_picture_settings(const PictureSettings& to) {
    warp12::set_thin(to.thin);  // (each says so on a change)
    warp12::set_reactive(to.reactive);
    warp12::set_from_before(to.fromBefore);
    warp12::set_dark(to.dark);
    std::lock_guard lock(settingsMutex);
    if (to.warps != current.warps || to.interpolate != current.interpolate || to.dumpFrame != current.dumpFrame)
        logf(
            "framegen paced d3d12: picture: %s%s%s",
            !to.warps ? "copies (framegen_paced_picture is not paced, or framegen_mode=copy): each frame twice"
            : to.interpolate
                ? "warped, picture perfect (framegen_mode=interpolate): the generated frame between the game's last two"
                : "warped, lowest latency (framegen_mode=extrapolate): the generated frame moved on from the game's "
                  "last",
            to.dumpFrame ? "; framegen_paced_dump: the inputs of game frame " : "",
            to.dumpFrame
                ? std::to_string(to.dumpFrame)
                      .append(to.dumpCount > 1 ? " and the " + std::to_string(to.dumpCount - 1) + " after it" : "")
                      .append(" with complete inputs written once")
                      .c_str()
                : "");
    static bool stated = false;  // (once a process, under the lock: the warp's own switches as the engine starts)
    if (!stated) {
        stated = true;
        logf("framegen paced d3d12: the D3D12 warp's switches: framegen_paced_d3d12_thin=%d "
             "framegen_paced_d3d12_reactive=%d framegen_paced_d3d12_from_before=%d framegen_paced_d3d12_dark=%d",
             to.thin ? 1 : 0, to.reactive ? 1 : 0, to.fromBefore ? 1 : 0, to.dark ? 1 : 0);
    }
    current = to;
}

PictureSettings picture_settings() {
    std::lock_guard lock(settingsMutex);
    return current;
}

void picture_gather_under_lock_for_tests(bool on) {
    gatherUnderLock = on;
}
void picture_retire_for_tests(bool on) {
    retireForTests = on;
    if (on) droppedForTests.clear();
}
void picture_fault_in_copy_for_tests(bool on) {
    faultInCopyForTests = on;
}
void picture_keep_list_for_tests(bool on) {
    keepListForTests = on;
}

void FramePicture::give_back() {
    const uint64_t value = read.load();
    for (const auto& r : leased) mv12::framegen_lease(r.Get(), ours.Get(), value);
    leased.clear();
    if (slot) {
        uint64_t was = slot->read.load();
        while (was < value && !slot->read.compare_exchange_weak(was, value)) {
        }
        slot->frames.fetch_sub(1);
        slot.reset();
    }
}

void FramePicture::reset() {
    give_back();
    moves = dump = false;
    mvFrame = 0;
    for (warp12::EyeSource& e : eye) e = warp12::EyeSource{};
    eyeUse[0] = eyeUse[1] = -1;
    useViews.clear();
    layer = -1;
    for (int e = 0; e < 2; ++e) place[e] = drawnDrift[e] = XrVector3f{};
    moved = 0;
    read = 0;
}

FramePicture::~FramePicture() {
    give_back();
}

Input take_picture(SessionPicture& sp, ID3D12Device* device, ID3D12CommandQueue* gameQueue, ID3D12Fence* ours,
                   const Kept& kept, const std::vector<PictureUse>& uses, XrTime time, bool armed, FramePicture& out,
                   PictureHistory* staged) {
    out.reset();  // (a FramePicture used before gives back its slot and leases first)
    Gathered mod;
    if (!gatherUnderLock) gather(kept, mod);  // (quad.mutex, the mod's call, its textures: before sp.m, never with it)
    std::unique_lock lock(sp.m);
    if (gatherUnderLock) gather(kept, mod);
    if (staged) *staged = sp;
    PictureHistory& history = staged ? *staged : static_cast<PictureHistory&>(sp);
    ++sp.counts.frames;
    out.ours = ours;
    Why why = Why::NoComposedEyes;
    Plan plan;
    if (mod.layer >= 0) {
        out.layer = mod.layer;
        const XrCompositionLayerProjection& l = kept.layers[mod.layer].projection;
        out.useViews.assign(uses.size(), 0);
        kept.each_chain([&](XrSwapchain h) {
            for (size_t i = 0; i < uses.size(); ++i) out.useViews[i] += uses[i].chain->h == h;
        });
        const Why eye[2] = {take_eye(sp, history, 0, l, mod, uses, time, ours, out, plan),
                            take_eye(sp, history, 1, l, mod, uses, time, ours, out, plan)};
        why = input_of_why(eye[1]) > input_of_why(eye[0]) ? eye[1] : eye[0];
        for (int e = 0; e < 2; ++e) out.place[e] = l.views[e].pose.position;
    }
    history.lastTime = time;
    if (why == Why::Complete && plan.count) {
        Reserved r;
        bool sent = false;
        if (reserve_copy(sp, device, ours, r)) {
            lock.unlock();  // (the recording touches the mod's textures)
            sent = record_owned(&sp, device, gameQueue, &plan, &r);
            lock.lock();
            finish_copy(sp, plan, r, sent, out);
        }
        if (sent) {
            ++sp.counts.copied;
        } else {
            ++sp.counts.copyFailed;
            why = Why::CopyNotMade;
            if (!std::exchange(sp.copyLogged, true))
                log_line(
                    "framegen paced d3d12: picture: a copy of the mod's own vectors and depth not made (no free slot "
                    "or list: our queue still reads them, or their copies still run): the frame is shown without a "
                    "generated one");
        }
    } else if (why == Why::Complete) {
        ++sp.counts.leased;
    }
    history.why = why;
    ++sp.counts.whys[(int)why];
    const Input input = input_of_why(why);
    if (input == Input::Ready) {
        out.moves = armed;
        const uint64_t n = ++history.withInputs;
        const PictureSettings dumping = picture_settings();
        // framegen_paced_dump: at the start the N-th frame with inputs on; a new value later (live) the next frames
        if (dumping.dumpFrame != history.dumpAsked) {
            history.dumpAsked = dumping.dumpFrame;
            history.dumpFrom = !dumping.dumpFrame ? 0 : n == 1 ? dumping.dumpFrame : n;
            if (history.dumpFrom && n > 1)
                logf(
                    "framegen paced d3d12: dump: asked live (framegen_paced_dump=%llu): the next %u frame(s) with "
                    "inputs written, from frame %llu",
                    (unsigned long long)dumping.dumpFrame, dumping.dumpCount, (unsigned long long)n);
        }
        out.dump = history.dumpFrom && n >= history.dumpFrom && n < history.dumpFrom + dumping.dumpCount;
        out.dumpAt = n;
        ++sp.counts.ready;
        history.missingRow = 0;
        if (++history.readyRow >= kReadyFrames) history.ready = true;
        if (!std::exchange(sp.firstLogged, true))
            logf(
                "framegen paced d3d12: picture: first frame with its inputs: eyes %ux%u, vectors %ux%u (%s), focus "
                "views %s",
                out.eye[0].w, out.eye[0].h, out.eye[0].outer.w, out.eye[0].outer.h,
                plan.count ? "copies of the mod's own textures" : "the core's rings, leased",
                out.eye[0].hasFocus ? "with their own vectors" : "by the eyes' vectors");
        return input;
    }
    if (input == Input::Skip) return input;
    history.readyRow = 0;
    history.missing = input;
    if (++history.missingRow >= kMissingFrames) history.ready = false;
    return input;
}

void PictureHistory::forget_inputs() {
    ready = false;
    readyRow = missingRow = 0;
    missing = Input::NoImage;
    for (EyeRecord& r : record) r = EyeRecord{};
}

void forget_picture(SessionPicture& sp) {
    std::lock_guard lock(sp.m);
    sp.forget_inputs();
}

bool picture_ready(SessionPicture& sp, Input& missing, Why& why) {
    std::lock_guard lock(sp.m);
    missing = sp.missing;
    why = sp.why;
    return sp.ready;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
