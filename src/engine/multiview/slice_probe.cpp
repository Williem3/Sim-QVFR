// The slice probe: our doubled UAV dispatch checked against slice 0 on sample frames.
#include "engine/multiview/slice_probe.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/screen_masks.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- the slice probe: on sample frames, our doubled UAV dispatch checked against slice 0 ----
//
// The doubled passes reach slice 1 through Texture2DArray views of first slice 1 where the game's shaders declare a
// Texture2D / RWTexture2D (proven on WARP and NVIDIA only). On a sample frame, around one doubled dispatch: slice 0's
// focus-view area copied before and after ours (it must not change) and slice 1's after (it should differ from slice
// 0's), compared by a compute of ours, read back once the list has run. Slice 0 changed: stage 1 off for the session.

bool probe_wanted(const PostPlan& plan) {
    if (!plan.output || plan.outputMip || post_blocked() || !device) return false;
    std::lock_guard<std::mutex> lock(post.lock);
    return !post.probe && frames.load(std::memory_order_relaxed) >= post.nextProbe.load(std::memory_order_relaxed);
}

void probe_before(List* l, ListState& s, const PostPlan& plan, std::shared_ptr<Probe>& probe) {
    probe.reset();
    if (s.comp) return comp_skip(kCompSkipDiag);
    Room room{};
    Geometry g;
    if (!probe_wanted(plan) || !room_of(plan.output, &room) || room.samples != 1 || !geometry_now(g) || !probe_setup())
        return;
    const uint32_t w = std::min(2 * g.focusW, 2 * g.eyeW), h = std::min(g.focusH, g.eyeH);
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           w,
                           h,
                           1,
                           1,
                           room.format,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_NONE};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    device->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    if (!total || rowBytes < 4) return;
    auto made = std::make_shared<Probe>();
    made->output = plan.output;
    made->format = room.format;
    made->w = w;
    made->h = h;
    made->words = static_cast<uint32_t>(rowBytes / 4);
    made->frame = frames.load();
    if (!opts.executeHook) {  // (no submission seen: read kRingFrames frames on)
        made->value.store(made->frame + 1);
        made->queue.store(0);
    }
    {
        std::lock_guard<std::mutex> lock(post.lock);
        ProbeKit& k = post.kit;
        if (k.bytes != total) {
            Own own;
            const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK},
                up{D3D12_HEAP_TYPE_UPLOAD};
            D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                   0,
                                   total,
                                   1,
                                   1,
                                   1,
                                   DXGI_FORMAT_UNKNOWN,
                                   {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   D3D12_RESOURCE_FLAG_NONE};
            ProbeKit fresh;
            bool ok = vram_room_for(device.Get(), 4 * alloc_bytes(device.Get(), bd), kVramProbe) &&
                      SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                IID_PPV_ARGS(&fresh.before))) &&
                      SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                IID_PPV_ARGS(&fresh.after))) &&
                      SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                IID_PPV_ARGS(&fresh.slice1)));
            bd.Width = 256;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ok = ok && SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                 IID_PPV_ARGS(&fresh.result)));
            bd.Flags = D3D12_RESOURCE_FLAG_NONE;
            ok = ok && SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd,
                                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                 IID_PPV_ARGS(&fresh.readback)));
            fresh.zero = k.zero;
            if (ok && !fresh.zero) {
                void* z = nullptr;
                ok = SUCCEEDED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd,
                                                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                               IID_PPV_ARGS(&fresh.zero))) &&
                     SUCCEEDED(fresh.zero->Map(0, nullptr, &z));
                if (ok) std::memset(z, 0, 256);
            }
            if (!ok) {
                if (say(kSayProbe, 2)) log_line("d3d12 multiview: post: slice probe: our buffers refused (no probe)");
                post.nextProbe.store(frames.load() + kProbeEvery);
                return;
            }
            fresh.bytes = total;
            for (ComPtr<ID3D12Resource>* old :
                 {std::addressof(k.before), std::addressof(k.after), std::addressof(k.slice1), std::addressof(k.result),
                  std::addressof(k.readback)})
                if (*old) bury(std::move(*old));  // (ComPtr's & is its own)
            k = std::move(fresh);
        }
        // (probe_after's copies, slice 0's and slice 1's, checked here too: a probe once begun is always read)
        const D3D12_BOX whole{0, 0, 0, w, h, 1};
        bool fine = true;
        for (const UINT sub : {subresource(0, 0, 0, room.mips, 2), subresource(0, 1, 0, room.mips, 2)}) {
            D3D12_TEXTURE_COPY_LOCATION into{k.before.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                from{plan.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            into.PlacedFootprint = fp;
            from.SubresourceIndex = sub;
            D3D12_RESOURCE_BARRIER t{};
            t.Transition = {plan.output, sub, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            fine = fine && safe_barriers(kSiteProbe, &t, 1) && safe_copy(kSiteProbe, into, 0, 0, 0, from, &whole);
        }
        if (!fine) {
            post.nextProbe.store(frames.load() + kProbeEvery);
            return;
        }
        post.probe = made;
    }
    // Slice 0's focus-view area as the game's dispatch left it (the output in the UAV state it was written in).
    const UINT sub0 = subresource(0, 0, 0, room.mips, 2);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {plan.output, sub0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    Own own;
    barrierOriginal(l, 1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{post.kit.before.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
        src{plan.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.PlacedFootprint = fp;
    src.SubresourceIndex = sub0;
    const D3D12_BOX box{0, 0, 0, w, h, 1};
    copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    barrierOriginal(l, 1, &b);
    s.probes.push_back(made);
    probe = made;
}

void probe_after(List* l, ListState& s, const PostPlan& plan, std::shared_ptr<Probe>& probe) {
    Room room{};
    if (!room_of(plan.output, &room)) return;
    const UINT sub0 = subresource(0, 0, 0, room.mips, 2), sub1 = subresource(0, 1, 0, room.mips, 2);
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           probe->w,
                           probe->h,
                           1,
                           1,
                           room.format,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_NONE};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    device->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
    ProbeKit& k = post.kit;  // (one probe in flight: its kit isn't replaced until it is read)
    D3D12_RESOURCE_BARRIER b[6] = {};
    b[0].Transition = {plan.output, sub0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[1].Transition = {plan.output, sub1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    Own own;
    barrierOriginal(l, 2, b);
    const D3D12_BOX box{0, 0, 0, probe->w, probe->h, 1};
    ID3D12Resource* into[2] = {k.after.Get(), k.slice1.Get()};
    const UINT from[2] = {sub0, sub1};
    for (int i = 0; i < 2; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dst{into[i], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            src{plan.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.PlacedFootprint = fp;
        src.SubresourceIndex = from[i];
        copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
    }
    for (int i = 0; i < 2; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b[2].Transition = {k.before.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    b[3].Transition = {k.after.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    b[4].Transition = {k.slice1.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    barrierOriginal(l, 5, b);
    l->CopyBufferRegion(k.result.Get(), 0, k.zero.Get(), 0, 256);
    b[5].Transition = {k.result.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    barrierOriginal(l, 1, &b[5]);
    psoOriginal(l, post.probePso.Get());
    computeRootSigOriginal(l, post.probeRoot.Get());
    computeSrvOriginal(l, 0, k.before->GetGPUVirtualAddress());
    computeSrvOriginal(l, 1, k.after->GetGPUVirtualAddress());
    computeSrvOriginal(l, 2, k.slice1->GetGPUVirtualAddress());
    computeUavOriginal(l, 3, k.result->GetGPUVirtualAddress());
    const UINT c[4] = {probe->words, fp.Footprint.RowPitch, probe->h, 0};
    computeConstsOriginal(l, 4, 4, c, 0);
    dispatchOriginal(l, probe->h, 1, 1);
    D3D12_RESOURCE_BARRIER e[4] = {};
    e[0].Transition = {k.result.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    e[1].Transition = {k.before.Get(), 0, read, D3D12_RESOURCE_STATE_COPY_DEST};
    e[2].Transition = {k.after.Get(), 0, read, D3D12_RESOURCE_STATE_COPY_DEST};
    e[3].Transition = {k.slice1.Get(), 0, read, D3D12_RESOURCE_STATE_COPY_DEST};
    barrierOriginal(l, 4, e);
    l->CopyBufferRegion(k.readback.Get(), 0, k.result.Get(), 0, 8);
    std::swap(e[0].Transition.StateBefore, e[0].Transition.StateAfter);
    e[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    e[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    barrierOriginal(l, 1, e);
    restore_compute(l, s);
}

// A probe whose list was reset unsubmitted: never read (the next sample frame takes another).
void drop_probe(const std::shared_ptr<Probe>& p) {
    bool check = false;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        if (post.probe == p) post.probe.reset();
        if (post.check == p) post.check.reset(), check = true;
    }
    if (!check) return;
    post.checkDue.store(true);  // (the next one recorded at once)
    if (say(kSayCheckDrop, 16))
        logf(
            "d3d12 multiview: check: the readback recorded at frame %llu dropped: the list it was recorded on was "
            "reset without being submitted; the next one recorded",
            static_cast<unsigned long long>(p->frame));
}

// Each frame: a probe whose list has run, read and judged.
void probe_frame() {
    std::shared_ptr<Probe> p;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        p = post.probe;
    }
    if (!p) return;
    const int q = p->queue.load(std::memory_order_acquire);
    if (q < 0 || q >= static_cast<int>(DescriptorRing::kQueues)) return;
    uint64_t done[DescriptorRing::kQueues];
    completed_values(done);
    if (done[q] < p->value.load(std::memory_order_acquire)) return;
    uint32_t counts2[2] = {};
    {
        std::lock_guard<std::mutex> lock(post.lock);
        void* m = nullptr;
        const D3D12_RANGE r{0, 8};
        if (post.kit.readback && SUCCEEDED(post.kit.readback->Map(0, &r, &m))) {
            std::memcpy(counts2, m, 8);
            const D3D12_RANGE none{0, 0};
            post.kit.readback->Unmap(0, &none);
        }
        post.probe.reset();
        post.nextProbe.store(frames.load() + kProbeEvery);
    }
    const uint64_t words = static_cast<uint64_t>(p->words) * p->h;
    post.lastChanged.store(counts2[0]);
    post.lastDiffers.store(counts2[1]);
    const uint32_t n = post.probesDone.fetch_add(1) + 1;
    bump(kSliceProbes);
    if (counts2[0]) {
        bump(kSliceProbeFails);
        post.block.store(2);
        logf(
            "d3d12 multiview: post: slice probe %u on %p (fmt %d, %ux%u): our doubled dispatch changed %u of %llu "
            "words of slice 0 -> CHECK (its slice-1 views reach slice 0 on this GPU): stage 1 off for the session, "
            "the focus image held",
            n, static_cast<void*>(p->output), static_cast<int>(p->format), p->w, p->h, counts2[0],
            static_cast<unsigned long long>(words));
        return;
    }
    if (!counts2[1]) post.probesInconclusive.fetch_add(1);
    if (n <= 4 || !counts2[1])
        logf(
            "d3d12 multiview: post: slice probe %u on %p (fmt %d, %ux%u): slice 0 unchanged by our dispatch (0 of "
            "%llu words), slice 1 differs from it in %u -> %s",
            n, static_cast<void*>(p->output), static_cast<int>(p->format), p->w, p->h,
            static_cast<unsigned long long>(words), counts2[1],
            counts2[1] ? "PASS" : "PASS for slice 0, slice 1 not told apart (a uniform image?)");
}
ID3D12Resource* lineage_read(ID3D12Resource* output, ID3D12Resource* const* read, uint32_t n, bool draw) {
    Room out{};
    if (!output || !room_of(output, &out) || (draw && out.mips != 1)) return nullptr;
    ID3D12Resource* best = nullptr;
    int bestScore = 0;
    for (uint32_t i = 0; i < n; ++i) {
        Room in{};
        if (read[i] == output || !room_of(read[i], &in) || !copy_compatible(in.format, out.format)) continue;
        const int score = (in.format == out.format ? 100 : 0) + colour_rank(in.format) + 1;
        if (score > bestScore) bestScore = score, best = read[i];
    }
    return best;
}
void msaa_resolve_seen(const ListState& s, ID3D12Resource* ms, ID3D12Resource* out, const UINT (&groups)[3]) {
    const unsigned long long cs = cs_hash(s.gamePso);
    msaaResolveCs.store(cs, std::memory_order_relaxed);
    bump(kGameMsaaResolves);
    static std::mutex saidLock;
    static SeenOnce<unsigned long long, 16> resolvesSaid;
    {
        std::lock_guard<std::mutex> lock(saidLock);
        if (!resolvesSaid.first(cs)) return;
    }
    Room room{};
    room_of(ms, &room);
    const D3D12_RESOURCE_DESC od = real_desc(out);
    uint32_t n[3] = {};
    threads_of(s.gamePso, n);
    logf(
        "d3d12 multiview: post: the game's MSAA resolve: pipeline %p (cs %016llx, %ux%ux%u threads), groups %ux%ux%u, "
        "reads room %p (fmt %d, %u samples), writes %p (%llux%u fmt %d, not a room); its bindings: %s",
        static_cast<void*>(s.gamePso), cs, n[0], n[1], n[2], groups[0], groups[1], groups[2], static_cast<void*>(ms),
        static_cast<int>(room.format), room.samples, static_cast<void*>(out), static_cast<unsigned long long>(od.Width),
        od.Height, static_cast<int>(od.Format), ao_binds(s, nullptr, true).text.c_str());
}

}  // namespace impl
}  // namespace simqvfr::mv12
