// Slice 1's freshness at a reading pass, and the upscaler's inputs and outputs handed back.
#include "engine/multiview/slice1_fresh.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/instance_doubling.h"
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/mask_scaled.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- slice 1's freshness at a reading pass (post_prepare): the chain lines, and a stale slice 1 filled ----
std::string pipeline_text(const void* pso) {
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(static_cast<ID3D12PipelineState*>(const_cast<void*>(pso))); it != vsHashes.end())
        h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    char t[64];
    std::snprintf(t, sizeof(t), "%p %016llx %016llx", pso, static_cast<unsigned long long>(h.first),
                  static_cast<unsigned long long>(h.second));
    return t;
}
// One line per (reader, room texture) each time its state (0 fresh, 1 stale and not filled, 2 stale and filled) or the
// reason changes: the route walked up its lineage too, so the log says why a fill was or wasn't possible.
SRWLOCK chainLock2 = SRWLOCK_INIT;
void chain_say(const void* reader, ID3D12Resource* r, const SliceWrites& w, int state, SliceFill how,
               const char* notFilled, const void* used, const std::string& route) {
    const uint64_t key = reinterpret_cast<uint64_t>(reader) * 1099511628211ull ^ reinterpret_cast<uint64_t>(r);
    const uint64_t code = static_cast<uint64_t>(state) ^ reinterpret_cast<uint64_t>(state == 2 ? used : notFilled) << 2;
    AcquireSRWLockExclusive(&chainLock2);
    auto it = chainSaid.find(key);
    const bool changed = it == chainSaid.end() ? chainSaid.size() < 1024 : it->second != code;
    if (changed) chainSaid[key] = code;
    ReleaseSRWLockExclusive(&chainLock2);
    if (!changed) return;
    Room room{};
    room_of(r, &room);
    if (!state) {
        logf("d3d12 multiview: post: chain: %s reads room %p (fmt %d): slice 1 fresh", pipeline_text(reader).c_str(),
             static_cast<void*>(r), static_cast<int>(room.format));
        return;
    }
    const std::string writer = w.writer                 ? "pipeline " + pipeline_text(w.writer)
                               : w.why == kUnseenWriter ? std::string("an unseen writer")
                                                        : std::string("a copy or resolve");
    char tail[192];
    if (state == 2)
        std::snprintf(tail, sizeof(tail), "filled from %p (%s) before it", used, slice_fill_name(how));
    else
        std::snprintf(tail, sizeof(tail), "not filled: %s", notFilled ? notFilled : "?");
    logf(
        "d3d12 multiview: post: chain: %s reads room %p (fmt %d): slice 1 stale: slice 0 last written by %s kept "
        "single: %s; %s; its lineage: %s",
        pipeline_text(reader).c_str(), static_cast<void*>(r), static_cast<int>(room.format), writer.c_str(),
        w.why ? w.why : "?", tail, route.empty() ? "none" : route.c_str());
}
// A room texture's state for fill_walk: its format, samples and slice writes.
bool fill_node(const void* x, FillNode& n) {
    auto* r = static_cast<ID3D12Resource*>(const_cast<void*>(x));
    Room room{};
    if (!room_of(r, &room)) return false;
    n.samples = room.samples;
    n.format = room.format;
    AcquireSRWLockShared(&freshLock);
    if (const auto it = freshness.find(r); it != freshness.end()) n.w = it->second;
    ReleaseSRWLockShared(&freshLock);
    return true;
}
// A stale slice 1 filled on the reading pass's list, just before it, from its nearest fresh ancestor's slice 1
// (fill_walk: past stale ones; slice 0's writer can't be made on slice 1: NGX's, a per-eye dispatch's), a
// multisampled one resolved, one of the same samples copied. Last resort: this frame's room of its format that the
// stereo draws wrote on both slices (the lit scene, without the steps after it: no AA in the focus then). `route`: the
// ancestors walked, for the chain line.
SRWLOCK fillSayLock = SRWLOCK_INIT;
bool fill_slice1_now(List* l, ListState& s, ID3D12Resource* r, const Room& to, ID3D12Resource* from, const Room& fr,
                     SliceFill how, const char*& why);
bool fill_slice1_done(ID3D12Resource* r, ID3D12Resource* from, const SliceWrites& w, SliceFill how, uint32_t hops,
                      bool lastResort, const std::string& route, ID3D12Resource*& used, bool comp);
bool fill_slice1(List* l, ListState& s, ID3D12Resource* r, const SliceWrites& w, SliceFill& how, const char*& why,
                 ID3D12Resource*& used, std::string& route) {
    how = SliceFill::kNone;
    used = nullptr;
    Room to{}, fr{};
    if (!room_of(r, &to)) return why = "no room texture now", false;
    if (!slice1_kept(s)) return why = "the GPU profile's P2 or the ghost bisect's slice-1 phase", false;
    const void* path[kFillHops] = {};
    uint32_t hops = 0;
    const char* walkWhy = nullptr;
    const void* found = fill_walk(r, w.from, to.samples, to.format, fill_node, path, hops, walkWhy);
    for (uint32_t i = 0; i < hops; ++i) {
        FillNode n;
        const bool known = fill_node(path[i], n);
        char step[96];
        std::snprintf(step, sizeof(step), "%s%p (fmt %d, slice 1 %s)", i ? " <- " : "", path[i],
                      known ? static_cast<int>(n.format) : -1, known && !slice1_stale(n.w) ? "fresh" : "stale");
        route += step;
    }
    bool lastResort = false;
    if (!found) {
        StereoWrite sw;
        AcquireSRWLockShared(&stereoLock);
        if (const auto it = stereoWrites.find(static_cast<int>(to.format)); it != stereoWrites.end()) sw = it->second;
        ReleaseSRWLockShared(&stereoLock);
        FillNode n;
        const uint64_t now = frames.load(std::memory_order_relaxed);
        if (sw.room && sw.room != r && sw.frame == now && fill_node(sw.room, n) && !slice1_stale(n.w) &&
            slice_fill(n.samples, n.format, to.samples, to.format) != SliceFill::kNone) {
            found = sw.room;
            lastResort = true;
            route += route.empty() ? "" : "; ";
            route += "last resort: this frame's stereo-drawn room of its format";
        } else {
            char t[160];
            std::snprintf(t, sizeof(t), "%sno stereo-drawn room of its format fresh this frame (%s)",
                          route.empty() ? "" : "; ",
                          !sw.room          ? "none seen"
                          : sw.room == r    ? "it is that room"
                          : sw.frame != now ? "the last drawn in an earlier frame"
                                            : "it is stale or doesn't copy");
            route += t;
        }
    }
    if (!found) return why = walkWhy, false;
    auto* from = static_cast<ID3D12Resource*>(const_cast<void*>(found));
    if (!room_of(from, &fr)) return why = "its source is no room texture now", false;
    how = slice_fill(fr.samples, fr.format, to.samples, to.format);
    if (how == SliceFill::kNone) return why = "its source's format or samples don't resolve or copy into it", false;
    if (how == SliceFill::kResolve && l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return why = "a resolve on a list that isn't a direct one", false;
    if (s.comp) {  // (focus textures: the room's texture filled from its source's, whole; their states are ours)
        Companion *ct = comp_of(s, r), *cf = comp_of(s, from);
        if (!ct || !cf) return comp_skip(kCompSkipNoTexture), why = "a room without its focus texture", false;
        if (ct->w != cf->w || ct->h != cf->h) return why = "its focus texture and its source's differ in size", false;
        D3D12_TEXTURE_COPY_LOCATION dl{ct->tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            sl{cf->tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        // (a multisampled source's focus texture resolved into the room's, whole: recon: ace/multiview-msaa)
        const bool resolve = how == SliceFill::kResolve;
        const DXGI_FORMAT f = readable(to.format);
        if (resolve ? !safe_resolve(kSiteSliceFill, ct->tex.Get(), 0, cf->tex.Get(), 0, f)
                    : !safe_copy(kSiteSliceFill, dl, 0, 0, 0, sl, nullptr))
            return why = "safe validation refused it", false;
        comp_need(l, s, *cf, resolve ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE);
        comp_need(l, s, *ct, resolve ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST);
        {
            Own own;
            if (resolve)
                resolveOriginal(l, ct->tex.Get(), 0, cf->tex.Get(), 0, f);
            else
                copyRegionOriginal(l, &dl, 0, 0, 0, &sl, nullptr);
        }
        compCopies.fetch_add(1, std::memory_order_relaxed);
    } else if (!fill_slice1_now(l, s, r, to, from, fr, how, why)) {
        return false;
    }
    return fill_slice1_done(r, from, w, how, hops, lastResort, route, used, s.comp != nullptr);
}
// fill_slice1's copy or resolve into slice 1 (its states read from the list or the closed lists, put back after).
bool fill_slice1_now(List* l, ListState& s, ID3D12Resource* r, const Room& to, ID3D12Resource* from, const Room& fr,
                     SliceFill how, const char*& why) {
    D3D12_RESOURCE_STATES ts{}, fs{};
    if (!state_in_list(s, r, 0, ts) && !closed_state(r, 0, ts)) return why = "its state isn't known", false;
    if (!state_in_list(s, from, 0, fs) && !closed_state(from, 0, fs))
        return why = "its source's state isn't known", false;
    // (a source in a write state, e.g. a render target at rest, is moved to the copy's source state and back: the
    // barrier orders its writes before the copy)
    const bool resolve = how == SliceFill::kResolve;
    const D3D12_RESOURCE_STATES dstOp = resolve ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
    const D3D12_RESOURCE_STATES srcOp =
        resolve ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
    const FocusStore toStore = focus_store(r, to), frStore = focus_store(from, fr);
    const UINT d1 = toStore.sub(0), s1 = frStore.sub(0);
    D3D12_RESOURCE_BARRIER to2[2] = {}, back[2] = {};
    UINT nb = 0;
    if (ts != dstOp) to2[nb++].Transition = {toStore.resource, d1, ts, dstOp};
    if (fs != srcOp) to2[nb++].Transition = {frStore.resource, s1, fs, srcOp};
    for (UINT i = 0; i < nb; ++i) {
        back[i] = to2[i];
        std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
    }
    if (nb && !safe_barriers(kSiteSliceFill, to2, nb)) return why = "safe validation refused its barriers", false;
    const DXGI_FORMAT f = readable(to.format);
    D3D12_TEXTURE_COPY_LOCATION dl{toStore.resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        sl{frStore.resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dl.SubresourceIndex = d1;
    sl.SubresourceIndex = s1;
    if (resolve ? !safe_resolve(kSiteSliceFill, toStore.resource, d1, frStore.resource, s1, f)
                : !safe_copy(kSiteSliceFill, dl, 0, 0, 0, sl, nullptr))
        return why = "safe validation refused it", false;
    {
        Own own;
        if (nb) barrierOriginal(l, nb, to2);
        if (resolve)
            resolveOriginal(l, toStore.resource, d1, frStore.resource, s1, f);
        else
            copyRegionOriginal(l, &dl, 0, 0, 0, &sl, nullptr);
        if (nb) barrierOriginal(l, nb, back);
    }
    return true;
}
// ... and what follows a fill: slice 1 (or the focus texture) fresh, the pass graph, the line said once a pair.
bool fill_slice1_done(ID3D12Resource* r, ID3D12Resource* from, const SliceWrites& w, SliceFill how, uint32_t hops,
                      bool lastResort, const std::string& route, ID3D12Resource*& used, bool comp) {
    const uint64_t seq = writeSeq.fetch_add(1) + 1;
    AcquireSRWLockExclusive(&freshLock);
    freshness[r].slice1 = seq;
    ReleaseSRWLockExclusive(&freshLock);
    graph_wrote(r, from);
    used = from;
    const uint64_t key = reinterpret_cast<uint64_t>(r) * 1099511628211ull ^ reinterpret_cast<uint64_t>(from);
    AcquireSRWLockExclusive(&fillSayLock);
    const bool first = fillSaid.size() < 256 && fillSaid.insert(key).second;
    ReleaseSRWLockExclusive(&fillSayLock);
    if (first)
        logf(
            "d3d12 multiview: post: room %p %s filled from %p (%s, %s): its writer %s can't be made on slice 1: "
            "%s; walked: %s",
            static_cast<void*>(r), comp ? "focus texture" : "slice 1", static_cast<void*>(from), slice_fill_name(how),
            lastResort ? "the last resort: this frame's stereo-drawn room of its format, the steps between skipped"
                       : (hops > 1 ? "its nearest fresh ancestor, the stale steps between skipped" : "its lineage"),
            w.writer ? ("pipeline " + pipeline_text(w.writer)).c_str()
                     : (w.why == kUnseenWriter ? "an unseen writer" : "a copy or resolve"),
            w.why ? w.why : "?", route.c_str());
    return true;
}
// A room texture a doubled (or final) pass reads: fresh, stale and filled, or stale (false: noted in the frame's pass
// graph with what the pass writes; post_frame holds the focus image if it feeds the final pass's image).
bool fresh_read(List* l, ListState& s, ID3D12Resource* r, const PassGraph::Stale& pass) {
    SliceWrites w;
    bool known = false;
    AcquireSRWLockShared(&freshLock);
    if (const auto it = freshness.find(r); it != freshness.end()) w = it->second, known = true;
    ReleaseSRWLockShared(&freshLock);
    if (!known || !slice1_stale(w)) {
        chain_say(s.gamePso, r, w, 0, SliceFill::kNone, nullptr, nullptr, std::string());
        return true;
    }
    SliceFill how = SliceFill::kNone;
    const char* notFilled = nullptr;
    ID3D12Resource* used = nullptr;
    std::string route;
    const bool filled = fill_slice1(l, s, r, w, how, notFilled, used, route);
    chain_say(s.gamePso, r, w, filled ? 2 : 1, how, notFilled, used, route);
    if (!filled) {
        PassGraph::Stale st = pass;
        st.reader = s.gamePso;
        st.room = r;
        AcquireSRWLockExclusive(&graphLock);
        graph.read_stale(st);
        ReleaseSRWLockExclusive(&graphLock);
    }
    return filled;
}

// A pass kept single that read the room: the frame's last one into a display format kept (or, none yet, any).
void note_single(ID3D12PipelineState* pso, ID3D12Resource* output, bool dispatch, const char* why, bool feeds) {
    const DXGI_FORMAT f = real_desc(output).Format;
    AcquireSRWLockExclusive(&post.singleLock);
    // (the writer of the final pass's input first, then a display-format output)
    if (feeds || (!post.single.feedsFinal && (display_referred(f) || !display_referred(post.single.format))))
        post.single = {pso, output, f, dispatch, why, feeds};
    ReleaseSRWLockExclusive(&post.singleLock);
}

// One descriptor of a remade table: a room texture's view as slice 1's, a veil's as ours, a pending hand-back's game
// output as our texture holding the upscaled focus view, any other copied from the CPU-heap slot it came from (still
// holding it) or made again from its record (its resource still alive).
bool remake_descriptor(const ViewRec& rec, uint32_t id, HeapRec& heap, UINT index, SIZE_T dst, PostVeil* veil,
                       ID3D12Resource* hand, const char*& why, ID3D12Resource* scene,
                       ID3D12Resource* sceneInput) {
    Room room;
    const D3D12_CPU_DESCRIPTOR_HANDLE to{dst};
    // A display tail texture outside the room (the chain off): ours in its place, read through a 2D view of its top mip
    // or written through a 2D UAV of mip 0 (ours has one mip); any other view refused (the eyes would show).
    if (rec.resource && (rec.kind == 1 || rec.kind == 2) && !room_of(rec.resource))
        if (ID3D12Resource* ours = tail_ours_of(rec.resource)) {
            if (rec.kind == 1) {
                if (!rec.hasDesc || rec.srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
                    rec.srv.Texture2D.MostDetailedMip != 0)
                    return why = "a display tail texture read through other than a 2D view of its top mip", false;
                D3D12_SHADER_RESOURCE_VIEW_DESC v{};
                v.Format = rec.srv.Format;
                v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                v.Shader4ComponentMapping = rec.srv.Shader4ComponentMapping;
                v.Texture2D = {0, 1, 0, 0.0f};
                if (!safe_srv(kSiteRemake, ours, &v))
                    return why = "safe validation refused our tail texture's view", false;
                srvOriginal(device.Get(), ours, &v, to);
                return true;
            }
            if (!rec.hasDesc || rec.uav.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D || rec.uav.Texture2D.MipSlice ||
                rec.counter)
                return why = "a display tail texture written through other than a 2D UAV of mip 0", false;
            D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
            v.Format = rec.uav.Format;
            v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            if (!safe_uav(kSiteRemake, ours, &v)) return why = "safe validation refused our tail texture's UAV", false;
            uavOriginal(device.Get(), ours, nullptr, &v, to);
            return true;
        }
    // The final pass's chosen input outside the room (a compute pass's output): read as our scene copy through a 2D
    // view of its top mip; any other view of it keeps the eyes (refused: the focus image would show them).
    if (scene && sceneInput && rec.kind == 1 && rec.resource == sceneInput && !room_of(rec.resource)) {
        if (!rec.hasDesc || rec.srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
            rec.srv.Texture2D.MostDetailedMip != 0)
            return why = "its chosen input isn't read through a 2D view of its top mip", false;
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = readable(scene->GetDesc().Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = rec.srv.Shader4ComponentMapping;
        v.Texture2D = {0, 1, 0, 0.0f};
        if (!safe_srv(kSiteRemake, scene, &v)) return why = "safe validation refused the scene copy's view", false;
        srvOriginal(device.Get(), scene, &v, to);
        return true;
    }
    // The final pass with the chain off: a colour room read at its top mip through a 2D view reads our scene copy
    // (atlas-size, the focus views where slice 1 has them); any other room read keeps its own slice 1 (logged).
    if (scene && rec.kind == 1 && rec.resource && room_of(rec.resource, &room)) {
        const bool colour = colour_rank(room.format) > 0;
        if (colour && rec.hasDesc && rec.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
            rec.srv.Texture2D.MostDetailedMip == 0) {
            D3D12_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = readable(scene->GetDesc().Format);
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Shader4ComponentMapping = rec.srv.Shader4ComponentMapping;
            v.Texture2D = {0, 1, 0, 0.0f};
            if (!safe_srv(kSiteRemake, scene, &v)) return why = "safe validation refused the scene copy's view", false;
            srvOriginal(device.Get(), scene, &v, to);
            return true;
        }
        if (say(kSaySceneKeep, 16))
            logf(
                "d3d12 multiview: post: final pass reads room %p (fmt %d, view dimension %d, top mip %u) through its "
                "own slice 1: %s",
                static_cast<void*>(rec.resource), static_cast<int>(room.format),
                rec.hasDesc ? static_cast<int>(rec.srv.ViewDimension) : -1,
                rec.hasDesc && rec.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D
                    ? rec.srv.Texture2D.MostDetailedMip
                    : 0u,
                !colour ? "not a colour format (depth, flags: as the stereo passes drew it)"
                        : "not a 2D view of its top mip (a multisampled or downsampled read)");
    }
    if (rec.kind == 1 && rec.resource && room_of(rec.resource, &room)) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v;
        if (!room_slice_view(rec, v)) return why = "a room view that doesn't fit its texture (no typed format)", false;
        if (!safe_srv(kSiteRemake, rec.resource, &v)) return why = "safe validation refused a remade view", false;
        srvOriginal(device.Get(), rec.resource, &v, to);
        return true;
    }
    if (rec.kind == 2 && rec.resource && room_of(rec.resource, &room)) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v = rec.uav;
        if (!rec.hasDesc || !slice_uav(v)) return why = "a room view that isn't a 2D one", false;
        if (!safe_uav(kSiteRemake, rec.resource, &v)) return why = "safe validation refused a remade view", false;
        uavOriginal(device.Get(), rec.resource, rec.counter, &v, to);
        return true;
    }
    if (veil) {
        if (!safe_srv(kSiteRemake, veil->ours.Get(), rec.hasDesc ? &rec.srv : nullptr))
            return why = "safe validation refused a remade view", false;
        srvOriginal(device.Get(), veil->ours.Get(), rec.hasDesc ? &rec.srv : nullptr, to);
        return true;
    }
    if (hand) {
        if (!safe_srv(kSiteRemake, hand, rec.hasDesc ? &rec.srv : nullptr))
            return why = "safe validation refused a remade view", false;
        srvOriginal(device.Get(), hand, rec.hasDesc ? &rec.srv : nullptr, to);
        return true;
    }
    if (rec.kind == 3) {
        if (!rec.hasDesc) return why = "a constant buffer view without a desc", false;
        cbvOriginal(device.Get(), &rec.cbv, to);
        return true;
    }
    if (const SIZE_T from = heap.origin[index].load(std::memory_order_relaxed)) {
        UINT at = 0;
        const std::shared_ptr<HeapRec> src = heap_at_cpu(from, at);
        if (src && src->ids[at].load(std::memory_order_relaxed) == id) {
            copySimpleOriginal(device.Get(), 1, to, {from}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            return true;
        }
    }
    const bool alive = (!rec.resource || is_live(rec.resource)) && (!rec.counter || is_live(rec.counter));
    if (!alive) return why = "a view of a resource whose lifetime we don't follow (made in the visible heap)", false;
    if (!rec.resource && !rec.hasDesc) return why = "a null view without a desc", false;
    if (rec.kind == 1 ? !safe_srv(kSiteRemake, rec.resource, rec.hasDesc ? &rec.srv : nullptr)
                      : !safe_uav(kSiteRemake, rec.resource, rec.hasDesc ? &rec.uav : nullptr))
        return why = "safe validation refused a remade view", false;
    if (rec.kind == 1)
        srvOriginal(device.Get(), rec.resource, rec.hasDesc ? &rec.srv : nullptr, to);
    else
        uavOriginal(device.Get(), rec.resource, rec.counter, rec.hasDesc ? &rec.uav : nullptr, to);
    return true;
}

// ---- F1b stage 3: the upscaler's inputs traced to their room textures, its focus outputs handed back ----
SRWLOCK lineageLock = SRWLOCK_INIT;

// A resource released, or another made at its address (forget_address): the records naming it by address alone go,
// so the new one is never taken for it. The mask values are queued (their lock may be held by whoever released it).
void forget_records(ID3D12Resource* r, const char* why) {
    if (!r || !recordsForget.load(std::memory_order_relaxed)) return;  // (at exit: dropped()'s guard stands first)
    mask_forget_address(r, why);
    uint32_t traced = 0;
    AcquireSRWLockExclusive(&lineageLock);
    traced += static_cast<uint32_t>(lineage.erase(r));
    for (auto it = lineage.begin(); it != lineage.end();)
        it = it->second.room == r ? (++traced, lineage.erase(it)) : std::next(it);
    ReleaseSRWLockExclusive(&lineageLock);
    for (auto& k : aaKindRoom) {
        ID3D12Resource* was = r;
        traced += k.compare_exchange_strong(was, nullptr) ? 1 : 0;
    }
    static std::atomic<int> tracesSaid{0};
    if (traced && tracesSaid.fetch_add(1) < 16)
        logf("d3d12 multiview: dlss: texture %p %s: %u upscaler input trace(s) naming it dropped",
             static_cast<void*>(r), why, traced);
}
std::atomic<uint32_t> pendingCount{0};

// Our focus output into slice 1 of `room` at focus view `eye`: the room's slice 1 from `roomState` to a copy's and back.
bool write_focus(List* l, ID3D12Resource* room, D3D12_RESOURCE_STATES roomState, int eye, ID3D12Resource* ours,
                 D3D12_RESOURCE_STATES oursState) {
    ListState& ls = state_of(l);
    Room r{};
    Geometry g;
    if (!room_of(room, &r) || r.samples != 1 || !reader_geometry(ls, g)) return false;
    FocusAt at;  // (focus textures: the list's set's texture of the room, `roomState` not used; else slice 1)
    if (!focus_at(ls, room, r, at)) return false;
    const D3D12_RESOURCE_DESC od = ours->GetDesc();
    if (!copy_compatible(od.Format, r.format)) {
        if (say(kSayHandBack, 8))
            logf("d3d12 multiview: dlss: focus output fmt %d can't be copied into room texture %p fmt %d: dropped",
                 static_cast<int>(od.Format), static_cast<void*>(room), static_cast<int>(r.format));
        return false;
    }
    uint32_t rect[2][4];
    float density[2];
    focus_rects(g, rect, density);
    if (at.comp && (od.Width != rect[eye][2] || od.Height != rect[eye][3])) {  // (made for another size: dropped)
        if (say(kSayHandBack, 8))
            logf(
                "d3d12 multiview: dlss: focus view %d's upscaled image is %llux%u, its focus texture's view %ux%u: "
                "dropped",
                eye, static_cast<unsigned long long>(od.Width), od.Height, rect[eye][2], rect[eye][3]);
        return false;
    }
    const UINT sub = at.sub;
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    auto move = [&](ID3D12Resource* res, UINT s1, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES into) {
        if (from == into) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {res, s1, from, into};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    };
    if (!at.comp) move(at.resource, sub, roomState, D3D12_RESOURCE_STATE_COPY_DEST);
    move(ours, 0, oursState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{at.resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{ours, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.SubresourceIndex = sub;
    const D3D12_BOX box{
        0, 0, 0, std::min<UINT>(static_cast<UINT>(od.Width), rect[eye][2]), std::min<UINT>(od.Height, rect[eye][3]), 1};
    if (!safe_barriers(kSiteHandBack, to.data(), to.size()) ||
        !safe_copy(kSiteHandBack, dst, rect[eye][0], rect[eye][1], 0, src, &box))
        return false;
    Own own;
    if (at.comp) comp_need(l, ls, *at.comp, D3D12_RESOURCE_STATE_COPY_DEST);  // (back to kCompRest at the close)
    if (!to.empty()) barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
    copyRegionOriginal(l, &dst, rect[eye][0], rect[eye][1], 0, &src, &box);
    if (!back.empty()) barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
    bump(kHandBacks);
    if (at.comp) {
        compHanded.store(true, std::memory_order_relaxed);
        compHandedEpoch.store(ls.compEpoch, std::memory_order_relaxed);
        at.comp->handed.store(true, std::memory_order_relaxed);  // (kept by a set made again for a room)
    }
    if (say(kSayHandBack, 8))
        logf("d3d12 multiview: dlss: focus view %d's upscaled image put into room texture %p's %s (%ux%u at %u,0)", eye,
             static_cast<void*>(room), at.comp ? "focus texture" : "slice 1", box.right, box.bottom, rect[eye][0]);
    return true;
}

// After a copy or a pass that moves a pending hand-back's game output into a room texture: ours goes there too. (A
// pass that reads it over one eye was made again reading ours instead, post_prepare: only a pass kept single, or one
// over the whole atlas, comes here; its own work on the output is then missing from the focus view, logged.)
void hand_back_from(List* l, ID3D12Resource* const* reads, uint32_t n, ID3D12Resource* room,
                    D3D12_RESOURCE_STATES roomState, bool afterPass) {
    if (!pendingCount.load(std::memory_order_relaxed) || !room || !room_of(room)) return;
    std::vector<HandBack> take;
    {
        std::lock_guard<std::mutex> lock(handLock);
        for (auto it = pendingHands.begin(); it != pendingHands.end();) {
            if (std::find(reads, reads + n, it->gameOutput) != reads + n) {
                take.push_back(std::move(*it));
                it = pendingHands.erase(it);
            } else {
                ++it;
            }
        }
        pendingCount.store(static_cast<uint32_t>(pendingHands.size()));
    }
    for (HandBack& h : take) {
        if (!write_focus(l, room, roomState, h.eye, h.ours.Get(), h.oursState)) {
            bump(kHandBacksDropped);
        } else if (afterPass && say(kSayHandBack, 16)) {
            logf(
                "d3d12 multiview: dlss: focus view %d's upscaled image copied into %p's slice 1 after the pass that "
                "read "
                "the game's output %p (that pass wasn't made again over its eye: its own work on the output is missing "
                "from the focus view)",
                h.eye, static_cast<void*>(room), static_cast<void*>(h.gameOutput));
        }
    }
}
void hand_back_after(List* l, ListState& s) {
    if (!s.handNew) return;
    s.handNew = false;
    if (pendingCount.load(std::memory_order_relaxed)) hand_back_from(l, s.handReads, 4, s.handOut, s.handState, true);
}

// Our upscaled focus view `h` at 0,0 of a texture of ours shaped as the game's output it stands for (the doubled pass
// reads that output by its viewport's coordinates, which start at 0,0 over a focus view). False with `why`.
ID3D12Resource* hand_texture(List* l, const HandBack& h, const char*& why) {
    const D3D12_RESOURCE_DESC game = real_desc(h.gameOutput);
    const D3D12_RESOURCE_DESC od = h.ours->GetDesc();
    if (game.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || game.SampleDesc.Count != 1 ||
        planar_format(game.Format) || !copy_compatible(od.Format, game.Format))
        return why = "a hand-back whose game output isn't a single-sample 2D texture of our output's format", nullptr;
    PostHand* t = nullptr;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        auto& slot = post.hands[h.gameOutput];
        if (slot && (slot->made.Width != game.Width || slot->made.Height != game.Height ||
                     slot->made.Format != game.Format || slot->made.MipLevels != game.MipLevels)) {
            bury(std::move(slot->ours));
            slot.reset();
        }
        if (!slot) {
            auto made = std::make_unique<PostHand>();
            made->made = game;
            D3D12_RESOURCE_DESC d = game;
            d.Flags = D3D12_RESOURCE_FLAG_NONE;
            d.Alignment = 0;
            d.DepthOrArraySize = 1;
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            Own own;
            if (!vram_room_for(device.Get(), alloc_bytes(device.Get(), d), kVramHand)) {
                post.hands.erase(h.gameOutput);
                return why = "our hand-back texture left out (memory guard)", nullptr;
            }
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, made->state, nullptr,
                                                       IID_PPV_ARGS(&made->ours)))) {
                post.hands.erase(h.gameOutput);
                return why = "our hand-back texture refused", nullptr;
            }
            slot = std::move(made);
        }
        t = slot.get();
    }
    const D3D12_RESOURCE_STATES read =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    D3D12_RESOURCE_BARRIER b{};
    if (t->state != D3D12_RESOURCE_STATE_COPY_DEST) {
        b.Transition = {t->ours.Get(), 0, t->state, D3D12_RESOURCE_STATE_COPY_DEST};
        to.push_back(b);
    }
    if (h.oursState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition = {h.ours.Get(), 0, h.oursState, D3D12_RESOURCE_STATE_COPY_SOURCE};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    }
    b.Transition = {t->ours.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    back.push_back(b);
    D3D12_TEXTURE_COPY_LOCATION dst{t->ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{h.ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    const D3D12_BOX box{
        0, 0, 0, static_cast<UINT>(std::min<UINT64>(od.Width, game.Width)), std::min<UINT>(od.Height, game.Height), 1};
    if (!safe_barriers(kSiteHandTexture, to.data(), to.size()) || !safe_copy(kSiteHandTexture, dst, 0, 0, 0, src, &box))
        return why = "safe validation refused the hand-back texture's copy", nullptr;
    Own own;
    if (!to.empty()) barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
    copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
    barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
    t->state = read;
    return t->ours.Get();
}

}  // namespace impl
}  // namespace simqvfr::mv12
