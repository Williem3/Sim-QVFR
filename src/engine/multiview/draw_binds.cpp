// A draw's setup: viewports, scissors, render targets and clears as the game sets them, and the focus pass before a
// draw.
#include "engine/multiview/msaa_vectors.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/msaa_vectors_log.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/live_mirror.h"
#include "engine/multiview/sky_eye.h"
#include "engine/multiview/focus_corners.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- the spray ghost (recon: ace/multiview-spray-ghost): dev keys, live, off by default. The probe
// (ace_multiview_ghost_probe) names every clear of a flags room once a second and compares, on GPU copies of probe
// pairs, what the readers see against what their frame made; the bisect (ace_multiview_ghost_bisect) changes one
// switch at a time (ghost::Phase); the candidate fixes (ace_multiview_flags_whole_clear, _two_viewports). ----
std::atomic<bool> ghostProbeOn{false}, ghostBisectOn{false}, wholeClearKey{false}, twoVpKey{false};
std::atomic<int> ghostPhase{-1};  // the bisect's phase now (ghost::Phase), -1: no bisect
bool per_eye_switch() {
    return switches_now().perEye;
}
std::atomic<uint64_t> ghostWholeClears{0}, ghostDsvWhole{0}, ghostUavWhole{0}, ghostTwoVpPasses{0};
std::atomic<ID3D12Resource*> ghostFadeTex{nullptr};  // the depth fade (a depth derivative screen masks named), if any
std::atomic<const void*> ghostMarker{nullptr};  // the probe's frame marker: a flags colour room the game clears whole
std::atomic<uint64_t> ghostProbes{0}, ghostShotsTaken{0};
// frames + 1 of the frame's first flags draw and first composite read
std::atomic<uint64_t> ghostFlagsDrawFrame{0}, ghostCompositeFrame{0};
// (ghostLogLock)
GhostRoomLog& ghost_room_log(const void* r) {
    for (GhostRoomLog& g : ghostRooms)
        if (g.room == r) return g;
    ghostRooms.push_back({});
    ghostRooms.back().room = r;
    return ghostRooms.back();
}
void ghost_clear_seen(List* l, const ListState& s, const void* r, int kind, UINT n, const D3D12_RECT* rects) {
    if (!ghostProbeOn.load(std::memory_order_relaxed) || !is_flags_room(r)) return;
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    GhostClear c;
    c.kind = kind;
    c.rects = rects ? n : 0;
    if (c.rects) c.first = rects[0];
    c.list = l;
    c.listDrewFlags = s.ghostFlagsDraws != 0;
    c.order = ghost::clear_order(ghostFlagsDrawFrame.load(std::memory_order_relaxed) == now,
                                 ghostCompositeFrame.load(std::memory_order_relaxed) == now);
    std::lock_guard<std::mutex> lock(ghostLogLock);
    GhostRoomLog& g = ghost_room_log(r);
    for (GhostClear& e : g.clears)
        if (e.kind == c.kind && e.rects == c.rects && std::memcmp(&e.first, &c.first, sizeof(c.first)) == 0 &&
            e.list == c.list && e.listDrewFlags == c.listDrewFlags && e.order == c.order)
            return void(++e.n);
    if (g.clears.size() < 12) g.clears.push_back(c), g.clears.back().n = 1;
}
void ghost_colour_value(const void* r, const FLOAT c[4]) {  // (the game's RTV clear of a flags room)
    if (!c || !is_flags_room(r)) return;
    std::lock_guard<std::mutex> lock(ghostLogLock);
    GhostRoomLog& g = ghost_room_log(r);
    g.colourSeen = true;
    std::memcpy(g.colour, c, sizeof(g.colour));
}
void ghost_depth_value(const void* r, float depth, uint8_t stencil) {  // (the game's DSV clear of a flags depth room)
    if (!is_flags_room(r)) return;
    std::lock_guard<std::mutex> lock(ghostLogLock);
    GhostRoomLog& g = ghost_room_log(r);
    g.depthValueSeen = true, g.depthValue = depth, g.stencilValue = stencil;
}

void forget_flags_room(const void* r) {
    if (!flagsRoomsN.load(std::memory_order_relaxed)) return;
    AcquireSRWLockExclusive(&flagsLock);
    const bool was = flagsRooms.forget(r);
    flagsRoomsN.store(static_cast<uint32_t>(flagsRooms.rooms.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&flagsLock);
    if (was) {
        const void* marker = r;  // (the probe's frame marker released: the next whole-cleared flags room takes over)
        ghostMarker.compare_exchange_strong(marker, nullptr);
        std::lock_guard<std::mutex> lock(ghostLogLock);
        ghostRooms.erase(
            std::remove_if(ghostRooms.begin(), ghostRooms.end(), [&](const GhostRoomLog& g) { return g.room == r; }),
            ghostRooms.end());
    }
    if (was) logf("d3d12 multiview: flags: room %p released: no longer a flags room (%u left)", r, flagsRoomsN.load());
}
// The width of the target this list draws into (its first room target, else its first render target that isn't a
// room: rooms off or refused, as the replay widens any target), 0: none bound.
uint64_t quarter_target_width(const ListState& s) {
    const uint64_t room = s.targetRoomsN && s.targetRooms[0] ? real_desc(s.targetRooms[0]).Width : 0;
    return quarter_widen_width(opts.widenQuarterStereo, switches_now().widen, room, s.plainTargetWidth);
}
std::atomic<uint64_t> plainWidenedPairs{0};
std::atomic<const void*> plainWidenedSaid{nullptr};  // (the last plain target named, so each new one is named once)
void quarter_widened(const ListState& s, const D3D12_VIEWPORT& was, uint64_t width) {
    if (!s.targetRoomsN) {  // (a target that isn't a room: widened, no flags room to note)
        plainWidenedPairs.fetch_add(1, std::memory_order_relaxed);
        if (plainWidenedSaid.exchange(s.plainTarget) != s.plainTarget)
            logf(
                "d3d12 multiview: flags: a stereo pair a quarter of its target wide (%.0fx%.0f each in a %llu-wide "
                "target %p that isn't a room: rooms off or refused) widened to the target's halves as the replay does "
                "(ace_multiview_flags_width=1): the left eye's flags not squeezed",
                was.Width, was.Height, static_cast<unsigned long long>(width), static_cast<void*>(s.plainTarget));
        return;
    }
    AcquireSRWLockExclusive(&flagsLock);
    bool added = false;
    for (uint32_t i = 0; i < s.targetRoomsN; ++i) added = flagsRooms.add(s.targetRooms[i]) || added;
    flagsRoomsN.store(static_cast<uint32_t>(flagsRooms.rooms.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&flagsLock);
    if (added)
        logf(
            "d3d12 multiview: flags: a stereo pair a quarter of its target wide (%.0fx%.0f each in a %llu-wide room "
            "%p) widened to the target's halves before the four views (ace_multiview_flags_width=1): the passes that "
            "read that room at the pixel see the scene at full width",
            was.Width, was.Height, static_cast<unsigned long long>(width), static_cast<void*>(s.targetRooms[0]));
}
// The game clearing a widened flags target with rects (its quarter pair): the target cleared whole too, so the halves
// we widened its pair to never keep an older frame's flags (car shapes that lag the head in the spray).
std::atomic<bool> flagsRectWhole{true};  // (the tests' control: false leaves the game's rect clear as it is)
void flags_rect_clear(List* l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT c[4], UINT n, const D3D12_RECT* r) {
    if (!switches_now().widen || !flagsRectWhole.load(std::memory_order_relaxed)) return;
    View v;
    if (!view_of(h, v) || v.depth) return;
    AcquireSRWLockShared(&flagsLock);
    const bool flags = flagsTestAll.load(std::memory_order_relaxed) || flagsRooms.has(v.resource);
    ReleaseSRWLockShared(&flagsLock);
    if (!flags) return;
    clearRtvOriginal(l, h, c, 0, nullptr);
    if (ghostProbeOn.load(std::memory_order_relaxed)) slice0_audit(kAuditRectWhole, v.resource, 0);
    flagsRectClears.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<bool> rectSaid{false};
    if (!rectSaid.exchange(true))
        logf(
            "d3d12 multiview: flags: the game clears its flags room %p with %u rect(s) (the first %ld,%ld-%ld,%ld): "
            "cleared whole as well (the halves its quarter pair is widened to)",
            static_cast<void*>(v.resource), n, r[0].left, r[0].top, r[0].right, r[0].bottom);
}
// A flags depth room's DSV clear: logged by the probe, its value kept (the pass-start clear's); with rects and the
// whole clear on (ace_multiview_flags_whole_clear, or the bisect's phase), the game's view cleared whole as well.
void flags_dsv_clear(List* l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT depth, UINT8 stencil, UINT n,
                     const D3D12_RECT* r) {
    View v;
    if (!view_of(h, v) || !v.depth || !is_flags_room(v.resource)) return;
    ghost_clear_seen(l, state_of(l), v.resource, kClearDsv, n, r);
    if (f & D3D12_CLEAR_FLAG_DEPTH) ghost_depth_value(v.resource, depth, stencil);
    if (!n || !r || !switches_now().widen || !switches_now().wholeClear) return;
    clearDsvOriginal(l, h, f, depth, stencil, 0, nullptr);
    if (ghostProbeOn.load(std::memory_order_relaxed)) slice0_audit(kAuditDsvWhole, v.resource, 0);
    if (ghostDsvWhole.fetch_add(1, std::memory_order_relaxed) == 0)
        logf(
            "d3d12 multiview: flags: the game clears its flags depth room %p with %u rect(s) (the first "
            "%ld,%ld-%ld,%ld): cleared whole as well (ace_multiview_flags_whole_clear)",
            static_cast<void*>(v.resource), n, r[0].left, r[0].top, r[0].right, r[0].bottom);
}
// A flags room's UAV clear with rects (a UAV view of it: the game's handles), whole as well with the whole clear on.
// True: cleared whole (the caller doesn't clear it again).
bool flags_uav_clear(List* l, ID3D12Resource* res, int kind, UINT n, const D3D12_RECT* r,
                     const std::function<void()>& whole) {
    if (!is_flags_room(res)) return false;
    ghost_clear_seen(l, state_of(l), res, kind, n, r);
    if (!n || !r || !switches_now().widen || !switches_now().wholeClear) return false;
    whole();
    if (ghostProbeOn.load(std::memory_order_relaxed)) slice0_audit(kAuditUavWhole, res, 0);
    if (ghostUavWhole.fetch_add(1, std::memory_order_relaxed) == 0)
        logf(
            "d3d12 multiview: flags: the game clears its flags room %p as a UAV with %u rect(s) (the first "
            "%ld,%ld-%ld,%ld): cleared whole instead (ace_multiview_flags_whole_clear)",
            static_cast<void*>(res), n, r[0].left, r[0].top, r[0].right, r[0].bottom);
    return true;
}
void STDMETHODCALLTYPE viewportsHook(List* l, UINT n, const D3D12_VIEWPORT* v) {
    HookClock clock(kHookLists);
    if (ownCalls) return viewportsOriginal(l, n, v);
    grp_flush(l, kGrpRaster);
    ListState& s = state_of(l);
    D3D12_VIEWPORT wide[2];
    s.flagsPass = false;
    if (n == 2 && v)
        if (const uint64_t w = quarter_target_width(s); w && quarter_stereo_widen(v, w, wide)) {
            quarter_widened(s, v[0], w);
            v = wide;
            s.flagsPass = s.targetRoomsN != 0;  // (a flags pass is a room's: a plain target's is only widened)
        }
    s.stereo = is_active() && opts.bind && opts.rooms && geometryKnown.load(std::memory_order_acquire) &&
               stereo_viewports(n, v);
    if (s.stereo && flagsTestAll.load(std::memory_order_relaxed)) s.flagsPass = true;
    s.vpCount = n;
    if (n && v) s.vp0 = v[0];
    s.vpN = v ? std::min<UINT>(n, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) : 0;
    if (s.vpN) std::memcpy(s.vps, v, s.vpN * sizeof(*v));
    s.flagsTwoVp = false;
    if (!s.stereo) return put_viewports(l, s, n, v);
    s.eyes[0] = v[0];
    s.eyes[1] = v[1];
    bump(kStereoPasses);
    if (s.flagsPass && switches_now().twoViewports) {  // (candidate fix: the eyes as the replay draws them)
        s.flagsTwoVp = true;
        ghostTwoVpPasses.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<bool> twoVpSaid{false};
        if (!twoVpSaid.exchange(true))
            log_line(
                "d3d12 multiview: flags: a widened flags pass keeps two viewports (ace_multiview_flags_two_viewports "
                "or the ghost bisect): the eyes drawn with the game's two, the four bound only around its focus draws");
        return bind_two(l, s);
    }
    set_four(l, s);
}

void STDMETHODCALLTYPE scissorsHook(List* l, UINT n, const D3D12_RECT* r) {
    HookClock clock(kHookLists);
    if (ownCalls) return scissorsOriginal(l, n, r);
    grp_flush(l, kGrpRaster);
    ListState& s = state_of(l);
    D3D12_RECT wide[2];
    if (n == 2 && r)
        if (const uint64_t w = quarter_target_width(s); w && quarter_stereo_widen(r, w, wide)) r = wide;
    s.scN = r ? std::min<UINT>(n, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) : 0;
    if (s.scN) std::memcpy(s.scs, r, s.scN * sizeof(*r));
    if (n == 2 && r) {
        s.eyeRects[0] = r[0];
        s.eyeRects[1] = r[1];
        s.eyeRectsSet = true;
        if (s.stereo) return s.flagsTwoVp ? bind_two(l, s) : set_four(l, s);
    } else {
        s.eyeRectsSet = false;
    }
    put_scissors(l, s, n, r);
}

void om_bind(List* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
             const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    ListState& s = state_of(l);
    finish_pass(l, s);
    flush_writes(s);
    s.ghostPassDraws = 0;
    s.targetRoomsN = 0;
    s.plainTarget = nullptr;
    s.plainTargetWidth = 0;
    if (opts.widenQuarterStereo && is_active() && n && rts)
        if (PlainRtv p; width_rtv(rts[0], p)) s.plainTarget = p.resource, s.plainTargetWidth = p.w;
    s.targetsSingle = false;
    s.roomTargets = false;
    s.debugTarget = nullptr;
    s.passFocusDraws = 0;
    s.rtN = 0;
    s.dsBound = s.dsRoom = false;
    s.dsRoomResource = nullptr;
    s.dsReadOnly = false;
    s.rtFirst = nullptr;
    s.finalTarget = {};
    s.plainTargetsN = 0;
    s.maskRt = {};
    s.plainRt = {};
    s.maskWriteRt = nullptr;
    s.compBound = false;  // (the game binds its own: our focus textures' targets are gone with it)
    s.compMiss = kCompSkipNone;
    s.compDs = nullptr;
    std::fill(std::begin(s.compRt), std::end(s.compRt), nullptr);
    if (mask_writers_on() && (!n || rts) && n <= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        for (UINT i = 0; i < n && !s.maskWriteRt; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = single ? rts[0] : rts[i];
            if (single) h.ptr += static_cast<SIZE_T>(i) * rtvStep;
            if (ID3D12Resource* t = mask_writer_view(h); mask_writer_slot(t) >= 0) s.maskWriteRt = t;
        }
        if (ds && !s.maskWriteRt)
            if (ID3D12Resource* t = mask_writer_view(*ds); mask_writer_slot(t) >= 0) s.maskWriteRt = t;
    }
    if (!opts.postChain && n == 1 && rts && !ds && any_rtv(rts[0], s.plainRt)) s.plainRtv = rts[0];
    if (opts.screenMasks && n == 1 && rts && mask_rtv(rts[0], s.maskRt)) {
        s.maskRtv = rts[0];
        s.maskRtDepth = ds != nullptr;
    }
    if (aa_auto() && (!n || rts) && n <= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        for (UINT i = 0; i < n; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = single ? rts[0] : rts[i];
            if (single) h.ptr += static_cast<SIZE_T>(i) * rtvStep;
            if (ID3D12Resource* t = aa_target_of(h)) s.plainTargets[s.plainTargetsN++] = t;
        }
        if (ds)
            if (ID3D12Resource* t = aa_target_of(*ds)) s.plainTargets[s.plainTargetsN++] = t;
    }
    s.otherRts = static_cast<uint8_t>(std::min<UINT>(n, 8) + (ds ? 1 : 0));  // (until the views are looked at)
    s.roomRts = 0;
    s.roomDepth = false;
    if (!is_active() || !opts.bind || n > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT || (!n && !ds) || (n && !rts))
        return omOriginal(l, n, rts, single, ds);
    D3D12_CPU_DESCRIPTOR_HANDLE ours[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
    D3D12_CPU_DESCRIPTOR_HANDLE seconds[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    View rtViews[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT], dsView;  // (focus textures: their views made alike)
    int room = 0, other = 0;
    ID3D12Resource* first = nullptr;  // the debug compose's candidate: the bound room target most like a lit colour
    int bestRank = 0;
    ID3D12Resource* anyRoom = nullptr;  // (the post's output when no room target is colour-like)
    for (UINT i = 0; i < n; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = single ? rts[0] : rts[i];
        if (single) h.ptr += static_cast<SIZE_T>(i) * rtvStep;
        View v;
        if (view_of(h, v) && !v.depth) {
            ours[i] = v.both;
            seconds[i] = v.second;
            rtViews[i] = v;
            s.targetRooms[s.targetRoomsN++] = v.resource;
            if (!anyRoom) anyRoom = v.resource;
            Room bound;
            if (room_of(v.resource, &bound) && colour_rank(bound.format) > bestRank) {
                bestRank = colour_rank(bound.format);
                first = v.resource;
            }
            ++room;
        } else {
            ours[i] = h;
            ++other;
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE oursDepth{}, secondDepth{};
    bool depthRoom = false;
    if (ds) {
        View v;
        if (view_of(*ds, v) && v.depth) {
            oursDepth = v.both;
            secondDepth = v.second;
            dsView = v;
            s.dsRoomResource = v.resource;
            lastDepthRoom.store(v.resource, std::memory_order_relaxed);  // (the AO diagnostics name it)
            s.dsReadOnly = v.readOnlyDepth;
            s.targetRooms[s.targetRoomsN++] = v.resource;
            depthRoom = true;
            ++room;
        } else {
            ++other;
        }
    }
    {
        Room bound{};
        s.roomFormat = first && room_of(first, &bound) ? bound.format : DXGI_FORMAT_UNKNOWN;
        s.roomRts = static_cast<uint8_t>(room - (depthRoom ? 1 : 0));
        if (mvl_on())  // ([experiment] ace_msaa_vectors_log: a fmt 35 room's writers named)
            for (uint32_t i = 0; i < s.targetRoomsN; ++i) mvl_room_bound(s, s.targetRooms[i], 0);
        for (uint32_t i = 0; mvv_on() && i < s.targetRoomsN; ++i)
            mvv_wrote(s.targetRooms[i], l, "bound as a render target or depth");  // (a target: written)
        s.roomDepth = depthRoom;
        s.otherRts = static_cast<uint8_t>(other);
    }
    if (!room && n == 1 && !ds && (opts.stages & kStagePost) && plain_rtv(rts[0], s.finalTarget))
        s.finalRtv = rts[0];  // (a final pass's candidate: one plain display-format target)
    if (!room) return omOriginal(l, n, rts, single, ds);
    if (other) {  // all or none: render targets of one array size (D3D12 takes the array index for all of them)
        s.targetsSingle = true;
        if (say(kSayMixed, 8))
            logf("d3d12 multiview: a pass binds %d room target(s) and %d other(s): left as bound, no focus views in it",
                 room, other);
        return omOriginal(l, n, rts, single, ds);
    }
    s.roomTargets = true;
    s.debugTarget = first;
    s.debugState = D3D12_RESOURCE_STATE_RENDER_TARGET;  // (bound as a render target: D3D12 asks it to be in that state)
    s.rtN = n;
    std::memcpy(s.rtBoth, ours, n * sizeof(ours[0]));
    std::memcpy(s.rtSecond, seconds, n * sizeof(seconds[0]));
    s.dsBound = ds != nullptr;
    s.dsRoom = depthRoom;
    s.dsBoth = ds ? (depthRoom ? oursDepth : *ds) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    s.dsSecond = secondDepth;
    if (s.comp) {  // (focus textures: the pass's focus views go to its rooms' textures, every one, or none)
        auto view = [&](const View& v, Companion*& c, D3D12_CPU_DESCRIPTOR_HANDLE& out) {
            c = comp_of(s, v.resource);
            if (!c) return s.compMiss = kCompSkipNoTexture, false;
            if (v.mip) return s.compMiss = kCompSkipMip, false;
            if (!comp_view(*c, v.format, v.dsvFlags, out)) return s.compMiss = kCompSkipNoView, false;
            return true;
        };
        for (UINT i = 0; i < n && !s.compMiss; ++i) view(rtViews[i], s.compRt[i], s.rtSecond[i]);
        if (!s.compMiss && ds && !depthRoom) s.compMiss = kCompSkipDepth;
        if (!s.compMiss && depthRoom) view(dsView, s.compDs, s.dsSecond);
        if (s.compMiss) {  // (none: slice 1's views kept, never a mix; its focus draws are skipped, counted)
            std::memcpy(s.rtSecond, seconds, n * sizeof(seconds[0]));
            s.dsSecond = secondDepth;
            std::fill(std::begin(s.compRt), std::end(s.compRt), nullptr);
            s.compDs = nullptr;
        }
    }
    s.rtFirst = first ? first : anyRoom;
    omOriginal(l, n, ours, FALSE, ds ? (depthRoom ? &oursDepth : ds) : nullptr);
    // A flags pass ends when another target is bound with the viewports kept (its next draws aren't split for it).
    if (s.flagsPass && !flagsTestAll.load(std::memory_order_relaxed)) {
        AcquireSRWLockShared(&flagsLock);
        s.flagsPass = s.targetRoomsN && flagsRooms.has(s.targetRooms[0]);
        ReleaseSRWLockShared(&flagsLock);
    }
    if (s.flagsTwoVp && !s.flagsPass) {  // (the viewports kept for a pass that isn't a flags pass: its four views)
        s.flagsTwoVp = false;
        if (s.stereo) set_four(l, s);
    }
}
// Live eyes, targets bound: viewports set before them scaled (or put back) to match the pass, its handles kept.
void live_bound(List* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    ListState& s = state_of(l);
    live_targets(s, n, rts, single, ds);
    LiveEyes le;
    if (s.liveScaled == live_pass(s, le) || !s.vpN) return;
    if (s.stereo && !s.flagsTwoVp) {
        set_four(l, s);
        return;
    }
    put_viewports(l, s, s.vpN, s.vps);
    if (s.scN) put_scissors(l, s, s.scN, s.scs);
}
void STDMETHODCALLTYPE omHook(List* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                              const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    HookClock clock(kHookLists);
    if (ownCalls) return omOriginal(l, n, rts, single, ds);
    grp_flush(l, kGrpTargets);
    om_bind(l, n, rts, single, ds);
    state_of(l).chainTarget = opts.liveEyes && opts.liveMirror && liveMirrorFix.load(std::memory_order_relaxed)
                                  ? live_chain_target(n, rts)
                                  : nullptr;
    state_of(l).tagTarget =
        opts.liveEyes && liveArmed.load(std::memory_order_relaxed) ? live_chain_target(n, rts) : nullptr;
    if (opts.liveEyes) {
        live_bound(l, n, rts, single, ds);
        live_mixed_targets(state_of(l), n, rts, single);
    }
    // A quarter-width pair set before its target was bound: widened now (its scissors too). Room targets bound as the
    // game bound them (a mixed pass) stay as before; a target that isn't a room is widened too.
    ListState& s = state_of(l);
    if (s.targetRoomsN && !s.roomTargets) return;
    if (const uint64_t w = quarter_target_width(s); w && s.vpN == 2) {
        const D3D12_VIEWPORT was[2] = {s.vps[0], s.vps[1]};
        D3D12_VIEWPORT wide[2];
        if (quarter_stereo_widen(was, w, wide)) {
            viewportsHook(l, 2, wide);
            if (!s.targetRoomsN) quarter_widened(s, was[0], w);
            s.flagsPass = s.targetRoomsN != 0;  // (widened here: viewportsHook saw a pair already the halves' width)
            if (s.scN == 2) {
                const D3D12_RECT rects[2] = {s.scs[0], s.scs[1]};
                scissorsHook(l, 2, rects);
            }
        }
    }
}

void STDMETHODCALLTYPE clearRtvHook(List* l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT c[4], UINT n,
                                    const D3D12_RECT* r) {
    HookClock clock(kHookLists);
    grp_flush(l, kGrpClear);
    {
        D3D12_RECT liveRects[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];  // (live eyes: in the region)
        clearRtvOriginal(l, h, c, n, live_clear_rects(state_of(l), h, n, r, liveRects));
    }
    if (!ownCalls && opts.liveEyes && liveArmed.load(std::memory_order_relaxed))
        if (PlainRtv p; plain_rtv(h, p) && p.resource) live_image_written_tag(p.resource, kTagClear, "a clear of it");
    if (!ownCalls && (flagsRoomsN.load(std::memory_order_relaxed) || flagsTestAll.load()))
        if (View gv; view_of(h, gv) && !gv.depth) {
            ghost_clear_seen(l, state_of(l), gv.resource, kClearRtv, n, r);
            ghost_colour_value(gv.resource, c);
            if (!n) ghost_marker_clear(state_of(l), gv.resource);  // (the probe's frame marker)
        }
    if (!ownCalls && n && r && (flagsRoomsN.load(std::memory_order_relaxed) || flagsTestAll.load()))
        flags_rect_clear(l, h, c, n, r);
    if (!ownCalls && aa_auto())
        if (ID3D12Resource* t = aa_target_of(h)) note_any_write(state_of(l), t);
    if (mvv_on()) mvv_wrote(aa_target_of(h), l, "a render target clear");  // ([experiment] framegen_msaa_vectors)
    if (!ownCalls && mask_writers_on())
        mask_writer_seen(l, state_of(l), mask_writer_view(h), "a render target clear", nullptr, false);
    View v;
    if (!ownCalls && is_active() && view_of(h, v) && !v.depth) {
        if (!slice1_kept(state_of(l))) {  // (the GPU profile's P2 or the ghost bisect: slice 1 not kept)
            flush_writes(state_of(l));
            return note_write(&state_of(l), v.resource, false, nullptr,
                              "the GPU profile's P2 or the ghost bisect's slice-1 phase (slice 1 not cleared)");
        }
        if (ListState& s = state_of(l); s.comp) {  // (focus textures: the room's texture cleared whole instead)
            Companion* t = comp_of(s, v.resource);
            D3D12_CPU_DESCRIPTOR_HANDLE th{};
            if (!t || v.mip || !comp_view(*t, v.format, v.dsvFlags, th)) {
                comp_skip(!t ? kCompSkipNoTexture : v.mip ? kCompSkipMip : kCompSkipNoView);
                flush_writes(s);
                return note_write(&s, v.resource, false, nullptr, "a clear whose room has no focus texture view");
            }
            comp_need(l, s, *t, D3D12_RESOURCE_STATE_RENDER_TARGET);
            clearRtvOriginal(l, th, c, 0, nullptr);
        } else {
            clearRtvOriginal(l, v.second, c, 0, nullptr);
        }
        bump(kSliceClears);
        flush_writes(state_of(l));
        note_write(&state_of(l), v.resource, true);
    }
}
void STDMETHODCALLTYPE clearDsvHook(List* l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT depth,
                                    UINT8 stencil, UINT n, const D3D12_RECT* r) {
    HookClock clock(kHookLists);
    grp_flush(l, kGrpClear);
    {
        D3D12_RECT liveRects[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];  // (as clearRtvHook)
        clearDsvOriginal(l, h, f, depth, stencil, n, live_clear_rects(state_of(l), h, n, r, liveRects));
    }
    if (!ownCalls && (flagsRoomsN.load(std::memory_order_relaxed) || flagsTestAll.load()))
        flags_dsv_clear(l, h, f, depth, stencil, n, r);
    if (!ownCalls && aa_auto())
        if (ID3D12Resource* t = aa_target_of(h)) note_any_write(state_of(l), t);
    if (mvv_on()) mvv_wrote(aa_target_of(h), l, "a depth clear");  // ([experiment] framegen_msaa_vectors)
    View v;
    if (!ownCalls && is_active() && view_of(h, v) && v.depth) {
        if (!slice1_kept(state_of(l))) {  // (the GPU profile's P2 or the ghost bisect: slice 1 not kept)
            flush_writes(state_of(l));
            return note_write(&state_of(l), v.resource, false, nullptr,
                              "the GPU profile's P2 or the ghost bisect's slice-1 phase (slice 1 not cleared)");
        }
        if (ListState& s = state_of(l); s.comp) {  // (as clearRtvHook)
            Companion* t = comp_of(s, v.resource);
            D3D12_CPU_DESCRIPTOR_HANDLE th{};
            if (!t || v.mip || !comp_view(*t, v.format, v.dsvFlags, th)) {
                comp_skip(!t ? kCompSkipNoTexture : v.mip ? kCompSkipMip : kCompSkipNoView);
                flush_writes(s);
                return note_write(&s, v.resource, false, nullptr, "a clear whose room has no focus texture view");
            }
            comp_need(l, s, *t, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            clearDsvOriginal(l, th, f, depth, stencil, 0, nullptr);
            if (!n)
                focus_corners_clear(l, s, th, f, depth);  // ([experiment] multiview_focus_mask: after a whole clear)
        } else {
            clearDsvOriginal(l, v.second, f, depth, stencil, 0, nullptr);
            if (!n && !v.mip) focus_corners_clear(l, state_of(l), v.second, f, depth);  // (a mip: not a view's depth)
        }
        bump(kSliceClears);
        flush_writes(state_of(l));
        note_write(&state_of(l), v.resource, true);
    }
}

// A stereo draw into the room targets that couldn't be doubled: a blocker (no doubling from the next frame until the
// frames are clean again); in a doubling list it is drawn by the game's pipeline among twin-drawn eyes (mixed).
// Counted by cause (BlockCause) for the per-second doubling line; its line said up to kMixedSaidEach times per reason
// (`key`: the cause, or an ExecuteIndirect's own reason), so a later reason is never hidden by an earlier one's lines.
void not_doubled(const ListState& s, BlockCause cause, const char* why, bool counted, int key) {
    if (!counted) stereoRoomDraws.fetch_add(1, std::memory_order_relaxed);
    blockers.fetch_add(1, std::memory_order_relaxed);
    blockedBy[cause].fetch_add(1, std::memory_order_relaxed);
    if (!s.doubling) return;
    mixedDraws.fetch_add(1, std::memory_order_relaxed);
    if (mixedSaid[key < 0 ? cause : key].fetch_add(1, std::memory_order_relaxed) < kMixedSaidEach)
        logf(
            "d3d12 multiview: doubling: a stereo draw in a doubling list drawn by the game's pipeline (%s): this "
            "frame's eyes mix the two pipeline sets (its focus image held); doubling off from the next frame",
            why);
}
// A stereo pipeline drawn into the room targets whose twin was refused: doubling off for the session (said once).
void refused_drawn(ID3D12PipelineState* pso, PipeKind k) {
    if (refusedDrawn.load()) return;
    std::string why = k == kPipeRootRefused ? "its root signature has no parameter of ours, or no twin could be queued"
                                            : refused_why(pso);
    char head[64];
    std::snprintf(head, sizeof(head), "pipeline %p's twin refused: ", static_cast<void*>(pso));
    {
        std::lock_guard<std::mutex> lock(refusedLock);
        refusedWhy = head + (why.empty() ? std::string("?") : why);
    }
    refusedDrawn.store(true);
}
// Each pipeline that reads a flags room (a room a widened quarter-width pair drew: quarter_widened) named once, with
// its shaders' hashes (48 lines at most): which draws read the flags at the pixel (a spray's or a splash's).
SRWLOCK flagsReadLock = SRWLOCK_INIT;
void flags_reader_note(const ListState& s) {
    if (!flagsRoomsN.load(std::memory_order_relaxed) || !s.gamePso || !s.gfxRoot) return;
    AcquireSRWLockShared(&flagsReadLock);
    const bool seen = flagsChecked.count(s.gamePso) != 0 || flagsChecked.size() >= 4096;
    ReleaseSRWLockShared(&flagsReadLock);
    if (seen) return;
    AcquireSRWLockExclusive(&flagsReadLock);
    flagsChecked.insert(s.gamePso);
    ReleaseSRWLockExclusive(&flagsReadLock);
    const std::shared_ptr<const RootShape> shape = shape_of(s.gfxRoot);
    if (!shape) return;
    std::vector<const void*> flagged;
    AcquireSRWLockShared(&flagsLock);
    flagged = flagsRooms.rooms;
    ReleaseSRWLockShared(&flagsLock);
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& ts = shape->params[i];
        if (!ts.table || ts.sampler || ts.unbounded || !s.gfxTables[i]) continue;
        UINT base = 0;
        const std::shared_ptr<HeapRec> heap = heap_at_gpu(s.gfxTables[i], base);
        for (uint32_t k = 0; heap && k < ts.count; ++k) {
            ViewRec rec;
            if (!(ts.used >> k & 1) || base + k >= heap->count ||
                !rec_of(heap->ids[base + k].load(std::memory_order_relaxed), rec) || rec.kind != 1 ||
                std::find(flagged.begin(), flagged.end(), rec.resource) == flagged.end())
                continue;
            AcquireSRWLockExclusive(&flagsReadLock);
            flagsReaders.insert(s.gamePso);
            ReleaseSRWLockExclusive(&flagsReadLock);
            static std::atomic<int> lines{0};
            if (lines.fetch_add(1) >= 48) return;
            std::pair<uint64_t, uint64_t> h{};
            AcquireSRWLockShared(&vsHashLock);
            if (const auto it = vsHashes.find(s.gamePso); it != vsHashes.end()) h = it->second;
            ReleaseSRWLockShared(&vsHashLock);
            logf(
                "d3d12 multiview: flags: pipeline %p (vs %016llx ps %016llx) reads the flags room %p (a %s draw, %u "
                "viewport(s))",
                static_cast<void*>(s.gamePso), static_cast<unsigned long long>(h.first),
                static_cast<unsigned long long>(h.second), static_cast<void*>(rec.resource),
                s.stereo     ? "stereo"
                : s.vpN == 1 ? "one-viewport"
                             : "other",
                s.vpN);
            return;
        }
    }
}
ID3D12PipelineState* before_draw(List* l, ListState& s, uint32_t instances, bool indirect) {
    if (ownCalls) return nullptr;
    if (s.liveClearDue) live_clear(l, s);
    flags_reader_note(s);
    if (ghostProbeOn.load(std::memory_order_relaxed) || s.flagsPass) ghost_draw(l, s);
    if (s.maskWriteRt) mask_writer_seen(l, s, s.maskWriteRt, "a draw into it", s.gamePso, false);
    if (s.stereo && aa_auto()) proj_capture(l, s);
    if (s.stereo && (skyDrawsN.load(std::memory_order_relaxed) || skyRuledN.load(std::memory_order_relaxed)))
        sky_eye_draw(l, s);  // (the sky's eye rows copied; a pipeline carrying the rule unmeasured noted)
    if (s.stereo && skyFogsN.load(std::memory_order_relaxed)) sky_fog_draw(l, s);   // (the log's haze rows copied)
    if (!s.stereo) {
        if (s.roomTargets) {
            bump(kPerEyeDraws);
        }
        if (opts.census && census_sampling() && !census_repeat(s.gamePso, s.gfxRoot)) {  // (lookups in the budget)
            const int64_t t0 = ticks();
            if (census_take(s.gamePso, s.gfxRoot)) {
                if (s.roomTargets) note_room_draw(s, instances);
                census_draw(s);
                censusScanned.fetch_add(1, std::memory_order_relaxed);
            }
            census_spend(t0);
        } else if (opts.census && censusSpent.load(std::memory_order_relaxed) &&
                   censusFrame.load(std::memory_order_relaxed) == frames.load(std::memory_order_relaxed)) {
            censusSkipped.fetch_add(1, std::memory_order_relaxed);
        }
        return nullptr;
    }
    int kind = 0;
    ID3D12PipelineState* twin = focus_twin(s, kind);
    const PipeKind pk = s.gamePso ? kind_of(s.gamePso) : kPipeNeverSeen;
    if (pk == kPipeNotStereo) {  // (one view, e.g. ACE's tyres: the game's pipeline in either mode)
        note_no_twin(s.gamePso, pk, instances);
        return nullptr;
    }
    if (!s.roomTargets) {
        if (!twin) note_no_twin(s.gamePso, pk, instances);
        if (s.targetsSingle) {  // (a room bound beside other targets: drawn as bound, never doubled)
            leftAlone[static_cast<int>(DoubleVerdict::kTargetsNotRooms)].fetch_add(1, std::memory_order_relaxed);
            not_doubled(s, kBlockTargets, "a pass binding room and other targets");
        }
        return nullptr;
    }
    if (!twin && s.doubling && pk == kPipeTwin && s.rootIndex != UINT32_MAX && is_active()) twin = twin_now(s.gamePso);
    if (!twin) {
        note_no_twin(s.gamePso, pk, instances);
        if (pk == kPipeTwinRefused || pk == kPipeRootRefused) refused_drawn(s.gamePso, pk);
        const BlockCause cause = pk == kPipeTwin        ? kBlockTwinNotReady
                                 : pk == kPipeNeverSeen ? kBlockNeverSeen
                                                        : kBlockTwinRefused;
        not_doubled(s, cause,
                    pk == kPipeTwin        ? "its twin not ready"
                    : pk == kPipeNeverSeen ? "a pipeline never seen made"
                                           : "its twin refused");
        return nullptr;
    }
    const DoubleVerdict v = double_verdict(true, opts.secondDraw, instances == UINT32_MAX ? 0 : instances);
    if (v == DoubleVerdict::kSwitchOff) {  // (the A/B: nothing doubled, every eye the game's: not a blocker)
        leftAlone[static_cast<int>(v)].fetch_add(1, std::memory_order_relaxed);
        stereoRoomDraws.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (v != DoubleVerdict::kDouble) {
        leftAlone[static_cast<int>(v)].fetch_add(1, std::memory_order_relaxed);
        not_doubled(s, kBlockInstances, "more than 2^31 instances");
        return nullptr;
    }
    if (opts.focusTextures && list_slot(s) == UINT32_MAX) {  // (no constants made for its list's set any more)
        comp_skip(kCompSkipSlot);
        return nullptr;
    }
    s.flagsSplit = false;
    // (a widened flags pass outside a split list: split when its flag twin is there, else doubled as before)
    const bool flagsOnly = !s.split && s.flagsPass && flagsEyesGame.load(std::memory_order_relaxed);
    // (focus textures: every stereo draw split, the focus views by the flag twin into the textures; never doubled)
    if (s.split || flagsOnly ||
        s.comp) {  // (focus culling's split: the focus-flag twin, or the eyes alone by the game's pipeline)
        std::shared_ptr<Twin> t;
        AcquireSRWLockShared(&twinLock);
        if (const auto it = twins.find(s.gamePso); it != twins.end()) t = it->second;
        ReleaseSRWLockShared(&twinLock);
        s.splitTwin = t ? t->flagPso.load(std::memory_order_acquire) : nullptr;
        s.splitTwinUav = s.splitTwin ? t->writesUav : -1;  // (written before flagPso was published)
        s.splitTwinSky = s.splitTwin && t->flagSky > 0;
        if (flagsOnly) {
            s.flagsSplit = s.splitTwin != nullptr;
            s.flagsTwinRecord = t != nullptr;
            s.flagsFlagRefused = t && t->flagRefused.load();
            static std::atomic<bool> flagsSaid{false};
            if (s.flagsSplit && !flagsSaid.exchange(true))
                logf(
                    "d3d12 multiview: flags: a widened flags pass's stereo draws split "
                    "(ace_multiview_flags_eyes_game=1): "
                    "the eyes by the game's own pipeline (pipeline %p), the focus views by its focus-flag twin %p",
                    static_cast<void*>(s.gamePso), static_cast<void*>(s.splitTwin));
        }
        if (s.comp && !s.splitTwin) {
            comp_skip(kCompSkipNoFlagTwin);
            not_doubled(s, kBlockFlagTwin, "its focus-flag twin not ready (focus textures: every stereo draw split)",
                        indirect);
            return nullptr;
        }
        if (!flagsOnly && !s.comp && !s.splitTwin) {
            if (t && t->flagRefused.load() && !splitOff.exchange(true))
                logf(
                    "d3d12 multiview: focus cull: split OFF for the session (pipeline %p's focus-flag twin refused); "
                    "the "
                    "lists reset from now on double as before",
                    static_cast<void*>(s.gamePso));
            splitBlocked.fetch_add(1, std::memory_order_relaxed);
            splitBlockedFlag.fetch_add(1, std::memory_order_relaxed);
            not_doubled(s, kBlockFlagTwin, "its focus-flag twin not ready (a split list)", indirect);
            return nullptr;
        }
    }
    if (!indirect) stereoRoomDraws.fetch_add(1, std::memory_order_relaxed);
    return twin;
}
// The twin and the focus constants bound for a doubled draw (the eyes and the focus views by its instances' bit 0),
// each only when not bound already: the twin stays bound for the list's next doubled draw (the game's pipeline is bound
// again before any draw that isn't doubled: game_pipeline).
// Focus groups: with `rec`, a recorded draw's twin, constants and mask table taken into it, none bound in the list.
bool focus_pass(List* l, ListState& s, ID3D12PipelineState* twin, GroupDraw* rec) {
    s.focusSlot = list_slot(s);  // (before_draw checked it's there: else the one now, as before)
    if (s.focusSlot == UINT32_MAX) s.focusSlot = frameSlot.load(std::memory_order_acquire);
    shift_slot_used(s, s.focusSlot);
    if (opts.liveEyes) live_mixed_check(s, s.focusSlot);  // (a resize's mixed frame: counted, told by frame())
    // Focus screen masks: a twin reading masks gets our table (its indices copied first: a dispatch of ours, before
    // the twin is bound). In a heap without our table the flag-0 constants (no slot resolved: the eye masks).
    bool masksOff = false;
    s.maskBound = 2;
    if (opts.screenMasks && s.maskIndex != UINT32_MAX) {
        if (s.maskFor != s.gamePso) {
            s.maskInfo = twin_masks(s.gamePso);
            s.maskFor = s.gamePso;
        }
        if (s.maskInfo && !s.maskInfo->reads.empty()) {
            s.maskBound = mask_bind(l, s, *s.maskInfo, s.focusSlot, rec ? &rec->maskTable : nullptr);
            masksOff = s.maskBound != 2;
        }
    }
    if (rec) {
        rec->pso = twin;
        rec->cbvAt = s.rootIndex;
        rec->cbv = cbv_at(s.focusSlot, !masksOff);
        rec->maskAt = s.maskIndex;
        ++s.passFocusDraws;
        return !masksOff;
    }
    if (s.boundTwin != twin) {
        psoOriginal(l, twin);
        s.boundTwin = twin;
        bump(kTwinBinds);
    }
    if (s.cbvSlot != s.focusSlot || s.cbvMasksOff != masksOff) {
        l->SetGraphicsRootConstantBufferView(s.rootIndex, cbv_at(s.focusSlot, !masksOff));
        s.cbvSlot = s.focusSlot;
        s.cbvMasksOff = masksOff;
    }
    ++s.passFocusDraws;
    return !masksOff;  // (false: the flag-0 constants bound, focus views only from an instance's bit)
}

}  // namespace impl
}  // namespace simqvfr::mv12
