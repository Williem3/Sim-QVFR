// The state hooks patched in on demand, the table, copy, resolve and descriptor heap hooks, and the census readouts.
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/sky_eye.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/live_mirror.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/live_gpu_time.h"

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> nullLeftRuleForTests{false};  // (the tests' control: a never-hooked slot taken as left in)
bool state_patch(void** vt, size_t slot, void* hook, void** original, bool on) {
    if (!vt) return true;
    const std::pair<void**, size_t> key{vt, slot};
    const auto left = std::find(slotsLeftIn.begin(), slotsLeftIn.end(), key);
    if (on) {
        if (left == slotsLeftIn.end()) return vtable_patch(vt, slot, hook, original);
        const bool hadOriginal = *original != nullptr || nullLeftRuleForTests.load(std::memory_order_relaxed);
        slotsLeftIn.erase(left);
        return hadOriginal || vtable_patch(vt, slot, hook, original);  // (one never hooked: patched now)
    }
    // Never hooked (an earlier slot refused before this one was reached): nothing of ours to take out or leave in.
    if (!*original && !nullLeftRuleForTests.load(std::memory_order_relaxed)) return true;
    if (left != slotsLeftIn.end() || vt[slot] == *original) return true;
    if (vt[slot] == hook) {
        void* dummy = nullptr;
        return vtable_patch(vt, slot, *original, &dummy);
    }
    slotsLeftIn.push_back(key);
    logf(
        "d3d12 multiview: state hooks: slot %zu left in as a pass-through: another hook took it after ours (putting "
        "ours back would remove that one)",
        slot);
    return true;
}
// (the tests) the group slot (its place in group_hooks' order) refused as it goes in, the later ones never reached as
// at a first install (their originals unset); -1: none. group_hooks' walk: 0 out, 1 in, 2 count ours in place.
std::atomic<int> grpRefuseSlotForTests{-1};
int grpWalkMode = 0, grpWalkIndex = 0, grpWalkOurs = 0, grpWalkTotal = 0;
template <class H>
bool group_patch(void** vt, size_t slot, bool on) {
    const int index = grpWalkIndex++;
    if (grpWalkMode == 2) {
        if (vt) ++grpWalkTotal, grpWalkOurs += vt[slot] == reinterpret_cast<void*>(&H::hook) && H::original ? 1 : 0;
        return true;
    }
    const int refuse = grpRefuseSlotForTests.load(std::memory_order_relaxed);
    if (on && refuse >= 0 && index >= refuse && vt && vt[slot] != reinterpret_cast<void*>(&H::hook)) {
        H::original = nullptr;  // (as never reached: a first install)
        if (index == refuse) return false;
    }
    return state_patch(vt, slot, reinterpret_cast<void*>(&H::hook), reinterpret_cast<void**>(&H::original), on);
}
bool group_hooks(bool on) {
    return group_walk(on ? 1 : 0);
}
bool group_walk(int mode) {
    const bool on = mode == 1;
    grpWalkMode = mode, grpWalkIndex = 0, grpWalkOurs = 0, grpWalkTotal = 0;
    return group_patch<GhClearState>(aaListVtable, simqvfr_slot_ClearState(), on) &&
           group_patch<GhDiscard>(aaListVtable, simqvfr_slot_DiscardResource(), on) &&
           group_patch<GhCopyTiles>(aaListVtable, simqvfr_slot_CopyTiles(), on) &&
           group_patch<GhBeginQuery>(aaListVtable, simqvfr_slot_BeginQuery(), on) &&
           group_patch<GhEndQuery>(aaListVtable, simqvfr_slot_EndQuery(), on) &&
           group_patch<GhResolveQuery>(aaListVtable, simqvfr_slot_ResolveQueryData(), on) &&
           group_patch<GhBundle>(aaListVtable, simqvfr_slot_ExecuteBundle(), on) &&
           (mode == 2 || state_patch(aaListVtable, simqvfr_slot_SOSetTargets(), reinterpret_cast<void*>(&soHook),
                                     reinterpret_cast<void**>(&soOriginal), on)) &&
           group_patch<GhAtomic>(aaList1Vtable, simqvfr_slot_AtomicCopyBufferUINT(), on) &&
           group_patch<GhAtomic64>(aaList1Vtable, simqvfr_slot_AtomicCopyBufferUINT64(), on) &&
           group_patch<GhDepthBounds>(aaList1Vtable, simqvfr_slot_OMSetDepthBounds(), on) &&
           group_patch<GhSamplePositions>(aaList1Vtable, simqvfr_slot_SetSamplePositions(), on) &&
           group_patch<GhResolveRegion>(aaList1Vtable, simqvfr_slot_ResolveSubresourceRegion(), on) &&
           group_patch<GhProtected>(grpList3Vtable, simqvfr_slot_SetProtectedResourceSession(), on) &&
           group_patch<GhInitMeta>(grpList4Vtable, simqvfr_slot_InitializeMetaCommand(), on) &&
           group_patch<GhExecMeta>(grpList4Vtable, simqvfr_slot_ExecuteMetaCommand(), on) &&
           group_patch<GhBuildAs>(grpList4Vtable, simqvfr_slot_BuildRaytracingAccelerationStructure(), on) &&
           group_patch<GhEmitAs>(grpList4Vtable, simqvfr_slot_EmitRaytracingAccelerationStructurePostbuildInfo(), on) &&
           group_patch<GhCopyAs>(grpList4Vtable, simqvfr_slot_CopyRaytracingAccelerationStructure(), on) &&
           group_patch<GhStateObject>(grpList4Vtable, simqvfr_slot_SetPipelineState1(), on) &&
           group_patch<GhRays>(grpList4Vtable, simqvfr_slot_DispatchRays(), on) &&
           group_patch<GhMesh>(grpList6Vtable, simqvfr_slot_DispatchMesh(), on) &&
           group_patch<GhStencilPair>(grpList8Vtable, simqvfr_slot_OMSetFrontAndBackStencilRef(), on) &&
           group_patch<GhDepthBias>(grpList9Vtable, simqvfr_slot_RSSetDepthBias(), on) &&
           group_patch<GhStripCut>(grpList9Vtable, simqvfr_slot_IASetIndexBufferStripCutValue(), on) &&
           group_patch<GhProgram>(grpList10Vtable, simqvfr_slot_SetProgram(), on) &&
           group_patch<GhGraph>(grpList10Vtable, simqvfr_slot_DispatchGraph(), on);
}
bool aa_state_hooks(bool on) {
    if (on == aaStateHooked || !aaListVtable) return on == aaStateHooked;
    const auto set = [&](void** vt, size_t slot, void* hook, void** original) {
        return state_patch(vt, slot, hook, original, on);
    };
    bool ok = set(aaListVtable, simqvfr_slot_SetGraphicsRootConstantBufferView(), reinterpret_cast<void*>(&gfxCbvHook),
                  reinterpret_cast<void**>(&gfxCbvOriginal)) &&
              set(aaListVtable, simqvfr_slot_SetDescriptorHeaps(), reinterpret_cast<void*>(&heapsHook),
                  reinterpret_cast<void**>(&heapsOriginal)) &&
              set(aaListVtable, simqvfr_slot_SetGraphicsRoot32BitConstant(), reinterpret_cast<void*>(&gfxConst1Hook),
                  reinterpret_cast<void**>(&gfxConst1Original)) &&
              set(aaListVtable, simqvfr_slot_SetGraphicsRoot32BitConstants(), reinterpret_cast<void*>(&gfxConstsHook),
                  reinterpret_cast<void**>(&gfxConstsOriginal)) &&
              set(aaListVtable, simqvfr_slot_SetGraphicsRootShaderResourceView(), reinterpret_cast<void*>(&gfxSrvHook),
                  reinterpret_cast<void**>(&gfxSrvOriginal)) &&
              set(aaListVtable, simqvfr_slot_IASetPrimitiveTopology(), reinterpret_cast<void*>(&topologyHook),
                  reinterpret_cast<void**>(&topologyOriginal)) &&
              set(aaListVtable, simqvfr_slot_IASetVertexBuffers(), reinterpret_cast<void*>(&vbHook),
                  reinterpret_cast<void**>(&vbOriginal)) &&
              set(aaListVtable, simqvfr_slot_IASetIndexBuffer(), reinterpret_cast<void*>(&ibHook),
                  reinterpret_cast<void**>(&ibOriginal)) &&
              set(aaListVtable, simqvfr_slot_OMSetBlendFactor(), reinterpret_cast<void*>(&blendHook),
                  reinterpret_cast<void**>(&blendOriginal)) &&
              set(aaListVtable, simqvfr_slot_OMSetStencilRef(), reinterpret_cast<void*>(&stencilHook),
                  reinterpret_cast<void**>(&stencilOriginal)) &&
              set(aaListVtable, simqvfr_slot_SetPredication(), reinterpret_cast<void*>(&predicationHook),
                  reinterpret_cast<void**>(&predicationOriginal)) &&
              set(aaListVtable, simqvfr_slot_ClearUnorderedAccessViewFloat(),
                  reinterpret_cast<void*>(&clearUavFloatHook), reinterpret_cast<void**>(&clearUavFloatOriginal)) &&
              set(aaListVtable, simqvfr_slot_ClearUnorderedAccessViewUint(), reinterpret_cast<void*>(&clearUavUintHook),
                  reinterpret_cast<void**>(&clearUavUintOriginal)) &&
              set(aaList2Vtable, simqvfr_slot_WriteBufferImmediate(), reinterpret_cast<void*>(&writeImmediateHook),
                  reinterpret_cast<void**>(&writeImmediateOriginal)) &&
              set(aaList1Vtable, simqvfr_slot_SetViewInstanceMask(), reinterpret_cast<void*>(&viewMaskHook),
                  reinterpret_cast<void**>(&viewMaskOriginal)) &&
              set(aaList5Vtable, simqvfr_slot_RSSetShadingRate(), reinterpret_cast<void*>(&shadingRateHook),
                  reinterpret_cast<void**>(&shadingRateOriginal)) &&
              set(aaList5Vtable, simqvfr_slot_RSSetShadingRateImage(), reinterpret_cast<void*>(&shadingImageHook),
                  reinterpret_cast<void**>(&shadingImageOriginal));
    if (ok) aaStateHooked = on;
    // (focus groups' flush hooks apart: one refused turns groups off, never the state hooks or the stages using them)
    const bool grpOk =
        (ok || !on) && (grpTest.load(std::memory_order_relaxed) & kGrpTestHooksRefused) == 0 ? group_hooks(on) : false;
    groupHooksIn = on && ok && grpOk && endPassIn;
    if (on && ok && !grpOk)
        logf(
            "d3d12 multiview: focus groups: a flush hook refused: focus groups off (each focus draw bound and drawn "
            "as before); the state hooks and every stage stay in");
    else if (on && ok && !endPassIn)
        logf(
            "d3d12 multiview: focus groups: off: EndRenderPass isn't hooked (a list's stereo draws after a render pass "
            "would be grouped across it); each focus draw bound and drawn as before");
    stateHookGen.fetch_add(1, std::memory_order_relaxed);  // (lists reset before follow no group: latched off)
    logf("d3d12 multiview: focus aa: the deferred redraw's state hooks %s%s", on ? "in" : "out",
         ok ? "" : " (a slot refused)");
    return ok;
}
void STDMETHODCALLTYPE ibHook(List* l, const D3D12_INDEX_BUFFER_VIEW* v) {
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        s.hasIb = v != nullptr;
        s.ib = v ? *v : D3D12_INDEX_BUFFER_VIEW{};
        grp_ib(s, v);
    }
    ibOriginal(l, v);
}
bool copy_slice1(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                 const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box);
void STDMETHODCALLTYPE copyRegionHook(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                      const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    HookClock clock(kHookLists);
    grp_flush(l, kGrpCopy);
    if (!ownCalls) ei_cut(state_of(l), kEiCutWrite);
    UINT liveX = x, liveY = y;  // (live eyes: a part of a room copied moved into the region, slice 0 only)
    const D3D12_BOX* liveBox = box;
    D3D12_BOX liveMoved{};
    bool liveSkip = false;
    if (!ownCalls && dst && src && dst->pResource && src->pResource && opts.liveEyes) {
        live_copy_move(state_of(l), dst, liveX, liveY, src, liveBox, liveMoved, liveSkip);
        if (opts.liveMirror && liveMirrorFix.load(std::memory_order_relaxed))
            live_image_copied(l, state_of(l), dst, src);  // (a copy into a swapchain image: the region it carries)
        live_image_copied_tag(l, state_of(l), dst);       // (by a launch-size list: the image's live tag cleared)
    }
    if (!ownCalls && dst && dst->pResource && aa_auto()) note_any_write(state_of(l), dst->pResource);
    if (!ownCalls && dst && dst->pResource && mask_writers_on())
        mask_writer_seen(l, state_of(l), dst->pResource, "a copy (CopyTextureRegion)", nullptr, false);
    if (!ownCalls && opts.census && dst && src && dst->pResource && src->pResource) {
        Room rs, rd;
        const bool fromRoom = room_of(src->pResource, &rs), intoRoom = room_of(dst->pResource, &rd);
        if (fromRoom || intoRoom) {
            const D3D12_RESOURCE_DESC dd = real_desc(dst->pResource), sd = real_desc(src->pResource);
            char key[256];
            std::snprintf(key, sizeof(key), "from %s %llux%u fmt %d box %s into %s %llux%u fmt %d at %u,%u (%s)",
                          fromRoom ? "a room texture" : "a texture", static_cast<unsigned long long>(sd.Width),
                          sd.Height, static_cast<int>(sd.Format),
                          box ? (std::to_string(box->left) + "-" + std::to_string(box->right) + " x " +
                                 std::to_string(box->top) + "-" + std::to_string(box->bottom))
                                    .c_str()
                              : "whole",
                          intoRoom ? "a room texture" : "a texture", static_cast<unsigned long long>(dd.Width),
                          dd.Height, static_cast<int>(dd.Format), x, y,
                          src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? "texture to texture"
                                                                                 : "with a buffer footprint");
            AcquireSRWLockExclusive(&copyCensusLock);
            ++copyCensus[key].n;
            ReleaseSRWLockExclusive(&copyCensusLock);
        }
    }
    // (live eyes: the game's mirror copy of a submitted image replaced by our stretch of the region)
    const bool mirrored = !liveSkip && !ownCalls && opts.liveEyes && dst && src && dst->pResource && src->pResource &&
                          live_mirror_copy(l, state_of(l), dst, x, y, z, src, box);
    // (live gpu time: a copy moved into the region)
    const bool moved = !liveSkip && !mirrored && (liveX != x || liveY != y || liveBox != box);
    if (moved && liveGpuTimeOn.load(std::memory_order_relaxed)) lg_list_open(l, state_of(l).recordGen);
    const uint32_t movedTimed = moved ? lg_begin(l) : 0;
    if (!liveSkip && !mirrored) copyRegionOriginal(l, dst, liveX, liveY, z, src, liveBox);
    lg_end(l, movedTimed, kLgMovedCopy);
    if (!ownCalls && opts.liveEyes) {
        ListState& ls = state_of(l);
        if (ls.liveEyeTex) live_eye_tex_clear(l, ls);
    }
    if (!ownCalls && ghostProbeOn.load(std::memory_order_relaxed)) ghost_copy_seen(l, dst, src, box);
    if (!ownCalls && !passing && dst && src && dst->pResource && src->pResource && !box && !x && !y && !z &&
        dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
        src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && !dst->SubresourceIndex && !src->SubresourceIndex &&
        room_of(src->pResource) && !room_of(dst->pResource))
        final_from_copy(l, dst->pResource, src->pResource, D3D12_RESOURCE_STATE_COPY_SOURCE, "texture copy");
    // Stage 3: a copy out of a room texture into another texture (a per-view input of the upscaler) traces it to the
    // room texture; a copy of a pending hand-back's game output into a room texture takes ours along. focus_aa's own
    // result written into slice 1 now (aaWrote): slice 1 as fresh as slice 0.
    bool aaWrote = false;
    if (!ownCalls && (opts.stages & kStageDlss) && dst && src && dst->pResource && src->pResource &&
        dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
        src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        const bool fromRoom = room_of(src->pResource), intoRoom = room_of(dst->pResource);
        if (fromRoom && !intoRoom) note_lineage(dst->pResource, src->pResource, 2);
        if (!fromRoom && intoRoom)
            hand_back_from(l, &src->pResource, 1, dst->pResource, D3D12_RESOURCE_STATE_COPY_DEST, false);
        aaWrote = aa_note_copy(l, dst, x, src, box, fromRoom, intoRoom);
    }
    // Slice 1's freshness: a copy into a room texture's slice 0 (mip 0) writes slice 1 only when made for it below.
    const bool texToTex = !ownCalls && dst && src && dst->pResource && src->pResource &&
                          dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                          src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const bool intoSlice0 = !ownCalls && dst && dst->pResource &&
                            dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && dst->SubresourceIndex == 0 &&
                            room_of(dst->pResource);
    if (intoSlice0) flush_writes(state_of(l));
    if (texToTex && !src->SubresourceIndex && room_of(src->pResource) && !room_of(dst->pResource))
        note_copied_from(dst->pResource, src->pResource);
    const bool made = copy_slice1(l, dst, x, y, z, src, box) || aaWrote;
    if (intoSlice0)
        note_write(&state_of(l), dst->pResource, made, nullptr,
                   made ? nullptr
                        : (src && src->pResource && room_of(src->pResource)
                               ? "a copy from a room texture not made for slice 1"
                               : "a copy from a texture outside the room (slice 1 not written)"),
                   src && src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? src->pResource : nullptr);
}
// Focus textures: a copy between two rooms made between their textures (mip 0 only: they have one). A whole copy (no
// box, or the room's whole) copies the whole texture; a part of one the same rectangle within the textures, clamped.
bool comp_copy(List* l, ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y,
               const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box, const Room& rs) {
    Companion *cd = comp_of(s, dst->pResource), *cs = comp_of(s, src->pResource);
    if (!cd || !cs) return comp_skip(kCompSkipNoTexture), false;
    if (dst->SubresourceIndex || src->SubresourceIndex) return comp_skip(kCompSkipMip), false;
    if (!slice1_kept(s)) return false;  // (the GPU profile's P2 or the ghost bisect: the focus views not kept)
    const bool whole =
        !x && !y && (!box || (!box->left && !box->top && box->right >= rs.width && box->bottom >= rs.height));
    D3D12_BOX b{0, 0, 0, std::min(cs->w, cd->w), std::min(cs->h, cd->h), 1};
    if (!whole) {
        const D3D12_BOX in = box ? *box : D3D12_BOX{0, 0, 0, rs.width, rs.height, 1};
        b = {in.left, in.top, 0, std::min<UINT>(in.right, cs->w), std::min<UINT>(in.bottom, cs->h), 1};
        if (b.right > b.left) b.right = std::min<UINT>(b.right, b.left + (cd->w > x ? cd->w - x : 0));
        if (b.bottom > b.top) b.bottom = std::min<UINT>(b.bottom, b.top + (cd->h > y ? cd->h - y : 0));
        if (b.right <= b.left || b.bottom <= b.top) return false;
    }
    // (multisampled textures copy only whole: no box; recon: ace/multiview-msaa)
    const bool ms = cs->samples > 1;
    if (ms && (!whole || cs->w != cd->w || cs->h != cd->h)) return comp_skip(kCompSkipMip), false;
    comp_need(l, s, *cs, D3D12_RESOURCE_STATE_COPY_SOURCE);
    comp_need(l, s, *cd, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION d1{cd->tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        s1{cs->tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    if (!safe_copy(kSiteSliceCopy, d1, whole ? 0 : x, whole ? 0 : y, 0, s1, ms ? nullptr : &b)) return false;
    {
        Own own;
        copyRegionOriginal(l, &d1, whole ? 0 : x, whole ? 0 : y, 0, &s1, ms ? nullptr : &b);
    }
    compCopies.fetch_add(1, std::memory_order_relaxed);
    bump(kSliceCopies);
    return true;
}
// A copy from a room texture's slice 0 into another's (the game's own whole-target copies: scene colour into its
// history or refraction source, depth into its float copy): slice 1 copied the same way, so the focus views follow.
bool copy_slice1(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                 const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    if (ownCalls || !opts.sliceCopies || !dst || !src || dst->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
        src->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
        return false;
    Room rs, rd;
    if (!room_of(src->pResource, &rs) || !room_of(dst->pResource, &rd) || src->SubresourceIndex >= rs.mips ||
        dst->SubresourceIndex >= rd.mips || rs.samples != rd.samples)
        return false;
    if (ListState& s = state_of(l); s.comp) return comp_copy(l, s, dst, x, y, src, box, rs);
    const FocusStore fd = focus_store(dst->pResource, rd), fs = focus_store(src->pResource, rs);
    D3D12_TEXTURE_COPY_LOCATION d1 = *dst, s1 = *src;
    d1.pResource = fd.resource;
    d1.SubresourceIndex = fd.sub(dst->SubresourceIndex);
    s1.pResource = fs.resource;
    s1.SubresourceIndex = fs.sub(src->SubresourceIndex);
    if (!slice1_kept(state_of(l))) return false;  // (the GPU profile's P2 or the ghost bisect: slice 1 not kept)
    if (!safe_copy(kSiteSliceCopy, d1, x, y, z, s1, box)) return false;
    const uint64_t timed = prof_begin(l, state_of(l));
    {
        Own own;
        copyRegionOriginal(l, &d1, x, y, z, &s1, box);
    }
    prof::end(l, timed, prof::kSliceCopy);
    bump(kSliceCopies);
    return true;
}
// The game's CBV/SRV/UAV heaps followed (the census, F1b); its main shader-visible heap (65536 descriptors or more) made
// with a tail of ours (F1b stage 1's remade tables live there: a table must be in the heap the list binds), up to the
// device's heap limit. Refused with the tail: made as asked, logged (its passes then stay single).
constexpr UINT kGrowFrom = 65536, kTailLeast = 64;
std::atomic<UINT> tailWanted{4096};  // (the tests: a game's heap near the device's limit)
constexpr UINT kPostKeep = 448;      // the post stage's share of a tail before focus screen masks take any
UINT heap_limit(ID3D12Device* d) {
    UINT most = 1000000;  // (resource binding tiers 1 and 2; tier 3 may say more)
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 o19{};
    if (SUCCEEDED(d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &o19, sizeof(o19))) &&
        o19.MaxViewDescriptorHeapSize > most)
        most = o19.MaxViewDescriptorHeapSize;
    return most;
}
ResolveFn resolveOriginal;
void STDMETHODCALLTYPE resolveHook(List* l, ID3D12Resource* dst, UINT dstSub, ID3D12Resource* src, UINT srcSub,
                                   DXGI_FORMAT format) {
    if (ownCalls || passing) return resolveOriginal(l, dst, dstSub, src, srcSub, format);
    resolve_census(l, dst, dstSub, src, srcSub, format, false, nullptr, 0, 0);  // (its key on: named, counted)
    grp_flush(l, kGrpResolve);
    if (opts.liveEyes) live_image_written_tag(dst, kTagResolve, "a resolve into it");
    if (aa_auto()) note_any_write(state_of(l), dst);
    if (mask_writers_on()) mask_writer_seen(l, state_of(l), dst, "a resolve (ResolveSubresource)", nullptr, false);
    {
        Passing p;  // (a wrapping layer's own hook below ours passes it through)
        resolveOriginal(l, dst, dstSub, src, srcSub, format);
    }
    Room rd{}, rs{};
    if (srcSub == 0 && dstSub == 0 && !room_of(dst) && room_of(src))  // (into a submitted image: the final pass)
        return final_from_copy(l, dst, src, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, "resolve");
    // Slice 1's freshness: a resolve into a room texture's slice 0 writes slice 1 only when made for it below.
    const bool intoSlice0 = dstSub == 0 && room_of(dst);
    if (intoSlice0) flush_writes(state_of(l));
    auto single = [&](const char* why) {
        if (intoSlice0) note_write(&state_of(l), dst, false, nullptr, why, src);
    };
    if (!(opts.stages & kStagePost) || !is_active() || !room_of(dst, &rd) || !room_of(src, &rs) || dstSub >= rd.mips ||
        srcSub >= rs.mips)
        return single("a resolve from a texture outside the room (slice 1 not written)");
    if (!slice1_kept(state_of(l)))
        return single("the GPU profile's P2 or the ghost bisect's slice-1 phase (slice 1 not kept)");
    if (ListState& s = state_of(l); s.comp) {  // (focus textures: the resolve between the two rooms' own, whole)
        Companion *cd = comp_of(s, dst), *cs = comp_of(s, src);
        if (!cd || !cs || dstSub || srcSub || cd->w != cs->w || cd->h != cs->h) {
            comp_skip(cd && cs ? kCompSkipMip : kCompSkipNoTexture);
            return single("a resolve between rooms whose focus textures can't take it (a mip past 0, or none)");
        }
        if (!safe_resolve(kSiteSliceResolve, cd->tex.Get(), 0, cs->tex.Get(), 0, format))
            return single("a resolve between focus textures refused by the validation");
        comp_need(l, s, *cs, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        comp_need(l, s, *cd, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        {
            Own own;
            resolveOriginal(l, cd->tex.Get(), 0, cs->tex.Get(), 0, format);
        }
        compCopies.fetch_add(1, std::memory_order_relaxed);
        bump(kSliceResolves);
        if (intoSlice0) note_write(&s, dst, true, nullptr, nullptr, src);
        if (say(kSayResolve, 2))
            logf(
                "d3d12 multiview: post: a resolve of room texture %p into room texture %p (%u samples, fmt %d) made "
                "between their focus textures too (%ux%u)",
                static_cast<void*>(src), static_cast<void*>(dst), rs.samples, static_cast<int>(format), cs->w, cs->h);
        return;
    }
    const FocusStore fd = focus_store(dst, rd), fs = focus_store(src, rs);
    const UINT dst1 = fd.sub(dstSub), src1 = fs.sub(srcSub);
    if (!safe_resolve(kSiteSliceResolve, fd.resource, dst1, fs.resource, src1, format))
        return single("a resolve from a room texture not made for slice 1 (refused by the validation)");
    const uint64_t timed = prof_begin(l, state_of(l));
    {
        Own own;
        resolveOriginal(l, fd.resource, dst1, fs.resource, src1, format);
    }
    prof::end(l, timed, prof::kSliceCopy);
    bump(kSliceResolves);
    if (intoSlice0)
        note_write(&state_of(l), dst, true, nullptr, nullptr, src);  // (its edge: the scene colour's lineage)
    if (say(kSayResolve, 2))
        logf(
            "d3d12 multiview: post: a resolve of room texture %p into room texture %p (%u samples, fmt %d) made for "
            "slice 1 too",
            static_cast<void*>(src), static_cast<void*>(dst), rs.samples, static_cast<int>(format));
}
void resolve_region_comp(ID3D12GraphicsCommandList1* l, ID3D12Resource* dst, ID3D12Resource* src) {
    if (ownCalls || passing || !dst || !src || !room_of(dst) || !room_of(src)) return;
    ListState& s = state_of(l);
    if (!s.comp) return;
    comp_skip(kCompSkipMip);
    note_write(&s, dst, false, nullptr,
               "a ResolveSubresourceRegion between rooms (not made between their focus textures)", src);
    static std::atomic<bool> regionSaid{false};
    if (!regionSaid.exchange(true))
        logf(
            "d3d12 multiview: focus textures: a ResolveSubresourceRegion of room %p into room %p isn't made between "
            "their focus textures: the destination's focus views keep what they had (booked stale for the freshness "
            "fill; said once a session)",
            static_cast<void*>(src), static_cast<void*>(dst));
}
SRWLOCK grownLock = SRWLOCK_INIT;
D3D12_DESCRIPTOR_HEAP_DESC* STDMETHODCALLTYPE heapGetDescHook(ID3D12DescriptorHeap* self,
                                                              D3D12_DESCRIPTOR_HEAP_DESC* out) {
    void* const* vt = *reinterpret_cast<void* const* const*>(self);
    const HeapClass* c = nullptr;
    for (const HeapClass& h : heapClasses)
        if (h.vtable.copy() == vt) c = &h;
    if (!c || !c->getDesc) {  // (never: the hook is only in the copies it was installed in)
        std::memset(out, 0, sizeof(*out));
        return out;
    }
    D3D12_DESCRIPTOR_HEAP_DESC* r = c->getDesc(self, out);
    if (!r) return r;
    AcquireSRWLockShared(&grownLock);
    const auto it = grownHeaps.find(self);
    const UINT tail = it != grownHeaps.end() ? it->second : 0;
    ReleaseSRWLockShared(&grownLock);
    if (tail && r->NumDescriptors > tail && !runtime_module(_ReturnAddress(), false)) r->NumDescriptors -= tail;
    return r;
}
void report_game_size(ID3D12DescriptorHeap* heap, UINT tail) {
    AcquireSRWLockExclusive(&grownLock);
    grownHeaps[heap] = tail;
    ReleaseSRWLockExclusive(&grownLock);
    AcquireSRWLockExclusive(&descLock);
    bool done = false;
    for (HeapClass& c : heapClasses)
        if (c.vtable.own() && c.vtable.adopt(heap)) {
            done = true;
            break;
        }
    if (!done)
        for (HeapClass& c : heapClasses) {
            if (c.vtable.own()) continue;
            void* original = nullptr;
            done =
                c.vtable.install(heap, simqvfr_slot_HeapSlots(),
                                 {{simqvfr_slot_HeapGetDesc(), reinterpret_cast<void*>(&heapGetDescHook), &original}});
            if (done) c.getDesc = reinterpret_cast<HeapGetDescFn>(original);
            break;
        }
    ReleaseSRWLockExclusive(&descLock);
    logf("d3d12 multiview: post: the grown heap %p %s", static_cast<void*>(heap),
         done ? "answers GetDesc with the game's size (the runtime sees ours)"
              : "can't have its GetDesc narrowed (its vtable unreadable): it answers its size with our tail");
}
void forget_grown(ID3D12DescriptorHeap* heap) {
    AcquireSRWLockExclusive(&grownLock);
    grownHeaps.erase(heap);
    ReleaseSRWLockExclusive(&grownLock);
}
thread_local int inHeapHook = 0;  // a wrapping layer's own CreateDescriptorHeap below ours: passed through
HRESULT STDMETHODCALLTYPE heapHook(ID3D12Device* d, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID riid, void** out) {
    if (inHeapHook) return heapOriginal(d, desc, riid, out);
    if (ownCalls) own_passed(ownHeaps);
    struct In {
        In() { ++inHeapHook; }
        ~In() { --inHeapHook; }
    } in;
    const bool follow = recording.load(std::memory_order_relaxed) && !ownCalls && desc &&
                        desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && riid == __uuidof(ID3D12DescriptorHeap);
    const bool visible = desc && (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE);
    UINT tail = 0;
    HRESULT hr = E_FAIL;
    if (follow && visible && (opts.stages & kStagePost) && desc->NumDescriptors >= kGrowFrom && !opts.heapTail)
        logf(
            "d3d12 multiview: post: the game's shader-visible heap of %u descriptors made as asked (no tail of ours: "
            "ace_multiview_heap_tail=0): its passes stay single",
            desc->NumDescriptors);
    if (follow && visible && (opts.stages & kStagePost) && desc->NumDescriptors >= kGrowFrom && opts.heapTail) {
        const UINT most = heap_limit(d);
        const UINT wanted = tailWanted.load(std::memory_order_relaxed);
        tail = most > desc->NumDescriptors ? std::min(wanted, most - desc->NumDescriptors) : 0;
        if (tail >= kTailLeast &&
            !vram_room_for(d, uint64_t{tail} * d->GetDescriptorHandleIncrementSize(desc->Type), kVramTail)) {
            tail = 0;  // (logged by the guard)
        } else if (tail >= kTailLeast) {
            D3D12_DESCRIPTOR_HEAP_DESC grown = *desc;
            grown.NumDescriptors += tail;
            hr = heapOriginal(d, &grown, riid, out);
            logf("d3d12 multiview: post: the game's shader-visible heap of %u descriptors %s (the device's limit %u)%s",
                 desc->NumDescriptors,
                 SUCCEEDED(hr) ? ("made with " + std::to_string(tail) + " more of ours at its end").c_str()
                               : "refused with our tail: made as asked, its passes stay single",
                 most,
                 SUCCEEDED(hr) && tail < wanted
                     ? (": a tail of " + std::to_string(tail) + " (we'd want " + std::to_string(wanted) +
                        "); the passes doubled in the frames in flight share it, the rest kept single (the per-second "
                        "post line counts them)")
                           .c_str()
                     : "");
        } else {
            logf(
                "d3d12 multiview: post: the game's shader-visible heap of %u descriptors leaves %u under the device's "
                "limit %u (we need %u): made as asked, its passes stay single",
                desc->NumDescriptors, tail, most, kTailLeast);
        }
        if (FAILED(hr)) tail = 0;
    }
    if (!tail) hr = heapOriginal(d, desc, riid, out);
    if (FAILED(hr) || !follow || !out || !*out) return hr;
    auto* heap = static_cast<ID3D12DescriptorHeap*>(*out);
    auto rec = std::make_shared<HeapRec>();
    rec->heap = heap;
    rec->cpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    rec->gpu = visible ? heap->GetGPUDescriptorHandleForHeapStart().ptr : 0;
    rec->count = desc->NumDescriptors;
    rec->step = d->GetDescriptorHandleIncrementSize(desc->Type);
    rec->visible = visible;
    rec->tail = tail;
    // Focus screen masks: the tail is the post stage's first (its remade tables, a ring); our tables (kFrames x 8) only
    // from what is left past kPostKeep slots for it, never from its share.
    constexpr UINT kMaskReserve = kFrames * dxil::kMaskSlots;
    if (tail && opts.screenMasks && tail >= kPostKeep + kMaskReserve)
        rec->maskAt = desc->NumDescriptors + tail - kMaskReserve;
    if (tail && opts.screenMasks)
        logf("d3d12 multiview: screen masks: heap of %u descriptors, a tail of %u: %s", desc->NumDescriptors, tail,
             rec->maskAt != UINT32_MAX ? ("our tables in its last " + std::to_string(kMaskReserve) + " slots, " +
                                          std::to_string(tail - kMaskReserve) + " left to the post stage")
                                             .c_str()
                                       : ("too small for our tables beside the post stage's " +
                                          std::to_string(kPostKeep) + ": its draws' focus views read the eye masks")
                                             .c_str());
    rec->generation = heapGeneration.fetch_add(1) + 1;
    rec->ids.reset(new std::atomic<uint32_t>[rec->count]());
    if (visible) rec->origin.reset(new std::atomic<SIZE_T>[rec->count]());
    if (viewAges.load(std::memory_order_relaxed)) rec->age.reset(new std::atomic<uint32_t>[rec->count]());
    uint32_t ringN = rec->maskAt != UINT32_MAX ? rec->maskAt - desc->NumDescriptors : tail;
    // (focus culling: fixed slots for its views, written once each, so its dispatches never wait on the ring)
    constexpr uint32_t kCullFixed = 32;
    if (tail && focusCullMode.load(std::memory_order_relaxed) && ringN >= kTailLeast + kCullFixed) {
        ringN -= kCullFixed;
        rec->cullAt = desc->NumDescriptors + ringN;
        rec->cullN = kCullFixed;
        logf(
            "d3d12 multiview: focus cull: heap of %u descriptors: %u fixed slots for our views at %u (%u left to the "
            "ring)",
            desc->NumDescriptors, kCullFixed, rec->cullAt, ringN);
    }
    // Reserve the last two UAV/SRV pairs only on the qualified ACE heap.
    if (volume_rule_asked() && rec->count == 999424 && rec->tail == 576 && rec->maskAt == 999936 &&
        rec->cullAt == 999904 && ringN == 480)
        ringN -= 4;
    if (tail) rec->ring.reset(ringN);
    if (rec->maskAt != UINT32_MAX) masks_new_heap(d, *rec);  // (every table slot written before any list binds it)
    viewStep.store(rec->step, std::memory_order_relaxed);
    forget_heap(heap, 0);  // (one made at an address a released heap had)
    AcquireSRWLockExclusive(&descRecordLock);
    recHeaps.insert(std::upper_bound(recHeaps.begin(), recHeaps.end(), rec->cpu,
                                     [](SIZE_T v, const std::shared_ptr<HeapRec>& h) { return v < h->cpu; }),
                    rec);
    ReleaseSRWLockExclusive(&descRecordLock);
    attach_sentinel(heap, kKindHeap, rec->generation);
    if (tail && opts.heapGetDesc) {
        report_game_size(heap, tail);
    } else if (tail) {
        logf(
            "d3d12 multiview: post: the grown heap %p keeps its vtable (ace_multiview_heap_getdesc=0): it answers "
            "GetDesc with our tail counted (%u more)",
            static_cast<void*>(heap), tail);
    }
    if (visible && opts.census)
        logf("d3d12 multiview: table census: a shader-visible heap of %u descriptors followed", desc->NumDescriptors);
    return hr;
}

}  // namespace impl
void census_sample_now(double budgetMs, bool forget) {
    censusBudgetMs = budgetMs;
    censusTicks.store(0);
    censusSpent.store(false);
    censusScanned.store(0);
    censusSkipped.store(0);
    censusRepeats.store(0);
    if (forget) {
        AcquireSRWLockExclusive(&censusSeenLock);
        censusSeen.clear();
        ReleaseSRWLockExclusive(&censusSeenLock);
    }
    censusSample.fetch_add(1);
    censusFrame.store(frames.load());
}
CensusCost census_cost() {
    return {ms(censusTicks.load()), censusScanned.load(), censusSkipped.load(), censusRepeats.load(),
            censusSpent.load()};
}
bool pass_census_of(ID3D12PipelineState* pso, PassCensusRow& out) {
    AcquireSRWLockShared(&passCensusLock);
    const auto it = passCensus.find(pso);
    const bool found = it != passCensus.end();
    if (found)
        out = {it->second.draws, it->second.dispatches, it->second.roomSrv, it->second.roomUav, it->second.otherUav};
    ReleaseSRWLockShared(&passCensusLock);
    return found;
}
size_t copy_census_rows() {
    AcquireSRWLockShared(&copyCensusLock);
    const size_t n = copyCensus.size();
    ReleaseSRWLockShared(&copyCensusLock);
    return n;
}

namespace impl {


void copy_census_log() {
    std::vector<std::pair<std::string, CopyEntry>> rows;
    AcquireSRWLockExclusive(&copyCensusLock);
    rows.assign(copyCensus.begin(), copyCensus.end());
    copyCensus.clear();
    ReleaseSRWLockExclusive(&copyCensusLock);
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.n > b.second.n; });
    for (size_t i = 0; i < rows.size() && i < 16; ++i)
        logf("d3d12 multiview: copy census: %llu copy(ies) %s", static_cast<unsigned long long>(rows[i].second.n),
             rows[i].first.c_str());
}
std::atomic<bool> fourAroundOff{false};  // (the tests' control: the focus draws left with the two viewports)

// The rain switches (set_rain_switches): a quarter-width stereo pair widened (Options::widenQuarterStereo), the scene
// colour's composite made again with the chain off. The rooms such a widened pass drew into (the flags; their readers
// named once, flags_reader_note).
std::atomic<bool> flagsWidthOn{true}, oitCompositeOn{true};
SRWLOCK flagsLock = SRWLOCK_INIT;
std::atomic<uint32_t> flagsRoomsN{0};
std::atomic<bool> flagsTestAll{false};  // (the tests: every stereo pass a widened flags pass, its target a flags room)

}  // namespace impl
}  // namespace simqvfr::mv12
