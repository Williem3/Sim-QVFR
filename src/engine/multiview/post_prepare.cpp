// A post pass prepared, begun and ended for the focus views.
#include "engine/multiview/post_prepare.h"
#include "engine/multiview/msaa_vectors_log.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/instance_doubling.h"
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/slice1_fresh.h"
#include "engine/multiview/slice_probe.h"
#include "engine/multiview/msaa_resolve.h"

namespace simqvfr::mv12 {
namespace impl {

bool post_prepare(List* l, ListState& s, bool dispatch, uint32_t vertices, uint32_t instances, const UINT (&groups)[3],
                  PostPlan& plan, bool finalPass) {
    // (post_after checked `passing` and holds it now; plan.perEyeMay: where it stops before its verdict, a scene draw
    // goes on to stage 2 as before)
    plan.perEyeMay = true;
    if (!(opts.stages & kStagePost) || ownCalls || !is_active() || !device || !s.gamePso) return false;
    // (the chain off: a full-screen draw into one target that isn't a room: the pass graph's, a display tail's)
    const bool plainTarget = !dispatch && !finalPass && !s.roomTargets && s.plainRt.resource && !opts.postChain &&
                             full_screen_draw(vertices, instances);
    if (!dispatch && !finalPass && !plainTarget &&
        (!s.roomTargets || s.otherRts || !full_screen_draw(vertices, instances)))
        return false;  // (no room target, or a scene draw: per-eye territory)
    // (the chain off: a pass into a room or a texture of the final pass's display tail is made again, final_tail; a
    // dispatch's, by the UAV it writes, below)
    bool tailPass = !opts.postChain && !finalPass && !dispatch &&
                    (plainTarget ? tail_pass(&s.plainRt.resource, 1) : tail_pass(s.targetRooms, s.targetRoomsN));
    const bool tailMaybe = !opts.postChain && dispatch && tail_any();
    ID3D12Resource* tailUav = nullptr;  // (a dispatch's UAV write of a display tail texture outside the room)
    bool tailRoomUav = false;           // (... of a display tail room)
    Geometry g;
    if (!list_geometry(s, g)) return false;  // (focus textures: the size the list's focus views are drawn at)
    ID3D12RootSignature* root = dispatch ? s.computeRoot : s.gfxRoot;
    const std::shared_ptr<const RootShape> shape = root ? shape_of(root) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape || !step) return false;
    plan.perEyeMay = false;
    flush_writes(s);  // (the draws before it: written before it reads)
    if (post_blocked()) {
        bump(kPostSingle);
        s.postWhy = "stage 1 off for the session";
        return false;
    }
    const UINT64* tables = dispatch ? s.computeTables : s.gfxTables;
    PassTally t;
    t.rootUav = (dispatch ? s.computeUavSet : s.gfxUavSet) != 0;
    t.directHeap = shape->directHeap;
    // (the final pass, a display tail pass into a texture outside the room: their target ours in the focus pass)
    t.roomTarget = finalPass || (!dispatch && s.roomRts > 0) || (plainTarget && tailPass);
    t.roomDepth = !dispatch && s.dsRoom;
    t.otherTarget = !finalPass && !dispatch && s.otherRts > 0 && !(plainTarget && tailPass);
    // The eye a draw's one viewport is over (a pending hand-back of that eye's is read as ours), else -1.
    int passEye = -1;
    if (!dispatch && s.vpN == 1) eye_of_viewport(g, s.vps[0], passEye);
    struct Use {
        UINT param = 0, base = 0;
        std::shared_ptr<HeapRec> heap;
    };
    Use uses[8];
    uint32_t nUses = 0;
    struct VeilUse {
        ViewRec rec;
        PostVeil* veil = nullptr;
    };
    std::vector<VeilUse> veils;
    struct HandUse {
        HandBack hand;
        ID3D12Resource* ours = nullptr;
    };
    std::vector<HandUse> hands;
    ID3D12Resource* output = dispatch ? nullptr : s.rtFirst;
    UINT outputMip = 0;
    int outputRank = -1;
    ID3D12Resource* roomRead[8] = {};  // (stage 3: the room textures it read, the texture it wrote)
    DXGI_FORMAT roomReadFormat[8] = {};
    ID3D12Resource* roomUavs[8] = {};  // (the room textures it writes: their slice 1 written with it, or not)
    UINT roomUavMip[8] = {};
    const void* reads[16] = {};  // (the pass graph: every texture it reads, every texture it writes)
    const void* writes[6] = {};
    uint32_t nReads = 0, nWrites = 0;
    ID3D12Resource* msRead = nullptr;  // (a multisampled room texture it reads: a single-sample output is its resolve)
    // (the final pass: every 2D texture it reads, rooms or not, by its view's format; the atlas-size ones outside the
    // room: one of them may be the input fed from the scene colour)
    ID3D12Resource* texRead[8] = {};
    DXGI_FORMAT texReadFormat[8] = {};
    uint32_t nTexRead = 0;
    const void* atlasOtherRes[8] = {};
    uint32_t nAtlasOther = 0;
    uint32_t nRoomRead = 0, nHandReads = 0, nOtherTex = 0, nRoomUav = 0;
    ID3D12Resource* otherTex = nullptr;
    std::memset(s.handReads, 0, sizeof(s.handReads));
    for (UINT i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& ts = shape->params[i];
        if (!ts.table || ts.sampler || !tables[i]) continue;
        if (ts.unbounded) {
            ++t.unbounded;
            if (ts.unboundedUav) ++t.unboundedUav;
            continue;
        }
        UINT base = 0;
        std::shared_ptr<HeapRec> heap = heap_at_gpu(tables[i], base);
        bool swap = false;
        for (uint32_t k = 0; k < ts.count; ++k) {
            if (!(ts.used >> k & 1)) continue;
            ViewRec rec;
            if (!heap || base + k >= heap->count || !rec_of(heap->ids[base + k].load(std::memory_order_relaxed), rec)) {
                ++t.unrecorded;
                continue;
            }
            Room room{};
            const bool isRoom = rec.resource && room_of(rec.resource, &room);
            if (isRoom && mvl_on() && (rec.kind == 1 || rec.kind == 2)) mvl_room_bound(s, rec.resource, rec.kind);
            if (rec.kind == 1 && isRoom && room.samples > 1) msRead = rec.resource;
            if (rec.kind == 2 && isRoom && nRoomUav < 8 &&
                std::find(roomUavs, roomUavs + nRoomUav, rec.resource) == roomUavs + nRoomUav) {
                roomUavMip[nRoomUav] = rec.hasDesc && rec.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D
                                           ? rec.uav.Texture2D.MipSlice
                                           : 0;
                roomUavs[nRoomUav++] = rec.resource;
                if (dispatch) live_uav_seen(s, rec.resource, roomUavMip[nRoomUav - 1]);  // (live eyes' clear)
            }
            if (rec.kind == 1 && rec.resource && nReads < 16 &&
                std::find(reads, reads + nReads, rec.resource) == reads + nReads)
                reads[nReads++] = rec.resource;
            if (rec.kind == 2 && rec.resource) note_any_write(s, rec.resource);
            if (rec.kind == 2 && rec.resource && nWrites < 6 &&
                std::find(writes, writes + nWrites, rec.resource) == writes + nWrites)
                writes[nWrites++] = rec.resource;
            if ((finalPass || tailPass || tailMaybe) && rec.kind == 1 && rec.resource &&
                rec.dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D && nTexRead < 8 &&
                std::find(texRead, texRead + nTexRead, rec.resource) == texRead + nTexRead) {
                texReadFormat[nTexRead] =
                    rec.hasDesc && rec.srv.Format != DXGI_FORMAT_UNKNOWN ? rec.srv.Format : rec.format;
                texRead[nTexRead++] = rec.resource;
                if (!isRoom && !opts.postChain) swap = true;  // (its table remade: the input may be swapped)
            }
            if (rec.kind == 1 && isRoom && nRoomRead < 8 &&
                std::find(roomRead, roomRead + nRoomRead, rec.resource) == roomRead + nRoomRead) {
                roomReadFormat[nRoomRead] = room.format;
                roomRead[nRoomRead++] = rec.resource;
            } else if (rec.kind == 1 && rec.resource && !isRoom && nHandReads < 4) {
                s.handReads[nHandReads++] = rec.resource;
            }
            if (rec.kind == 2 && rec.resource && !isRoom && rec.dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                otherTex = rec.resource;
                ++nOtherTex;
            }
            HandBack hand;
            if (rec.kind == 1 && isRoom) {
                D3D12_SHADER_RESOURCE_VIEW_DESC v = rec.srv;
                ++(rec.hasDesc && slice_srv(v) ? t.roomSrv : t.badView);
                swap = true;
            } else if (rec.kind == 1 && rec.resource && (finalPass || tailPass || tailMaybe) &&
                       tail_ours_of(rec.resource)) {
                ++t.roomSrv;  // (a display tail texture outside the room: read as ours, remake_descriptor)
                swap = true;
            } else if (rec.kind == 1 && rec.resource && passEye >= 0 && (opts.stages & kStageDlss) &&
                       hand_pending(rec.resource, passEye, hand)) {
                ++t.hands;
                swap = true;
                if (std::none_of(hands.begin(), hands.end(),
                                 [&](const HandUse& u) { return u.hand.gameOutput == rec.resource; }))
                    hands.push_back({hand, nullptr});
            } else if (rec.kind == 1 && rec.resource && rec.dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                       veil_level(rec.w, rec.h, 2 * g.eyeW, g.eyeH)) {
                ++t.veils;
                swap = true;
                if (std::none_of(veils.begin(), veils.end(),
                                 [&](const VeilUse& u) { return u.rec.resource == rec.resource; }))
                    veils.push_back({rec, nullptr});
            } else if (rec.kind == 1) {
                ++t.otherSrv;
                if (rec.resource && rec.dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rec.w == 2 * g.eyeW &&
                    rec.h == g.eyeH) {
                    ++t.atlasOther;
                    if (nAtlasOther < 8) atlasOtherRes[nAtlasOther++] = rec.resource;
                }
            } else if (rec.kind == 2 && isRoom) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC v = rec.uav;
                ++(rec.hasDesc && slice_uav(v) ? t.roomUav : t.badView);
                if (tailMaybe && tail_pass(&rec.resource, 1)) tailRoomUav = true;
                const UINT mip = rec.hasDesc && rec.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D
                                     ? rec.uav.Texture2D.MipSlice
                                     : 0;
                t.uavMipLo = std::min<uint32_t>(t.uavMipLo, mip);
                t.uavMipHi = std::max<uint32_t>(t.uavMipHi, mip);
                swap = true;
                if (dispatch && colour_rank(room.format) > outputRank) {
                    outputRank = colour_rank(room.format);
                    output = rec.resource;
                    outputMip = rec.hasDesc && rec.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D
                                    ? rec.uav.Texture2D.MipSlice
                                    : 0;
                }
            } else if (rec.kind == 2 && rec.resource && tailMaybe && rec.dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                       tail_pass(&rec.resource, 1)) {
                ++t.roomUav;  // (a display tail texture outside the room: written as ours, remake_descriptor)
                swap = true;
                tailUav = rec.resource;
            } else if (rec.kind == 2) {
                ++t.otherUav;
                if (!rec.resource || (rec.w <= 1 && rec.h <= 1)) ++t.dummyUav;
                if (t.otherUav == 1) {
                    t.otherUavRes = rec.resource;
                    t.otherUavW = rec.w;
                    t.otherUavH = rec.h;
                }
            }
        }
        if (swap) {
            if (nUses == 8 || !heap || !heap->tail) {
                ++(heap && !heap->tail ? t.noTail : t.unrecorded);  // (nowhere to remake it)
                continue;
            }
            uses[nUses++] = {i, base, heap};
        }
    }
    s.writesKnown = !t.unrecorded && !t.unboundedUav && !t.directHeap && !t.rootUav;
    if (dispatch) {  // (live eyes: what it writes, for the line naming a pass with no rule)
        s.liveWroteN = nWrites;
        std::copy(writes, writes + nWrites, s.liveWrote);
        s.liveReadN = std::min<uint32_t>(nReads, 6);
        std::copy(reads, reads + s.liveReadN, s.liveRead);
        s.liveReadRoom = nRoomRead > 0 || t.roomSrv > 0;
        s.liveReadsKnown = !t.unrecorded && !t.unbounded && !t.directHeap;
    }
    if (tailMaybe && (tailUav || tailRoomUav)) tailPass = true;
    // (the chain off: a final pass whose only image is a display-referred atlas-size texture outside the room is a
    // display tail's candidate: final_tail decides, not "reads no room texture")
    if (finalPass && !opts.postChain && !t.roomSrv && !t.veils && !t.hands)
        for (uint32_t i = 0; i < nTexRead; ++i)
            if (!room_of(texRead[i]) && display_referred(texReadFormat[i]) && is_live(texRead[i]) &&
                real_desc(texRead[i]).Width == 2ull * g.eyeW && real_desc(texRead[i]).Height == g.eyeH) {
                ++t.roomSrv;
                break;
            }
    // A dispatch reading a multisampled room and writing a texture that isn't one: the game's own MSAA resolve (ACE's
    // reads two MSAA rooms and a history): its shader named, once each, with every binding (for the focus MSAA path).
    if (dispatch && msRead && otherTex) msaa_resolve_seen(s, msRead, otherTex, groups);
    // The pass graph: what it writes from what it reads (the final pass: the root; a draw: its targets).
    if (finalPass) {
        nWrites = 0;
        writes[nWrites++] = final_root();
    } else if (!dispatch) {
        for (uint32_t i = 0; i < s.targetRoomsN && nWrites < 6; ++i)
            if (std::find(writes, writes + nWrites, s.targetRooms[i]) == writes + nWrites)
                writes[nWrites++] = s.targetRooms[i];
        if (s.rtFirst && nWrites < 6 && std::find(writes, writes + nWrites, s.rtFirst) == writes + nWrites)
            writes[nWrites++] = s.rtFirst;
        if (plainTarget && nWrites < 6) writes[nWrites++] = s.plainRt.resource;
    }
    if (nReads) {
        AcquireSRWLockExclusive(&graphLock);
        for (uint32_t o = 0; o < nWrites; ++o)
            for (uint32_t i = 0; i < nReads; ++i) graph.wrote(writes[o], reads[i]);
        ReleaseSRWLockExclusive(&graphLock);
    }
    if (finalPass) {
        SubmittedLayout seen;
        if (submitted_layout(s.finalTarget.resource, seen)) note_final_target(s.finalTarget);
    }
    ID3D12Resource* sceneTex = nullptr;  // (the chain off, the final pass: our scene copy, its colour reads' source)
    ID3D12Resource* sceneRoom = nullptr;
    ID3D12Resource* sceneInput = nullptr;  // (... the input fed from it: rooms or not)
    const PostVerdict verdict = post_verdict(t, dispatch);
    const char* why = verdict == PostVerdict::kDouble ? nullptr : post_verdict_name(verdict);
    plan.perEyeMay = verdict != PostVerdict::kDouble && per_eye_may_take(verdict);
    // The chain off: a pass that would be doubled stays single (its reads and writes are in the pass graph above: the
    // scene colour's lineage); only the final pass is made again.
    const bool chainOff = !opts.postChain;
    // (focus textures: the final pass and the scene colour's composite are drawn over the whole focus texture, once the
    // guard below proves their reads take a UV over the viewport; a pass of the post chain or of a display tail isn't
    // made for them: the set refused, all or nothing, and this one skipped)
    if (s.comp && verdict == PostVerdict::kDouble && !finalPass && (!chainOff || tailPass)) {
        comp_refuse_pass(s, chainOff ? "a display tail pass made again" : "a post chain pass made again (chain on)");
        comp_skip(chainOff ? kCompSkipFinal : kCompSkipPost);
        s.postWhy = "focus textures in use: a pass not made for them (the set refused)";
        return false;
    }
    // The scene colour's composite (ACE's transparency composite: it reads the transparents' rooms and the flags and
    // writes the lit scene): a full-screen draw into the stereo-drawn scene colour whose every room read was drawn by
    // the stereo passes this frame or last (their slice 1 holds the focus views), no eye-layout texture read: made again
    // on slice 1 with the chain off (ace_multiview_oit_composite), the scene copy taken again after it.
    bool composite = false;
    if (!why && !finalPass && !dispatch && chainOff && !tailPass) {
        ID3D12Resource* const scene = post.sceneRoom.load(std::memory_order_relaxed);
        const bool writesScene =
            scene && std::find(s.targetRooms, s.targetRooms + s.targetRoomsN, scene) != s.targetRooms + s.targetRoomsN;
        uint32_t drawn = 0;
        bool readsScene = false;
        AcquireSRWLockShared(&tallyLock);
        for (uint32_t i = 0; i < nRoomRead; ++i) {
            readsScene = readsScene || roomRead[i] == scene;
            drawn += slice1Drawn.drawn(roomRead[i]) ? 1 : 0;
        }
        ReleaseSRWLockShared(&tallyLock);
        composite = scene_composite(oitCompositeOn.load(std::memory_order_relaxed), writesScene, nRoomRead, drawn,
                                    readsScene, t.atlasOther, t.veils, t.hands);
        if (composite) {
            static std::mutex saidLock;
            static SeenOnce<const void*, 32> compositeSaid;
            bool first = false;
            {
                std::lock_guard<std::mutex> lock(saidLock);
                first = compositeSaid.first(s.gamePso);
            }
            if (first) {
                std::pair<uint64_t, uint64_t> h{};
                AcquireSRWLockShared(&vsHashLock);
                if (const auto it = vsHashes.find(s.gamePso); it != vsHashes.end()) h = it->second;
                ReleaseSRWLockShared(&vsHashLock);
                logf(
                    "d3d12 multiview: post: the scene colour's composite: pipeline %p (vs %016llx ps %016llx) reads %u "
                    "room(s) the stereo passes drew this frame or last and writes the scene colour %p: made again on "
                    "slice 1 with the chain off (ace_multiview_oit_composite=1), the scene copy taken after it",
                    static_cast<void*>(s.gamePso), static_cast<unsigned long long>(h.first),
                    static_cast<unsigned long long>(h.second), nRoomRead, static_cast<void*>(scene));
            }
        }
    }
    plan.composite = composite;
    if (!finalPass && !dispatch && chainOff && !tailPass && !composite)
        composite_not_said(s, why, t, roomRead, roomReadFormat, nRoomRead, atlasOtherRes, nAtlasOther);
    if (!why && !finalPass && chainOff && !tailPass && !composite)
        why = "the post chain off (ace_multiview_post_chain=0): only the final pass is made again";
    int transient = -1;  // (a Transient: the focus image held while it lasts)
    if (!why && l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        why = "on a compute (or copy) list: async compute kept single";
    if (!why && finalPass) {  // (its viewport over the submitted image mapped to the atlas the room is laid out in)
        SubmittedLayout lay;
        D3D12_VIEWPORT atlasVp{};
        why = final_target_why(s.finalTarget.samples, s.finalTarget.format);
        if (!why && !submitted_layout(s.finalTarget.resource, lay))
            why = "its target is a swap chain image not submitted as a projection view last frame";
        if (!why && s.vpN != 1) why = "it sets more than one viewport";
        if (!why) why = final_viewport(g, lay, s.vps[0], s.finalTarget.w, s.finalTarget.h, atlasVp);
        plan.comp = s.comp != nullptr;
        plan.compEpoch = s.compEpoch;
        // (focus quality: over the output's size, focus AA's; the drawn size at DLAA)
        if (!why && plan.comp && !comp_draw_area(out_geometry(g), atlasVp, plan.vp, plan.sc)) {
            why = "focus textures: the final pass isn't drawn over the whole atlas (per eye): the set refused";
            comp_refuse_pass(s, "a final pass not drawn over the whole atlas (a per-eye viewport)");
        }
        if (!why && plan.comp && compAtlasVp.load(std::memory_order_relaxed)) plan.vp = atlasVp;  // (the control)
        if (!why && !plan.comp && !post_draw_area(g, atlasVp, plan.vp, plan.sc)) why = "no focus views to draw into";
        if (!why) final_texture(g, s.finalTarget, plan, why);
        if (!why) note_path(s.gamePso);
        // (a display-referred input: its display tail made again reads the scene copy; the final pass their slice 1)
        bool tailLive = false;
        if (!why && chainOff && !finalRoomsOnly.load(std::memory_order_relaxed) &&
            !tailOff.load(std::memory_order_relaxed))
            why = final_tail(texRead, texReadFormat, nTexRead, tailLive);
        plan.tailLive = tailLive;
        if (!why && tailLive && plan.comp) {
            why = "focus textures: the final pass reads a display tail (not made for them): the set refused";
            comp_refuse_pass(s, "the final pass reads a display tail (its passes aren't made for focus textures)");
        }
        if (!why && chainOff && !tailLive)
            why = finalRoomsOnly.load(std::memory_order_relaxed)
                      ? final_scene(roomRead, roomReadFormat, nRoomRead, sceneTex, sceneRoom, sceneInput)
                      : final_scene(texRead, texReadFormat, nTexRead, sceneTex, sceneRoom, sceneInput);
        // (focus textures: the scene copy of the list's set only, at its size; another set's (a size change) or slice
        // 1's: the focus image held this frame)
        if (!why && sceneTex && opts.focusTextures && post.sceneEpoch.load(std::memory_order_relaxed) != s.compEpoch) {
            why = "the scene copy was taken from another focus texture set than this list's (a size change)";
            transient = kTrComp;
        }
        // (... and while the upscaler hands nothing back into them: held until it does or the set is refused)
        if (!why && list_slot(s) == UINT32_MAX) {
            why = "focus textures: its list's frame constants are gone from the ring";
            transient = kTrComp;
        }
        if (!why) plan.sceneTex = sceneTex;
        // (focus quality: focus AA's output at the output's size, read in the deferred redraw)
        if (!why && sceneTex && plan.comp && focus_upscaled(g)) plan.upTex = up_texture(g, sceneTex, why);
        if (!why && sceneInput && !room_of(sceneInput)) {
            // (fed from the scene copy: not a veil to resample, not an atlas-size read in the eye layout)
            veils.erase(std::remove_if(veils.begin(), veils.end(),
                                       [&](const VeilUse& v) { return v.rec.resource == sceneInput; }),
                        veils.end());
            uint32_t left = 0;
            for (uint32_t i = 0; i < nAtlasOther; ++i) left += atlasOtherRes[i] != sceneInput ? 1 : 0;
            t.atlasOther = left;
        }
    } else if (!why && !dispatch && s.comp) {  // (focus textures: the composite, over the whole focus texture)
        plan.comp = true;
        if (!(s.vpN == 1 && comp_draw_area(g, s.vps[0], plan.vp, plan.sc))) {
            why = "focus textures: a pass made again not drawn over the whole atlas: the set refused";
            comp_refuse_pass(s, "a pass made again not drawn over the whole atlas (a per-eye viewport)");
        }
    } else if (!why && !dispatch && !(s.vpN == 1 && post_draw_area(g, s.vps[0], plan.vp, plan.sc))) {
        why = "its viewport isn't the atlas or one eye (kept single)";
    }
    // The display tail's first pass (the tonemap: it reads an HDR image): that read fed from the scene copy, as the
    // final pass's is without a tail; the others read the tail rooms' slice 1.
    if (!why && tailPass) {
        int rank = 0;
        DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN;
        for (uint32_t i = 0; i < nTexRead; ++i)
            if (colour_rank(texReadFormat[i]) > rank) rank = colour_rank(texReadFormat[i]), f = texReadFormat[i];
        if (rank > 0 && !display_referred(f)) {
            why = final_scene(texRead, texReadFormat, nTexRead, sceneTex, sceneRoom, sceneInput,
                              "the display tail's first pass");
            if (!why) plan.sceneTex = sceneTex;
            if (!why && sceneInput && !room_of(sceneInput)) {
                veils.erase(std::remove_if(veils.begin(), veils.end(),
                                           [&](const VeilUse& v) { return v.rec.resource == sceneInput; }),
                            veils.end());
                uint32_t left = 0;
                for (uint32_t i = 0; i < nAtlasOther; ++i) left += atlasOtherRes[i] != sceneInput ? 1 : 0;
                t.atlasOther = left;
            }
        }
    }
    // A display tail pass into a texture outside the room: made again into ours (its RTV, or its UAV for a dispatch).
    if (!why && tailPass && (plainTarget || tailUav)) {
        ID3D12Resource* node = plainTarget ? s.plainRt.resource : tailUav;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
        const char* oursWhy = nullptr;
        if (ID3D12Resource* ours = tail_ours_for(g, node, plainTarget ? s.plainRt.format : DXGI_FORMAT_UNKNOWN,
                                                 plainTarget ? &rtv : nullptr, oursWhy)) {
            plan.tailNode = node;
            plan.tailOurs = ours;
            plan.tailOursRtv = rtv;
            plan.tailOursUav = !plainTarget;
        } else {
            why = oursWhy;
        }
    }
    if (!why && dispatch) {
        uint32_t n[3];
        DispatchCut cut;
        const uint32_t gr[3] = {groups[0], groups[1], groups[2]};
        if (!threads_of(s.gamePso, n)) {
            why = "its numthreads unknown (no PSV0 of validator 1.6 on, or its creation unseen: kept single)";
            transient = kTrThreads;
        } else if (!dispatch_cut(gr, n, 2 * g.eyeW, g.eyeH, 2 * g.focusW, g.focusH, cut)) {
            why = cut.why;
        } else {
            std::memcpy(plan.groups, cut.groups, sizeof(plan.groups));
        }
    }
    // Slice 1's freshness (the chain on): every room texture it reads must have slice 1 as fresh as slice 0. A stale one
    // is filled from its lineage just before; else the focus image is held. The pass is still made again (kept single,
    // its own outputs would go stale in turn). The chain off: the final pass's colour reads are the scene copy.
    if (!why && !chainOff) {
        PassGraph::Stale pass;
        std::copy(writes, writes + nWrites, pass.outs);
        pass.nOuts = nWrites;
        for (uint32_t i = 0; i < nRoomRead; ++i)
            if (!fresh_read(l, s, roomRead[i], pass)) post.stale.fetch_add(1, std::memory_order_relaxed);
    }
    // Focus textures: every room read becomes its focus texture's (the colour one read as the scene copy, remade
    // below); proven first by the guard for each binding we replace, all or nothing.
    const auto topMip2d = [](const ViewRec& rec) {
        return rec.hasDesc && rec.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
               rec.srv.Texture2D.MostDetailedMip == 0;
    };
    const auto sceneTakes = [&](const ViewRec& rec, const Room& room) {  // (remake_descriptor's scene copy reads)
        return sceneTex && colour_rank(room.format) > 0 && topMip2d(rec);
    };
    if (!why && plan.comp) {
        std::vector<CompReplaced> replaced;
        const char* compWhy = nullptr;
        std::string viewText, compDetail;
        for (uint32_t u = 0; u < nUses && !compWhy && !why; ++u) {
            const TableShape& ts = shape->params[uses[u].param];
            const HeapRec& heap = *uses[u].heap;
            for (uint32_t k = 0; k < ts.count && !compWhy && !why; ++k) {
                if (!(ts.used >> k & 1)) continue;
                ViewRec rec;
                if (!rec_of(heap.ids[uses[u].base + k].load(std::memory_order_relaxed), rec) || !rec.resource) continue;
                Room room{};
                const bool isRoom = room_of(rec.resource, &room);
                if (rec.kind == 2 && isRoom) compWhy = "a pass made again that writes a room through a UAV";
                if (rec.kind != 1 || (!isRoom && rec.resource != sceneInput)) continue;
                CompReplaced rep;
                bool named = false;
                for (const TableShape::SrvRange& r : ts.srvRanges)
                    if (k >= r.offset && (r.count == UINT_MAX || k - r.offset < r.count)) {
                        rep.binding = r.space << 16 | (r.base + (k - r.offset));
                        named = true;
                        break;
                    }
                if (Companion* c = isRoom && !sceneTakes(rec, room) ? comp_of(s, rec.resource) : nullptr)
                    rep.w = c->w, rep.h = c->h;
                else if (sceneTex && (!isRoom || sceneTakes(rec, room)))
                    rep.w = static_cast<uint32_t>(sceneTex->GetDesc().Width), rep.h = sceneTex->GetDesc().Height;
                if (plan.upTex && sceneTex && (!isRoom || sceneTakes(rec, room)))  // (the deferred redraw's read)
                    rep.w = static_cast<uint32_t>(plan.upTex->GetDesc().Width), rep.h = plan.upTex->GetDesc().Height;
                if (isRoom && !sceneTakes(rec, room)) {
                    if (!comp_of(s, rec.resource)) {  // (made after the set: the next set has it)
                        comp_skip(kCompSkipNoTexture);
                        why = "focus textures: a room it reads has no focus texture in this list's set";
                        transient = kTrComp;
                        break;
                    }
                    // (a colour room the final pass reads as the scene copy keeps that rule: a 2D view of its top mip)
                    const bool sceneRule = sceneTex && colour_rank(room.format) > 0;
                    const Companion* cc = comp_of(s, rec.resource);
                    CompView cv = comp_view_fit(rec.hasDesc ? &rec.srv : nullptr, is_typeless(room.format), room.mips,
                                                room.samples, cc ? cc->samples : 1);
                    if ((comp_old(kCompOldView) || sceneRule) && !topMip2d(rec))
                        cv = {CompViewFit::kRefused, false, 0,
                              sceneRule ? "a colour room the scene copy stands for, read other than at its top mip "
                                          "through a 2D view"
                                        : "only a 2D view of its top mip taken (the old rule)"};
                    rep.mip0 = cv.fit == CompViewFit::kTopIfMip0 && !comp_old(kCompOldView);
                    if (cv.fit == CompViewFit::kRefused) {
                        compWhy = "a room read through a view other than a 2D view of its top mip";
                        comp_view_text(rec, room, named ? rep.binding : UINT32_MAX, compDetail);
                        compDetail += ": ";
                        compDetail += cv.why;
                    } else if ((cv.ms || cv.fit == CompViewFit::kTopIfMip0 || cv.plane || !topMip2d(rec)) &&
                               say(kSayCompView, 8)) {  // (only a view other than a plain 2D one of the top mip)
                        comp_view_text(rec, room, named ? rep.binding : UINT32_MAX, viewText);
                        logf(
                            "d3d12 multiview: focus textures: pipeline %p reads a room through %s: remade over its "
                            "focus texture as %s",
                            static_cast<void*>(s.gamePso), viewText.c_str(),
                            cv.fit == CompViewFit::kTop
                                ? (cv.ms ? "a multisampled view of its one sample" : "a 2D view of its one mip")
                                : "its one mip, if the guard finds only same-pixel loads of mip 0");
                    }
                }
                if (named) replaced.push_back(rep);
                if (!named) compWhy = "a replaced read whose shader register isn't in its table's ranges";
            }
        }
        // (focus quality: the final pass's target at the output's size, the composite's at the drawn size)
        const Geometry tg = finalPass ? out_geometry(g) : g;
        if (!why && !compWhy) compWhy = comp_guard_why(s, replaced, 2 * tg.focusW, tg.focusH);
        if (!why && compWhy) {
            comp_refuse_pass(s, compWhy, compDetail.empty() ? nullptr : compDetail.c_str());
            why = "focus textures: the guard refused this pass (the set refused)";
        }
        if (!why && say(finalPass ? kSayCompFinal : kSayCompComposite, 8))
            logf(
                "d3d12 multiview: focus textures: %s pipeline %p drawn %ux%u over its list's set %llu (%zu replaced "
                "binding(s) of focus textures or the scene copy; the guard checked their reads in the pixel shader, "
                "at an interpolated TEXCOORD or at the pixel; the vertex shader isn't checked)",
                finalPass ? "the final pass's" : "the composite's", static_cast<void*>(s.gamePso), 2 * g.focusW,
                g.focusH, static_cast<unsigned long long>(s.compEpoch), replaced.size());
    }
    // The veils first (our dispatch changes the compute state, put back), then the hand-backs, then the remade tables.
    for (VeilUse& v : veils) {
        if (why) break;
        if (!nUses) {
            why = "no heap tail";
            break;
        }
        const char* veilWhy = nullptr;
        if (!resample_veil(l, s, v.rec, g, uses[0].heap, v.veil, veilWhy, transient)) why = veilWhy;
    }
    for (HandUse& h : hands) {
        if (why) break;
        const char* handWhy = nullptr;
        if (!(h.ours = hand_texture(l, h.hand, handWhy))) {
            why = handWhy;
            transient = kTrHand;
        }
    }
    plan.nSwaps = 0;
    for (uint32_t u = 0; u < nUses && !why; ++u) {
        const TableShape& ts = shape->params[uses[u].param];
        HeapRec& heap = *uses[u].heap;
        uint32_t at = 0;
        if (!ring_take(s, uses[u].heap, ts.count, at)) {
            bump(kPostRingFull);
            why = "our heap tail is full (slots still in flight)";
            transient = kTrRing;
            break;
        }
        Own own;
        for (uint32_t k = 0; k < ts.count && !why; ++k) {
            if (!(ts.used >> k & 1)) continue;
            const UINT index = uses[u].base + k;
            const uint32_t id = heap.ids[index].load(std::memory_order_relaxed);
            ViewRec rec;
            rec_of(id, rec);
            PostVeil* veil = nullptr;
            ID3D12Resource* hand = nullptr;
            for (const VeilUse& v : veils)
                if (rec.kind == 1 && v.rec.resource == rec.resource && !room_of(rec.resource)) veil = v.veil;
            for (const HandUse& h : hands)
                if (rec.kind == 1 && h.hand.gameOutput == rec.resource) hand = h.ours;
            const char* slotWhy = nullptr;
            Room room{};
            if (plan.comp && rec.kind == 1 && rec.resource && room_of(rec.resource, &room) && !sceneTakes(rec, room)) {
                Companion* c = comp_of(s, rec.resource);  // (the guard above found each one)
                D3D12_SHADER_RESOURCE_VIEW_DESC v{};
                const CompView cv = comp_view_fit(rec.hasDesc ? &rec.srv : nullptr, is_typeless(room.format), room.mips,
                                                  room.samples, c ? c->samples : 1);
                if (!c || !comp_srv(*c, rec, v, &cv) || !safe_srv(kSiteRemake, c->tex.Get(), &v)) {
                    why = "focus textures: a focus texture we can't view";
                    break;
                }
                srvOriginal(device.Get(), c->tex.Get(), &v,
                            {heap.cpu + static_cast<SIZE_T>(heap.count + at + k) * heap.step});
                if (std::find(plan.compReads, plan.compReads + plan.nCompReads, c) ==
                    plan.compReads + plan.nCompReads) {
                    if (plan.nCompReads == 8) {
                        why = "focus textures: more than 8 focus textures read by one pass";
                        break;
                    }
                    plan.compReads[plan.nCompReads++] = c;
                }
                continue;
            }
            if (!remake_descriptor(rec, id, heap, index,
                                   heap.cpu + static_cast<SIZE_T>(heap.count + at + k) * heap.step, veil, hand, slotWhy,
                                   sceneTex, sceneInput))
                why = slotWhy;
        }
        plan.swaps[plan.nSwaps++] = {uses[u].param, heap.gpu + static_cast<UINT64>(heap.count + at) * heap.step};
    }
    // Focus quality: the same tables remade again with our output texture in the scene copy's place (the deferred
    // redraw's; the game's list keeps the scene copy's).
    plan.nUpSwaps = 0;
    for (uint32_t u = 0; u < nUses && !why && plan.upTex; ++u) {
        const TableShape& ts = shape->params[uses[u].param];
        HeapRec& heap = *uses[u].heap;
        uint32_t at = 0;
        if (!ring_take(s, uses[u].heap, ts.count, at)) {
            bump(kPostRingFull);
            why = "our heap tail is full (slots still in flight)";
            transient = kTrRing;
            break;
        }
        Own own;
        for (uint32_t k = 0; k < ts.count && !why; ++k) {
            if (!(ts.used >> k & 1)) continue;
            const UINT index = uses[u].base + k;
            const uint32_t id = heap.ids[index].load(std::memory_order_relaxed);
            ViewRec rec;
            rec_of(id, rec);
            const SIZE_T dst = heap.cpu + static_cast<SIZE_T>(heap.count + at + k) * heap.step;
            Room room{};
            const char* slotWhy = nullptr;
            if (rec.kind == 1 && rec.resource && room_of(rec.resource, &room) && !sceneTakes(rec, room)) {
                Companion* c = comp_of(s, rec.resource);  // (as the first table: plan.comp is set with upTex)
                D3D12_SHADER_RESOURCE_VIEW_DESC v{};
                const CompView cv = comp_view_fit(rec.hasDesc ? &rec.srv : nullptr, is_typeless(room.format), room.mips,
                                                  room.samples, c ? c->samples : 1);
                if (!c || !comp_srv(*c, rec, v, &cv) || !safe_srv(kSiteRemake, c->tex.Get(), &v)) {
                    why = "focus textures: a focus texture we can't view";
                    break;
                }
                srvOriginal(device.Get(), c->tex.Get(), &v, {dst});
                continue;
            }
            PostVeil* veil = nullptr;
            ID3D12Resource* hand = nullptr;
            for (const VeilUse& v : veils)
                if (rec.kind == 1 && v.rec.resource == rec.resource && !room_of(rec.resource)) veil = v.veil;
            for (const HandUse& h : hands)
                if (rec.kind == 1 && h.hand.gameOutput == rec.resource) hand = h.ours;
            if (!remake_descriptor(rec, id, heap, index, dst, veil, hand, slotWhy, plan.upTex, sceneInput))
                why = slotWhy;
        }
        plan.upSwaps[plan.nUpSwaps++] = {uses[u].param, heap.gpu + static_cast<UINT64>(heap.count + at) * heap.step};
    }
    if (finalPass)
        note_final(s.gamePso, t.roomSrv, s.finalTarget, why);
    else
        note_post(s.gamePso, dispatch, why ? why : post_verdict_name(PostVerdict::kDouble), t, groups);
    s.handOut = output;
    s.handState = dispatch ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
    s.handNew = true;
    // Stage 3: a dispatch kept single that wrote one texture outside the room from room reads (a per-view copy of the
    // scene for the upscaler): that texture's focus views are the room texture's, of its format if it read several.
    if (why && dispatch && (opts.stages & kStageDlss) && nOtherTex == 1 && nRoomRead) {
        const DXGI_FORMAT f = real_desc(otherTex).Format;
        ID3D12Resource* from = roomRead[0];
        for (uint32_t i = 0; i < nRoomRead; ++i)
            if (copy_compatible(roomReadFormat[i], f)) from = roomRead[i];
        note_lineage(otherTex, from, 3);
    }
    if (why) {
        bump(kPostSingle);
        if (opts.aaTrace) aa_trace_pass(s, *shape, tables, dispatch, groups, g, why);
        // Its room outputs written on slice 0 only (a draw's: noted after it, note_draw); a single-sample output of a
        // multisampled room read is that room resolved (its lineage).
        s.postWhy = why;
        s.postFrom = msRead ? msRead : lineage_read(s.rtFirst, roomRead, nRoomRead, true);
        for (uint32_t i = 0; i < nRoomUav && dispatch; ++i)
            note_write(
                &s, roomUavs[i], false, s.gamePso, why,
                msRead ? msRead : (roomUavMip[i] ? nullptr : lineage_read(roomUavs[i], roomRead, nRoomRead, false)));
        if (transient >= 0) post.transient[transient].fetch_add(1, std::memory_order_relaxed);
        const bool feeds = output && output == post.finalInput.load(std::memory_order_relaxed);
        if (output && (t.roomSrv || t.roomUav || nRoomRead || feeds))
            note_single(s.gamePso, output, dispatch, why, feeds);
        if (finalPass && t.roomSrv) note_single(s.gamePso, s.finalTarget.resource, false, why);
        return false;
    }
    for (const HandUse& h : hands) {  // (read by the doubled pass: nothing to write after it)
        hand_consumed(h.hand.gameOutput, h.hand.eye);
        bump(kHandsRead);
        if (say(kSayHandBack, 8))
            logf(
                "d3d12 multiview: dlss: focus view %d's upscaled image read in place of the game's output %p by the "
                "pass made again on slice 1 (its own work then applies to it)",
                h.hand.eye, static_cast<void*>(h.hand.gameOutput));
    }
    if (t.atlasOther) {
        post.atlasOther.fetch_add(1, std::memory_order_relaxed);
        note_post(s.gamePso, dispatch,
                  "doubled, but it reads an atlas-size texture outside the room (eye layout at focus coordinates): the "
                  "focus image held while it does",
                  t, groups);
    }
    if (finalPass) {  // (no room output: the focus image is our texture, copied after the draw)
        plan.slot = list_slot(s);  // (focus textures: the slot of the list's set, or of slice 1)
        for (uint32_t i = 0; i < nRoomRead; ++i)
            if (!plan.input || colour_rank(roomReadFormat[i]) > colour_rank(real_desc(plan.input).Format))
                plan.input = roomRead[i];
        if (sceneRoom) plan.input = sceneRoom;  // (the chain off: the check reads the scene colour's slices)
        return true;
    }
    post.doubled.fetch_add(1, std::memory_order_relaxed);
    if (tailPass && plan.tailNode)
        tail_drawn(&plan.tailNode, 1), plan.tail = true;
    else if (tailPass && dispatch)
        tail_drawn(roomUavs, nRoomUav), plan.tail = true;
    else if (tailPass)
        tail_drawn(s.targetRooms, s.targetRoomsN), plan.tail = true;
    for (uint32_t i = 0; i < nRoomUav && dispatch; ++i) note_write(&s, roomUavs[i], true);
    plan.output = output;
    plan.outputMip = outputMip;
    plan.slot = frameSlot.load(std::memory_order_acquire);
    return true;
}
// Ours for a display tail texture outside the room: to the state its doubled pass writes it in, or back.
void tail_ours_barrier(List* l, const PostPlan& plan, bool to) {
    if (!plan.tailOurs) return;
    D3D12_RESOURCE_BARRIER b{};
    const D3D12_RESOURCE_STATES use =
        plan.tailOursUav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition = {plan.tailOurs, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, to ? kTailOursRest : use,
                    to ? use : kTailOursRest};
    barrierOriginal(l, 1, &b);
}
void post_begin(List* l, ListState& s, bool dispatch, const PostPlan& plan) {
    tail_ours_barrier(l, plan, true);
    comp_reads_ready(l, s, plan);
    if (dispatch) {
        for (uint32_t i = 0; i < plan.nSwaps; ++i) computeTableOriginal(l, plan.swaps[i].param, {plan.swaps[i].gpu});
        return;
    }
    if (plan.tailOurs) {
        omOriginal(l, 1, &plan.tailOursRtv, FALSE, nullptr);
    } else {
        for (UINT i = 0; i < s.rtN; ++i)  // (focus textures: rtSecond names them, each moved to RENDER_TARGET first)
            if (s.compRt[i]) comp_need(l, s, *s.compRt[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
        omOriginal(l, s.rtN, s.rtSecond, FALSE, nullptr);
    }
    viewportsOriginal(l, 1, &plan.vp);
    scissorsOriginal(l, 1, &plan.sc);
    for (uint32_t i = 0; i < plan.nSwaps; ++i) gfxTableOriginal(l, plan.swaps[i].param, {plan.swaps[i].gpu});
}

void post_end(List* l, ListState& s, bool dispatch, const PostPlan& plan) {
    tail_ours_barrier(l, plan, false);
    if (dispatch) {
        for (uint32_t i = 0; i < plan.nSwaps; ++i)
            computeTableOriginal(l, plan.swaps[i].param, {s.computeTables[plan.swaps[i].param]});
    } else {
        for (uint32_t i = 0; i < plan.nSwaps; ++i)
            gfxTableOriginal(l, plan.swaps[i].param, {s.gfxTables[plan.swaps[i].param]});
        if (plan.tailOurs)
            omOriginal(l, 1, &s.plainRtv, FALSE, nullptr);  // (the game's own target back: it bound no depth)
        else
            omOriginal(l, s.rtN, s.rtBoth, FALSE, s.dsBound ? &s.dsBoth : nullptr);
        s.compBound = false;
        if (s.vpN) put_viewports(l, s, s.vpN, s.vps);
        if (s.scN) {
            put_scissors(l, s, s.scN, s.scs);
        } else {
            const D3D12_RECT whole{static_cast<LONG>(s.vps[0].TopLeftX), static_cast<LONG>(s.vps[0].TopLeftY),
                                   static_cast<LONG>(s.vps[0].TopLeftX + s.vps[0].Width),
                                   static_cast<LONG>(s.vps[0].TopLeftY + s.vps[0].Height)};
            put_scissors(l, s, 1, &whole);
        }
    }
    bump(dispatch ? kPostDispatches : kPostDraws);
    // (the scene colour's composite made again: the final pass's scene copy is this pass's result)
    if (plan.composite) scene_copy(l, s, post.sceneRoom.load(std::memory_order_relaxed));
    if (!plan.output) return;
    // The focus image: slice 1 of the game's final output (last frame's last doubled pass's into a display-referred
    // format: the image the display reads, never an HDR intermediate), as this pass left it.
    Room room;
    if (!room_of(plan.output, &room)) return;
    if (display_referred(room.format)) post.lastOutput.store(plan.output, std::memory_order_relaxed);
    if (!opts.debugImage && plan.output == post.finalSource.load(std::memory_order_relaxed) && room.samples == 1) {
        debug_copy(l, plan.output, room,
                   dispatch ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET, plan.slot);
        bump(kFinalCopies);
    }
}

}  // namespace impl
}  // namespace simqvfr::mv12
