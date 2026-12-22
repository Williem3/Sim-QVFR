// The final pass: the draw that writes the image submitted to OpenXR, made again into a texture of ours.
#include "engine/multiview/final_pass.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/slice1_fresh.h"
#include "engine/multiview/slice_probe.h"
#include "engine/multiview/post_prepare.h"
#include "engine/multiview/focus_frame.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- the final pass: the draw that writes the image submitted to OpenXR, made again into a texture of ours ----

// The check (opts.check): small copies into a readback buffer of the box edge and a band inside the box from the focus
// image (eye 0's focus view, at its top left) and from the submitted image (eye 0's box), and the same band of the
// tonemap input's two slices when known. Judged by check_frame once the list has run: never a stall. Recorded on the
// final pass's list after it (check_record), or with the focus image the compositor is handed for any other source
// (check_on_image, our own list). Each reason it isn't recorded is logged once (check_skip).
SRWLOCK checkSayLock = SRWLOCK_INIT;
struct CheckImage {
    ID3D12Resource* r = nullptr;
    D3D12_RESOURCE_STATES state{};
};
bool check_copies(List* l, const Geometry& g, const SubmittedLayout& lay, CheckImage focus, CheckImage eye,
                  uint64_t eyeImageW, uint32_t eyeImageH, ID3D12Resource* input, D3D12_RESOURCE_STATES inState,
                  std::shared_ptr<Probe>& made, const char*& why) {
    if (!g.focusW || !g.focusH || !g.eyeW) return why = "no focus views drawn yet", false;
    if (!lay.on[0]) return why = "the submitted image's view 0 isn't known", false;
    struct Want {
        ID3D12Resource* r;
        UINT sub;
        D3D12_BOX box;
        int group;
    };
    std::vector<Want> want;
    const UINT fw = g.focusW, fh = g.focusH, b = std::max(2u, fw / 32), bh = std::max(2u, fh / 32);
    auto strips = [&](ID3D12Resource* r, UINT sub, UINT x0, UINT y0, UINT x1, UINT y1, UINT bx, UINT by, int group) {
        if (x1 <= x0 + 2 * bx || y1 <= y0 + 2 * by) return;
        want.push_back({r, sub, {x0, y0, 0, x1, y0 + by, 1}, group});
        want.push_back({r, sub, {x0, y1 - by, 0, x1, y1, 1}, group});
        want.push_back({r, sub, {x0, y0 + by, 0, x0 + bx, y1 - by, 1}, group});
        want.push_back({r, sub, {x1 - bx, y0 + by, 0, x1, y1 - by, 1}, group});
    };
    auto band = [&](ID3D12Resource* r, UINT sub, UINT x0, UINT y0, UINT x1, UINT y1, UINT by, int group) {
        const UINT mid = (y0 + y1) / 2;
        if (x1 > x0 && y1 > y0 + by) want.push_back({r, sub, {x0, mid - by / 2, 0, x1, mid - by / 2 + by, 1}, group});
    };
    strips(focus.r, 0, 0, 0, fw, fh, b, bh, 0);
    band(focus.r, 0, 0, 0, fw, fh, bh, 2);
    // Eye 0's box on the submitted image (its view's rect), and in the atlas (the tonemap input's slice 0); eye 1's box
    // edge too (groups 6, 7: each eye judged on its own data).
    const double bx = g.box, by = g.boxY > 0 ? g.boxY : g.box;
    double cx = g.centre[0][0], cy = g.centre[0][1];
    auto rect = [&](double ox, double oy, double w, double h, UINT maxW, UINT maxH, UINT(&out)[4]) {
        out[0] = static_cast<UINT>(std::clamp(ox + (cx - bx + 1) / 2 * w, 0.0, double(maxW)));
        out[2] = static_cast<UINT>(std::clamp(ox + (cx + bx + 1) / 2 * w, 0.0, double(maxW)));
        out[1] = static_cast<UINT>(std::clamp(oy + (1 - (cy + by)) / 2 * h, 0.0, double(maxH)));
        out[3] = static_cast<UINT>(std::clamp(oy + (1 - (cy - by)) / 2 * h, 0.0, double(maxH)));
    };
    UINT e[4];
    rect(lay.x[0], lay.y[0], lay.w[0], lay.h[0], static_cast<UINT>(eyeImageW), eyeImageH, e);
    const UINT ebx = std::max(1u, b * (e[2] - e[0]) / fw), eby = std::max(1u, bh * (e[3] - e[1]) / fh);
    strips(eye.r, 0, e[0], e[1], e[2], e[3], ebx, eby, 1);
    band(eye.r, 0, e[0], e[1], e[2], e[3], eby, 3);
    if (lay.on[1]) {
        cx = g.centre[1][0];
        cy = g.centre[1][1];
        UINT e1[4];
        rect(lay.x[1], lay.y[1], lay.w[1], lay.h[1], static_cast<UINT>(eyeImageW), eyeImageH, e1);
        strips(focus.r, 0, fw, 0, 2 * fw, fh, b, bh, 6);
        strips(eye.r, 0, e1[0], e1[1], e1[2], e1[3], std::max(1u, b * (e1[2] - e1[0]) / fw),
               std::max(1u, bh * (e1[3] - e1[1]) / fh), 7);
        cx = g.centre[0][0];
        cy = g.centre[0][1];
    }
    // The tonemap input (the room the final pass read): slice 1's band in the focus view, slice 0's in the eye's box.
    Room in{};
    const bool hasInput = input && room_of(input, &in) && in.samples == 1 && !write_state(inState);
    if (hasInput) {
        UINT a[4];
        rect(0, 0, g.eyeW, g.eyeH, g.eyeW, g.eyeH, a);
        band(input, subresource(0, 1, 0, in.mips, 2), 0, 0, fw, fh, bh, 4);
        band(input, 0, a[0], a[1], a[2], a[3], std::max(1u, bh * (a[3] - a[1]) / fh), 5);
    }
    // Their footprints in one buffer (rows 256-aligned, regions 512-aligned).
    std::lock_guard<std::mutex> lock(post.lock);
    if (post.check && frames.load() > post.check->frame + kCheckFrames) {  // (any queue, any source: never stuck)
        if (say(kSayCheckDrop, 16))
            logf(
                "d3d12 multiview: check: the readback recorded at frame %llu not back after %llu frames (queue %d): "
                "dropped, this one recorded",
                static_cast<unsigned long long>(post.check->frame), static_cast<unsigned long long>(kCheckFrames),
                post.check->queue.load());
        post.check.reset();
    }
    if (post.check) return why = "a check already in flight", false;
    post.nRegions = 0;
    uint64_t total = 0;
    float rgb[3];
    const uint8_t zero[16] = {};
    std::vector<const Want*> used;  // (each region's source)
    for (const Want& w : want) {
        if (post.nRegions == std::size(post.regions)) break;
        const DXGI_FORMAT f = real_desc(w.r).Format;
        const uint32_t bpp = texel_rgb(f, zero, rgb);
        if (!bpp) continue;
        used.push_back(&w);
        Post::CheckRegion& c = post.regions[post.nRegions++];
        c.w = w.box.right - w.box.left;
        c.h = w.box.bottom - w.box.top;
        c.pitch = (c.w * bpp + 255) & ~255u;
        c.offset = (total + 511) & ~511ull;
        c.format = f;
        c.group = w.group;
        total = c.offset + static_cast<uint64_t>(c.pitch) * c.h;
    }
    if (!post.nRegions) return why = "no region of a format the check reads", false;
    if (!post.checkBuf || post.checkBufBytes < total) {
        Own own;
        const D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        ComPtr<ID3D12Resource> buf;
        if (FAILED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&buf))))
            return why = "its readback buffer not made", false;
        bury(std::move(post.checkBuf));
        post.checkBuf = buf;
        post.checkBufBytes = total;
    }
    // Sources to COPY_SOURCE and back: the focus image and the submitted image as they rest, the input's two slices.
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    auto move = [&](ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES from) {
        if (from == D3D12_RESOURCE_STATE_COPY_SOURCE) return;
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {r, sub, from, D3D12_RESOURCE_STATE_COPY_SOURCE};
        to.push_back(x);
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        back.push_back(x);
    };
    move(focus.r, 0, focus.state);
    move(eye.r, 0, eye.state);
    if (hasInput) {
        move(input, 0, inState);
        move(input, subresource(0, 1, 0, in.mips, 2), inState);
    }
    if (!to.empty() && !safe_barriers(kSiteProbe, to.data(), to.size()))
        return why = "safe validation refused its barriers", false;
    Own own;
    if (!to.empty()) barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
    for (uint32_t i = 0; i < post.nRegions; ++i) {
        const Want& w = *used[i];
        const Post::CheckRegion& c = post.regions[i];
        D3D12_TEXTURE_COPY_LOCATION dst{post.checkBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            src{w.r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.PlacedFootprint = {c.offset, {c.format, c.w, c.h, 1, c.pitch}};
        src.SubresourceIndex = w.sub;
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, &w.box);
    }
    if (!back.empty()) barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
    made = std::make_shared<Probe>();
    made->frame = frames.load();
    made->source = post.from.load(std::memory_order_relaxed);
    post.check = made;
    post.checkDue.store(false);
    return true;
}
// On the final pass's list, after it (its texture of ours and the submitted image as render targets).
void check_record(List* l, ListState& s, const PostPlan& plan) {
    if (!post.checkDue.load(std::memory_order_relaxed)) return;
    if (s.comp) return comp_skip(kCompSkipDiag);
    const char* why = nullptr;
    Geometry g;
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[plan.slot % kFrames];
    ReleaseSRWLockShared(&geometryLock);
    SubmittedLayout lay;
    D3D12_RESOURCE_STATES inState{};
    const bool input = plan.input && (state_in_list(s, plan.input, 0, inState) || closed_state(plan.input, 0, inState));
    std::shared_ptr<Probe> p;
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !plan.ours)
        why = "the final pass on a list that isn't a direct one";
    else if (!submitted_layout(s.finalTarget.resource, lay))
        why = "the final pass's target isn't a submitted image now";
    else if (check_copies(l, g, lay, {plan.ours, D3D12_RESOURCE_STATE_RENDER_TARGET},
                          {s.finalTarget.resource, D3D12_RESOURCE_STATE_RENDER_TARGET}, s.finalTarget.w,
                          s.finalTarget.h, input ? plan.input : nullptr, inState, p, why)) {
        // (no ExecuteCommandLists hook: no submission seen, read kRingFrames frames on, as the slice probe is)
        if (!opts.executeHook) {
            p->value.store(p->frame + 1);
            p->queue.store(0);
        }
        s.probes.push_back(p);
        return;
    }
    if (why) check_skip(why);
}
// The image the final pass last wrote (a submitted image): the eye the check compares any focus image source against.
void note_final_target(const PlainRtv& target) {
    std::lock_guard<std::mutex> lock(post.finalLock);
    post.checkEye = target;
}
// With the focus image the compositor is handed (any source but the final pass, whose check rides its own list): on our
// list, before it closes; stamped with our fence on our queue.
void check_on_image(List* l, ID3D12Resource* image, const Geometry& g, std::shared_ptr<Probe>& out) {
    out.reset();
    if (g.companion) return comp_skip(kCompSkipDiag);  // (its tonemap band read from slice 1)
    if (!opts.check || !post.checkDue.load(std::memory_order_relaxed)) return;
    PlainRtv eye;
    {
        std::lock_guard<std::mutex> lock(post.finalLock);
        eye = post.checkEye;
    }
    SubmittedLayout lay;
    const char* why = nullptr;
    if (!eye.resource)
        why = "no final pass seen (the submitted image it would be compared with is unknown)";
    else if (!submitted_layout(eye.resource, lay))
        why = "the image the final pass last wrote isn't a submitted image now";
    else if (check_copies(l, g, lay, {image, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE},
                          {eye.resource, D3D12_RESOURCE_STATE_RENDER_TARGET}, eye.w, eye.h, nullptr, {}, out, why))
        return;
    if (why) check_skip(why);
}

void note_final(ID3D12PipelineState* pso, uint32_t roomSrv, const PlainRtv& target, const char* why) {
    const uint64_t key = reinterpret_cast<uint64_t>(pso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(why) ^ 0x5a5a;
    AcquireSRWLockExclusive(&post.sayLock);
    const bool first = post.said.size() < 256 && post.said.insert(key).second;
    ReleaseSRWLockExclusive(&post.sayLock);
    if (!first) return;
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(pso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    logf(
        "d3d12 multiview: post: final pass %p %016llx %016llx reading %u room SRV(s) into a non-room target %p "
        "%llux%u fmt %d (a submitted swap chain image): %s%s",
        static_cast<void*>(pso), static_cast<unsigned long long>(h.first), static_cast<unsigned long long>(h.second),
        roomSrv, static_cast<void*>(target.resource), static_cast<unsigned long long>(target.w), target.h,
        static_cast<int>(target.format), why ? "kept single: " : "doubled into our focus image", why ? why : "");
}

// Our texture for the final pass (made again when the target's format family changes or the atlas does), its RTV in
// the game's view format. False with why (the memory guard, a creation refused).
bool final_texture(const Geometry& g, const PlainRtv& target, PostPlan& plan, const char*& why) {
    DXGI_FORMAT oursFormat, copyFormat;
    final_formats(target.format, oursFormat, copyFormat);
    std::lock_guard<std::mutex> lock(post.finalLock);
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                plan.comp ? 2ull * out_geometry(g).focusW : 2ull * g.eyeW,  // (focus textures: AA's
                                plan.comp ? out_geometry(g).focusH : g.eyeH,                // output's size)
                                1,
                                1,
                                oursFormat,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    if (!post.finalTex || post.finalMade.Width != d.Width || post.finalMade.Height != d.Height ||
        post.finalMade.Format != d.Format) {
        Own own;
        ComPtr<ID3D12Resource> made;
        if (!post.finalRtvHeap) {
            const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
            if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&post.finalRtvHeap)))) {
                why = "our RTV heap not made";
                return false;
            }
        }
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        const uint64_t bytes = alloc_bytes(device.Get(), d);
        if (!vram_room_for(device.Get(), bytes, kVramFinal)) {
            why = "our texture left out (the video memory guard)";
            return false;
        }
        const HRESULT hr = device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&made));
        vram_alive(SUCCEEDED(hr) ? made.Get() : nullptr, kVramFinal, bytes);
        if (FAILED(hr)) {
            why = "our texture not made (CreateCommittedResource failed)";
            return false;
        }
        bury(std::move(post.finalTex));  // (lists recorded before may still draw into it)
        post.finalTex = made;
        post.finalMade = d;
        post.finalView = DXGI_FORMAT_UNKNOWN;
        logf("d3d12 multiview: post: final pass: our texture %llux%u fmt %d made (the game's target %p %llux%u fmt %d)",
             static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
             static_cast<void*>(target.resource), static_cast<unsigned long long>(target.w), target.h,
             static_cast<int>(target.format));
    }
    if (post.finalView != target.format) {  // (an RTV is read when it's bound: rewriting it leaves recorded lists be)
        D3D12_RENDER_TARGET_VIEW_DESC v{};
        v.Format = target.format;
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        rtvOriginal(device.Get(), post.finalTex.Get(), &v, post.finalRtvHeap->GetCPUDescriptorHandleForHeapStart());
        post.finalView = target.format;
        post.finalCopy = copyFormat;
    }
    if (plan.sc.right > static_cast<LONG>(d.Width) || plan.sc.bottom > static_cast<LONG>(d.Height)) {
        why = "the focus views don't fit our texture";  // (safe validation: never a draw past ours)
        return false;
    }
    plan.ours = post.finalTex.Get();
    plan.oursRtv = post.finalRtvHeap->GetCPUDescriptorHandleForHeapStart();
    return true;
}

void final_begin(List* l, const PostPlan& plan) {
    comp_reads_ready(l, state_of(l), plan);
    omOriginal(l, 1, &plan.oursRtv, FALSE, nullptr);
    viewportsOriginal(l, 1, &plan.vp);
    scissorsOriginal(l, 1, &plan.sc);
    for (uint32_t i = 0; i < plan.nSwaps; ++i) gfxTableOriginal(l, plan.swaps[i].param, {plan.swaps[i].gpu});
}

// The game's tables, target, viewport and scissor back; our texture's focus views copied into the focus image.
void final_end(List* l, ListState& s, const PostPlan& plan) {
    for (uint32_t i = 0; i < plan.nSwaps; ++i)
        gfxTableOriginal(l, plan.swaps[i].param, {s.gfxTables[plan.swaps[i].param]});
    omOriginal(l, 1, &s.finalRtv, FALSE, nullptr);
    if (s.vpN) put_viewports(l, s, s.vpN, s.vps);
    if (s.scN) {
        put_scissors(l, s, s.scN, s.scs);
    } else {
        const D3D12_RECT whole{static_cast<LONG>(s.vps[0].TopLeftX), static_cast<LONG>(s.vps[0].TopLeftY),
                               static_cast<LONG>(s.vps[0].TopLeftX + s.vps[0].Width),
                               static_cast<LONG>(s.vps[0].TopLeftY + s.vps[0].Height)};
        put_scissors(l, s, 1, &whole);
    }
    bump(kPostDraws);
    post.finalPasses.fetch_add(1, std::memory_order_relaxed);
    DXGI_FORMAT copyFormat;
    {
        std::lock_guard<std::mutex> lock(post.finalLock);
        copyFormat = post.finalCopy;
    }
    if (opts.check) check_record(l, s, plan);
    final_publish(l, plan, s.finalTarget.resource, copyFormat);
}
// Our texture's focus views into the focus image (final_end, and focus_aa's deferred redraw).
// `again`: the deferred list's copy over one the game's list already made this frame (not counted twice).
void final_publish(List* l, const PostPlan& plan, ID3D12Resource* finalTarget, DXGI_FORMAT copyFormat, bool again) {
    if (opts.debugImage) return;  // (the debug source's copies make the image then)
    if (post_fallback()) {        // (seen: the post source is back from the next frame on)
        post.finalThis.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // A drop-first size change (video memory short): the old set let go, the new not made yet: the last good image held
    // (bounded by comp_frame's DropFirst), never the capped slice-1 views drawn meanwhile.
    if (compDropHold.load(std::memory_order_relaxed) && !compDropHoldOffForTests.load(std::memory_order_relaxed)) {
        post.finalThis.fetch_add(1, std::memory_order_relaxed);  // (a final pass was drawn: its source stays)
        compHolds.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Focus textures, the upscaler or focus AA in use: until a hand-back went into this set (its first frames, a size
    // change; one into its textures under an earlier set counts), the last good image held (never the unprocessed
    // views); after it, a frame without one is drawn as slice 1 draws it. In our deferred list this is decided after
    // its own hand-back. comp_frame refuses a set that gets none (kCompHoldFrames and compNoHandMs from its first use).
    if (plan.comp && !compHandHoldOff.load(std::memory_order_relaxed)) {
        const uint64_t now = frames.load(std::memory_order_relaxed);
        const bool inUse = now <= compSourcedFrame.load(std::memory_order_relaxed) + 2;
        const ListState& ps = state_of(l);
        const bool oldRule = compOldHand.load(std::memory_order_relaxed);
        bool unhanded = compHandedEpoch.load(std::memory_order_relaxed) != plan.compEpoch;
        if (oldRule)
            unhanded = unhanded || (compNoHandNow.load(std::memory_order_relaxed) && !compHanded.load());
        else if (ps.comp && ps.comp->epoch == plan.compEpoch)
            unhanded = !comp_set_handed(*ps.comp);
        if (inUse && unhanded) {  // (not a passing hold of the source: the last good image stays shown)
            post.finalThis.fetch_add(1, std::memory_order_relaxed);  // (a final pass was drawn: its source stays)
            compHolds.fetch_add(1, std::memory_order_relaxed);
            if (compHeldFrame.exchange(now, std::memory_order_relaxed) + 1 < now && say(kSayCompHold, 16))
                logf(
                    "d3d12 multiview: focus textures: focus image held: no hand-back into set %llu yet (%s): the last "
                    "good image shown until the first one, or the set refused %u frames and %u ms after its first use",
                    static_cast<unsigned long long>(plan.compEpoch), again ? "our deferred list" : "the game's list",
                    kCompHoldFrames, compNoHandMs.load(std::memory_order_relaxed));
            return;
        }
    }
    // Focus quality: below DLAA only our deferred list's redraw is published, and only with both eyes upscaled (or,
    // an eye out over kUpHoldFrames lists, the current frame's own views: up_look_now); else the last image held.
    bool upPublish = false;
    if (plan.upTex) {
        const int done = again ? deferredUpDone : 0;
        const bool game = !again && !upGameForTests.load(std::memory_order_relaxed);
        if (game || (again && done != 3)) {
            if (game) {
                post.finalThis.fetch_add(1, std::memory_order_relaxed);  // (a final pass was drawn: its source stays)
                upHeldGame.fetch_add(1, std::memory_order_relaxed);
            } else {
                for (int e = 0; e < 2; ++e)
                    if (!(done >> e & 1)) up_hold(e ? kUpHoldEye1 : kUpHoldEye0);
            }
            compHeldFrame.store(frames.load(std::memory_order_relaxed), std::memory_order_relaxed);
            return;
        }
        upPublish = again;
    }
    const Room ours{copyFormat, 1, 1, 0};
    const uint64_t before = debug.copies.load();
    debug_copy(l, plan.ours, ours, D3D12_RESOURCE_STATE_RENDER_TARGET, plan.slot, 0, again && !upPublish);
    if (debug.copies.load() == before || (again && !upPublish)) return;  // (refused: logged by the validation)
    bump(kFinalCopies);
    if (upPublish) upPublished.fetch_add(1, std::memory_order_relaxed);
    {  // (the longest gap between published images: the longest hold, in the per-second line)
        const uint64_t now = GetTickCount64(), was = upLastPubMs.exchange(now, std::memory_order_relaxed);
        const uint64_t gap = was && now > was ? now - was : 0;
        for (uint64_t m = upLongestMs.load(std::memory_order_relaxed);
             gap > m && !upLongestMs.compare_exchange_weak(m, gap, std::memory_order_relaxed);) {
        }
    }
    if (!upPublish) post.finalThis.fetch_add(1, std::memory_order_relaxed);  // (below DLAA: the game list's hold did)
    post.finalImage.store(finalTarget, std::memory_order_relaxed);
}

// Focus quality: below DLAA (our output texture in the plan) the game list's redraw of the final pass, over the
// drawn-size scene copy into the output-size texture, is never published (final_publish holds it for the deferred
// list's): not drawn once the deferred redraw's capture was taken. Its accounting kept (the hold, the counts).
bool up_final_skip(List* l, ListState& s, const PostPlan& plan, bool captured) {
    const bool control = upCaptureSkipForTests.load(std::memory_order_relaxed);
    if (!plan.upTex || (!captured && !control) || opts.debugImage ||
        upGameFinalForTests.load(std::memory_order_relaxed) || upGameForTests.load(std::memory_order_relaxed))
        return false;
    post.finalPasses.fetch_add(1, std::memory_order_relaxed);
    DXGI_FORMAT copyFormat;
    {
        std::lock_guard<std::mutex> lock(post.finalLock);
        copyFormat = post.finalCopy;
    }
    final_publish(l, plan, s.finalTarget.resource, copyFormat);  // (below DLAA it records nothing: the hold's counts)
    if (upFinalSkipped.fetch_add(1, std::memory_order_relaxed) == 0)  // (then counted in the per-second line)
        logf(
            "d3d12 multiview: focus upscale: the game list's final pass not drawn again below DLAA (%.0fx%.0f): its "
            "image is never published, our deferred list's redraw from the output texture is",
            plan.vp.Width, plan.vp.Height);
    return true;
}

}  // namespace impl
}  // namespace simqvfr::mv12
