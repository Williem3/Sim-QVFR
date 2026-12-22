// Frame generation's inputs (framegen_view): the core supplies what a mod hands otherwise.
#include "engine/multiview/framegen.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/frame.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- frame generation's inputs (SqvfrD3D12MultiView::framegen_view): the core supplies what a mod hands otherwise ----
//
// The eyes (views 0-1): the game's upscaler inputs (its packed vectors, the camera's motion and the objects', its depth
// and its reactive mask) copied at the upscaler call (the mod's focus_aa_after_upscaler) out of the eye's region into a
// ring of 3 of ours, from the states that list's own barriers left them in (exact only: else nothing copied). The focus
// views (2-3): focus_aa's vectors (RG16F, focus pixels, the box's move in) and depth, copied in its deferred list right
// after it ran. Handed over fresh only for the frame the focus image the compositor got was drawn in, once each.
constexpr uint64_t kFgRecentFrames = 90;  // a view copied within this many frames: its caps say so

// The memory guard shedding (over the OS's budget): our rings are optional, let go at once (buried: a list may still
// read them), nothing made until it restores. (under fg.lock) True: shedding now.
bool fg_shed_check() {
    const bool over = vramOver.load(std::memory_order_relaxed);
    if (over && !fg.shedding) {
        uint64_t bytes = 0;
        for (FgView& v : fg.views)
            for (FgEntry& e : v.ring) {
                e.tag.made = false;
                for (ComPtr<ID3D12Resource>* t :
                     {std::addressof(e.motion), std::addressof(e.depth), std::addressof(e.reactive)})
                    if (*t) {
                        const uint64_t b = alloc_bytes(device.Get(), (*t)->GetDesc());
                        bytes += b;
                        vram_unmade(kVramFramegen, b);
                        bury(std::move(*t));
                    }
            }
        if (fg.stage) {
            const uint64_t b = alloc_bytes(device.Get(), fg.stage->GetDesc());
            bytes += b;
            vram_unmade(kVramFramegen, b);
            bury(std::move(fg.stage));
        }
        bytes += d3d12_vectors::vram_bytes();
        d3d12_vectors::shed_memory();
        ++fg.sheds;
        logf(
            "d3d12 multiview: framegen: the memory guard sheds: frame generation's rings let go (%llu MB); no copies "
            "until it restores (frame generation repeats the real frame meanwhile)",
            static_cast<unsigned long long>(bytes >> 20));
    } else if (!over && fg.shedding) {
        log_line("d3d12 multiview: framegen: the memory guard restored: frame generation's copies made again");
    }
    fg.shedding = over;
    return over;
}

void fg_refuse(int eye, bool byState, const char* why) {  // (under fg.lock)
    ++(byState ? fg.refusedState : fg.refusedOther);
    ++(byState ? fg.secRefusedState : fg.secRefusedOther);
    fg.lastRefusal = why;
    if (say(kSayFramegen, 12))
        logf(
            "d3d12 multiview: framegen: eye %d's inputs not copied this frame: %s (not fresh: the core repeats the "
            "real frame there)",
            eye, why);
}

// A ring texture of ours (w x h, format f, resting in NON_PIXEL_SHADER_RESOURCE): made again on a change, the old one
// buried (a list may still read it). False: refused (the memory guard, or D3D12).
bool fg_texture(ComPtr<ID3D12Resource>& t, uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_STATES state) {
    if (t) {
        const D3D12_RESOURCE_DESC have = t->GetDesc();
        if (have.Width == w && have.Height == h && have.Format == f) return true;
        vram_unmade(kVramFramegen, alloc_bytes(device.Get(), have));
        bury(std::move(t));
    }
    if (!device) return false;
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 w,
                                 h,
                                 1,
                                 1,
                                 f,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_NONE};
    Own own;
    const uint64_t bytes = alloc_bytes(device.Get(), rd);
    if (!vram_room_for(device.Get(), bytes, kVramFramegen)) {
        t.Reset();
        return false;
    }
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&t)))) {
        vram_unmade(kVramFramegen, bytes);  // (booked above, never made)
        t.Reset();
        return false;
    }
    return true;
}

// A depth-stencil depth's stage: its typeless family, never a depth format (a texture without the depth flag).
DXGI_FORMAT fg_stage_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
            return DXGI_FORMAT_R16_TYPELESS;
        default:
            return format_family(f);
    }
}

// `from` (its subresource 0: slice 0, mip 0, in `was`) at `base`, w x h, into `to` (ours, resting in `rest`) at 0,0.
// Recorded with our barriers named on subresource 0 only, the game's state put back.
void fg_copy(List* l, ID3D12Resource* to, D3D12_RESOURCE_STATES rest, ID3D12Resource* from, D3D12_RESOURCE_STATES was,
             const uint32_t (&base)[2], uint32_t w, uint32_t h) {
    D3D12_RESOURCE_BARRIER b[2] = {};
    UINT n = 0;
    const bool move = (was & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
    if (move) b[n++].Transition = {from, 0, was, D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[n++].Transition = {to, 0, rest, D3D12_RESOURCE_STATE_COPY_DEST};
    barrierOriginal(l, n, b);
    D3D12_TEXTURE_COPY_LOCATION dst{to, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    const D3D12_BOX box{base[0], base[1], 0, base[0] + w, base[1] + h, 1};
    copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
    for (UINT i = 0; i < n; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    barrierOriginal(l, n, b);
}

void fg_early() {
    if (!opts.framegen) return;
    // (the eyes' states come from the lists' own barriers, which stage post follows; focus_aa's trigger gives the call)
    const char* off = !(opts.stages & kStagePost) ? "it needs stage post (the lists' barriers followed)"
                      : !opts.focusAa             ? "it needs focus_aa (the player's [experiment] focus_aa=0)"
                      : !(opts.focusAaFlags & kFocusAaAuto)
                          ? "it needs the mod's focus_aa_after_upscaler trigger (SQVFR_FOCUS_AA_AUTO)"
                          : nullptr;
    if (off) {
        opts.framegen = false;
        logf(
            "d3d12 multiview: framegen: inputs provider OFF: the mod asked for it, but %s; frame generation gets no "
            "vectors from the core",
            off);
        return;
    }
    log_line(
        "d3d12 multiview: framegen: inputs provider ON (the mod's start framegen=1): the eyes' vectors (the game's "
        "packed upscaler input), depth and reactive mask copied at its upscaler call, the focus views' from focus_aa's "
        "deferred list, rings of 3 in NON_PIXEL_SHADER_RESOURCE; handed fresh only with the focus image of their "
        "frame");
}

void fg_eye_copies(List* l, ListState& s, const FocusAaInputs& in) {
    if (!opts.framegen || !l || in.eye < 0 || in.eye > 1) return;
    if (ownCalls) {
        if (say(kSayFramegen, 12))
            logf(
                "d3d12 multiview: framegen: eye %d: the trigger came inside our own scope (our own work, not the "
                "game's upscaler call): no copy",
                in.eye);
        return;
    }
    const int eye = in.eye;
    std::lock_guard<std::mutex> lock(fg.lock);
    if (fg_shed_check()) return fg_refuse(eye, false, "the memory guard sheds (frame generation's rings let go)");
    if (!is_active()) return fg_refuse(eye, false, "the focus views aren't drawn now (the session not running)");
    if (s.renderPass) return fg_refuse(eye, false, "the upscaler call is inside a render pass");
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return fg_refuse(eye, false, "a list that isn't a direct one");
    Geometry g;
    if (!geometry_now(g) || !g.eyeW || !g.eyeH) return fg_refuse(eye, false, "no eye size yet");
    // The upscaler's input region (its render size: smaller than the eye in an upscaling mode), else the eye's.
    const bool sized = in.sizeGiven && in.inputSize[0] && in.inputSize[1];
    const uint32_t w = sized ? in.inputSize[0] : g.eyeW, h = sized ? in.inputSize[1] : g.eyeH;
    ID3D12Resource* src[3] = {in.depth, in.motion, in.reactive};
    static const char* kName[3] = {"depth", "vectors", "reactive mask"};
    D3D12_RESOURCE_STATES st[3] = {};
    DXGI_FORMAT ours[3] = {};
    uint32_t base[3][2] = {};
    bool staged = false;
    const char* reactiveWhy = in.reactive ? "" : "the mod gave none";
    for (int i = 0; i < 3; ++i) {
        ID3D12Resource* r = src[i];
        if (!r) continue;
        const D3D12_RESOURCE_DESC d = real_desc(r);
        base[i][0] = in.basesGiven ? in.inputBase[i][0] : fg_default_base_x(eye, d.Width, w);
        base[i][1] = in.basesGiven ? in.inputBase[i][1] : 0;
        const bool ds = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
        const focus_ngx::FramegenCopyWay way = focus_ngx::framegen_copy_way(ds, d.SampleDesc.Count, d.Format);
        const char* why = "";
        char text[160];
        if (way == focus_ngx::FramegenCopyWay::none) {
            std::snprintf(text, sizeof(text), "its %s can't be copied (fmt %d, %u sample(s))", kName[i],
                          static_cast<int>(d.Format), d.SampleDesc.Count);
            why = text;
        } else if (base[i][0] + w > d.Width || base[i][1] + h > d.Height) {
            std::snprintf(text, sizeof(text), "the eye's %ux%u at %u,%u is past its %s (%llux%u)", w, h, base[i][0],
                          base[i][1], kName[i], static_cast<unsigned long long>(d.Width), d.Height);
            why = text;
        } else if (way == focus_ngx::FramegenCopyWay::staged && i != 0) {
            std::snprintf(text, sizeof(text), "its %s is a depth-stencil texture", kName[i]);
            why = text;
        } else if (!state_in_list(s, r, 0, st[i])) {
            if (i == 2) {
                reactiveWhy = "its state not set by this list's own barriers (not exact)";
                src[2] = nullptr;
                continue;
            }
            std::snprintf(text, sizeof(text), "its %s's state not set by this list's own barriers (not exact)",
                          kName[i]);
            return fg_refuse(eye, true, text);
        }
        if (*why) {
            if (i == 2) {
                reactiveWhy = "it can't be copied (a format, samples or region the copy refuses)";
                src[2] = nullptr;
                continue;
            }
            return fg_refuse(eye, false, why);
        }
        ours[i] = focus_ngx::framegen_copy_format(d.Format);
        if (i == 0) staged = way == focus_ngx::FramegenCopyWay::staged;
    }
    if (!src[0] || !src[1]) return fg_refuse(eye, false, "the mod gave no depth or no vectors");
    FgView& v = fg.views[eye];
    FgEntry& e = v.ring[v.next];
    e.tag.made = false;  // (its textures may be made again below: nothing handed from it until recorded)
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (!fg_texture(e.depth, w, h, ours[0], rest) || !fg_texture(e.motion, w, h, ours[1], rest) ||
        (src[2] && !fg_texture(e.reactive, w, h, ours[2], rest)))
        return fg_refuse(eye, false, "a ring texture of ours not made (the memory guard, or a format D3D12 refused)");
    const D3D12_RESOURCE_DESC dd = real_desc(src[0]);
    if (staged && !fg_texture(fg.stage, static_cast<uint32_t>(dd.Width), dd.Height, fg_stage_format(dd.Format),
                              D3D12_RESOURCE_STATE_COPY_DEST))
        return fg_refuse(eye, false, "the depth stage of ours not made");
    {
        Own own;
        if (staged) {  // the depth-stencil slice 0 whole into the stage, then the eye's region from there
            ID3D12Resource* stage = fg.stage.Get();
            D3D12_RESOURCE_BARRIER b{};
            const bool move = (st[0] & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
            b.Transition = {src[0], 0, st[0], D3D12_RESOURCE_STATE_COPY_SOURCE};
            if (move) barrierOriginal(l, 1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst{stage, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                from{src[0], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            copyRegionOriginal(l, &dst, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            if (move) barrierOriginal(l, 1, &b);
            fg_copy(l, e.depth.Get(), rest, stage, D3D12_RESOURCE_STATE_COPY_DEST, base[0], w, h);
        } else {
            fg_copy(l, e.depth.Get(), rest, src[0], st[0], base[0], w, h);
        }
        fg_copy(l, e.motion.Get(), rest, src[1], st[1], base[1], w, h);
        if (src[2]) fg_copy(l, e.reactive.Get(), rest, src[2], st[2], base[2], w, h);
    }
    if (!src[2] && e.reactive) {  // (no mask this frame: the entry hands none)
        vram_unmade(kVramFramegen, alloc_bytes(device.Get(), e.reactive->GetDesc()));
        bury(std::move(e.reactive));
    }
    e.w = w, e.h = h;
    e.tag.made = true;
    e.tag.frame = frames.load(std::memory_order_relaxed) + 1;
    e.tag.seq = ++v.seq;
    e.tag.reset = false;
    e.projFrame = s.projFrame ? s.projFrame : e.tag.frame;
    e.density[0] = e.density[1] = 1;
    e.reactiveBits = src[2] ? in.reactiveBits : 0;
    std::memcpy(e.base, base, sizeof(base));
    for (int i = 0; i < 3; ++i) {
        e.formats[i] = src[i] ? static_cast<int>(real_desc(src[i]).Format) : 0;
        e.oursFormats[i] = src[i] ? static_cast<int>(ours[i]) : 0;
    }
    e.depthStaged = staged;
    e.reactiveWhy = reactiveWhy;
    v.next = (v.next + 1) % kFgRing;
    v.lastMade = e.tag.frame;
    ++fg.eyeCopies, ++fg.secEye;
}

void fg_focus_note(int eye, ID3D12Resource* vectors, ID3D12Resource* depth, uint32_t w, uint32_t h, int reset,
                   const float (&density)[2]) {
    if (eye < 0 || eye > 1) return;
    std::lock_guard<std::mutex> lock(fg.lock);
    FgNote& n = fg.notes[eye];
    n.vectors = vectors, n.depth = depth;
    n.w = w, n.h = h;
    n.reset = reset;
    n.density[0] = density[0], n.density[1] = density[1];
    n.fresh = true;
}

void fg_focus_after(List* l, int eye, uint64_t frame) {
    if (!opts.framegen || !l || eye < 0 || eye > 1) return;
    std::lock_guard<std::mutex> lock(fg.lock);
    FgNote& n = fg.notes[eye];
    if (!n.fresh || !n.vectors || !n.depth || !n.w || !n.h) return;
    n.fresh = false;
    if (fg_shed_check()) return;
    // (no eye copied lately: nothing would hand these; no ring of the focus views booked for nothing)
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    for (int i = 0; i < 2; ++i)
        if (!fg.views[i].lastMade || fg.views[i].lastMade + kFgRecentFrames < now) {
            if (fg.focusWithoutEyes++ % 600 == 0)
                logf(
                    "d3d12 multiview: framegen: focus view %d's copy skipped: eye %d not copied within %llu frames "
                    "(no eye inputs reach the core: the mod's trigger not seen; %llu skipped so far)",
                    eye, i, static_cast<unsigned long long>(kFgRecentFrames),
                    static_cast<unsigned long long>(fg.focusWithoutEyes));
            return;
        }
    FgView& v = fg.views[2 + eye];
    FgEntry& e = v.ring[v.next];
    e.tag.made = false;  // (its textures may be made again below)
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const DXGI_FORMAT df = n.depth->GetDesc().Format, vf = n.vectors->GetDesc().Format;
    if (!fg_texture(e.motion, n.w, n.h, vf, rest) || !fg_texture(e.depth, n.w, n.h, df, rest)) {
        ++fg.refusedOther, ++fg.secRefusedOther;
        fg.lastRefusal = "a focus ring texture of ours not made";
        if (say(kSayFramegen, 12))
            logf(
                "d3d12 multiview: framegen: focus view %d's inputs not copied: a ring texture of ours not made (the "
                "memory guard, or D3D12)",
                eye);
        return;
    }
    {
        Own own;
        const uint32_t zero[2] = {0, 0};
        // (focus_aa's textures rest in NON_PIXEL_SHADER_RESOURCE: ours, exact)
        fg_copy(l, e.motion.Get(), rest, n.vectors.Get(), rest, zero, n.w, n.h);
        fg_copy(l, e.depth.Get(), rest, n.depth.Get(), rest, zero, n.w, n.h);
    }
    if (e.reactive) {
        vram_unmade(kVramFramegen, alloc_bytes(device.Get(), e.reactive->GetDesc()));
        bury(std::move(e.reactive));
    }
    e.w = n.w, e.h = n.h;
    e.tag.made = true;
    e.tag.frame = frame;
    e.tag.seq = ++v.seq;
    e.tag.reset = n.reset != kAaKeep;
    e.projFrame = frame;
    e.density[0] = n.density[0], e.density[1] = n.density[1];
    e.reactiveBits = 0;
    std::memset(e.base, 0, sizeof(e.base));
    e.formats[0] = e.oursFormats[0] = static_cast<int>(df);
    e.formats[1] = e.oursFormats[1] = static_cast<int>(vf);
    e.formats[2] = e.oursFormats[2] = 0;
    e.depthStaged = false;
    e.reactiveWhy = "none for a focus view (the core reads the eye's in the box)";
    v.next = (v.next + 1) % kFgRing;
    v.lastMade = frame;
    ++fg.focusCopies, ++fg.secFocus;
}
// Focus quality: the shift focus view `eye`'s image of `frame` was drawn with, on the entry fg_focus_after just made
// (none made for that frame: nothing).
void fg_focus_shift(int eye, uint64_t frame, const float (&shift)[2]) {
    if (!opts.framegen || eye < 0 || eye > 1) return;
    std::lock_guard<std::mutex> lock(fg.lock);
    FgView& v = fg.views[2 + eye];
    FgEntry& e = v.ring[(v.next + kFgRing - 1) % kFgRing];
    if (!e.tag.made || e.tag.frame != frame) return;
    e.coreShift[0] = shift[0], e.coreShift[1] = shift[1];
}

void fg_image(uint64_t gameFrame) {
    std::lock_guard<std::mutex> lock(fg.lock);
    fg.imageFrame = gameFrame;
}

// (under proj.seqLock, from proj_read) each eye's content shift and depth terms of frame `f`.
void fg_proj_read(uint64_t f, const JitterRows (&rows)[2], const float (&off)[2][2], const uint8_t* p,
                  const bool (&zKnown)[2], uint32_t eyeW, uint32_t eyeH) {
    if (!opts.framegen || !eyeW || !eyeH) return;
    const float one[2] = {1, 1};
    for (int eye = 0; eye < 2; ++eye) {
        // x by the pair (the eyes' static parts cancel), y less this eye's own mean (an eye's y may run the other way)
        proj.fgOff[eye].add(f, off[0][0], off[1][0], off[eye][1]);
        float j[2], px[2];
        if (proj.fgOff[eye].ndc(f, j)) {
            fg_content_px(j, static_cast<float>(eyeW), static_cast<float>(eyeH), one, px);
            proj.fgSeq[eye].add(f, px[0], px[1]);
        }
        double t0 = 0, t1 = 0, residual = 0;
        bool known = false;
        std::string why;
        if (!zKnown[eye]) {
            why = "the z row isn't between SV_Position's y and w rows (not two apart)";
        } else {
            float z[4];
            std::memcpy(z, p + kProjZAt + eye * 16, sizeof(z));
            known = fg_depth_terms(z, rows[eye].drawn[2], t0, t1, &residual);
            if (!known) why = "the z row isn't a multiple of the w row plus a constant";
        }
        const bool changed = known != proj.termsKnown[eye] ||
                             (known && (std::fabs(t0 - proj.terms[eye][0]) > 1e-6 * (1 + std::fabs(t0)) ||
                                        std::fabs(t1 - proj.terms[eye][1]) > 1e-6 * (1 + std::fabs(t1)))) ||
                             (!known && why != proj.termsWhy[eye]);
        proj.termsKnown[eye] = known;
        proj.terms[eye][0] = t0, proj.terms[eye][1] = t1;
        proj.termsResidual[eye] = residual;
        proj.termsWhy[eye] = why;
        if (changed && say(kSayFramegenTerms, 8))
            logf(
                known
                    ? "d3d12 multiview: framegen: eye %d depth terms from the drawn projection's z and w rows: depth = "
                      "%.6g + %.6g / distance (residual %.2g)%s"
                    : "d3d12 multiview: framegen: eye %d depth terms NOT known: %s%s",
                eye, known ? t0 : 0.0, known ? t1 : 0.0, residual, known ? "" : why.c_str());
    }
    proj.fgRows[0] = rows[0], proj.fgRows[1] = rows[1];
    proj.fgRowsKnown = true;
}

void fg_second() {
    std::lock_guard<std::mutex> lock(fg.lock);
    const ULONGLONG now = GetTickCount64();
    if (!fg.secondStart) fg.secondStart = now;
    if (now - fg.secondStart < 1000) return;
    fg.secondStart = now;
    fg_shed_check();
    const uint64_t own[5] = {ownScopes.load(), ownExecutes.load(), ownRoots.load(), ownLists.load(), ownHeaps.load()};
    uint64_t ownSec[5];
    for (int i = 0; i < 5; ++i) ownSec[i] = own[i] - fg.ownSeen[i], fg.ownSeen[i] = own[i];
    std::string why;
    for (int i = 1; i < kFgWhys; ++i)
        if (fg.secWhy[i]) why += (why.empty() ? "" : ", ") + std::to_string(fg.secWhy[i]) + " " + fg_why_name(i);
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    logf(
        "d3d12 multiview: framegen: last second: handed %llu eyes (%llu fresh) / %llu focus views (%llu fresh); not "
        "fresh: %s; copied %llu eyes, %llu focus views; refused %llu by state (not exact), %llu otherwise%s%s; own "
        "scope: %llu scopes, passed through %llu submissions, %llu root signatures, %llu lists, %llu heaps",
        u(fg.secHanded[0]), u(fg.secFresh[0]), u(fg.secHanded[1]), u(fg.secFresh[1]),
        why.empty() ? "none" : why.c_str(), u(fg.secEye), u(fg.secFocus), u(fg.secRefusedState), u(fg.secRefusedOther),
        fg.lastRefusal.empty() ? "" : " (last: ", fg.lastRefusal.empty() ? "" : (fg.lastRefusal + ")").c_str(),
        u(ownSec[0]), u(ownSec[1]), u(ownSec[2]), u(ownSec[3]), u(ownSec[4]));
    fg.secEye = fg.secFocus = fg.secRefusedState = fg.secRefusedOther = 0;
    fg.secHanded[0] = fg.secHanded[1] = fg.secFresh[0] = fg.secFresh[1] = 0;
    std::fill(std::begin(fg.secWhy), std::end(fg.secWhy), 0);
    fg.lastRefusal.clear();
}

}  // namespace impl

bool framegen_on() {
    return opts.framegen && is_active();
}

bool framegen_view(int view, FramegenView& out) {
    out = FramegenView{};
    if (!opts.framegen || view < 0 || view > 3) return false;
    const bool focusView = view >= 2;
    const int eye = view & 1;
    std::lock_guard<std::mutex> lock(fg.lock);
    FgView& v = fg.views[view];
    FgTag tags[kFgRing];
    for (int i = 0; i < kFgRing; ++i) tags[i] = v.ring[i].tag;
    int index = -1;
    const FgWhy why = fg_pick(tags, kFgRing, fg.imageFrame, v.handedSeq, index);
    ++fg.secWhy[why];
    if (index < 0) return false;
    const FgEntry& e = v.ring[index];
    bool termsKnown;
    double terms[2];
    float shift[2] = {}, drawnPlain[2] = {};
    bool shiftKnown;
    double residual;
    {
        std::lock_guard<std::mutex> p(proj.seqLock);
        termsKnown = proj.termsKnown[eye];
        terms[0] = proj.terms[eye][0], terms[1] = proj.terms[eye][1];
        residual = proj.termsResidual[eye];
        shiftKnown = proj.fgSeq[eye].at(e.projFrame, shift);
        if (proj.fgRowsKnown) {
            Geometry g;
            float r = 0;
            if (geometry_now(g))
                jitter_of(proj.fgRows[eye], static_cast<float>(g.eyeW), static_cast<float>(g.eyeH), drawnPlain, r);
        }
    }
    out.motion = e.motion.Get();
    out.depth = termsKnown ? e.depth.Get() : nullptr;  // (no terms: no depth, never an assumed near plane)
    out.reactive = e.reactive.Get();
    out.width = e.w, out.height = e.h;
    out.depthTerms[0] = termsKnown ? terms[0] : 0.0;
    out.depthTerms[1] = termsKnown ? terms[1] : 0.0;
    out.jitter[0] = shift[0] * e.density[0];  // (focus views: the eye's pixels times the density)
    out.jitter[1] = shift[1] * e.density[1];
    if (focusView) out.jitter[0] += e.coreShift[0], out.jitter[1] += e.coreShift[1];  // (focus quality's shift)
    out.reactiveBits = e.reactiveBits;
    out.fresh = why == kFgFresh;
    out.why = why;
    if (out.fresh) v.handedSeq = e.tag.seq;
    ++fg.handed[view], ++fg.secHanded[focusView ? 1 : 0];
    if (out.fresh) ++fg.freshN[view], ++fg.secFresh[focusView ? 1 : 0];
    if (!v.said) {
        v.said = true;
        static const char* kNames[3] = {"depth", "vectors", "reactive mask"};
        std::string sources;
        for (int i = 0; i < 3; ++i) {
            char t[160];
            if (focusView && i == 2) break;
            std::snprintf(t, sizeof(t), "%s%s fmt %d at %u,%u -> ours fmt %d", sources.empty() ? "" : "; ", kNames[i],
                          e.formats[i], e.base[i][0], e.base[i][1], e.oursFormats[i]);
            if (i < 2 || e.formats[2]) sources += t;
        }
        logf(
            "d3d12 multiview: framegen: view %d (%s %d) first hand-over: %s %ux%u (%s%s); %s; states "
            "NON_PIXEL_SHADER_RESOURCE; jitter: drawn - plain projection %.4f,%.4f eye px, the drawn offsets' content "
            "shift %.4f,%.4f eye px%s x density %.3f,%.3f -> %.4f,%.4f texels; depth %s = %.6g + %.6g / distance "
            "(residual %.2g); reactiveBits 0x%x; head motion left in; %s (%s; entry frame %llu, image frame %llu)",
            view, focusView ? "focus view" : "eye", eye,
            focusView ? "focus_aa's vectors (RG16F, focus px, the box's move in) and depth"
                      : "the game's upscaler inputs (its packed vectors: camera and objects)",
            e.w, e.h, sources.c_str(), e.depthStaged ? "; the depth-stencil depth copied whole into a stage first" : "",
            e.reactive ? "a reactive mask" : (std::string("no reactive mask: ") + e.reactiveWhy).c_str(), drawnPlain[0],
            drawnPlain[1], shift[0], shift[1], shiftKnown ? "" : " (NOT known yet: 0)", e.density[0], e.density[1],
            out.jitter[0], out.jitter[1], termsKnown ? "handed" : "NOT handed (terms not known)", out.depthTerms[0],
            out.depthTerms[1], residual, static_cast<unsigned>(out.reactiveBits), out.fresh ? "fresh" : "NOT fresh",
            fg_why_name(why), static_cast<unsigned long long>(e.tag.frame),
            static_cast<unsigned long long>(fg.imageFrame));
    }
    return true;
}

FramegenCaps framegen_caps() {
    FramegenCaps c;
    if (!framegen_on()) return c;
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    std::lock_guard<std::mutex> lock(fg.lock);
    const auto recent = [&](int view) {
        return fg.views[view].lastMade && fg.views[view].lastMade + kFgRecentFrames >= now;
    };
    c.vectors = recent(0) && recent(1);
    {
        std::lock_guard<std::mutex> p(proj.seqLock);
        c.depth = c.vectors && proj.termsKnown[0] && proj.termsKnown[1];
    }
    c.focusVectors = c.vectors && recent(2) && recent(3);
    return c;
}

void set_framegen_for_tests(bool on) {
    opts.framegen = on;
}

FramegenCounts framegen_counts() {
    FramegenCounts c;
    std::lock_guard<std::mutex> lock(fg.lock);
    c.eyeCopies = fg.eyeCopies, c.focusCopies = fg.focusCopies;
    c.refusedState = fg.refusedState, c.refusedOther = fg.refusedOther;
    for (int i = 0; i < 4; ++i) c.handed[i] = fg.handed[i], c.fresh[i] = fg.freshN[i];
    c.ownScopes = ownScopes.load(), c.ownExecutes = ownExecutes.load(), c.ownRoots = ownRoots.load();
    c.ownLists = ownLists.load(), c.ownHeaps = ownHeaps.load();
    return c;
}

bool framegen_entry_for_tests(int view, FramegenView& out) {
    out = FramegenView{};
    if (view < 0 || view > 3) return false;
    std::lock_guard<std::mutex> lock(fg.lock);
    const FgView& v = fg.views[view];
    int newest = -1;
    for (int i = 0; i < kFgRing; ++i)
        if (v.ring[i].tag.made && (newest < 0 || v.ring[i].tag.seq > v.ring[newest].tag.seq)) newest = i;
    if (newest < 0) return false;
    const FgEntry& e = v.ring[newest];
    out.motion = e.motion.Get(), out.depth = e.depth.Get(), out.reactive = e.reactive.Get();
    out.width = e.w, out.height = e.h;
    out.reactiveBits = e.reactiveBits;
    return true;
}

uint64_t framegen_image_frame() {
    std::lock_guard<std::mutex> lock(fg.lock);
    return fg.imageFrame;
}

}  // namespace simqvfr::mv12
