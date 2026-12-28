// The spray ghost's probe: its shots and depth copies.
#include "engine/multiview/ghost_probe.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/display_tail.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- the spray ghost's probe (ace_multiview_ghost_probe; recon: ace/multiview-spray-ghost) ----
//
// Every 60 frames a window of 4 frames: GPU copies (the left eye's central half) of the flags right after a flags pass
// and at their reader (the composite), of the scene depth where each pass that writes it ends and again at that
// reader, of the depth fade at the reader, of the AA's depth where the AA takes it, and at the packing pass of ACE's
// eye velocity and the pass's projection rows. Each copy is tagged with ACE's frame on the GPU (ghost::shot_frame: the
// marker room's whole clears numbered in submission order) and compared 8 frames after the window closes, on a thread
// of its own, only a frame's truth against the same frame's reader (ghost::pair_by_frame). Into readback buffers of
// ours (no Map on the render thread). Exact states only: a state this list's barriers set, or the one D3D12 asks of a
// bound target at a draw; anything else isn't copied and says why. Nothing of ours inside a render pass.
const char* const kShotNames[kShots] = {"the flags at their last draw",
                                        "the flags at their reader",
                                        "the depth fade",
                                        "the scene depth",
                                        "the scene depth at the reader",
                                        "the AA's depth",
                                        "ACE's eye velocity",
                                        "the packing pass's rows"};
int ghostState = 0;    // 0 idle, 1 open (copies taken), 2 closed (its lists submitted, read later), 3 on the worker
std::atomic<bool> ghostTaking{false};  // state 1 (the hooks' quick look)
uint64_t ghostClosedAt = 0, ghostNext = 0, ghostRecord = 0;
uint64_t ghostAceBase = 0, ghostSubmits = 0;  // (ghostLock) marker clears submitted so far; lists submitted
const void* ghostQueue = nullptr;             // (ghostLock) the queue the marker's lists are submitted on
bool ghostDepthTried = false;
ID3D12Resource* ghostSceneRoom = nullptr;  // (ghostLock) the scene depth room last copied
GhostPhaseStats ghostStats[ghost::kPhases];  // (ghostLock) this phase's windows, read at its end

uint32_t ghost_bpp(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT:
        case DXGI_FORMAT_A8_UNORM:
            return 1;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R8G8_UNORM:
            return 2;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return 4;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_TYPELESS:
            return 8;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return 16;
        default:
            return 0;
    }
}
// The slot of kind `k` for this list's recording at its marker count: the one taken already (`again`: copied again over
// it, as a later pass of the same frame overwrites; else null: the first stays), or a new one; null when full. (ghostLock)
GhostShot* ghost_slot(int k, List* l, const ListState& s, bool again) {
    GhostWindow& g = ghostWin;
    for (int i = 0; i < g.n[k]; ++i) {
        GhostShot& sh = g.shot[k][i];
        if (sh.list == l && sh.gen == s.recordGen && sh.marker == s.ghostMarkers) return again ? &sh : nullptr;
    }
    if (g.n[k] >= kGhostSlots) {
        g.why[k] = "the window's slots were full";
        return nullptr;
    }
    GhostShot& sh = g.shot[k][g.n[k]++];
    sh.taken = false, sh.src = nullptr, sh.list = l, sh.gen = s.recordGen, sh.marker = s.ghostMarkers;
    sh.ourFrame = frames.load(std::memory_order_relaxed) + 1, sh.frame = 0, sh.submit = 0, sh.rows = 0;
    return &sh;
}
// Our readback buffer of at least `bytes` for the shot. (ghostLock)
bool ghost_rb(GhostShot& sh, uint64_t bytes, const char*& why) {
    if (sh.rb && sh.bytes >= bytes) return true;
    if (!device) return why = "no device yet", false;
    const D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> made;
    Own own;
    if (FAILED(device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&made))))
        return why = "our readback buffer not made", false;
    bury(std::move(sh.rb));  // (a list recorded before may still copy into it)
    sh.rb = made, sh.bytes = bytes;
    return true;
}
// The region of `src`'s subresource `sub` (a texture that isn't a depth or multisampled one), in state `st`, into the
// shot's readback buffer. (ghostLock)
bool ghost_shot(List* l, ID3D12Resource* src, UINT sub, D3D12_RESOURCE_STATES st, GhostShot& sh, const char*& why) {
    const GhostWindow& g = ghostWin;
    sh.src = src;
    const D3D12_RESOURCE_DESC d = real_desc(src);
    const uint32_t bpp = ghost_bpp(d.Format);
    if (!bpp) return why = "a format the probe doesn't read", false;
    if (d.SampleDesc.Count != 1) return why = "multisampled", false;
    if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) return why = "a depth texture (copied only whole)", false;
    if (d.Width <= g.x0 || d.Height <= g.y0) return why = "smaller than the eye's region", false;
    const UINT w = std::min<UINT>(g.w, static_cast<UINT>(d.Width) - g.x0), h = std::min<UINT>(g.h, d.Height - g.y0);
    const UINT pitch = (w * bpp + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    if (!ghost_rb(sh, static_cast<uint64_t>(pitch) * h, why)) return false;
    D3D12_TEXTURE_COPY_LOCATION dst{sh.rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
        from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.PlacedFootprint = {0, {d.Format, w, h, 1, pitch}};
    from.SubresourceIndex = sub;
    const D3D12_BOX box{g.x0, g.y0, 0, g.x0 + w, g.y0 + h, 1};
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {src, sub, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
    const bool move = st != D3D12_RESOURCE_STATE_COPY_SOURCE;
    if ((move && !safe_barriers(kSiteProbe, &b, 1)) || !safe_copy(kSiteProbe, dst, 0, 0, 0, from, &box))
        return why = "refused by the copy's validation", false;
    {
        Own own;
        if (move) barrierOriginal(l, 1, &b);
        copyRegionOriginal(l, &dst, 0, 0, 0, &from, &box);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        if (move) barrierOriginal(l, 1, &b);
    }
    sh.w = w, sh.h = h, sh.bpp = bpp, sh.pitch = pitch, sh.format = d.Format;
    ghost_tagged(sh);
    return true;
}

// ---- the probe's depth copies: slice 0 of a depth (a room or not), single-sample or multisampled ----

bool ghost_depth_setup() {  // (ghostLock)
    if (ghostDepthPso[0] && ghostDepthPso[1]) return true;
    if (ghostDepthTried || !device) return false;
    ghostDepthTried = true;
    Own own;
    ComPtr<ID3DBlob> code[2], errors, blob;
    for (int ms = 0; ms < 2; ++ms) {
        const D3D_SHADER_MACRO defs[] = {{"GHOST_MS", ms ? "1" : "0"}, {nullptr, nullptr}};
        if (FAILED(D3DCompile(ghost::kDepthCs, sizeof(ghost::kDepthCs) - 1, "mv12_ghost_depth", defs, nullptr, "main",
                              "cs_5_0", 0, 0, &code[ms], &errors))) {
            log_line("d3d12 multiview: ghost probe: our depth copy's shader didn't compile: no compute depth copies");
            return false;
        }
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 4};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {2, ranges};
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                            IID_PPV_ARGS(&ghostDepthRoot))))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = ghostDepthRoot.Get();
    for (int ms = 0; ms < 2; ++ms) {
        pd.CS = {code[ms]->GetBufferPointer(), code[ms]->GetBufferSize()};
        if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&ghostDepthPso[ms])))) return false;
    }
    return true;
}
// An R32F texture of ours, made (again) at `w` x `h` with `flags`, in `rest`. (ghostLock)
bool ghost_tex(ComPtr<ID3D12Resource>& t, UINT64 w, UINT h, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES rest) {
    if (t) {
        const D3D12_RESOURCE_DESC d = t->GetDesc();
        if (d.Width == w && d.Height == h) return true;
    }
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0,    w, h, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,       flags};
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> made;
    Own own;
    if (!device || !vram_room_for(device.Get(), alloc_bytes(device.Get(), d), kVramProbe) ||
        FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, rest, nullptr, IID_PPV_ARGS(&made))))
        return false;
    bury(std::move(t));  // (lists recorded before may still use it)
    t = made;
    return true;
}
// The visible heap this list has set, with a tail of ours (our depth compute's two descriptors), or null.
std::shared_ptr<HeapRec> ghost_heap(const ListState& s) {
    std::shared_ptr<HeapRec> heap;
    AcquireSRWLockShared(&descRecordLock);
    for (const auto& h : recHeaps)
        for (UINT i = 0; i < s.heapN; ++i)
            if (h->visible && h->tail && h->heap == s.heaps[i]) heap = h;
    ReleaseSRWLockShared(&descRecordLock);
    return heap;
}
std::atomic<int> ghostDepthRoutesSaid{0};
// Slice 0 of depth `r` (a room or the AA's own), in state `st` (exact), over the region, into the shot: copied whole
// then its region (single-sample 32-bit float), or sample 0 by our compute (ghost::depth_route). (ghostLock)
bool ghost_depth_shot(List* l, ListState& s, ID3D12Resource* r, D3D12_RESOURCE_STATES st, GhostShot& sh,
                      const char*& why) {
    const GhostWindow& g = ghostWin;
    sh.src = r;
    if (l->GetType() == D3D12_COMMAND_LIST_TYPE_COPY) return why = "on a copy list", false;
    const D3D12_RESOURCE_DESC rd = real_desc(r);
    DXGI_FORMAT srvFormat{};
    const ghost::DepthRoute route = ghost::depth_route(rd.SampleDesc.Count, rd.Format, srvFormat, why);
    if (route == ghost::kDepthRefused) return false;
    if (rd.Width <= g.x0 || rd.Height <= g.y0) return why = "smaller than the eye's region", false;
    const UINT w = std::min<UINT>(g.w, static_cast<UINT>(rd.Width) - g.x0), h = std::min<UINT>(g.h, rd.Height - g.y0);
    const UINT pitch = (w * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    if (!ghost_rb(sh, static_cast<uint64_t>(pitch) * h, why)) return false;
    D3D12_TEXTURE_COPY_LOCATION into{sh.rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    into.PlacedFootprint = {0, {DXGI_FORMAT_R32_FLOAT, w, h, 1, pitch}};
    if (ghostDepthRoutesSaid.fetch_add(1) < 4)
        logf(
            "d3d12 multiview: ghost probe: depth %p (%llux%u fmt %d, %u sample(s)): slice 0 %s, the eye's central "
            "half into our readback",
            static_cast<void*>(r), static_cast<unsigned long long>(rd.Width), rd.Height, static_cast<int>(rd.Format),
            rd.SampleDesc.Count,
            route == ghost::kDepthCopy ? "copied whole into our R32F texture, then its region"
                                       : "sample 0 read by our compute shader into our R32F texture");
    if (route == ghost::kDepthCopy) {
        if (!ghost_tex(ghostCopyTex, rd.Width, rd.Height, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST))
            return why = "our depth copy texture not made (the memory guard, or refused)", false;
        D3D12_RESOURCE_BARRIER to[2] = {}, mid{}, back[2] = {};
        UINT n = 0;
        if (st != D3D12_RESOURCE_STATE_COPY_SOURCE) to[n++].Transition = {r, 0, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
        for (UINT i = 0; i < n; ++i)
            back[i] = to[i], std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
        mid.Transition = {ghostCopyTex.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        D3D12_RESOURCE_BARRIER rest = mid;
        std::swap(rest.Transition.StateBefore, rest.Transition.StateAfter);
        D3D12_TEXTURE_COPY_LOCATION whole{ghostCopyTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            from{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            ours{ghostCopyTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        const D3D12_BOX box{g.x0, g.y0, 0, g.x0 + w, g.y0 + h, 1};
        if (!safe_barriers(kSiteProbe, to, n) || !safe_copy(kSiteProbe, whole, 0, 0, 0, from, nullptr) ||
            !safe_copy(kSiteProbe, into, 0, 0, 0, ours, &box))
            return why = "refused by the copy's validation", false;
        Own own;
        if (n) barrierOriginal(l, n, to);
        copyRegionOriginal(l, &whole, 0, 0, 0, &from, nullptr);  // (a depth texture: whole)
        barrierOriginal(l, 1, &mid);
        copyRegionOriginal(l, &into, 0, 0, 0, &ours, &box);
        barrierOriginal(l, 1, &rest);
        if (n) barrierOriginal(l, n, back);
    } else {
        if (!ghost_depth_setup()) return why = "our depth copy's pipelines aren't there", false;
        const std::shared_ptr<HeapRec> heap = ghost_heap(s);
        if (!heap) return why = "no heap with a tail of ours set on this list", false;
        if (!ghost_tex(ghostDepthTex, w, h, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COPY_SOURCE))
            return why = "our depth texture not made (the memory guard, or refused)", false;
        const bool ms = rd.SampleDesc.Count > 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC dv{};
        dv.Format = srvFormat;
        dv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (ms) {
            dv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
            dv.Texture2DMSArray = {0, 1};
        } else {
            dv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            dv.Texture2DArray = {0, 1, 0, 1, 0, 0.0f};
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC du{};
        du.Format = DXGI_FORMAT_R32_FLOAT;
        du.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        if (!safe_srv(kSiteProbe, r, &dv) || !safe_uav(kSiteProbe, ghostDepthTex.Get(), &du))
            return why = "safe validation refused our depth copy's views", false;
        // (readable by a compute shader: a read state gets the shader read added, a write state is moved to it)
        const D3D12_RESOURCE_STATES reads = D3D12_RESOURCE_STATE_GENERIC_READ | D3D12_RESOURCE_STATE_DEPTH_READ;
        const bool readOnly = st != D3D12_RESOURCE_STATE_COMMON && !(st & ~reads);
        D3D12_RESOURCE_BARRIER to[2] = {}, mid{}, back[2] = {};
        UINT n = 0;
        if (!(st & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
            to[n++].Transition = {r, 0, st,
                                  readOnly ? st | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                           : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        to[n++].Transition = {ghostDepthTex.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        for (UINT i = 0; i < n; ++i)
            back[i] = to[i], std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
        mid.Transition = back[n - 1].Transition;  // (ours: UNORDERED_ACCESS -> COPY_SOURCE before the copy)
        D3D12_TEXTURE_COPY_LOCATION ours{ghostDepthTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        if (!safe_barriers(kSiteProbe, to, n) || !safe_copy(kSiteProbe, into, 0, 0, 0, ours, nullptr))
            return why = "refused by the copy's validation", false;
        uint32_t at = 0;
        if (!ring_take(s, heap, 2, at)) return why = "our heap tail is full (slots in flight)", false;
        const D3D12_CPU_DESCRIPTOR_HANDLE c0{heap->cpu + static_cast<SIZE_T>(heap->count + at) * heap->step},
            c1{c0.ptr + heap->step};
        const UINT64 gpu = heap->gpu + static_cast<UINT64>(heap->count + at) * heap->step;
        const uint32_t k[4] = {g.x0, g.y0, w, h};
        Own own;
        srvOriginal(device.Get(), r, &dv, c0);
        uavOriginal(device.Get(), ghostDepthTex.Get(), nullptr, &du, c1);
        barrierOriginal(l, n, to);
        psoOriginal(l, ghostDepthPso[ms ? 1 : 0].Get());
        computeRootSigOriginal(l, ghostDepthRoot.Get());
        computeConstsOriginal(l, 0, 4, k, 0);
        computeTableOriginal(l, 1, {gpu});
        dispatchOriginal(l, (w + 7) / 8, (h + 7) / 8, 1);
        barrierOriginal(l, 1, &mid);  // (ours readable by the copy; the depth put back after it)
        copyRegionOriginal(l, &into, 0, 0, 0, &ours, nullptr);
        if (n > 1) barrierOriginal(l, n - 1, back);
        restore_compute(l, s);  // (the game's pipeline and compute bindings back)
        s.boundTwin = nullptr;
    }
    sh.w = w, sh.h = h, sh.bpp = 4, sh.pitch = pitch, sh.format = DXGI_FORMAT_R32_FLOAT;
    ghost_tagged(sh);
    return true;
}

// The frame marker: the game's whole clear of the marker room (the first flags colour room it clears whole; once an
// ACE frame), counted in its list's recording; numbered when the list is submitted (ghost_submitted).
void ghost_marker_clear(ListState& s, const void* r) {
    if (!ghostProbeOn.load(std::memory_order_relaxed) || !is_flags_room(r)) return;
    const void* m = ghostMarker.load(std::memory_order_relaxed);
    if (!m && ghostMarker.compare_exchange_strong(m, r)) {
        m = r;
        logf(
            "d3d12 multiview: ghost probe: frame marker: flags room %p's whole clear (once an ACE frame) numbers ACE's "
            "frames in the order their lists are submitted; each copy of the probe takes the frame its list's GPU "
            "order gives it",
            r);
    }
    if (m == r) ++s.ghostMarkers;
}
// The game's ExecuteCommandLists (before it runs), the probe on: each list's marker clears numbered after every one
// submitted before (in the array's order), and the window's copies in those lists given their ACE frame.
void ghost_submitted(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    struct One {
        const void* list;
        uint64_t gen;
        uint32_t markers;
    };
    std::vector<One> ones;
    ones.reserve(n);
    AcquireSRWLockShared(&listLock);
    for (UINT i = 0; i < n; ++i) {
        const auto it = lists.find(reinterpret_cast<List*>(cmds[i]));
        if (it != lists.end() && it->second)
            ones.push_back({cmds[i], it->second->recordGen, it->second->ghostMarkers});
        else
            ones.push_back({cmds[i], 0, 0});
    }
    ReleaseSRWLockShared(&listLock);
    std::lock_guard<std::mutex> lock(ghostLock);
    for (const One& o : ones) {
        if (o.markers && !ghostQueue) ghostQueue = q;
        const uint64_t base = ghostAceBase, submit = ++ghostSubmits;
        if (ghostState == 1 || ghostState == 2)
            for (int k = 0; k < kShots; ++k)
                for (int i = 0; i < ghostWin.n[k]; ++i) {
                    GhostShot& sh = ghostWin.shot[k][i];
                    if (sh.list != o.list || sh.gen != o.gen || sh.submit) continue;
                    sh.submit = submit;
                    if (ghostQueue && q != ghostQueue) {
                        ghostWin.otherQueue = q;  // (another queue's order against the marker's isn't known)
                        continue;
                    }
                    sh.frame = ghost::shot_frame(base, sh.marker);
                }
        if (!ghostQueue || q == ghostQueue) ghostAceBase += o.markers;
    }
}

}  // namespace impl
}  // namespace simqvfr::mv12
