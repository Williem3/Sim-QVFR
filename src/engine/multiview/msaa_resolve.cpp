// The game's own MSAA resolve made again for the focus views.
#include "engine/multiview/msaa_resolve.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/instance_doubling.h"
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/mask_producers.h"
#include "engine/multiview/slice1_fresh.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- MSAA (b): the game's own MSAA resolve made again for the focus views ----
//
// After each dispatch of a resolve dxil::msaa_resolve_shape recognised (one per eye, its viewport in its constants),
// with the chain off: our patch of its constants (msaa_focus_constants on the GPU: the game's buffer read by its
// address, the focus view of the eye its offset names, both blocks taken to focus NDC, the history reset by the
// previous w), our depth (slice 1's sample 0 of the multisampled depth room), then its own pipeline again over one
// focus view with its table remade (the multisampled room's slice 1, our depth, our history, our output) and our
// constants; our output copied into our history after. The final pass reads our output (final_scene). Exact states:
// the rooms' slice 1 only as this list's barriers left them, ours at rest outside our use.
bool msaa_setup() {
    std::lock_guard<std::mutex> lock(msaaF.lock);
    if (msaaF.patch) return true;
    if (msaaF.tried || !device) return false;
    msaaF.tried = true;
    Own own;
    ComPtr<ID3DBlob> patch, depth, errors, blob;
    if (FAILED(D3DCompile(kMsaaPatchCs, sizeof(kMsaaPatchCs) - 1, "mv12_msaa_patch", nullptr, nullptr, "main", "cs_5_0",
                          0, 0, &patch, &errors)) ||
        FAILED(D3DCompile(kMsaaDepthCs, sizeof(kMsaaDepthCs) - 1, "mv12_msaa_depth", nullptr, nullptr, "main", "cs_5_0",
                          0, 0, &depth, &errors))) {
        log_line("d3d12 multiview: post: msaa: our shaders didn't compile: (a) our box resolve for the focus views");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 1}};
    D3D12_ROOT_PARAMETER p[4] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {1, 0, kMsaaConsts};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[3].DescriptorTable = {2, ranges};
    const D3D12_ROOT_SIGNATURE_DESC rd{4, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(
            rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&msaaF.root))))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = msaaF.root.Get();
    pd.CS = {patch->GetBufferPointer(), patch->GetBufferSize()};
    ComPtr<ID3D12PipelineState> a, b;
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&a)))) return false;
    pd.CS = {depth->GetBufferPointer(), depth->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&b)))) return false;
    msaaF.depthCopy = b;
    msaaF.patch = a;
    return true;
}
// Ours made (again) for the game's output `gd` (its size and format): false with why. Under msaaF.lock.
bool msaa_ours(const D3D12_RESOURCE_DESC& gd, const char*& why) {
    const D3D12_RESOURCE_DESC& m = msaaF.made;
    if (msaaF.out && m.Width == gd.Width && m.Height == gd.Height && m.Format == gd.Format) return true;
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC c{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                gd.Width,
                                gd.Height,
                                1,
                                1,
                                gd.Format,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC d = c;
    d.Format = DXGI_FORMAT_R32_FLOAT;
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 static_cast<UINT64>(kMsaaSlotBytes) * kMsaaSlots,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    Own own;
    const uint64_t bytes = 2 * alloc_bytes(device.Get(), c) + alloc_bytes(device.Get(), d);
    ComPtr<ID3D12Resource> out, hist, depth, cb;
    if (!vram_room_for(device.Get(), bytes, kVramFinal)) return why = "our textures left out (the memory guard)", false;
    if (FAILED(
            device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &c, kSceneRest, nullptr, IID_PPV_ARGS(&out))) ||
        FAILED(
            device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &c, kSceneRest, nullptr, IID_PPV_ARGS(&hist))) ||
        FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSceneRest, nullptr,
                                               IID_PPV_ARGS(&depth))) ||
        FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&cb)))) {
        vram_unmade(kVramFinal, bytes);
        return why = "our textures refused (CreateCommittedResource)", false;
    }
    // (booked as one: each texture takes its part out when it goes)
    vram_alive(out.Get(), kVramFinal, alloc_bytes(device.Get(), c));
    vram_alive(hist.Get(), kVramFinal, alloc_bytes(device.Get(), c));
    vram_alive(depth.Get(), kVramFinal, alloc_bytes(device.Get(), d));
    bury(std::move(msaaF.out));  // (lists recorded before may still read them)
    bury(std::move(msaaF.hist));
    bury(std::move(msaaF.depth));
    bury(std::move(msaaF.cb));
    msaaF.out = out, msaaF.hist = hist, msaaF.depth = depth, msaaF.cb = cb;
    msaaF.made = gd;
    msaaF.remade = true;
    logf(
        "d3d12 multiview: post: msaa: our output, history (%llux%u fmt %d) and depth made for the game's resolve "
        "made again: the final pass reads our output for the focus views",
        static_cast<unsigned long long>(gd.Width), gd.Height, static_cast<int>(gd.Format));
    return true;
}
bool msaa_scratch_uav(const ViewRec& rec, ID3D12Resource*& out, D3D12_UNORDERED_ACCESS_VIEW_DESC& v, const char*& why) {
    if (!rec.hasDesc || rec.uav.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D || rec.counter)
        return why = "a UAV of the game's besides its output that isn't a 2D texture's (no stand-in of ours)", false;
    const DXGI_FORMAT f = rec.uav.Format != DXGI_FORMAT_UNKNOWN ? rec.uav.Format : real_desc(rec.resource).Format;
    if (f == DXGI_FORMAT_UNKNOWN || is_typeless(f))
        return why = "a UAV of the game's besides its output with no typed format (no stand-in of ours)", false;
    std::lock_guard<std::mutex> lock(scratchLock);
    ComPtr<ID3D12Resource>& t = scratchUavs[f];
    if (!t) {
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC d{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D,        0, 1, 1, 1, 1, f, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        Own own;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   nullptr, IID_PPV_ARGS(&t))))
            return why = "our scratch UAV texture refused (CreateCommittedResource)", false;
        logf(
            "d3d12 multiview: post: msaa: a UAV of the game's resolve besides its output (%p, fmt %d) written by our "
            "focus dispatches into a 1x1 texture of ours, never the game's",
            static_cast<void*>(rec.resource), static_cast<int>(f));
    }
    out = t.Get();
    v = D3D12_UNORDERED_ACCESS_VIEW_DESC{};
    v.Format = f;
    v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    return true;
}
void msaa_again(List* l, ListState& s) {
    if (opts.msaaFocus < 2 || !(opts.stages & kStagePost) || opts.postChain || opts.debugImage || !is_active() ||
        !device || !s.gamePso || !s.computeRoot)
        return;
    if (s.comp && comp_old(kCompOldMsaaSkip)) return comp_skip(kCompSkipMaskMsaa);  // (the tests' control)
    const std::shared_ptr<const MsaaPipe> pipe = msaa_pipe(s.gamePso);
    if (!pipe || !pipe->shape.found) return;  // (its msaa line said why at its recognition)
    // (counted only for a recognised resolve, never for every dispatch; with multisampled focus textures in use not made
    // again for them yet: (a) our box resolve of the set stands in; recon: ace/multiview-msaa)
    if (s.comp) {  // (the path line names this reason, not an older refusal's)
        std::lock_guard<std::mutex> lock(msaaF.lock);
        msaaF.why =
            "focus textures in use (the game's resolve isn't made again for them yet: our box resolve stands in)";
        return comp_skip(kCompSkipMsaaResolve);
    }
    const dxil::MsaaResolveShape& r = pipe->shape;
    ID3D12Resource* traceScene = nullptr;  // (the trace: the multisampled scene colour once its binding is read)
    const auto refuse = [&](const char* why) {
        msaa_trace_again(l, s, pipe->hash, why, traceScene);  // ([experiment] ace_multiview_msaa_trace: once a reason)
        msaaF.refused.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(msaaF.lock);
            msaaF.why = why;
        }
        if (say(kSayMsaaAgain, 24))
            logf(
                "d3d12 multiview: post: msaa: the game's resolve (cs %016llx) not made again for the focus views: %s "
                "((a) our box resolve stands in)",
                static_cast<unsigned long long>(pipe->hash), why);
    };
    Geometry g;
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return refuse("on a list that isn't a direct one");
    if (s.renderPass) return refuse("inside a render pass");
    if (!geometry_now(g) || !g.focusW || !g.focusH) return refuse("no focus geometry yet");
    if (!msaa_setup()) return refuse("our pipelines aren't there");
    const std::shared_ptr<const RootShape> shape = shape_of(s.computeRoot);
    if (!shape) return refuse("its root signature isn't known");
    int cbParam = -1;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& ts = shape->params[i];
        if (ts.rootCbv && ts.cbvReg == r.cbReg && ts.cbvSpace == r.cbSpace && s.computeKind[i] == 3)
            cbParam = static_cast<int>(i);
    }
    if (cbParam < 0) return refuse("its constant buffer isn't a root CBV set on this list");
    // The four bindings (the multisampled scene, the depth, the history, the output): in one table or several, each
    // table remade whole below (ACE's resolve isn't in one table: its SRVs and UAVs apart, or a table each).
    MsaaPlaces places;
    if (const char* placeWhy = msaa_places(*shape, r.msReg, r.depthReg, r.historyReg, r.uavReg, places)) {
        static std::atomic<bool> layoutSaid{false};
        if (!layoutSaid.exchange(true))
            logf(
                "d3d12 multiview: post: msaa: the game's resolve (cs %016llx): %s; its root signature's parameters: %s",
                static_cast<unsigned long long>(pipe->hash), placeWhy, root_tables_text(*shape).c_str());
        return refuse(placeWhy);
    }
    int tables[4] = {};
    const uint32_t tableN = msaa_tables(places, tables);
    struct Table {
        int param = -1;
        UINT base = 0;
        std::shared_ptr<HeapRec> heap;
    } tab[4];
    for (uint32_t j = 0; j < tableN; ++j) {
        tab[j].param = tables[j];
        if (!s.computeTables[tables[j]]) return refuse("a table holding one of its four bindings isn't set");
        tab[j].heap = heap_at_gpu(s.computeTables[tables[j]], tab[j].base);
        if (!tab[j].heap || !tab[j].heap->tail) return refuse("its table's heap has no tail of ours");
        if (tab[j].heap != tab[0].heap) return refuse("its tables are in more than one heap");
    }
    const auto tableOf = [&](int k) -> const Table& {
        for (uint32_t j = 0; j < tableN; ++j)
            if (tab[j].param == places.param[k]) return tab[j];
        return tab[0];
    };
    const std::shared_ptr<HeapRec> heap = tab[0].heap;
    ViewRec rec[4];
    for (int k = 0; k < 4; ++k) {
        const UINT at = tableOf(k).base + places.at[k];
        if (at >= heap->count || !rec_of(heap->ids[at].load(std::memory_order_relaxed), rec[k]))
            return refuse("a binding's view wasn't seen made");
    }
    {
        static std::atomic<bool> placesSaid{false};
        if (tableN > 1 && !placesSaid.exchange(true))
            logf(
                "d3d12 multiview: post: msaa: the game's resolve (cs %016llx) binds its four bindings in %u tables "
                "(parameters: scene %d, depth %d, history %d, output %d): each remade in our heap tail",
                static_cast<unsigned long long>(pipe->hash), tableN, places.param[0], places.param[1], places.param[2],
                places.param[3]);
    }
    traceScene = rec[0].resource;
    Room ms{}, dr{};
    ID3D12Resource* depthRoom = msaaDepthRoom.load(std::memory_order_relaxed);
    if (rec[0].kind != 1 || !room_of(rec[0].resource, &ms) || ms.samples < 2)
        return refuse("its multisampled input isn't a multisampled room");
    if (!depthRoom || !room_of(depthRoom, &dr) || dr.samples != ms.samples ||
        (dr.format != DXGI_FORMAT_R32_TYPELESS && dr.format != DXGI_FORMAT_D32_FLOAT))
        return refuse("no 32-bit multisampled depth room bound with the scene colour");
    // (our depth copy reads it through an R32_FLOAT view: only a typeless resource takes one, never a typed D32_FLOAT)
    if (!msaa_depth_viewable(dr.format))
        return refuse("its multisampled depth room is D32_FLOAT, fully typed: no R32_FLOAT view of it can be made");
    ID3D12Resource* gameOut = rec[3].resource;
    if (rec[3].kind != 2 || !gameOut || room_of(gameOut) || !rec[3].hasDesc ||
        rec[3].uav.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D || rec[3].uav.Texture2D.MipSlice)
        return refuse("its output isn't a texture outside the room written through a 2D UAV of mip 0");
    const D3D12_RESOURCE_DESC od = real_desc(gameOut);
    if (od.Width != 2ull * g.eyeW || od.Height != g.eyeH) return refuse("its output isn't the atlas's size");
    if (rec[2].kind != 1 || !rec[2].hasDesc) return refuse("its history isn't a recorded shader resource view");
    // The rooms' slice 1 as this list's barriers left them (readable by a compute shader, or made so and put back).
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    for (const auto& [res, info] : {std::pair<ID3D12Resource*, Room>{rec[0].resource, ms}, {depthRoom, dr}}) {
        const FocusStore store = focus_store(res, info);
        const UINT sub = store.sub(0);
        D3D12_RESOURCE_STATES st{};
        if (state_in_flight(s, store.resource, sub))
            return refuse("a multisampled room's slice 1 in a split barrier begun and not ended in this list");
        if (!state_in_list(s, store.resource, sub, st)) {
            // (no barrier of this list: the state the list closed last left, when that is exact for this list)
            const char* carried = nullptr;
            if (!closed_state_exact(store.resource, sub, l, st, carried) || carried) {
                thread_local char text[200];
                std::snprintf(text, sizeof(text),
                              "a multisampled room's slice 1 state isn't known in this list, nor exactly carried (%s)",
                              carried ? carried : "no closed list left it a state");
                return refuse(text);
            }
        }
        if (st & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) continue;
        if (!msaa_read_state(st)) return refuse("a multisampled room's slice 1 is in a write state");
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {store.resource, sub, st, st | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    }
    // Ours, and this frame's history resets (once a frame: both eyes' dispatches take the same).
    ComPtr<ID3D12Resource> out, hist, depth, cb;
    uint32_t slot = 0, resetBits = 0;
    float cur[2][4], was[2][4];
    {
        std::lock_guard<std::mutex> lock(msaaF.lock);
        const char* why = nullptr;
        if (!msaa_ours(od, why)) {
            msaa_trace_again(l, s, pipe->hash, why, traceScene);
            msaaF.why = why;
            if (say(kSayMsaaAgain, 24))
                logf("d3d12 multiview: post: msaa: the game's resolve not made again for the focus views: %s", why);
            return;
        }
        const uint64_t now = frames.load(std::memory_order_relaxed);
        if (msaaF.frame != now) {
            const bool gap = msaaF.frame + 1 != now, samples = msaaF.samples != ms.samples;
            float rows[kRows * 4];
            remap_rows(g, true, rows);
            msaaF.resetBits = 0;
            for (int e = 0; e < 2; ++e) {
                const FocusPlace place = focus_place(g, e);
                float shift[2];
                const int reset = focus_aa_reset(msaaF.histories[e], place, false,
                                                 std::clamp(opts.focusAaJumpPercent, 1u, 100u) / 100.0, shift);
                const char* reason = msaaF.remade       ? "our textures made (again)"
                                     : samples          ? "the sample count changed"
                                     : gap              ? "a frame without it (its history isn't last frame's)"
                                     : reset != kAaKeep ? kAaResetNames[reset]
                                                        : nullptr;
                std::memcpy(msaaF.was[e], reason ? rows + 4 * e : msaaF.cur[e], sizeof(msaaF.was[e]));
                std::memcpy(msaaF.cur[e], rows + 4 * e, sizeof(msaaF.cur[e]));
                if (reason) {
                    msaaF.resetBits |= 1u << e;
                    if (say(kSayMsaaReset, 32))
                        logf(
                            "d3d12 multiview: post: msaa: focus view %d history reset: %s (box moved %.1f,%.1f focus "
                            "px; jump limit %u%%)",
                            e, reason, shift[0], shift[1], opts.focusAaJumpPercent);
                }
                msaaF.histories[e] = {true, place};
            }
            msaaF.remade = false;
            msaaF.samples = ms.samples;
            msaaF.frame = now;
        }
        out = msaaF.out, hist = msaaF.hist, depth = msaaF.depth, cb = msaaF.cb;
        slot = msaaF.slot++ % kMsaaSlots;
        resetBits = msaaF.resetBits;
        std::memcpy(cur, msaaF.cur, sizeof(cur));
        std::memcpy(was, msaaF.was, sizeof(was));
    }
    // Our descriptors: the game's tables remade (its four bindings ours or slice 1), then our depth copy's two.
    uint32_t first[4] = {}, n = 0;  // each table's first descriptor in our span
    for (uint32_t j = 0; j < tableN; ++j) first[j] = n, n += shape->params[static_cast<size_t>(tab[j].param)].count;
    const uint32_t depthAt = n;
    n += 2;
    uint32_t ring = 0;
    if (!ring_take(s, heap, n, ring)) {
        bump(kPostRingFull);
        return refuse("our heap tail is full (slots still in flight)");
    }
    const auto cpu = [&](uint32_t k) { return heap->cpu + static_cast<SIZE_T>(heap->count + ring + k) * heap->step; };
    const UINT64 gpu0 = heap->gpu + static_cast<UINT64>(heap->count + ring) * heap->step;
    for (uint32_t j = 0; j < tableN; ++j) {
        const TableShape& ts = shape->params[static_cast<size_t>(tab[j].param)];
        const UINT base = tab[j].base;
        // (this table's place of binding `b`, or none)
        const auto bindingAt = [&](int b, uint32_t k) { return places.param[b] == tab[j].param && places.at[b] == k; };
        Own own;
        for (uint32_t k = 0; k < ts.count; ++k) {
            if (!(ts.used >> k & 1)) continue;
            const D3D12_CPU_DESCRIPTOR_HANDLE dst{cpu(first[j] + k)};
            if (bindingAt(0, k)) {
                D3D12_SHADER_RESOURCE_VIEW_DESC v;
                if (!room_slice_view(rec[0], v) || !safe_srv(kSiteRemake, rec[0].resource, &v))
                    return refuse("no slice-1 view of the multisampled scene colour");
                srvOriginal(device.Get(), rec[0].resource, &v, dst);
            } else if (bindingAt(1, k) || bindingAt(2, k)) {
                const bool isDepth = bindingAt(1, k);
                D3D12_SHADER_RESOURCE_VIEW_DESC v{};
                v.Format = isDepth ? DXGI_FORMAT_R32_FLOAT
                                   : (rec[2].srv.Format != DXGI_FORMAT_UNKNOWN ? rec[2].srv.Format : od.Format);
                v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                v.Shader4ComponentMapping =
                    isDepth ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING : rec[2].srv.Shader4ComponentMapping;
                v.Texture2D = {0, 1, 0, 0.0f};
                ID3D12Resource* t = isDepth ? depth.Get() : hist.Get();
                if (!safe_srv(kSiteRemake, t, &v)) return refuse("safe validation refused our view");
                srvOriginal(device.Get(), t, &v, dst);
            } else if (bindingAt(3, k)) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
                v.Format = rec[3].uav.Format;
                v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                if (!safe_uav(kSiteRemake, out.Get(), &v)) return refuse("safe validation refused our output's UAV");
                uavOriginal(device.Get(), out.Get(), nullptr, &v, dst);
            } else {
                if (base + k >= heap->count) return refuse("a table runs past its heap");
                ViewRec other;
                const uint32_t id = heap->ids[base + k].load(std::memory_order_relaxed);
                const char* why = nullptr;
                // (a UAV of the game's other than the output, its 1x1 exposure among them: ours stands in, so our
                // focus dispatch never writes the game's)
                if (rec_of(id, other) && other.kind == 2) {
                    ID3D12Resource* scratch = nullptr;
                    D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
                    if (!msaa_scratch_uav(other, scratch, v, why)) return refuse(why);
                    if (!safe_uav(kSiteRemake, scratch, &v)) return refuse("safe validation refused our scratch UAV");
                    uavOriginal(device.Get(), scratch, nullptr, &v, dst);
                    continue;
                }
                if (!rec_of(id, other) ||
                    !remake_descriptor(other, id, *heap, base + k, cpu(first[j] + k), nullptr, nullptr, why))
                    return refuse(why ? why : "a binding's view wasn't seen made");
            }
        }
    }
    {
        Own own;
        const FocusStore depthStore = focus_store(depthRoom, dr);
        const D3D12_SHADER_RESOURCE_VIEW_DESC dv = focus_ms_srv(depthStore.layout, DXGI_FORMAT_R32_FLOAT);
        D3D12_UNORDERED_ACCESS_VIEW_DESC du{};
        du.Format = DXGI_FORMAT_R32_FLOAT;
        du.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        if (!safe_srv(kSiteRemake, depthStore.resource, &dv) || !safe_uav(kSiteRemake, depth.Get(), &du))
            return refuse("safe validation refused our depth copy's views");
        srvOriginal(device.Get(), depthStore.resource, &dv, {cpu(depthAt)});
        uavOriginal(device.Get(), depth.Get(), nullptr, &du, {cpu(depthAt + 1)});
    }
    // Our constants: k0 rows, k1 y up / resets / slot, k2 focus size and the eye split, each eye's boxes.
    uint32_t k[kMsaaConsts] = {};
    k[0] = static_cast<uint32_t>(r.offsetRow), k[1] = static_cast<uint32_t>(r.inverse),
    k[2] = static_cast<uint32_t>(r.previous), k[3] = std::min<uint32_t>((r.cbSize + 15) / 16, 32);
    k[4] = r.yUp ? 1 : 0, k[5] = resetBits, k[6] = slot * kMsaaSlotBytes;
    const float k2[4] = {static_cast<float>(g.focusW), static_cast<float>(g.focusH), g.eyeW * 0.5f, 0};
    std::memcpy(&k[8], k2, sizeof(k2));
    std::memcpy(&k[12], cur, sizeof(cur));
    std::memcpy(&k[20], was, sizeof(was));
    const D3D12_GPU_VIRTUAL_ADDRESS cbVa = cb->GetGPUVirtualAddress();
    D3D12_RESOURCE_BARRIER mine[4] = {};
    mine[0].Transition = {cb.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    mine[1].Transition = {depth.Get(), 0, kSceneRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    mine[2].Transition = {out.Get(), 0, kSceneRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    for (const D3D12_RESOURCE_BARRIER& b : mine)
        if (b.Transition.pResource) to.push_back(b);
    if (!safe_barriers(kSiteVeil, to.data(), to.size())) return refuse("safe validation refused a barrier");
    const D3D12_BOX box{
        0, 0, 0, std::min<UINT>(2 * g.focusW, static_cast<UINT>(od.Width)), std::min<UINT>(g.focusH, od.Height), 1};
    D3D12_TEXTURE_COPY_LOCATION dst{hist.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{out.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    if (!safe_copy(kSiteVeil, dst, 0, 0, 0, src, &box)) return refuse("safe validation refused our history copy");
    {
        Own own;
        barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
        psoOriginal(l, msaaF.patch.Get());
        computeRootSigOriginal(l, msaaF.root.Get());
        computeCbvOriginal(l, 0, s.computeVa[cbParam]);
        computeConstsOriginal(l, 1, kMsaaConsts, k, 0);
        computeUavOriginal(l, 2, cbVa);
        dispatchOriginal(l, 1, 1, 1);
        psoOriginal(l, msaaF.depthCopy.Get());
        computeTableOriginal(l, 3, {gpu0 + static_cast<UINT64>(depthAt) * heap->step});
        dispatchOriginal(l, (2 * g.focusW + 7) / 8, (g.focusH + 7) / 8, 1);
        D3D12_RESOURCE_BARRIER mid[2] = {};
        mid[0].Transition = {cb.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
        mid[1].Transition = {depth.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSceneRest};
        barrierOriginal(l, 2, mid);
        // The game's pipeline and arguments, its table ours and its constants ours: one focus view.
        restore_compute(l, s);
        for (uint32_t j = 0; j < tableN; ++j)
            computeTableOriginal(l, static_cast<UINT>(tab[j].param),
                                 {gpu0 + static_cast<UINT64>(first[j]) * heap->step});
        computeCbvOriginal(l, static_cast<UINT>(cbParam), cbVa + static_cast<UINT64>(slot) * kMsaaSlotBytes);
        const uint32_t tx = pipe->threads[0] ? pipe->threads[0] : 8, ty = pipe->threads[1] ? pipe->threads[1] : 8;
        dispatchOriginal(l, (g.focusW + tx - 1) / tx, (g.focusH + ty - 1) / ty, 1);
        D3D12_RESOURCE_BARRIER end[3] = {};
        end[0].Transition = {out.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        end[1].Transition = {hist.Get(), 0, kSceneRest, D3D12_RESOURCE_STATE_COPY_DEST};
        end[2].Transition = {cb.Get(), 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON};
        barrierOriginal(l, 3, end);
        copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
        end[0].Transition = {out.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, kSceneRest};
        end[1].Transition = {hist.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, kSceneRest};
        barrierOriginal(l, 2, end);
        if (!back.empty()) barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
        restore_compute(l, s);
    }
    msaaF.gameOut.store(gameOut);
    msaaF.outFrame.store(frames.load(std::memory_order_relaxed));
    if (msaaF.runs.fetch_add(1) == 0)
        logf(
            "d3d12 multiview: post: msaa: the game's resolve (cs %016llx, %u samples) made again for the focus views "
            "for the first time: its output %p stood in by ours (%ux%u focus px a view, history reset bits %u)",
            static_cast<unsigned long long>(pipe->hash), ms.samples, static_cast<void*>(gameOut), g.focusW, g.focusH,
            resetBits);
}

// A full-screen draw into the scene colour, or one reading a flags room, not taken as the scene colour's composite with
// the chain off: why, once a pipeline and reason, with each room it reads (its format, focus passes drawn into it this
// frame or last) and its atlas-size reads outside the rooms (a texture the memory guard left without a room, or one
// the game made unlike the eye atlas). Kept single is the safe side: its focus views go without it.
void composite_not_said(const ListState& s, const char* why, const PassTally& t, ID3D12Resource* const* roomRead,
                        const DXGI_FORMAT* roomFormat, uint32_t nRoomRead, const void* const* atlasOther,
                        uint32_t nAtlasOther) {
    ID3D12Resource* const scene = post.sceneRoom.load(std::memory_order_relaxed);
    const bool writesScene =
        scene && s.roomTargets &&
        std::find(s.targetRooms, s.targetRooms + s.targetRoomsN, scene) != s.targetRooms + s.targetRoomsN;
    bool readsFlags = false;
    if (flagsRoomsN.load(std::memory_order_relaxed)) {
        AcquireSRWLockShared(&flagsLock);
        for (uint32_t i = 0; i < nRoomRead; ++i) readsFlags = readsFlags || flagsRooms.has(roomRead[i]);
        ReleaseSRWLockShared(&flagsLock);
    }
    if (!writesScene && !readsFlags) return;
    uint32_t drawn = 0;
    bool readsScene = false, isDrawn[8] = {};
    AcquireSRWLockShared(&tallyLock);
    for (uint32_t i = 0; i < nRoomRead && i < 8; ++i) {
        isDrawn[i] = slice1Drawn.drawn(roomRead[i]);
        drawn += isDrawn[i] ? 1 : 0;
        readsScene = readsScene || roomRead[i] == scene;
    }
    ReleaseSRWLockShared(&tallyLock);
    const char* no = why ? why
                         : scene_composite_why(oitCompositeOn.load(std::memory_order_relaxed), writesScene, nRoomRead,
                                               drawn, readsScene, t.atlasOther, t.veils, t.hands);
    if (!no) return;
    static std::mutex saidLock;
    static SeenOnce<uint64_t, 64> notSaid;
    {
        std::lock_guard<std::mutex> lock(saidLock);
        if (!notSaid.first(reinterpret_cast<uint64_t>(s.gamePso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(no)))
            return;
    }
    std::string reads;  // (the strings only for a line said)
    for (uint32_t i = 0; i < nRoomRead && i < 8; ++i) {
        char one[96];
        std::snprintf(one, sizeof(one), "%s%p fmt %d %s", i ? ", " : "", static_cast<void*>(roomRead[i]),
                      static_cast<int>(roomFormat[i]), isDrawn[i] ? "drawn" : "NOT drawn");
        reads += one;
    }
    std::string others;
    for (uint32_t i = 0; i < nAtlasOther; ++i) {
        char one[48];
        std::snprintf(one, sizeof(one), "%s%p", i ? ", " : "", atlasOther[i]);
        others += one;
    }
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(s.gamePso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    logf(
        "d3d12 multiview: post: not the scene colour's composite: pipeline %p (vs %016llx ps %016llx), %s; it %s the "
        "scene colour %p%s; room reads (%u, %u with focus passes drawn this frame or last): %s; atlas-size reads "
        "outside the rooms %u%s%s%s (the memory guard: %llu room(s) left out so far): kept single, its focus views "
        "without it",
        static_cast<const void*>(s.gamePso), static_cast<unsigned long long>(h.first),
        static_cast<unsigned long long>(h.second), no, writesScene ? "writes" : "doesn't write",
        static_cast<void*>(scene), readsFlags ? ", reads a flags room" : "", nRoomRead, drawn,
        reads.empty() ? "none" : reads.c_str(), t.atlasOther, others.empty() ? "" : " (", others.c_str(),
        others.empty() ? "" : ")", static_cast<unsigned long long>(vramRefused.load()));
}

// Focus textures: the set refused for the pass the list is at (`why`: static text): every focus view in slice 1 at its
// capped size from the next frame, this frame's focus image held. Its pipeline's hashes said once per pipeline.
// A room's view as the refusal and the remade-view lines name it: its binding (UINT32_MAX: not named), the view as the
// game made it, the room as it is.
void comp_view_text(const ViewRec& rec, const Room& room, uint32_t binding, std::string& out) {
    char b[400];
    const D3D12_SHADER_RESOURCE_VIEW_DESC& v = rec.srv;
    const bool d2 = rec.hasDesc && v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D,
               a2 = rec.hasDesc && v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    const UINT most = d2 ? v.Texture2D.MostDetailedMip : a2 ? v.Texture2DArray.MostDetailedMip : 0;
    const UINT levels = d2 ? v.Texture2D.MipLevels : a2 ? v.Texture2DArray.MipLevels : 1;
    const UINT first = a2 ? v.Texture2DArray.FirstArraySlice : 0, size = a2 ? v.Texture2DArray.ArraySize : 1;
    char reg[48] = "an unnamed register";
    if (binding != UINT32_MAX) std::snprintf(reg, sizeof(reg), "t%u space %u", binding & 0xffff, binding >> 16);
    std::snprintf(b, sizeof(b),
                  "binding %s: view dimension %d, format %d, first mip %u, mips %d, slices %u+%u, desc %s; room %p "
                  "format %d, mips %u, samples %u",
                  reg, rec.hasDesc ? static_cast<int>(v.ViewDimension) : -1,
                  rec.hasDesc ? static_cast<int>(v.Format) : -1, most,
                  levels == UINT(-1) ? -1 : static_cast<int>(levels), first, size, rec.hasDesc ? "yes" : "no (default)",
                  static_cast<void*>(rec.resource), static_cast<int>(room.format), room.mips, room.samples);
    out = b;
}
void comp_refuse_pass(const ListState& s, const char* why, const char* detail) {
    comp_refuse(why, s.comp.get());
    post.transient[kTrComp].fetch_add(1, std::memory_order_relaxed);
    static std::mutex refusedSaidLock;
    static SeenOnce<const void*, 64> refusedSaid;
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(refusedSaidLock);
        first = refusedSaid.first(s.gamePso);
    }
    if (!first) return;
    const std::pair<uint64_t, uint64_t> h = pso_hashes(s.gamePso);
    logf("d3d12 multiview: focus textures: refused by pipeline %p (vs %016llx ps %016llx), set %llu: %s%s%s%s",
         static_cast<const void*>(s.gamePso), static_cast<unsigned long long>(h.first),
         static_cast<unsigned long long>(h.second), static_cast<unsigned long long>(s.compEpoch), why,
         detail ? " (" : "", detail ? detail : "", detail ? ")" : "");
}
const char* comp_guard_why(const ListState& s, const std::vector<CompReplaced>& replaced, uint32_t tw, uint32_t th) {
    const std::shared_ptr<const CompGuard> guard = comp_guard(s.gamePso);
    if (!guard) return "the guard: its pixel shader wasn't kept (made before the key, or it has vertex input)";
    const dxil::FinalPassReads& r = guard->reads;
    if (!r.why.empty()) return "the guard: its pixel shader couldn't be read";
    if (r.readsPosition) return "the guard: its pixel shader uses SV_Position other than as a load's own pixel";
    if (r.unknown) return "the guard: its pixel shader reads a texture whose binding can't be named";
    for (const CompReplaced& x : replaced) {
        if (x.mip0 && !r.at_pixel_only(x.binding))
            return "the guard: a binding we replace is a view of several mips read other than by a same-pixel load "
                   "of mip 0 (the focus texture has one mip)";
        if (r.at_uv_only(x.binding)) continue;
        if (!r.at_pixel_only(x.binding))
            return "the guard: a binding we replace is read other than at TEXCOORD as interpolated or at the pixel "
                   "(arithmetic, an offset, another coordinate, its size)";
        if (x.w != tw || x.h != th)
            return "the guard: a binding we replace is loaded at the pixel from a texture of another size than the "
                   "target";
    }
    for (const uint32_t b : r.pixel)
        if (std::none_of(replaced.begin(), replaced.end(), [&](const CompReplaced& x) { return x.binding == b; }))
            return "the guard: a texture we don't replace is loaded at the pixel (its content laid out for the atlas)";
    return nullptr;
}

// [experiment] mv12_aa_trace (off by default): a pass kept single that reads three or more textures through its tables
// and writes a texture of the eye's or the atlas's size (a game's own upscaler or AA run as passes: its FSR), said once
// per pipeline with each binding: the resource, room or not, the room it was traced to, its size and format, and
// whether it is the final pass's input. What the core would need to find the colour, depth and vectors such a pass
// reads by structure.
void aa_trace_pass(const ListState& s, const RootShape& shape, const UINT64* tables, bool dispatch,
                   const UINT (&groups)[3], const Geometry& g, const char* why) {
    static std::mutex saidLock;
    static SeenOnce<const void*, 64> traced;
    static std::atomic<int> lines{0};
    if (!opts.aaTrace || lines.load(std::memory_order_relaxed) >= 48) return;
    std::string reads, writes;
    uint32_t nReads = 0;
    bool eyeSizeOut = false;
    const void* finalIn = post.finalInput.load(std::memory_order_relaxed);
    auto sized = [&](uint64_t w, uint32_t h) { return h == g.eyeH && (w == g.eyeW || w == 2ull * g.eyeW); };
    auto describe = [&](const ViewRec& rec, uint32_t reg, uint32_t space, bool named, uint32_t param, uint32_t k) {
        char b[260];
        Room room{};
        const bool isRoom = room_of(rec.resource, &room);
        Lineage from{};
        if (!isRoom) {
            AcquireSRWLockShared(&lineageLock);
            if (const auto it = lineage.find(rec.resource); it != lineage.end()) from = it->second;
            ReleaseSRWLockShared(&lineageLock);
        }
        char where[80];
        if (named)
            std::snprintf(where, sizeof(where), "%c%u space %u", rec.kind == 2 ? 'u' : 't', reg, space);
        else
            std::snprintf(where, sizeof(where), "param %u slot %u", param, k);
        std::snprintf(b, sizeof(b), " [%s: %p %ux%u fmt %d view fmt %d, %s%s]", where, static_cast<void*>(rec.resource),
                      rec.w, rec.h, static_cast<int>(rec.format),
                      rec.hasDesc ? static_cast<int>(rec.kind == 2 ? rec.uav.Format : rec.srv.Format) : -1,
                      isRoom      ? "a room"
                      : from.room ? (from.how == 2 ? "copied from a room" : "made from a room by a pass")
                                  : "not a room",
                      rec.resource == finalIn ? ", the final pass's input" : "");
        return std::string(b);
    };
    for (UINT i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& ts = shape.params[i];
        if (!ts.table || ts.sampler || !tables[i] || ts.unbounded) continue;
        UINT base = 0;
        const std::shared_ptr<HeapRec> heap = heap_at_gpu(tables[i], base);
        if (!heap) continue;
        for (uint32_t k = 0; k < ts.count; ++k) {
            if (!(ts.used >> k & 1) || base + k >= heap->count) continue;
            ViewRec rec;
            if (!rec_of(heap->ids[base + k].load(std::memory_order_relaxed), rec) || !rec.resource ||
                rec.dim != D3D12_RESOURCE_DIMENSION_TEXTURE2D || (rec.kind != 1 && rec.kind != 2))
                continue;
            uint32_t reg = 0, space = 0;
            bool named = false;
            for (const TableShape::SrvRange& r : rec.kind == 2 ? ts.uavRanges : ts.srvRanges)
                if (k >= r.offset && (r.count == UINT_MAX || k - r.offset < r.count)) {
                    reg = r.base + (k - r.offset), space = r.space, named = true;
                    break;
                }
            if (rec.kind == 1) {
                ++nReads;
                reads += describe(rec, reg, space, named, i, k);
            } else {
                eyeSizeOut |= sized(rec.w, rec.h);
                writes += describe(rec, reg, space, named, i, k);
            }
        }
    }
    if (!dispatch && s.rtFirst) {
        const D3D12_RESOURCE_DESC d = real_desc(s.rtFirst);
        eyeSizeOut |= sized(d.Width, d.Height);
        char b[120];
        std::snprintf(b, sizeof(b), " [render target: %p %llux%u fmt %d]", static_cast<void*>(s.rtFirst),
                      static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format));
        writes += b;
    }
    if (nReads < 3 || !eyeSizeOut) return;
    {
        std::lock_guard<std::mutex> lock(saidLock);
        if (!traced.first(s.gamePso)) return;
    }
    lines.fetch_add(1, std::memory_order_relaxed);
    if (dispatch) aa_trace_named(s.gamePso);  // (its shader saved and its arguments said after its dispatch)
    const std::pair<uint64_t, uint64_t> h = pso_hashes(s.gamePso);
    logf(
        "d3d12 multiview: focus aa: trace: %s %p (vs/cs %016llx ps %016llx) %ux%ux%u kept single (%s); reads %u:%s; "
        "writes:%s",
        dispatch ? "dispatch" : "draw", static_cast<void*>(s.gamePso), static_cast<unsigned long long>(h.first),
        static_cast<unsigned long long>(h.second), groups[0], groups[1], groups[2], why, nReads, reads.c_str(),
        writes.c_str());
}

}  // namespace impl
}  // namespace simqvfr::mv12
