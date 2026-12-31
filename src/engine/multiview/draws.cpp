// The draw hooks: a stereo draw made again for the focus views (split, grouped or instanced), and CopyResource.
#include "engine/multiview/draws.h"
#include "engine/multiview/object_motion.h"
#include "engine/multiview/object_volumes.h"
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
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/mask_scaled.h"
#include "engine/multiview/leave_out.h"
#include "engine/multiview/live_mirror.h"
#include "engine/multiview/live_gpu_time.h"
#include "engine/multiview/sky_eye.h"

namespace simqvfr::mv12 {
namespace impl {

// A split draw's eyes by the flag twin too (its flag-0 constants): for the texture detail's per-view bias, and for a
// twin that remaps sky reads per eye (the sky eye fix: all four views get it or none; the game's pipeline would leave
// the eyes unremapped beside remapped focus views).
bool eyes_by_twin(const ListState& s) {
    if (s.splitTwin && s.splitTwinVolume && (s.comp || s.split)) {
        static std::atomic<bool> reported{false};
        if (!reported.load(std::memory_order_relaxed) && !reported.exchange(true))
            logf("d3d12 multiview: stereo volume: split eyes using corrected flag twin (texture detail route %d)",
                 int(s.splitEyesTwin));
        return true;
    }
    if (s.splitEyesTwin) return true;
    // (only while the rows of the slot this list's draws read hold a remap: an eye with the game's read draws by the
    // game's own pipeline, as before; never a widened flags pass, whose key promises the game's pipeline for the eyes)
    if (!s.splitTwinSky || (s.flagsSplit && !s.split && !s.comp) || !sky_eye_slot_remap(s.focusSlot)) return false;
    static std::atomic<bool> saidOnce{false};
    if (!saidOnce.load(std::memory_order_relaxed) && !saidOnce.exchange(true))
        logf(
            "d3d12 multiview: sky eye fix: a split draw (pipeline %p) whose focus-flag twin remaps its sky: its eyes "
            "drawn by that twin too (flag-0 constants), so all four views are remapped, never the focus views alone",
            static_cast<void*>(s.gamePso));
    return true;
}
void game_pipeline(List* l, ListState& s) {  // the game's own pipeline back where a twin was left bound
    if (!s.boundTwin) return;
    psoOriginal(l, s.gamePso);
    s.boundTwin = nullptr;
}

void first_doubled(const char* what, UINT instances) {
    if (say(kSayDoubled, 2))
        logf(
            "d3d12 multiview: first stereo %s doubled: %u instance(s) drawn as %u by its twin, one draw (eyes in slice "
            "0, focus views in slice 1); StartInstanceLocation as the game gave it",
            what, instances, 2 * instances);
}
// A split list's stereo draw (focus culling): the game's pipeline draws the eyes, its focus-flag twin the focus views
// with the same arguments (row 6.x 1 in the focus constants). `focusDraw` may draw from other arguments (stage 3).
// Texture detail per view (splitEyesTwin): the flag twin draws the eyes too, with the flag-0 constants (its eyes' mip
// bias; positions and targets as the game's), every stereo draw of the list alike, then the focus constants again.
// Focus screen masks with no slot of ours to read here (mask_bind 1: no slot resolved, masks suspended, a heap without
// our table or another heap): the focus views drawn with flag 1 and no slot resolved, reading the eye masks. Only with
// no table bound at all (0) is the draw a blocker.
// (debug level) the first eye draw by a flag twin that reads mask slot 0: its flag-0 constants' row 7 (6.x the flag,
// 7.z/w the resolved bits) and its remap rows, as the frame slot holds them now: an eye must read the game's masks.
std::atomic<bool> eyesTwinMaskSaid{false};
void eyes_twin_mask_rows(const ListState& s) {
    if (!log_debug() || !s.maskInfo || !constantsMapped) return;
    bool slot0 = false;
    for (const dxil::MaskRead& m : s.maskInfo->reads) slot0 = slot0 || m.slot == 0;
    if (!slot0 || eyesTwinMaskSaid.exchange(true)) return;
    float r[kRows * 4];
    std::memcpy(r, constantsMapped + (s.focusSlot * kViewsPerFrame + 0) * kCbvBytes, sizeof(r));
    uint32_t bits[2];
    std::memcpy(bits, r + 30, sizeof(bits));
    logd(
        "d3d12 multiview: periphery texture detail: the first eye draw by a flag twin reading mask slot 0 (pipeline "
        "%p): flag-0 row 6 %g %g %g %g, row 7 %g %g bits %08x %08x; clip rows %g %g %g %g / %g %g %g %g; pixel map "
        "rows %g %g %g %g %g %g / %g %g %g %g %g %g",
        static_cast<void*>(s.gamePso), r[24], r[25], r[26], r[27], r[28], r[29], bits[0], bits[1], r[0], r[1], r[2],
        r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[16], r[17], r[18], r[19], r[20], r[21]);
}
// (a split draw's focus views drawn with the no-mask constants: counted, said twice per reason)
void split_eye_masks_note(const ListState& s) {
    splitEyeMasks.fetch_add(1, std::memory_order_relaxed);
    const uint8_t why = s.maskOff < kMaskOffs ? s.maskOff : kMaskOffNoTable;
    static std::atomic<int> saidBy[kMaskOffs] = {};
    if (splitEyeMasksBy[why].fetch_add(1, std::memory_order_relaxed), saidBy[why].fetch_add(1) < 2)
        logf(
            "d3d12 multiview: focus cull: a split draw whose twin reads masks, with no mask slot of ours to read "
            "here (%s): its focus views drawn with the focus constants and no slot resolved (the eye masks), not "
            "a blocker",
            kMaskOffNames[why]);
}
template <class Eyes, class Focus>
bool split_draw(List* l, ListState& s, Eyes eyes, Focus focusDraw) {  // (false: the focus call not made)
    bool ok;
    D3D12_GPU_VIRTUAL_ADDRESS volume = 0;
    if (eyes_by_twin(s)) {
        ok = focus_pass(l, s, s.splitTwin);  // (the twin, its mask table when it reads one)
        if (s.splitTwinVolume) volume = fog_rows(l, s);
        l->SetGraphicsRootConstantBufferView(s.rootIndex, volume ? volume : cbv_at(s.focusSlot, false));
        if (volume) s.cbvSlot = UINT32_MAX;
        eyes();
        mipEyeDraws.fetch_add(1, std::memory_order_relaxed);
        if (!eyesTwinMaskSaid.load(std::memory_order_relaxed)) eyes_twin_mask_rows(s);
        l->SetGraphicsRootConstantBufferView(s.rootIndex, volume && ok ? volume + kCbvBytes : cbv_at(s.focusSlot, ok));
    } else {
        game_pipeline(l, s);
        eyes();
        ok = focus_pass(l, s, s.splitTwin);
    }
    if (!ok && s.maskBound == 1 && !splitMasksBlock.load(std::memory_order_relaxed)) {
        l->SetGraphicsRootConstantBufferView(s.rootIndex,
                                             volume ? volume + 2 * kCbvBytes : focus_no_masks_cbv(s.focusSlot));
        s.cbvSlot = UINT32_MAX;  // (not focus_pass's constants: bound again at the list's next doubled draw)
        split_eye_masks_note(s);
        ok = true;
    }
    bool focus = false;
    if (!ok) {
        splitBlocked.fetch_add(1, std::memory_order_relaxed);
        splitBlockedNoTable.fetch_add(1, std::memory_order_relaxed);
        not_doubled(s, kBlockNoTable, "a split draw without its focus constants (the mask table not bound)", true);
    } else if (!splitNoFocus.load(std::memory_order_relaxed) && !leaveFocusCall) {  // (leave out: the focus call)
        const FourAround four(l, s);  // (a flags pass with two viewports: the four only for the focus views)
        focusDraw();
        focus = true;
    }
    note_draw(s, false);
    doubled(s);
    return focus;
}
// Focus textures: a stereo draw split, its focus views drawn into the pass's focus textures (their targets bound first,
// the rooms' put back before the next draw: comp_restore). A pass without a whole set draws its eyes alone (counted).
template <class Eyes, class Focus>
void comp_split_draw(List* l, ListState& s, Eyes eyes, Focus focus) {
    split_draw(l, s, eyes, [&] {
        if (!comp_bind(l, s)) return;
        focus();
        compDraws.fetch_add(1, std::memory_order_relaxed);
    });
}
// Focus groups: whether a stereo draw's focus views can be recorded in its list's group (kKeeps), else why not.
uint8_t group_keep(const ListState& s) {
    if (!s.grp.on || s.grp.hookGen != stateHookGen.load(std::memory_order_relaxed)) return kKeepOff;
    if (s.grp.broken) return kKeepBroken;
    if (s.renderPass) return kKeepRenderPass;
    if (s.flagsTwoVp) return kKeepTwoViewports;  // (its four viewports bound around each focus draw: FourAround)
    if (s.grp.soMask) return kKeepStreamOut;
    if (s.splitTwinUav != 0) return kKeepUav;  // (eyes and focus views would write it in another order)
    return kKeeps;
}
// (the sky state log) how the sky's stereo draw on this list is drawn, as the hooks below decide it
void sky_route_note(List* l, ListState& s, ID3D12PipelineState* twin, bool eyesOnly) {
    uint8_t route = kSkyRouteGame, keep = kKeeps;
    if (twin && s.doubling && !eyesOnly) {
        if (s.comp)
            keep = group_keep(s), route = keep == kKeeps ? kSkyRouteGroup : kSkyRouteKept;
        else
            route = s.split || s.flagsSplit ? kSkyRouteSplit : kSkyRouteDoubled;
    }
    sky_eye_route(l, route, keep, route == kSkyRouteDoubled || (route != kSkyRouteGame && eyes_by_twin(s)));
}
// A stereo draw kept per draw: counted, the group drawn first (it is drawn now, after the group's draws).
void group_kept(List* l, ListState& s, uint8_t keep) {
    grpKept[keep < kKeeps ? keep : kKeepOff].fetch_add(1, std::memory_order_relaxed);
    if (s.grp.draws) group_flush(l, s, kGrpDraw);
}
thread_local uint32_t grpRecordN = 0;
// As comp_split_draw, its focus draw recorded into the group (drawn with the pass's other focus draws at its flush):
// the eyes drawn now; the twin, our constants and the mask table taken into the record, none bound in the list.
// `prep` completes the record (an ExecuteIndirect's culled commands).
template <class Eyes, class Prep>
void comp_group_draw(List* l, ListState& s, Eyes eyes, GroupDraw d, Prep prep) {
    const bool timed = (++grpRecordN & 63) == 0;  // (one in 64 timed: the clock costs more than a record)
    const int64_t t0 = timed ? ticks() : 0;
    bool ok;
    D3D12_GPU_VIRTUAL_ADDRESS volume = 0;
    if (eyes_by_twin(s)) {  // (the eyes by the flag twin with the flag-0 constants, as split_draw)
        ok = focus_pass(l, s, s.splitTwin);
        if (s.splitTwinVolume) volume = fog_rows(l, s);
        l->SetGraphicsRootConstantBufferView(s.rootIndex, volume ? volume : cbv_at(s.focusSlot, false));
        eyes();
        mipEyeDraws.fetch_add(1, std::memory_order_relaxed);
        if (!eyesTwinMaskSaid.load(std::memory_order_relaxed)) eyes_twin_mask_rows(s);
        s.cbvSlot = UINT32_MAX;  // (the flag-0 constants stay bound: the focus ones only in the record)
        d.pso = s.splitTwin;
        d.cbvAt = s.rootIndex;
        d.cbv = volume && ok ? volume + kCbvBytes : cbv_at(s.focusSlot, ok);
        d.maskAt = s.maskIndex;
        d.maskTable = s.maskIndex != UINT32_MAX ? s.maskTable : 0;
    } else {
        game_pipeline(l, s);
        eyes();
        ok = focus_pass(l, s, s.splitTwin, &d);
    }
    if (!ok && s.maskBound == 1 && !splitMasksBlock.load(std::memory_order_relaxed)) {
        d.cbv = volume ? volume + 2 * kCbvBytes : focus_no_masks_cbv(s.focusSlot);
        split_eye_masks_note(s);
        ok = true;
    }
    if (!ok) {
        splitBlocked.fetch_add(1, std::memory_order_relaxed);
        splitBlockedNoTable.fetch_add(1, std::memory_order_relaxed);
        not_doubled(s, kBlockNoTable, "a split draw without its focus constants (the mask table not bound)", true);
    } else if (!splitNoFocus.load(std::memory_order_relaxed) && !leaveFocusCall) {  // (leave out: the focus call)
        if (s.compMiss) {
            comp_skip(s.compMiss);  // (as comp_bind: no whole set for the pass)
        } else {
            prep(d);
            group_record(l, s, d);
            compDraws.fetch_add(1, std::memory_order_relaxed);
        }
    }
    note_draw(s, false);
    doubled(s);
    if (timed) {
        grpRecordTicks.fetch_add(static_cast<uint64_t>(std::max<int64_t>(0, ticks() - t0)) * 64,
                                 std::memory_order_relaxed);
        grpRecordsTimed.fetch_add(64, std::memory_order_relaxed);
    }
}
// The group's focus draws drawn: the focus textures' targets bound once, each draw with the state it was recorded
// with (the logged ops in order, its twin, constants and mask table), then everything the replay changed put back as
// the list had it (its hooks' values, our bookkeeping) and the rooms' targets bound again. `why`: what called it.
void group_flush(List* l, ListState& s, uint8_t why) {
    FocusGroup& g = s.grp;
    if (!g.draws) return;
    const uint32_t test = grpTest.load(std::memory_order_relaxed);
    if (why < kGrpWhys && why != kGrpClose && why != kGrpFull && (test >> why & 1)) return;  // (the tests' control)
    if (skyFlushFor.load(std::memory_order_relaxed) == l) sky_eye_flushed(l, why);  // (the sky state log)
    const int64_t t0 = ticks();
    Own own;  // (our calls through the hooks pass through, followed by none of them)
    if (comp_bind(l, s)) {
        // The replay's view of the list: the root signature and arguments it has now (its hooks' shadow), what the
        // replay changed, and our parameters it set itself (their value in the list isn't in the shadow).
        ID3D12RootSignature* root = s.gfxRoot;
        uint8_t kind[64];
        UINT64 val[64];
        std::memcpy(kind, g.kind, sizeof(kind));
        std::memcpy(val, g.val, sizeof(val));
        uint64_t set = g.set, touched = 0, ours = 0;
        bool rootMoved = false, topology = false, ib = false, blend = false, stencil = false;
        uint32_t vbs = 0;
        ID3D12PipelineState* pso = nullptr;
        const bool reversed = (test & kGrpTestReversed) != 0, noConsts = (test & kGrpTestNoConsts) != 0;
        // (a null root view is what an ExecuteIndirect left: not set, nothing reads it before the game sets it again)
        const auto param = [&](UINT i, uint8_t k, UINT64 v, bool our) {
            if (i >= 64) return;
            const uint64_t bit = 1ull << i;
            if ((set & bit) && kind[i] == k && val[i] == v && (!our || (ours & bit))) return;
            switch (k) {
                case kParamTable:
                    l->SetGraphicsRootDescriptorTable(i, {v});
                    break;
                case kParamCbv:
                    if (v) l->SetGraphicsRootConstantBufferView(i, v);
                    break;
                case kParamSrv:
                    if (v) l->SetGraphicsRootShaderResourceView(i, v);
                    break;
                case kParamUav:
                    if (v) l->SetGraphicsRootUnorderedAccessView(i, v);
                    break;
                default:
                    return;
            }
            kind[i] = k;
            val[i] = v;
            set |= bit;
            touched |= bit;
            if (our) ours |= bit;
        };
        // After a replayed ExecuteIndirect: what its signature sets is as D3D12 leaves it (null, 0), changed by the
        // replay. The last one's reset is logged after its draw, past where the replay stops: without this the
        // put-back skips what the game set after it (a root argument no other op of the replay touched).
        const auto ei_replayed = [&](ID3D12CommandSignature* sig) {
            IndirectLayout lay;
            if (!signature_layout(sig, lay) || lay.compute) return;
            for (uint8_t k = 0; k < lay.setN; ++k) {
                const IndirectSet& x = lay.sets[k];
                const uint64_t bit = x.index < 64 ? 1ull << x.index : 0;
                const bool view = x.what == kSetCbv || x.what == kSetSrv || x.what == kSetUav;
                if ((test & (view ? kGrpTestNoEiMarkViews : kGrpTestNoEiMark)) != 0) continue;
                if (x.what == kSetVb) {
                    if (x.index < 16) vbs |= 1u << x.index;
                } else if (x.what == kSetIb) {
                    ib = true;
                } else if (bit && (x.what == kSetConsts || view)) {
                    kind[x.index] = x.what == kSetConsts ? kParamConsts
                                    : x.what == kSetCbv  ? kParamCbv
                                    : x.what == kSetSrv  ? kParamSrv
                                                         : kParamUav;
                    val[x.index] = 0;
                    set |= bit;
                    touched |= bit;
                    ours &= ~bit;
                }
            }
        };
        const auto apply = [&](const GroupOp& op) {
            switch (op.kind) {
                case kGopRoot: {
                    auto* r = reinterpret_cast<ID3D12RootSignature*>(static_cast<uintptr_t>(op.v));
                    if (r && r != root) {  // (another one: its arguments unset, as D3D12 does; the same one keeps them)
                        l->SetGraphicsRootSignature(r);
                        root = r;
                        rootMoved = true;
                        set = ours = 0;
                    }
                    break;
                }
                case kGopParam:
                    param(op.index, static_cast<uint8_t>(op.n), op.v, false);
                    break;
                case kGopConsts:
                    if (noConsts) break;
                    l->SetGraphicsRoot32BitConstants(op.index, op.n, &g.words[op.v], op.at);
                    kind[op.index] = kParamConsts;
                    set |= 1ull << op.index;
                    touched |= 1ull << op.index;
                    break;
                case kGopTopology:
                    l->IASetPrimitiveTopology(static_cast<D3D12_PRIMITIVE_TOPOLOGY>(op.at));
                    topology = true;
                    break;
                case kGopVb:
                    l->IASetVertexBuffers(op.index, op.n, op.v == UINT64_MAX ? nullptr : &g.vbViews[op.v]);
                    vbs |= ((op.n >= 16 ? 0xffffu : (1u << op.n) - 1) << op.index) & 0xffffu;
                    break;
                case kGopIb:
                    l->IASetIndexBuffer(op.v == UINT64_MAX ? nullptr : &g.ibViews[op.v]);
                    ib = true;
                    break;
                case kGopBlend: {
                    float f[4];
                    std::memcpy(f, &g.words[op.v], sizeof(f));
                    l->OMSetBlendFactor(f);
                    blend = true;
                    break;
                }
                case kGopStencil:
                    l->OMSetStencilRef(op.at);
                    stencil = true;
                    break;
                default:
                    break;
            }
        };
        const auto draw = [&](const GroupDraw& d) {
            if (d.pso != pso) psoOriginal(l, pso = d.pso);
            if (d.cbv) param(d.cbvAt, kParamCbv, d.cbv, true);
            if (d.maskTable) param(d.maskAt, kParamTable, d.maskTable, true);
            const uint32_t moved = static_cast<uint32_t>(std::popcount(d.vbMoved));
            for (uint32_t m = d.vbMoved, k = 0; m; m &= m - 1, ++k)  // (culled commands: their instances)
                l->IASetVertexBuffers(static_cast<UINT>(std::countr_zero(m)), 1, &g.vbViews[d.vbAt + k]);
            if (d.kind == 0)
                drawOriginal(l, d.a[0], d.a[1], d.a[2], d.a[3]);
            else if (d.kind == 1)
                drawIndexedOriginal(l, d.a[0], d.a[1], d.a[2], d.base, d.a[3]);
            else
                indirectOriginal(l, d.sig, d.max, d.args, d.argOffset, d.count, d.countOffset);
            for (uint32_t m = d.vbMoved, k = 0; m; m &= m - 1, ++k)
                l->IASetVertexBuffers(static_cast<UINT>(std::countr_zero(m)), 1, &g.vbViews[d.vbAt + moved + k]);
            vbs |= d.vbMoved;
            if (d.kind == 2) ei_replayed(d.sig);
        };
        if (!reversed) {  // (up to the last draw: what the game set after it is in the list already, the put-back)
            size_t end = 0;
            for (size_t k = 0; k < g.ops.size(); ++k)
                if (g.ops[k].kind == kGopDraw) end = k + 1;
            for (size_t k = 0; k < end; ++k) g.ops[k].kind == kGopDraw ? draw(g.recs[g.ops[k].v]) : apply(g.ops[k]);
        } else {  // (the tests' control: each draw with its own state, the last first)
            for (size_t k = g.ops.size(); k-- > 0;) {
                if (g.ops[k].kind != kGopDraw) continue;
                for (size_t i = 0; i < k; ++i)
                    if (g.ops[i].kind != kGopDraw) apply(g.ops[i]);
                draw(g.recs[g.ops[k].v]);
            }
        }
        // Put back: the list's pipeline, root signature and arguments as its hooks and our bookkeeping have them.
        // (put back whatever the replay changed: the tests' control leaves it out)
        if (!(test & kGrpTestNoPutBack)) {
            if (ID3D12PipelineState* now = s.boundTwin ? s.boundTwin : s.gamePso; now && now != pso)
                psoOriginal(l, now);
            if (rootMoved && root != s.gfxRoot && s.gfxRoot) l->SetGraphicsRootSignature(s.gfxRoot);
            const uint64_t back = rootMoved ? g.set : touched & g.set;
            uint64_t viewsBack = 0;
            for (uint64_t m = back; m; m &= m - 1) {
                const UINT i = static_cast<UINT>(std::countr_zero(m));
                switch (g.kind[i]) {
                    case kParamTable:
                        l->SetGraphicsRootDescriptorTable(i, {g.val[i]});
                        break;
                    case kParamCbv:
                        if (g.val[i]) l->SetGraphicsRootConstantBufferView(i, g.val[i]), ++viewsBack;
                        break;
                    case kParamSrv:
                        if (g.val[i]) l->SetGraphicsRootShaderResourceView(i, g.val[i]), ++viewsBack;
                        break;
                    case kParamUav:
                        if (g.val[i]) l->SetGraphicsRootUnorderedAccessView(i, g.val[i]), ++viewsBack;
                        break;
                    case kParamConsts:
                        for (uint64_t c = s.gfxConsts ? s.gfxConstSet[i] : 0; c;) {
                            const UINT first = static_cast<UINT>(std::countr_zero(c));
                            UINT n = 0;
                            while (first + n < 64 && (c >> (first + n) & 1)) ++n;
                            l->SetGraphicsRoot32BitConstants(i, n, &s.gfxConsts[i * 64 + first], first);
                            c &= n >= 64 ? 0 : ~(((1ull << n) - 1) << first);
                        }
                        break;
                    default:
                        break;
                }
            }
            // (our mask table: the list's own back where the replay set one or the root signature moved; our constants'
            // slot not known any more: bound again at the next focus pass)
            if (s.maskIndex < 64 && ((touched >> s.maskIndex & 1) || rootMoved) && !(g.set >> s.maskIndex & 1)) {
                if (s.maskTable) l->SetGraphicsRootDescriptorTable(s.maskIndex, {s.maskTable});
            }
            s.cbvSlot = UINT32_MAX;
            if (topology && s.topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) l->IASetPrimitiveTopology(s.topology);
            for (uint32_t m = vbs; m; m &= m - 1) {
                const UINT i = static_cast<UINT>(std::countr_zero(m));
                l->IASetVertexBuffers(i, 1, (s.vbMask >> i & 1) ? &s.vbs[i] : nullptr);
            }
            if (ib) l->IASetIndexBuffer(s.hasIb ? &s.ib : nullptr);
            if (blend) l->OMSetBlendFactor(s.blend);
            if (stencil) l->OMSetStencilRef(s.stencilRef);
            grpViewsBack.fetch_add(viewsBack, std::memory_order_relaxed);
        }
    }
    if (why == kGrpTargets || why == kGrpClose)
        s.compBound = false;  // (the game binds targets of its own next, or closes the list: no restore needed)
    else
        comp_restore(l, s);
    grpGroups.fetch_add(1, std::memory_order_relaxed);
    grpDraws.fetch_add(g.draws, std::memory_order_relaxed);
    grpFlushes[why < kGrpWhys ? why : kGrpOurs].fetch_add(1, std::memory_order_relaxed);
    g.ops.clear();
    g.words.clear();
    g.vbViews.clear();
    g.ibViews.clear();
    g.recs.clear();
    g.draws = 0;
    grpReplayTicks.fetch_add(static_cast<uint64_t>(std::max<int64_t>(0, ticks() - t0)), std::memory_order_relaxed);
}
// A stereo draw in a widened flags pass outside a split list: split, or why not (flags_split_why), for the per-second
// line (flags_second).
void flags_tally(const ListState& s, ID3D12PipelineState* twin, bool eyesOnlyPhase) {
    if (!s.flagsPass || s.split || ownCalls || !flagsEyesGame.load(std::memory_order_relaxed)) return;
    const FlagsSplitWhy why = flags_split_why(twin != nullptr, s.doubling && !eyesOnlyPhase, s.flagsTwinRecord,
                                              s.flagsSplit, s.flagsFlagRefused);
    flagsWhyCount[why].fetch_add(1, std::memory_order_relaxed);
}
// Each second with a widened flags pass drawn: how many of its stereo draws were split, and why the others weren't.
void flags_second() {
    static uint64_t last[kFlagsWhys] = {}, lastSplit = 0, lastRect = 0;
    uint64_t d[kFlagsWhys], notSplit = 0;
    for (int i = 0; i < kFlagsWhys; ++i) {
        const uint64_t v = flagsWhyCount[i].load(std::memory_order_relaxed);
        d[i] = v - last[i], last[i] = v;
        if (i != kFlagsSplit) notSplit += d[i];
    }
    const uint64_t split = flagsSplitDraws.load(), rect = flagsRectClears.load();
    const uint64_t dSplit = split - lastSplit, dRect = rect - lastRect;
    lastSplit = split, lastRect = rect;
    if (!d[kFlagsSplit] && !notSplit && !dSplit && !dRect) return;
    std::string why;
    for (int i = 1; i < kFlagsWhys; ++i)
        if (d[i]) why += (why.empty() ? "" : ", ") + std::to_string(d[i]) + " " + kFlagsSplitNames[i];
    logf(
        "d3d12 multiview: flags: last second %llu widened flags draws split (eyes by the game's pipeline, focus views "
        "by the flag twin; %llu split calls made), %llu not split (%s); %llu rect clears made whole; %u flags room(s)",
        static_cast<unsigned long long>(d[kFlagsSplit]), static_cast<unsigned long long>(dSplit),
        static_cast<unsigned long long>(notSplit), why.empty() ? "none" : why.c_str(),
        static_cast<unsigned long long>(dRect), flagsRoomsN.load());
}
void STDMETHODCALLTYPE drawHook(List* l, UINT v, UINT i, UINT sv, UINT si) {
    if (!ownCalls) aa_fire(l, true);  // (focus_aa armed for this list: before the game's draw)
    HookClock clock(kHookLists);
    ListState& s = state_of(l);
    if (s.compBound && !ownCalls) comp_restore(l, s);  // (focus textures: the rooms' targets back for this draw)
    if (liveGpuTimeOn.load(std::memory_order_relaxed)) lg_list_open(l, s.recordGen);  // (live gpu time: from here)
    if (s.plainTargetsN && !ownCalls) note_plain_targets(s);
    if (s.chainTarget && !ownCalls && opts.liveMirror) live_image_written(l, s, s.chainTarget);  // (the region it is drawn with)
    ID3D12PipelineState* twin = before_draw(l, s, i);
    // ([experiment] ace_multiview_leave_out: its focus views left out: the eyes-only route, or the split's focus call
    // where the flag twin draws the eyes)
    const bool out =
        twin && s.doubling && !prof::phase_draws_eyes_only(s.profPhase) && leave_out_doubled(l, s, s.gamePso);
    const bool splitOut = out && eyes_by_twin(s) && (s.comp || s.split || s.flagsSplit);
    const bool eyesOnly = prof::phase_draws_eyes_only(s.profPhase) || (out && !splitOut);
    const LeaveSplit leaveSplit(splitOut);
    flags_tally(s, twin, eyesOnly);
    if (skyRouteFor.load(std::memory_order_relaxed) == l) sky_route_note(l, s, twin, eyesOnly);
    // (focus groups: any other draw is drawn after the group's)
    if (s.grp.draws && !(twin && s.doubling && s.comp && !eyesOnly)) group_flush(l, s, kGrpDraw);
    // (the GPU profile's P5: stereo direct draws for the eyes only, as P2 draws them)
    if (twin && s.doubling && !eyesOnly) {  // one draw, four views: 2 x id + focus
        if (s.comp) {
            const auto again = [&] { drawOriginal(l, v, i, sv, si); };
            const auto eyes = [&] { live_call(l, s, false, again), lg_call_done(l); };  // (live eyes: their constants)
            if (const uint8_t keep = group_keep(s); keep == kKeeps) {
                GroupDraw d;
                d.kind = 0;
                d.a[0] = v, d.a[1] = i, d.a[2] = sv, d.a[3] = si;
                return comp_group_draw(l, s, eyes, d, [](GroupDraw&) {});
            } else {
                group_kept(l, s, keep);
            }
            return comp_split_draw(l, s, eyes, again);
        }
        if (s.split || s.flagsSplit) {  // (focus culling's split, or a widened flags pass's: the eyes by the game's
                                        // pipeline, the focus views by its flag twin)
            const auto again = [&] { drawOriginal(l, v, i, sv, si); };
            split_draw(l, s, [&] { live_call(l, s, false, again), lg_call_done(l); }, again);
            (s.split ? splitDraws : flagsSplitDraws).fetch_add(1, std::memory_order_relaxed);
            return;
        }
        live_shared(s);  // (live eyes: one call for eyes and focus views can't give the eyes their own constants)
        focus_pass(l, s, twin);
        {
            const FourAround four(l, s);
            drawOriginal(l, v, 2 * i, sv, si);
        }
        note_draw(s, false);
        bump(kDoubledDraws);
        doubled(s);
        return first_doubled("draw", i);
    }
    game_pipeline(l, s);
    s.lastDraw = {false, v, i, sv, si, 0};
    live_call(l, s, false, [&] { drawOriginal(l, v, i, sv, si); });  // (live eyes: an eye's pass, its constants)
    lg_call_done(l);  // (live gpu time: the patch before it, to its end)
    const UINT none[3] = {};
    const PostOutcome o = post_after(l, s, false, v, i, none, [&](const PostPlan&) { drawOriginal(l, v, i, sv, si); });
    // (after the draw, its list's region known: a launch-size write into a swapchain image clears its live tag)
    if (s.tagTarget && !ownCalls) live_image_whole(l, s, s.tagTarget);
    const uint32_t drawn = s.passFocusDraws;
    if (o == PostOutcome::kNotPost) per_eye_after(l, s, [&] { drawOriginal(l, v, i, sv, si); });
    // (kept single by stage 1, or a full-screen draw it left to stage 2 that stage 2 didn't take: slice 0 only)
    note_draw(s,
              o == PostOutcome::kKeptSingle || (o == PostOutcome::kNotPost && s.postWhy && s.passFocusDraws == drawn));
    return hand_back_after(l, s);
}
void STDMETHODCALLTYPE drawIndexedHook(List* l, UINT c, UINT i, UINT si, INT bv, UINT sinst) {
    if (!ownCalls) aa_fire(l, true);  // (focus_aa armed for this list: before the game's draw)
    HookClock clock(kHookLists);
    ListState& s = state_of(l);
    if (!ownCalls) obj_draw_hook(l, s, c, i);  // ([experiment] ace_object_motion_log: a sampled frame's blocks)
    if (!ownCalls) vol_draw_hook(l, s, c, si, bv);  // ([experiment] ace_object_motion: each draw's block copied)
    if (s.compBound && !ownCalls) comp_restore(l, s);  // (as drawHook)
    if (liveGpuTimeOn.load(std::memory_order_relaxed)) lg_list_open(l, s.recordGen);
    if (s.plainTargetsN && !ownCalls) note_plain_targets(s);
    if (s.chainTarget && !ownCalls && opts.liveMirror) live_image_written(l, s, s.chainTarget);  // (the region it is drawn with)
    ID3D12PipelineState* twin = before_draw(l, s, i);
    // (leave out: as drawHook)
    const bool out =
        twin && s.doubling && !prof::phase_draws_eyes_only(s.profPhase) && leave_out_doubled(l, s, s.gamePso);
    const bool splitOut = out && eyes_by_twin(s) && (s.comp || s.split || s.flagsSplit);
    const bool eyesOnly = prof::phase_draws_eyes_only(s.profPhase) || (out && !splitOut);
    const LeaveSplit leaveSplit(splitOut);
    flags_tally(s, twin, eyesOnly);
    if (skyRouteFor.load(std::memory_order_relaxed) == l) sky_route_note(l, s, twin, eyesOnly);
    if (s.grp.draws && !(twin && s.doubling && s.comp && !eyesOnly)) group_flush(l, s, kGrpDraw);  // (as drawHook)
    if (twin && s.doubling && !eyesOnly) {                                                         // (P5: as drawHook)
        if (s.comp) {
            const auto again = [&] { drawIndexedOriginal(l, c, i, si, bv, sinst); };
            const auto eyes = [&] { live_call(l, s, false, again), lg_call_done(l); };  // (live eyes: their constants)
            if (const uint8_t keep = group_keep(s); keep == kKeeps) {
                GroupDraw d;
                d.kind = 1;
                d.a[0] = c, d.a[1] = i, d.a[2] = si, d.a[3] = sinst;
                d.base = bv;
                return comp_group_draw(l, s, eyes, d, [](GroupDraw&) {});
            } else {
                group_kept(l, s, keep);
            }
            return comp_split_draw(l, s, eyes, again);
        }
        if (s.split || s.flagsSplit) {  // (as drawHook)
            const auto again = [&] { drawIndexedOriginal(l, c, i, si, bv, sinst); };
            split_draw(l, s, [&] { live_call(l, s, false, again), lg_call_done(l); }, again);
            (s.split ? splitDraws : flagsSplitDraws).fetch_add(1, std::memory_order_relaxed);
            return;
        }
        live_shared(s);  // (as drawHook)
        focus_pass(l, s, twin);
        {
            const FourAround four(l, s);
            drawIndexedOriginal(l, c, 2 * i, si, bv, sinst);
        }
        note_draw(s, false);
        bump(kDoubledDraws);
        doubled(s);
        return first_doubled("indexed draw", i);
    }
    game_pipeline(l, s);
    s.lastDraw = {true, c, i, si, sinst, bv};
    live_call(l, s, false, [&] { drawIndexedOriginal(l, c, i, si, bv, sinst); });  // (as drawHook)
    lg_call_done(l);
    const UINT none[3] = {};
    const PostOutcome o =
        post_after(l, s, false, c, i, none, [&](const PostPlan&) { drawIndexedOriginal(l, c, i, si, bv, sinst); });
    // (after the draw, its list's region known: a launch-size write into a swapchain image clears its live tag)
    if (s.tagTarget && !ownCalls) live_image_whole(l, s, s.tagTarget);
    const uint32_t drawn = s.passFocusDraws;
    if (o == PostOutcome::kNotPost) per_eye_after(l, s, [&] { drawIndexedOriginal(l, c, i, si, bv, sinst); });
    // (kept single by stage 1, or a full-screen draw it left to stage 2 that stage 2 didn't take: slice 0 only)
    note_draw(s,
              o == PostOutcome::kKeptSingle || (o == PostOutcome::kNotPost && s.postWhy && s.passFocusDraws == drawn));
    return hand_back_after(l, s);
}
void STDMETHODCALLTYPE indirectHook(List* l, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args,
                                    UINT64 argOffset, ID3D12Resource* count, UINT64 countOffset) {
    HookClock clock(kHookLists);
    ListState& s = state_of(l);
    // (whichever way it is drawn: after it, the bindings its signature sets as D3D12 leaves them, in the shadow)
    struct AfterEi {
        ListState& s;
        IndirectLayout lay;
        bool on;
        ~AfterEi() {
            if (on) ei_after(s, lay);
        }
    } after{s, {}, false};
    after.on = !ownCalls && signature_layout(sig, after.lay) && after.lay.setN;
    if (s.compBound && !ownCalls) comp_restore(l, s);  // (as drawHook)
    if (liveGpuTimeOn.load(std::memory_order_relaxed)) lg_list_open(l, s.recordGen);
    if (s.plainTargetsN && !ownCalls) note_plain_targets(s);
    if (!ownCalls) cull_indirect(s);  // (focus culling: an indirect dispatch on its buffers)
    if (!ownCalls) obj_indirect_hook();  // ([experiment] ace_object_motion_log: counted)
    ID3D12PipelineState* twin = before_draw(l, s, UINT32_MAX, true);
    // (leave out: as drawHook)
    const bool out = twin && s.doubling && !prof::phase_ei_eyes_only(s.profPhase) && leave_out_doubled(l, s, s.gamePso);
    const bool splitOut = out && eyes_by_twin(s) && (s.comp || s.split || s.flagsSplit);
    const bool eyesOnly = prof::phase_ei_eyes_only(s.profPhase) || (out && !splitOut);
    const LeaveSplit leaveSplit(splitOut);
    flags_tally(s, twin, eyesOnly);
    if (skyRouteFor.load(std::memory_order_relaxed) == l) sky_route_note(l, s, twin, eyesOnly);
    // Under a twin: the commands run from our copy of their arguments, each InstanceCount doubled on the GPU (the
    // count buffer as the game wrote it; a signature's own root arguments set per command as before, ours a parameter
    // no signature names). One that can't be copied is a blocker (counted, the reason logged).
    if (twin) {
        ArgPlan plan;
        const int why = arg_plan(s, sig, max, args, argOffset, count, countOffset, plan);
        if (why == kEiNotDraw) {
            twin = nullptr;  // (it draws nothing: as the game made it in either mode)
        } else {
            stereoRoomDraws.fetch_add(1, std::memory_order_relaxed);
            if (s.comp && s.doubling && !eyesOnly) {
                // Focus textures: split as focus culling's (its culled commands for the focus views when it runs), the
                // focus views into the textures; never a doubled argument copy.
                ei_cut(s, kEiCutOtherEi);
                // (what its commands set is followed and reset after it, ei_after; the replay binds the root
                // signature the game had bound at it, so the signature's own must be that one)
                uint8_t keep = group_keep(s);
                if (keep == kKeeps && plan.lay.setsCut) keep = kKeepIndirect;
                if (keep == kKeeps && plan.lay.root && plan.lay.root != s.gfxRoot) keep = kKeepIndirectRoot;
                if (keep == kKeeps) {
                    GroupDraw d;
                    d.kind = 2;
                    d.sig = sig, d.max = max, d.args = args, d.argOffset = argOffset, d.count = count;
                    d.countOffset = countOffset;
                    comp_group_draw(
                        l, s,
                        [&] {
                            live_call(l, s, false,
                                      [&] { indirectOriginal(l, sig, max, args, argOffset, count, countOffset); });
                        },
                        d,
                        [&](GroupDraw& r) {  // (focus culling: our culled commands, its instances' buffers moved)
                            CullEiPlan cp;
                            if (!s.split || !cull_focus_ei(l, s, sig, max, args, argOffset, count, countOffset, &cp))
                                return;
                            r.args = cp.commands;
                            r.vbMoved = cp.moved;
                            r.vbAt = static_cast<uint32_t>(s.grp.vbViews.size());
                            for (uint32_t m = cp.moved; m; m &= m - 1) {
                                D3D12_VERTEX_BUFFER_VIEW v = s.vbs[std::countr_zero(m)];
                                v.BufferLocation = cp.to + (v.BufferLocation - cp.from);
                                s.grp.vbViews.push_back(v);
                            }
                            for (uint32_t m = cp.moved; m; m &= m - 1)
                                s.grp.vbViews.push_back(s.vbs[std::countr_zero(m)]);
                        });
                    unknownWrites.fetch_add(1, std::memory_order_relaxed);
                    if (s.split) splitIndirect.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                group_kept(l, s, keep);
                comp_split_draw(
                    l, s,
                    [&] {
                        live_call(l, s, false,
                                  [&] { indirectOriginal(l, sig, max, args, argOffset, count, countOffset); });
                    },
                    [&] {
                        if (!s.split || !cull_focus_ei(l, s, sig, max, args, argOffset, count, countOffset, nullptr))
                            indirectOriginal(l, sig, max, args, argOffset, count, countOffset);
                    });
                unknownWrites.fetch_add(1, std::memory_order_relaxed);
                if (s.split) splitIndirect.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (s.flagsSplit && !s.split && s.doubling && !eyesOnly) {
                // (a widened flags pass: as the split below, no culled commands)
                ei_cut(s, kEiCutOtherEi);
                const auto again = [&] { indirectOriginal(l, sig, max, args, argOffset, count, countOffset); };
                split_draw(l, s, [&] { live_call(l, s, false, again), lg_call_done(l); }, again);
                flagsSplitDraws.fetch_add(1, std::memory_order_relaxed);
                unknownWrites.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (s.split && s.doubling && !eyesOnly) {
                // Focus culling's split: no argument copy, no doubled instances: the game's call for the eyes, the
                // same call under the flag twin for the focus views.
                ei_cut(s, kEiCutOtherEi);
                const bool focus = split_draw(
                    l, s,
                    [&] {
                        live_call(l, s, false,
                                  [&] { indirectOriginal(l, sig, max, args, argOffset, count, countOffset); });
                    },
                    [&] {  // (stage 3: from our culled commands when they're there)
                        if (!cull_focus_ei(l, s, sig, max, args, argOffset, count, countOffset, nullptr))
                            indirectOriginal(l, sig, max, args, argOffset, count, countOffset);
                    });
                if (!focus) cullDrawsLeft[kLeftNoFocusCall].fetch_add(1, std::memory_order_relaxed);
                unknownWrites.fetch_add(1, std::memory_order_relaxed);
                splitIndirect.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            ID3D12Resource* copy = nullptr;
            UINT64 copyOffset = 0;
            if (why != kEiLefts) {
                ei_left(s, why, true);
            } else if (s.doubling && !eyesOnly) {  // (the GPU profile's P4: eyes only; leave out)
                // (batched: joins the list's run, or opens one; -1: this one copied alone, as with batching off)
                const int batched = opts.eiBatch ? arg_batch(l, s, plan, copy, copyOffset) : -1;
                bool copied = batched == 1;
                if (batched < 0) {
                    const uint64_t timed = prof_begin(l, s);
                    copied = arg_copy(l, s, plan, copy, copyOffset);
                    if (copied) prof::end(l, timed, prof::kArgCopy);
                }
                if (copied) {
                    live_shared(s);  // (as drawHook)
                    focus_pass(l, s, twin);
                    {
                        const FourAround four(l, s);
                        indirectOriginal(l, sig, max, copy, copyOffset, count, countOffset);
                    }
                    note_draw(s, false);
                    unknownWrites.fetch_add(1, std::memory_order_relaxed);
                    bump(kDoubledIndirect);
                    doubled(s);
                    return;
                }
            }
        }
    }
    if (s.grp.draws) {  // (focus groups: a dispatch or another draw: drawn after the group's)
        IndirectLayout lay;
        signature_layout(sig, lay);
        group_flush(l, s, lay.kind == 3 ? kGrpDispatch : kGrpDraw);
    }
    ei_cut(s, kEiCutOtherEi);  // (its commands may write what a later ExecuteIndirect of the run reads)
    game_pipeline(l, s);
    if (!opts.liveEyes || !liveArmed.load(std::memory_order_relaxed)) {  // (no signature looked up: live not asked)
        indirectOriginal(l, sig, max, args, argOffset, count, countOffset);
    } else {  // (live eyes: an eye's pass or an indirect dispatch, its constants; one whose signature sets a patched one
              // held)
        IndirectLayout lay;
        liveIndirectLooks.fetch_add(1, std::memory_order_relaxed);
        const bool dispatch = signature_layout(sig, lay) && lay.kind == 3;
        if (lay.setN) live_signature_sets(s, dispatch, lay);
        if (dispatch) live_indirect_dispatch(s);
        live_call(l, s, dispatch, [&] { indirectOriginal(l, sig, max, args, argOffset, count, countOffset); });
        lg_call_done(l);
    }
    note_draw(s, false);
    unknownWrites.fetch_add(1, std::memory_order_relaxed);  // (its commands' UAV writes aren't enumerated)
    if (!twin) per_eye_after(l, s, [&] { indirectOriginal(l, sig, max, args, argOffset, count, countOffset); });
}

void STDMETHODCALLTYPE copyResourceHook(List* l, ID3D12Resource* dst, ID3D12Resource* src) {
    HookClock clock(kHookLists);
    if (ownCalls) return copyResourceOriginal(l, dst, src);
    grp_flush(l, kGrpCopy);
    ei_cut(state_of(l), kEiCutWrite);
    if (opts.liveEyes) live_written(state_of(l), dst, 0, UINT64_MAX);  // (a buffer: our copies of it made again)
    if (opts.liveEyes) live_image_written_tag(dst, kTagWholeCopy, "a whole copy into it");
    if (aa_auto()) note_any_write(state_of(l), dst);
    if (ghostProbeOn.load(std::memory_order_relaxed))
        ghost_clear_seen(l, state_of(l), dst, kClearCopyResource, 0, nullptr);
    Room ra, rb;
    const bool a = room_of(dst, &ra), b = room_of(src, &rb);
    if (a) flush_writes(state_of(l));
    if (a == b) {  // (both rooms: every subresource, slice 1's too)
        copyResourceOriginal(l, dst, src);
        if (ListState& s = state_of(l); a && s.comp) {  // (focus textures: theirs too, whole)
            const D3D12_TEXTURE_COPY_LOCATION to{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            comp_copy(l, s, &to, 0, 0, &from, nullptr, rb);
        }
        if (a) note_write(&state_of(l), dst, true, nullptr, nullptr, src);
        if (!a) cull_copy(l, dst, 0, src, 0, 0, true);  // (focus culling: a copy into a culling buffer, into ours too)
        return;
    }
    if (a)
        note_write(&state_of(l), dst, false, nullptr,
                   "CopyResource from a texture outside the room (slice 1 not written)");
    if (b) note_copied_from(dst, src);
    // One has two slices, the other one: slice 0, every mip (subresource m of each: mip m of slice 0; no planes).
    const uint32_t mips = a ? ra.mips : rb.mips;
    Own own;  // (our copies: not the table census's)
    for (uint32_t m = 0; m < mips; ++m) {
        D3D12_TEXTURE_COPY_LOCATION to{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        to.SubresourceIndex = from.SubresourceIndex = m;
        if (safe_copy(kSiteNarrowCopy, to, 0, 0, 0, from, nullptr)) l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    bump(kCopiesNarrowed);
    if (b && !a) final_from_copy(l, dst, src, D3D12_RESOURCE_STATE_COPY_SOURCE, "CopyResource");
    if (say(kSayCopy, 4))
        logf("d3d12 multiview: CopyResource %p -> %p (one of them a room texture): copied slice 0 only (%u mip(s))",
             static_cast<void*>(src), static_cast<void*>(dst), mips);
}

}  // namespace impl
}  // namespace simqvfr::mv12
