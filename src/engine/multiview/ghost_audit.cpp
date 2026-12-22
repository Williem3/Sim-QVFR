// The spray ghost's probe: the audit of our writes to slice 0 of a room.
#include "engine/multiview/ghost_audit.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/ghost_probe.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- the audit of our writes to slice 0 of a room (the probe on) ----
uint64_t ghostAuditSecond[kAuditSites] = {};              // (ghostAuditLock) this second, by site
const void* ghostAuditLast[kAuditSites] = {};
std::atomic<uint64_t> ghostSlice0Ours{0}, ghostSlice0Game{0};  // session totals (the tests)
bool audit_is_game(int site) {  // the game's own write, issued by us (its CopyResource per mip of slice 0)
    return site == kSiteNarrowCopy;
}
bool audit_on_purpose(int site) {  // a fix of ours that clears slice 0 on purpose (the flags keys)
    return site >= kAuditRectWhole;
}
void slice0_audit(int site, ID3D12Resource* r, UINT sub, bool viewHasDesc, bool array, UINT first, UINT n) {
    if (!r || site < 0 || site >= kAuditSites) return;
    Room info{};
    if (!room_of(r, &info)) return;
    const bool slice0 = sub == UINT_MAX ? ghost::view_covers_slice0(viewHasDesc, array, first, n)
                                        : ghost::slice_of(sub, info.mips, 2) == 0;
    if (!slice0) return;
    (audit_is_game(site) ? ghostSlice0Game : ghostSlice0Ours).fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(ghostAuditLock);
    ++ghostAuditSecond[site];
    ghostAuditLast[site] = r;
    if (!audit_is_game(site)) ++ghostSlice0Of[r];
}
// A texture a temporal pass reads or writes: named, a room or not, and our slice-0 writes to it so far.
std::string ghost_tex_text(ID3D12Resource* r) {
    if (!r) return "none";
    Room info{};
    char t[192];
    if (!room_of(r, &info)) {
        const D3D12_RESOURCE_DESC d = real_desc(r);
        std::snprintf(t, sizeof(t), "%p (%llux%u fmt %d) not a room", static_cast<void*>(r),
                      static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format));
        return t;
    }
    uint64_t ours = 0;
    {
        std::lock_guard<std::mutex> lock(ghostAuditLock);
        ghostTemporalTex.insert(r);
        if (const auto it = ghostSlice0Of.find(r); it != ghostSlice0Of.end()) ours = it->second;
    }
    std::snprintf(t, sizeof(t), "%p a room (fmt %d, %u sample(s)), our writes to its slice 0 so far %llu",
                  static_cast<void*>(r), static_cast<int>(info.format), info.samples,
                  static_cast<unsigned long long>(ours));
    return t;
}
// Once per temporal pass and textures: its history and inputs, each a room or not, and our slice-0 writes to them.
void ghost_temporal(const char* pass, const char* const* names, ID3D12Resource* const* tex, int n) {
    uint64_t key = 1469598103934665603ull;
    for (const char* c = pass; *c; ++c) key = (key ^ static_cast<uint8_t>(*c)) * 1099511628211ull;
    for (int i = 0; i < n; ++i) key = (key ^ reinterpret_cast<uintptr_t>(tex[i])) * 1099511628211ull;
    {
        static std::mutex saidLock;
        static SeenOnce<uint64_t, 32> passSaid;
        std::lock_guard<std::mutex> lock(saidLock);
        if (!passSaid.first(key)) return;
    }
    std::string text;
    for (int i = 0; i < n; ++i) text += std::string(i ? "; " : "") + names[i] + " " + ghost_tex_text(tex[i]);
    logf("d3d12 multiview: ghost probe: temporal pass %s: %s", pass, text.c_str());
}
// The state of `r`'s slice 0 set by this list's barriers (exact), or why not.
const char* ghost_exact(const ListState& s, ID3D12Resource* r, D3D12_RESOURCE_STATES& st) {
    if (!r) return "not known";
    if (!is_live(r)) return "released";
    if (state_in_flight(s, r, 0)) return "a split barrier in flight on it";
    if (!state_in_list(s, r, 0, st)) return "its state not set by a barrier in this list (not exact)";
    return nullptr;
}
// The AA's depth, taken where the AA takes it (`route` names how), into the window. (not under ghostLock)
void ghost_aa_depth(List* l, ListState& s, ID3D12Resource* r, const char* route) {
    if (!ghostTaking.load(std::memory_order_relaxed) || !r) return;
    std::lock_guard<std::mutex> lock(ghostLock);
    if (ghostState != 1) return;
    GhostWindow& g = ghostWin;
    if (s.renderPass) return void(g.why[kShotAa] = "inside a render pass");
    D3D12_RESOURCE_STATES st{};
    if (const char* why = ghost_exact(s, r, st)) return void(g.why[kShotAa] = why);
    GhostShot* sh = ghost_slot(kShotAa, l, s, false);
    if (!sh) return;
    const D3D12_RESOURCE_DESC d = real_desc(r);
    const char* why = nullptr;
    const bool ok = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || d.SampleDesc.Count > 1
                        ? ghost_depth_shot(l, s, r, st, *sh, why)
                        : ghost_shot(l, r, 0, st, *sh, why);
    if (!ok) return void(g.why[kShotAa] = why);
    if (g.aaRoute != route) {
        g.aaRoute = route;
        static SeenOnce<const char*, 8> routeSaid;
        if (routeSaid.first(route))
            logf("d3d12 multiview: ghost probe: the AA's depth: %s: texture %p (%llux%u fmt %d, %u sample(s), %s)",
                 route, static_cast<void*>(r), static_cast<unsigned long long>(d.Width), d.Height,
                 static_cast<int>(d.Format), d.SampleDesc.Count, room_of(r) ? "a room" : "not a room");
    }
}
// focus_aa's trigger (aa_run): the game's upscaler inputs (DLSS / FSR): the temporal pass named, its depth taken.
void ghost_upscaler(List* l, ListState& s, ID3D12Resource* const (&in)[3], ID3D12Resource* out) {
    if (!ghostProbeOn.load(std::memory_order_relaxed)) return;
    static const char* const names[4] = {"colour", "depth", "motion", "output (history kept by the upscaler)"};
    ID3D12Resource* const tex[4] = {in[0], in[1], in[2], out};
    ghost_temporal("the upscaler (DLSS / FSR, its inputs as the game hands them)", names, tex, 4);
    bool copied = false;
    {
        AcquireSRWLockShared(&freshLock);
        copied = in[1] && copiedFrom.count(in[1]) != 0;
        ReleaseSRWLockShared(&freshLock);
    }
    ghost_aa_depth(l, s, in[1],
                   room_of(in[1]) ? "the upscaler's depth input, a room itself"
                   : copied       ? "the upscaler's depth input, made by a copy out of a room"
                                  : "the upscaler's depth input, made by a pass (no copy into it seen)");
}
// After a dispatch: the game's MSAA resolve (its t2 depth, t3 history: named; its depth taken), the packing pass (ACE's
// eye velocity and its projection rows taken).
void ghost_dispatch(List* l, ListState& s) {
    if (!ghostProbeOn.load(std::memory_order_relaxed) || !s.gamePso || s.renderPass) return;
    if (const std::shared_ptr<const MsaaPipe> pipe = msaa_pipe(s.gamePso); pipe && pipe->shape.found && s.computeRoot) {
        const dxil::MsaaResolveShape& r = pipe->shape;
        const std::shared_ptr<const RootShape> shape = shape_of(s.computeRoot);
        MsaaPlaces places;
        if (!shape || msaa_places(*shape, r.msReg, r.depthReg, r.historyReg, r.uavReg, places)) return;
        ID3D12Resource* tex[4] = {};
        for (int k = 0; k < 4; ++k) {
            const int param = places.param[k];
            if (param < 0 || param >= 64 || !s.computeTables[param]) return;
            UINT base = 0;
            const std::shared_ptr<HeapRec> heap = heap_at_gpu(s.computeTables[param], base);
            ViewRec rec;
            const UINT at = base + places.at[k];
            if (!heap || at >= heap->count || !rec_of(heap->ids[at].load(std::memory_order_relaxed), rec)) return;
            tex[k] = rec.resource;
        }
        static const char* const names[4] = {"multisampled scene (t0)", "depth (t2)", "history (t3)", "output (u0)"};
        char pass[96];
        std::snprintf(pass, sizeof(pass), "the MSAA resolve (cs %016llx)", static_cast<unsigned long long>(pipe->hash));
        ghost_temporal(pass, names, tex, 4);
        ghost_aa_depth(l, s, tex[1],
                       tex[1] == msaaDepthRoom.load(std::memory_order_relaxed)
                           ? "the MSAA resolve's t2, the multisampled scene depth room itself (a pass reads it)"
                           : "the MSAA resolve's t2");
        return;
    }
    if (!ghostTaking.load(std::memory_order_relaxed)) return;
    const std::shared_ptr<const PackingPass> pp = packing_of(s.gamePso);
    if (!pp || !s.computeRoot) return;
    const std::shared_ptr<const RootShape> shape = shape_of(s.computeRoot);
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    for (size_t i = 0; shape && i < shape->params.size() && i < 64; ++i)
        if (shape->params[i].rootCbv && shape->params[i].cbvReg == pp->enc.cbReg &&
            shape->params[i].cbvSpace == pp->enc.cbSpace && s.computeKind[i] == 3)
            va = s.computeVa[i];
    std::lock_guard<std::mutex> lock(ghostLock);
    if (ghostState != 1) return;
    GhostWindow& g = ghostWin;
    g.enc = pp->enc, g.encSet = true;
    // ACE's eye velocity (the vectors room, slice 0) as the packing pass reads it: once a list and frame.
    if (ID3D12Resource* vectors = aaRoleRoom[2].load(std::memory_order_relaxed)) {
        D3D12_RESOURCE_STATES st{};
        if (const char* why = ghost_exact(s, vectors, st)) {
            g.why[kShotVel] = why;
        } else if (GhostShot* sh = ghost_slot(kShotVel, l, s, false)) {
            const char* why2 = nullptr;
            if (!ghost_shot(l, vectors, 0, st, *sh, why2)) g.why[kShotVel] = why2;
        }
    } else {
        g.why[kShotVel] = "no vectors room known (focus AA's triggers name it: DLAA / FSR)";
    }
    // Its rows (inverse, current, previous, the pixel offset) out of its constant buffer by address: both dispatches.
    if (!va) return void(g.why[kShotRows] = "its constant buffer isn't a root CBV set on this list");
    GhostShot* sh = ghost_slot(kShotRows, l, s, true);
    if (!sh || sh->rows >= 2) return;
    const char* why = nullptr;
    if (!proj_setup()) return void(g.why[kShotRows] = "the projections' copy pipeline isn't there");
    if (!ghost_rb(*sh, 2 * kGhostRowsBytes, why)) return void(g.why[kShotRows] = why);
    if (!ghostRowsBuf) {
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     uint64_t(kGhostSlots) * 2 * kGhostRowsBytes,
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        Own own;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                   IID_PPV_ARGS(&ghostRowsBuf))))
            return void(g.why[kShotRows] = "our rows buffer not made");
    }
    const dxil::CameraMotionEncoding& e = pp->enc;
    if (e.inverse < 0 || e.current < 0 || e.previous < 0 || e.pixelOffsetRow < 0)
        return void(g.why[kShotRows] = "the packing pass's encoding names no rows");
    uint32_t k[24] = {};
    for (uint32_t i = 0; i < 20; ++i)
        k[i] = static_cast<uint32_t>(i < 4    ? e.inverse + static_cast<int>(i)
                                     : i < 8  ? e.current + static_cast<int>(i - 4)
                                     : i < 12 ? e.previous + static_cast<int>(i - 8)
                                              : e.pixelOffsetRow);
    const uint64_t slot = static_cast<uint64_t>(sh - g.shot[kShotRows]);
    const uint64_t at = (slot * 2 + sh->rows) * kGhostRowsBytes;
    Own own;
    l->SetPipelineState(proj.pso.Get());
    l->SetComputeRootSignature(proj.root.Get());
    l->SetComputeRootConstantBufferView(0, va);
    l->SetComputeRoot32BitConstants(1, 24, k, 0);
    l->SetComputeRootUnorderedAccessView(2, ghostRowsBuf->GetGPUVirtualAddress() + at);
    l->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {ghostRowsBuf.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &b);
    l->CopyBufferRegion(sh->rb.Get(), uint64_t(sh->rows) * kGhostRowsBytes, ghostRowsBuf.Get(), at, kGhostRowsBytes);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    l->ResourceBarrier(1, &b);
    restore_compute(l, s);
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
    sh->src = s.gamePso;
    if (++sh->rows == 2) ghost_tagged(*sh);
}

// A pass ended in the window: the flags room's last draw (each flags pass overwrites: the last one stays), and the scene
// depth's slice 0 where a pass that wrote it ends (the last pass in the frame stays).
void ghost_pass_end(List* l, ListState& s) {
    if (!ghostTaking.load(std::memory_order_relaxed) || !s.ghostPassDraws || s.renderPass) return;
    std::lock_guard<std::mutex> lock(ghostLock);
    if (ghostState != 1) return;
    GhostWindow& g = ghostWin;
    const void* marker = ghostMarker.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < s.rtN && i < s.targetRoomsN; ++i) {
        ID3D12Resource* r = s.targetRooms[i];
        if (!is_flags_room(r) || (marker && r != marker)) continue;
        if (state_in_flight(s, r, 0)) return void(g.why[kShotFlagsMade] = "a split barrier in flight on it");
        // (bound and drawn into: RENDER_TARGET, the state D3D12 asks of a render target at a draw)
        D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_RENDER_TARGET;
        state_in_list(s, r, 0, st);
        GhostShot* sh = ghost_slot(kShotFlagsMade, l, s, true);
        if (!sh) return;
        const char* why = nullptr;
        if (!ghost_shot(l, r, 0, st, *sh, why)) g.why[kShotFlagsMade] = why;
        return;
    }
    // The scene depth: a writable depth room of the atlas's width, not a flags one.
    if (!s.dsRoom || s.dsReadOnly || !s.dsRoomResource || is_flags_room(s.dsRoomResource)) return;
    ID3D12Resource* room = s.dsRoomResource;
    if (real_desc(room).Width != 2ull * g.eyeW) return;
    if (state_in_flight(s, room, 0)) return void(g.why[kShotScene] = "a split barrier in flight on the scene depth");
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_DEPTH_WRITE;  // (a writable depth view bound at a draw)
    state_in_list(s, room, 0, st);
    GhostShot* sh = ghost_slot(kShotScene, l, s, true);
    if (!sh) return;
    const char* why = nullptr;
    if (!ghost_depth_shot(l, s, room, st, *sh, why))
        g.why[kShotScene] = why;
    else
        ghostSceneRoom = room;
}
// The flags' reader (a draw by a pipeline that reads a flags room, not into one), its first in this list's frame: the
// flags room, the depth fade and the scene depth, each from a state this list's barriers set.
void ghost_reader(List* l, ListState& s) {
    std::lock_guard<std::mutex> lock(ghostLock);
    if (ghostState != 1) return;
    GhostWindow& g = ghostWin;
    GhostShot* seen = ghost_slot(kShotFlagsSeen, l, s, false);
    if (!seen) return;  // (taken already in this list's frame)
    if (s.renderPass) {
        g.why[kShotFlagsSeen] = g.why[kShotFade] = g.why[kShotSceneSeen] = "inside a render pass";
        return;
    }
    const auto take = [&](int k, ID3D12Resource* r, GhostShot* sh, bool depth) {
        D3D12_RESOURCE_STATES st{};
        const char* why = ghost_exact(s, r, st);
        if (!why && !sh) sh = ghost_slot(k, l, s, false);
        if (!why && sh) {
            if (depth)
                ghost_depth_shot(l, s, r, st, *sh, why);
            else
                ghost_shot(l, r, 0, st, *sh, why);
        }
        if (why) g.why[k] = why;
    };
    ID3D12Resource* flags =
        static_cast<ID3D12Resource*>(const_cast<void*>(ghostMarker.load(std::memory_order_relaxed)));
    if (!flags)
        g.why[kShotFlagsSeen] = "no marker room yet";
    else
        take(kShotFlagsSeen, flags, seen, false);
    if (ID3D12Resource* fade = ghostFadeTex.load(std::memory_order_relaxed))
        take(kShotFade, fade, nullptr, false);
    else
        g.why[kShotFade] = "no depth fade named (a single-sample 32-bit float room an index names: focus_screen_masks)";
    if (ghostSceneRoom)
        take(kShotSceneSeen, ghostSceneRoom, nullptr, true);
    else
        g.why[kShotSceneSeen] = "no scene depth copied yet";
}
std::atomic<uint64_t> ghostFlagsDrawsSecond{0};
void flags_whole_clear(List* l, ListState& s) {
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    static std::atomic<int> saidWhy{0};
    if (s.renderPass) {
        if (saidWhy.fetch_add(1) < 2)
            log_line("d3d12 multiview: flags: the whole clear not made: the flags pass is inside a render pass");
        return;
    }
    for (uint32_t i = 0; i <= s.rtN && i < s.targetRoomsN; ++i) {
        const bool depth = i == s.rtN;
        ID3D12Resource* r = s.targetRooms[i];
        if (depth && (!s.dsRoom || s.dsReadOnly || r != s.dsRoomResource)) continue;
        if (!is_flags_room(r)) continue;
        float colour[4] = {0, 0, 0, 0}, dv = 0;
        uint8_t stencil = 0;
        bool valueSeen = false;
        {
            std::lock_guard<std::mutex> lock(ghostLogLock);
            uint64_t& at = wholeClearedFrame[r];
            if (at == now) continue;
            at = now;
            for (const GhostRoomLog& g : ghostRooms)
                if (g.room == r && (g.depthValueSeen || g.colourSeen)) {
                    valueSeen = true, dv = g.depthValue, stencil = g.stencilValue;
                    std::memcpy(colour, g.colour, sizeof(colour));
                }
        }
        // (bound at a draw: RENDER_TARGET / DEPTH_WRITE, as D3D12 asks; a barrier of this list saying else: not ours)
        D3D12_RESOURCE_STATES st = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
        const D3D12_RESOURCE_STATES bound = st;
        if (state_in_flight(s, r, 0) || (state_in_list(s, r, 0, st) && st != bound)) {
            if (saidWhy.fetch_add(1) < 4)
                logf("d3d12 multiview: flags: the whole clear of room %p not made: its state in this list isn't %s",
                     static_cast<void*>(r), depth ? "DEPTH_WRITE" : "RENDER_TARGET");
            continue;
        }
        {
            Own own;
            if (depth) {
                Room info;
                room_of(r, &info);
                const bool hasStencil =
                    info.format == DXGI_FORMAT_R24G8_TYPELESS || info.format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                    info.format == DXGI_FORMAT_R32G8X24_TYPELESS || info.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
                const D3D12_CLEAR_FLAGS cf =
                    hasStencil ? D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAG_DEPTH;
                clearDsvOriginal(l, s.dsBoth, cf, dv, stencil, 0, nullptr);
                if (s.compDs) {  // (focus textures: the room's texture too)
                    comp_need(l, s, *s.compDs, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                    clearDsvOriginal(l, s.dsSecond, cf, dv, stencil, 0, nullptr);
                }
            } else {
                clearRtvOriginal(l, s.rtBoth[i], colour, 0, nullptr);
                if (s.compRt[i]) {
                    comp_need(l, s, *s.compRt[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
                    clearRtvOriginal(l, s.rtSecond[i], colour, 0, nullptr);
                }
            }
        }
        if (ghostProbeOn.load(std::memory_order_relaxed)) slice0_audit(kAuditWholeClear, r, 0);
        if (ghostWholeClears.fetch_add(1, std::memory_order_relaxed) < 2)
            logf(
                "d3d12 multiview: flags: whole clear (ace_multiview_flags_whole_clear or the ghost bisect): flags %s "
                "room %p cleared whole, both slices, at the first draw of the frame's first widened flags pass, with "
                "%s "
                "(%s)",
                depth ? "depth" : "colour", static_cast<void*>(r), valueSeen ? "the game's own clear value" : "0",
                depth ? (valueSeen ? std::to_string(dv).c_str()
                                   : "no DSV clear of it seen: 0, ACE's far with its inverted depth")
                      : (std::to_string(colour[0]) + "," + std::to_string(colour[1]) + "," + std::to_string(colour[2]) +
                         "," + std::to_string(colour[3]))
                            .c_str());
    }
}
void ghost_draw(List* l, ListState& s) {
    ++s.ghostPassDraws;
    const bool probe = ghostProbeOn.load(std::memory_order_relaxed);
    if (s.flagsPass && s.roomTargets && switches_now().widen && switches_now().wholeClear) {
        if (s.grp.draws) group_flush(l, s, kGrpOurs);
        flags_whole_clear(l, s);
    }
    if (!probe) return;
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    const bool intoFlags = s.flagsPass || (s.roomTargets && s.targetRoomsN && is_flags_room(s.targetRooms[0]));
    if (intoFlags) {
        ++s.ghostFlagsDraws;
        ghostFlagsDrawsSecond.fetch_add(1, std::memory_order_relaxed);
        if (ghostFlagsDrawFrame.load(std::memory_order_relaxed) != now) ghostFlagsDrawFrame.store(now);
        return;
    }
    if (s.gamePso != s.ghostPso) {
        s.ghostPso = s.gamePso;
        s.ghostReader = s.gamePso && flags_reader_is(s.gamePso);
    }
    if (!s.ghostReader) return;
    if (ghostCompositeFrame.load(std::memory_order_relaxed) != now) ghostCompositeFrame.store(now);
    if (ghostTaking.load(std::memory_order_relaxed)) ghost_reader(l, s);
}
// A copy the game made: into a flags room (the clears log), or the AA's depth (a depth room's left eye copied into a
// texture outside the room, taken after the copy in the COPY_DEST its list's barrier set: exact) in the window.
void ghost_copy_seen(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, const D3D12_TEXTURE_COPY_LOCATION* src,
                     const D3D12_BOX* box) {
    if (!dst || !src || !dst->pResource || !src->pResource) return;
    ListState& s = state_of(l);
    const D3D12_RECT rect = box ? D3D12_RECT{static_cast<LONG>(box->left), static_cast<LONG>(box->top),
                                             static_cast<LONG>(box->right), static_cast<LONG>(box->bottom)}
                                : D3D12_RECT{};
    ghost_clear_seen(l, s, dst->pResource, kClearCopy, box ? 1 : 0, box ? &rect : nullptr);
    if (!ghostTaking.load(std::memory_order_relaxed) || s.renderPass) return;
    if (dst->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX || dst->SubresourceIndex ||
        src->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX || src->SubresourceIndex || (box && box->left) ||
        room_of(dst->pResource))
        return;
    Room info;
    if (!room_of(src->pResource, &info) || info.samples != 1) return;
    const auto r32 = [](DXGI_FORMAT f) {
        return f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_R32_FLOAT || f == DXGI_FORMAT_D32_FLOAT;
    };
    if (!r32(info.format) || !r32(real_desc(dst->pResource).Format)) return;
    ghost_aa_depth(l, s, dst->pResource, "a copy of a depth room's left eye into a texture outside the room");
}

// The bisect's clock and the probe's windows (each frame: ghost_frame).
constexpr uint32_t kGhostPhaseMs = 20000;
constexpr uint64_t kGhostEvery = 60, kGhostReadAfter = 8, kGhostWindowFrames = 4;
// The window read back and compared (a worker thread of its own, 8 frames after it closed): a frame's truth only
// against the same ACE frame's reader (ghost::pair_by_frame), how many the pairing before would have mixed.
struct GhostMeasure {
    ghost::Pairing p;
    uint32_t pairs = 0, cross = 0, oursPairs = 0;
    uint64_t n = 0, m = 0, u = 0, texels = 0;
    const char* why = nullptr;
};
void ghost_compare() {
    GhostWindow& g = ghostWin;  // (ours alone while ghostState is 3)
    const uint8_t* mapped[kShots][kGhostSlots] = {};
    ghost::Tagged tag[kShots][kGhostSlots];
    int slotOf[kShots][kGhostSlots] = {}, tn[kShots] = {};
    for (int k = 0; k < kShots; ++k)
        for (int i = 0; i < g.n[k]; ++i) {
            GhostShot& sh = g.shot[k][i];
            if (!sh.taken || !sh.rb) continue;
            const D3D12_RANGE range{0, k == kShotRows ? 2 * kGhostRowsBytes : static_cast<SIZE_T>(sh.pitch) * sh.h};
            void* q = nullptr;
            if (FAILED(sh.rb->Map(0, &range, &q))) continue;
            mapped[k][i] = static_cast<const uint8_t*>(q);
            slotOf[k][tn[k]] = i;
            tag[k][tn[k]++] = {sh.frame, (sh.submit << 24) | (sh.record & 0xFFFFFF), sh.ourFrame};
        }
    const auto shotAt = [&](int k, int t) -> const GhostShot& { return g.shot[k][slotOf[k][t]]; };
    const auto image = [&](int k, int t) { return ghost::Image{mapped[k][slotOf[k][t]], shotAt(k, t).pitch}; };
    const auto measure = [&](int truthK, int seenK) {
        GhostMeasure r;
        r.p = ghost::pair_by_frame(tag[truthK], tn[truthK], tag[seenK], tn[seenK]);
        for (const ghost::Quad& q : r.p.quads) {
            const GhostShot *t1 = &shotAt(truthK, q.truth1), *s1 = &shotAt(seenK, q.seen1),
                            *t0 = &shotAt(truthK, q.truth0), *s0 = &shotAt(seenK, q.seen0);
            if (t1->bpp != s1->bpp || t0->bpp != s0->bpp || t0->bpp != t1->bpp) {
                r.why = "different texel sizes";
                continue;
            }
            const UINT w = std::min({t1->w, s1->w, t0->w, s0->w}), h = std::min({t1->h, s1->h, t0->h, s0->h});
            const ghost::Compare c = ghost::compare(image(truthK, q.truth0), image(seenK, q.seen0),
                                                    image(truthK, q.truth1), image(seenK, q.seen1), w, h, t1->bpp);
            ++r.pairs;
            r.n += c.differ, r.m += c.stale, r.u += c.frozen, r.texels += c.texels;
        }
        const ghost::Pairing ours = ghost::pair_by_our_frame(tag[truthK], tn[truthK], tag[seenK], tn[seenK]);
        r.oursPairs = static_cast<uint32_t>(ours.quads.size());
        r.cross = ghost::cross_frame_pairs(ours, tag[truthK], tag[seenK]);
        return r;
    };
    const auto whyNone = [&](int k) { return g.why[k] ? g.why[k] : "none taken in the window"; };
    const auto pairText = [&](const GhostMeasure& r, int truthK, int seenK) {
        char t[400];
        if (!r.pairs) {
            std::snprintf(t, sizeof(t),
                          "not compared (%s; %u frame(s) seen, dropped %u: %u unresolved, %u without "
                          "the truth's frame, %u without the frame before)",
                          !tn[seenK]    ? whyNone(seenK)
                          : !tn[truthK] ? whyNone(truthK)
                          : r.why       ? r.why
                                        : "no ACE frame with both and the frame before",
                          r.p.seenFrames, r.p.dropped(), r.p.unresolved, r.p.noTruth, r.p.noBefore);
            return std::string(t);
        }
        const double per = static_cast<double>(r.texels) / r.pairs;
        std::snprintf(t, sizeof(t),
                      "%u pair(s) of one ACE frame (dropped %u: %u unresolved, %u without the truth's frame, %u "
                      "without the frame before): differ %.0f, matching the frame before's and not this one M %.0f, "
                      "unchanged while the truth changed U %.0f a pair (of %.0f px); by our frame counter %u of %u "
                      "pair(s) would mix ACE frames",
                      r.pairs, r.p.dropped(), r.p.unresolved, r.p.noTruth, r.p.noBefore,
                      static_cast<double>(r.n) / r.pairs, static_cast<double>(r.m) / r.pairs,
                      static_cast<double>(r.u) / r.pairs, per, r.cross, r.oursPairs);
        return std::string(t);
    };
    const GhostMeasure flags = measure(kShotFlagsMade, kShotFlagsSeen);
    const GhostMeasure fade = measure(kShotScene, kShotFade);
    const GhostMeasure sceneSeen = measure(kShotScene, kShotSceneSeen);
    const GhostMeasure aa = measure(kShotScene, kShotAa);
    // The velocity check: each ACE frame with the scene depth, ACE's eye velocity and both packing rows.
    ghost::Velocity vel;
    uint32_t velFrames = 0;
    const char* velWhy = nullptr;
    if (!g.encSet) velWhy = "no packing pass dispatched in the window";
    for (int v = 0; v < tn[kShotVel] && !velWhy; ++v) {
        const uint64_t f = tag[kShotVel][v].frame;
        if (!f) continue;
        int scene = -1, rows = -1;
        for (int t = 0; t < tn[kShotScene]; ++t)
            if (tag[kShotScene][t].frame == f && (scene < 0 || tag[kShotScene][t].order > tag[kShotScene][scene].order))
                scene = t;
        for (int t = 0; t < tn[kShotRows]; ++t)
            if (tag[kShotRows][t].frame == f) rows = t;
        if (scene < 0 || rows < 0) continue;
        const GhostShot& vs = shotAt(kShotVel, v);
        const GhostShot& ds = shotAt(kShotScene, scene);
        if (vs.format != DXGI_FORMAT_R16G16_FLOAT && vs.format != DXGI_FORMAT_R16G16_TYPELESS &&
            vs.format != DXGI_FORMAT_R32G32_FLOAT && vs.format != DXGI_FORMAT_R32G32_TYPELESS) {
            velWhy = "a velocity format the check doesn't read";
            break;
        }
        // The rows of both dispatches; the left eye's has the lower pixel offset x (row 12).
        const uint8_t* rp = mapped[kShotRows][slotOf[kShotRows][rows]];
        float block[2][20][4];
        std::memcpy(block[0], rp, sizeof(block[0]));
        std::memcpy(block[1], rp + kGhostRowsBytes, sizeof(block[1]));
        if (block[0][12][0] == block[1][12][0]) {
            velWhy = "the two packing dispatches' eyes can't be told apart";
            break;
        }
        const int left = block[0][12][0] < block[1][12][0] ? 0 : 1;
        ghost::MotionRows m;
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                m.inv[r][c] = block[left][r][c], m.cur[r][c] = block[left][4 + r][c],
                m.prev[r][c] = block[left][8 + r][c];
        m.factor[0] = g.enc.factor[0], m.factor[1] = g.enc.factor[1], m.yNeg = g.enc.yNegated;
        const UINT w = std::min(vs.w, ds.w), h = std::min(vs.h, ds.h);
        std::vector<float> vf(static_cast<size_t>(w) * h * 2);
        const uint8_t* vp = mapped[kShotVel][slotOf[kShotVel][v]];
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
                for (int c = 0; c < 2; ++c) {
                    float& o = vf[(static_cast<size_t>(y) * w + x) * 2 + c];
                    if (vs.bpp == 4) {
                        uint16_t hv;
                        std::memcpy(&hv, vp + static_cast<size_t>(y) * vs.pitch + x * 4 + c * 2, 2);
                        o = ghost::half_to_float(hv);
                    } else {
                        std::memcpy(&o, vp + static_cast<size_t>(y) * vs.pitch + x * 8 + c * 4, 4);
                    }
                }
        const ghost::Velocity one = ghost::velocity_check(
            m, reinterpret_cast<const float*>(mapped[kShotScene][slotOf[kShotScene][scene]]), ds.pitch / 4, vf.data(),
            static_cast<size_t>(w) * 2, g.x0, g.y0, w, h, g.eyeW, g.eyeH, 1.0f);
        ++velFrames;
        vel.texels += one.texels, vel.zero += one.zero, vel.compared += one.compared, vel.disagree += one.disagree;
        vel.noPosition += one.noPosition, vel.dx += one.dx, vel.dy += one.dy, vel.mag += one.mag;
        vel.camera += one.camera;
    }
    for (int k = 0; k < kShots; ++k)
        for (int t = 0; t < tn[k]; ++t) {
            const D3D12_RANGE none{0, 0};
            g.shot[k][slotOf[k][t]].rb->Unmap(0, &none);
        }
    uint64_t lo = 0, hi = 0;
    for (int k = 0; k < kShots; ++k)
        for (int t = 0; t < tn[k]; ++t)
            if (const uint64_t f = tag[k][t].frame) lo = lo ? std::min(lo, f) : f, hi = std::max(hi, f);
    const uint64_t window = ghostProbes.fetch_add(1, std::memory_order_relaxed) + 1;
    const int phase = g.phase;
    const std::string phaseText =
        phase >= 0    ? std::string("P") + std::to_string(phase) + " (" + ghost::kPhaseNames[phase] + ")"
        : phase == -2 ? std::string("changed within the window (not counted)")
                      : std::string("none");
    logf(
        "d3d12 multiview: ghost probe: window %llu (our frames %llu-%llu, ACE frames %llu-%llu by GPU order%s; bisect "
        "phase %s): flags at their reader against their last draw (the eye's central half of room %p): %s",
        static_cast<unsigned long long>(window), static_cast<unsigned long long>(g.opened),
        static_cast<unsigned long long>(g.opened + kGhostWindowFrames - 1), static_cast<unsigned long long>(lo),
        static_cast<unsigned long long>(hi), g.otherQueue ? ", some lists on another queue: unresolved" : "",
        phaseText.c_str(), ghostMarker.load(), pairText(flags, kShotFlagsMade, kShotFlagsSeen).c_str());
    logf(
        "d3d12 multiview: ghost probe: window %llu: against the scene depth of the same ACE frame: fade depth %s; "
        "scene depth at the flags' reader %s; AA depth (%s) %s",
        static_cast<unsigned long long>(window), pairText(fade, kShotScene, kShotFade).c_str(),
        pairText(sceneSeen, kShotScene, kShotSceneSeen).c_str(), g.aaRoute ? g.aaRoute : "not found",
        pairText(aa, kShotScene, kShotAa).c_str());
    if (velFrames && vel.compared)
        logf(
            "d3d12 multiview: ghost probe: window %llu: velocity: %u ACE frame(s), %llu px: ACE's eye velocity zero "
            "(the packing pass fills camera motion there) %llu, no position %llu, compared %llu: disagreeing with the "
            "camera motion rebuilt from the scene depth and the packing rows by more than 1 eye px %llu, their mean "
            "offset %.2f,%.2f eye px (mean length %.2f); the rebuilt camera motion's mean %.2f eye px (head motion)",
            static_cast<unsigned long long>(window), velFrames, static_cast<unsigned long long>(vel.texels),
            static_cast<unsigned long long>(vel.zero), static_cast<unsigned long long>(vel.noPosition),
            static_cast<unsigned long long>(vel.compared), static_cast<unsigned long long>(vel.disagree),
            vel.disagree ? vel.dx / vel.disagree : 0.0, vel.disagree ? vel.dy / vel.disagree : 0.0,
            vel.disagree ? vel.mag / vel.disagree : 0.0, vel.camera / static_cast<double>(vel.compared));
    else
        logf("d3d12 multiview: ghost probe: window %llu: velocity: not checked (%s)",
             static_cast<unsigned long long>(window),
             velWhy           ? velWhy
             : !tn[kShotVel]  ? whyNone(kShotVel)
             : !tn[kShotRows] ? whyNone(kShotRows)
             : velFrames      ? "no texel ACE's velocity names (all zero, or no position)"
                              : "no ACE frame with the scene depth, the velocity and both packing rows");
    std::lock_guard<std::mutex> lock(ghostLock);
    if (phase >= 0) {
        GhostPhaseStats& p = ghostStats[phase];
        ++p.windows;
        p.flagsPairs += flags.pairs, p.flagsDropped += flags.p.dropped(), p.crossFrame += flags.cross;
        p.flagsN += flags.n, p.flagsM += flags.m, p.flagsU += flags.u;
        const GhostMeasure* d[3] = {&fade, &sceneSeen, &aa};
        for (int i = 0; i < 3; ++i)
            p.depthPairs[i] += d[i]->pairs, p.depthM[i] += d[i]->m, p.depthU[i] += d[i]->u, p.depthD[i] += d[i]->n;
        p.velFrames += velFrames, p.velCompared += vel.compared, p.velDisagree += vel.disagree, p.velMag += vel.mag;
    }
    ghostState = 0;
}
ULONGLONG ghostBisectStart = 0;
std::string ghost_phase_summary(int p) {  // (ghostLock)
    const GhostPhaseStats& s = ghostStats[p];
    const auto per = [](uint64_t v, uint32_t n) { return n ? static_cast<double>(v) / n : 0.0; };
    char t[768];
    std::snprintf(t, sizeof(t),
                  "windows %u: flags %u pair(s) of one ACE frame (dropped %u; %u the pairing by our counter would "
                  "have mixed): N %.0f / M %.0f / U %.0f a pair; fade depth M %.0f / U %.0f a pair (%u); scene depth "
                  "at the reader M %.0f / U %.0f (%u); AA depth M %.0f / U %.0f (%u); velocity %u frame(s): %.0f of "
                  "%.0f px disagreeing a frame (mean %.2f eye px)",
                  s.windows, s.flagsPairs, s.flagsDropped, s.crossFrame, per(s.flagsN, s.flagsPairs),
                  per(s.flagsM, s.flagsPairs), per(s.flagsU, s.flagsPairs), per(s.depthM[0], s.depthPairs[0]),
                  per(s.depthU[0], s.depthPairs[0]), s.depthPairs[0], per(s.depthM[1], s.depthPairs[1]),
                  per(s.depthU[1], s.depthPairs[1]), s.depthPairs[1], per(s.depthM[2], s.depthPairs[2]),
                  per(s.depthU[2], s.depthPairs[2]), s.depthPairs[2], s.velFrames, per(s.velDisagree, s.velFrames),
                  per(s.velCompared, s.velFrames), s.velDisagree ? s.velMag / static_cast<double>(s.velDisagree) : 0.0);
    return t;
}
void ghost_bisect_tick() {
    if (!ghostBisectOn.load(std::memory_order_relaxed)) {
        if (ghostPhase.exchange(-1) != -1)
            log_line("d3d12 multiview: ghost bisect: off (ace_multiview_ghost_bisect=0): the switches as the keys say");
        ghostBisectStart = 0;
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (!ghostBisectStart) {
        if (!flagsRoomsN.load(std::memory_order_relaxed) && !flagsTestAll.load())
            return;  // (from the first flags pass)
        ghostBisectStart = now;
        std::string order;
        for (int p = 0; p < ghost::kPhases; ++p)
            order += (p ? ", P" : "P") + std::to_string(p) + " " + ghost::kPhaseNames[p];
        logf(
            "d3d12 multiview: ghost bisect: ON (ace_multiview_ghost_bisect=1) from the first flags pass: one switch at "
            "a time, %u s a phase, a cycle %u s, round and round: %s",
            kGhostPhaseMs / 1000, kGhostPhaseMs / 1000 * ghost::kPhases, order.c_str());
    }
    const int p = ghost::phase_at(now - ghostBisectStart, kGhostPhaseMs);
    const int was = ghostPhase.exchange(p);
    if (was == p) return;
    std::string last;
    {
        std::lock_guard<std::mutex> lock(ghostLock);
        if (was >= 0) last = ghost_phase_summary(was);
        ghostStats[p] = {};
    }
    // (the phases latched by each list at its reset: lists recorded before keep the phase they began in)
    const char* latched = p == ghost::kNoFocusViews ? " (lists recorded from now take the GPU profile's P2)"
                          : p == ghost::kNoFocusAa  ? " (lists recorded from now take the GPU profile's P1)"
                          : p == ghost::kNoSlice1   ? " (lists recorded from now keep no slice 1: copies, resolves, "
                                                      "clears and fills)"
                                                    : "";
    logf("d3d12 multiview: ghost bisect: phase P%d begins (%s)%s at %.0f s; %s", p, ghost::kPhaseNames[p], latched,
         (now - ghostBisectStart) / 1000.0,
         was >= 0
             ? (std::string("the last phase P") + std::to_string(was) + " (" + ghost::kPhaseNames[was] + "): " + last)
                   .c_str()
             : "the first phase");
}
void ghost_frame() {
    ghost_bisect_tick();
    const uint64_t n = frames.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(ghostLock);
    if (!ghostProbeOn.load(std::memory_order_relaxed)) {
        if (ghostState == 1 || ghostState == 2) ghostState = 0;
        ghostTaking.store(false);
        return;
    }
    const int phase = ghostPhase.load(std::memory_order_relaxed);
    GhostWindow& g = ghostWin;
    if (ghostState == 0) {
        if (n >= ghostNext && (flagsRoomsN.load(std::memory_order_relaxed) || flagsTestAll.load())) {
            for (int k = 0; k < kShots; ++k) g.n[k] = 0, g.why[k] = nullptr;
            g.opened = n, g.phase = phase, g.aaRoute = nullptr, g.encSet = false, g.otherQueue = nullptr;
            if (ghost_region(g))
                ghostState = 1;
            else
                ghostNext = n + kGhostEvery;
        }
    } else if (ghostState == 1) {
        if (g.phase != phase) g.phase = -2;
        if (n >= g.opened + kGhostWindowFrames) ghostState = 2, ghostClosedAt = n, ghostNext = n + kGhostEvery;
    } else if (ghostState == 2 && n >= ghostClosedAt + kGhostReadAfter) {
        ghostState = 3;
        std::thread(ghost_compare).detach();
    }
    ghostTaking.store(ghostState == 1, std::memory_order_relaxed);
}
// Each second with the probe on: each flags room's clears (and copies into it) in the last second, and our writes to
// slice 0 of any room (there must be none but the flags keys' clears).
void ghost_second() {
    if (!ghostProbeOn.load(std::memory_order_relaxed)) return;
    {
        uint64_t sec[kAuditSites];
        const void* last[kAuditSites];
        size_t temporal = 0;
        {
            std::lock_guard<std::mutex> lock(ghostAuditLock);
            std::memcpy(sec, ghostAuditSecond, sizeof(sec));
            std::memcpy(last, ghostAuditLast, sizeof(last));
            std::memset(ghostAuditSecond, 0, sizeof(ghostAuditSecond));
            for (int i = 0; i < kAuditSites; ++i)
                if (sec[i] && !audit_is_game(i) && ghostTemporalTex.count(ghostAuditLast[i])) ++temporal;
        }
        uint64_t ours = 0, purpose = 0, game = 0;
        std::string text;
        for (int i = 0; i < kAuditSites; ++i) {
            if (!sec[i]) continue;
            (audit_is_game(i) ? game : audit_on_purpose(i) ? purpose : ours) += sec[i];
            if (audit_is_game(i)) continue;
            char one[200];
            std::snprintf(one, sizeof(one), "%s%s x%llu (room %p)", text.empty() ? "" : ", ",
                          i < kSites ? kSiteNames[i] : kAuditNames[i - kSites], static_cast<unsigned long long>(sec[i]),
                          last[i]);
            text += one;
        }
        logf(
            "d3d12 multiview: ghost probe: our writes to slice 0 of a room, last second: %llu -> %s; on purpose (the "
            "flags clear keys) %llu; %s%s; the game's own CopyResource issued by us per mip of slice 0: %llu",
            static_cast<unsigned long long>(ours), ours ? "CHECK (ours wrote slice 0)" : "PASS (none)",
            static_cast<unsigned long long>(purpose), text.empty() ? "no site" : text.c_str(),
            temporal ? " (into a texture a temporal pass reads)" : "", static_cast<unsigned long long>(game));
    }
    std::vector<GhostRoomLog> logs;
    {
        std::lock_guard<std::mutex> lock(ghostLogLock);
        logs = ghostRooms;
        for (GhostRoomLog& g : ghostRooms) g.clears.clear();
    }
    const uint64_t draws = ghostFlagsDrawsSecond.exchange(0);
    AcquireSRWLockShared(&flagsLock);
    const std::vector<const void*> flagged = flagsRooms.rooms;
    ReleaseSRWLockShared(&flagsLock);
    for (const void* r : flagged) {
        const GhostRoomLog* g = nullptr;
        for (const GhostRoomLog& x : logs)
            if (x.room == r) g = &x;
        Room info;
        if (!room_of(static_cast<ID3D12Resource*>(const_cast<void*>(r)), &info)) continue;
        const D3D12_RESOURCE_DESC d = real_desc(static_cast<ID3D12Resource*>(const_cast<void*>(r)));
        std::string what;
        for (size_t i = 0; g && i < g->clears.size(); ++i) {
            const GhostClear& c = g->clears[i];
            char one[320];
            std::snprintf(
                one, sizeof(one), "%s%s x%u %s%s in list %p (%s), %s", i ? "; " : "", kGhostClearNames[c.kind], c.n,
                c.rects ? (std::to_string(c.rects) + " rect(s), the first " + std::to_string(c.first.left) + "," +
                           std::to_string(c.first.top) + "-" + std::to_string(c.first.right) + "," +
                           std::to_string(c.first.bottom))
                              .c_str()
                        : "whole",
                "", c.list, c.listDrewFlags ? "a list that drew flags before it" : "no flags drawn in it before",
                c.order);
            what += one;
        }
        logf(
            "d3d12 multiview: ghost probe: clears: flags room %p (%llux%u fmt %d, %s): last second %s; flags draws "
            "into "
            "the flags rooms %llu",
            r, static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(info.format),
            (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? "depth" : "colour",
            what.empty()
                ? "no clear and no copy into it (only draws write it: what they don't cover keeps older frames)"
                : what.c_str(),
            static_cast<unsigned long long>(draws));
    }
}

}  // namespace impl
}  // namespace simqvfr::mv12
