// The display tail's textures of ours, and the setup of the post and probe pipelines.
#include "engine/multiview/display_tail.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- the display tail's textures of ours: an atlas-size LDR texture after the tonemap that isn't a room ----
//
// One texture of ours per such game texture: the atlas's size, one slice, the game's format and its render target /
// UAV flags, its focus views at their places (as slice 1 of a room holds them). The tail pass that writes the game's
// texture is made again into ours (a draw: our RTV over the focus area; a dispatch: our UAV over the focus groups);
// the passes after it read ours (a 2D view of its top mip) where they read the game's. At rest in kTailOursRest; our
// own barriers around each use. Made again with its own RTV heap when the game's texture, the atlas or the view
// format changes; let go when it leaves the tail (the pair buried).
void tail_ours_bury(TailOurs& m) {  // (tailOursLock)
    if (m.bytes) vram_unmade(kVramDisplayTail, m.bytes);
    m.bytes = 0;
    bury(std::move(m.tex));
    if (m.rtvHeap) tailHeapGrave.emplace_back(frames.load() + kGraveFrames, std::move(m.rtvHeap));
}
// Whether ours can stand in for `d` (an atlas-size 2D texture of one slice and one sample, no depth).
bool tail_ours_can(const D3D12_RESOURCE_DESC& d) {
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.DepthOrArraySize == 1 && d.SampleDesc.Count == 1 &&
           !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && !planar_format(d.Format);
}
// Ours for the game's texture `game` (its RTV in `rtvFormat` when one is asked: DXGI_FORMAT_UNKNOWN for none), made or
// made again as needed. Null with why.
ID3D12Resource* tail_ours_for(const Geometry& g, ID3D12Resource* game, DXGI_FORMAT rtvFormat,
                              D3D12_CPU_DESCRIPTOR_HANDLE* rtv, const char*& why) {
    if (!device) return why = "no device yet", nullptr;
    const D3D12_RESOURCE_DESC gd = real_desc(game);
    if (gd.Width != 2ull * g.eyeW || gd.Height != g.eyeH || !tail_ours_can(gd))
        return why = "the display tail's texture isn't one ours can stand in for", nullptr;
    const D3D12_RESOURCE_DESC d{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        0,
        gd.Width,
        gd.Height,
        1,
        1,
        gd.Format,
        {1, 0},
        D3D12_TEXTURE_LAYOUT_UNKNOWN,
        gd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)};
    std::lock_guard<std::mutex> lock(tailOursLock);
    TailOurs& m = tailOurs[game];
    const bool viewChanged = rtvFormat != DXGI_FORMAT_UNKNOWN && m.view != rtvFormat;
    if (!m.tex || m.made.Width != d.Width || m.made.Height != d.Height || m.made.Format != d.Format ||
        m.made.Flags != d.Flags || viewChanged) {
        Own own;
        ComPtr<ID3D12DescriptorHeap> rh;
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
        if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
            FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rh))))
            return why = "our RTV heap for the display tail's texture not made", nullptr;
        const uint64_t bytes = alloc_bytes(device.Get(), d);
        if (!vram_room_for(device.Get(), bytes, kVramDisplayTail))
            return why = "our texture for the display tail left out (the video memory guard)", nullptr;
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        ComPtr<ID3D12Resource> made;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kTailOursRest, nullptr,
                                                   IID_PPV_ARGS(&made)))) {
            vram_unmade(kVramDisplayTail, bytes);
            return why = "our texture for the display tail not made (CreateCommittedResource failed)", nullptr;
        }
        const DXGI_FORMAT view = rtvFormat != DXGI_FORMAT_UNKNOWN ? rtvFormat : m.view;
        if (rh && view != DXGI_FORMAT_UNKNOWN) {
            D3D12_RENDER_TARGET_VIEW_DESC v{};
            v.Format = view;
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            rtvOriginal(device.Get(), made.Get(), &v, rh->GetCPUDescriptorHandleForHeapStart());
        }
        tail_ours_bury(m);
        m.tex = made;
        m.rtvHeap = rh;
        m.made = d;
        m.view = view;
        m.bytes = bytes;
        if (say(kSayTail, 96))
            logf(
                "d3d12 multiview: post: chain off: display tail texture %p %llux%u fmt %d flags 0x%x isn't a room: our "
                "texture %p made for its focus views (at their places in the atlas)",
                static_cast<void*>(game), static_cast<unsigned long long>(gd.Width), gd.Height,
                static_cast<int>(gd.Format), static_cast<unsigned>(gd.Flags), static_cast<void*>(made.Get()));
    }
    if (rtv) {
        if (!m.rtvHeap || m.view == DXGI_FORMAT_UNKNOWN) return why = "our texture has no render target view", nullptr;
        *rtv = m.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    return m.tex.Get();
}
// Whether `r` is one of ours (its state is kTailOursRest outside our own passes).
bool tail_ours_is(const void* r) {
    std::lock_guard<std::mutex> lock(tailOursLock);
    for (const auto& [game, m] : tailOurs)
        if (m.tex.Get() == r) return true;
    return false;
}
// The game's textures still in the tail keep theirs; the others are let go; graves past their frames released.
void tail_ours_keep(const std::vector<const void*>& keep) {
    std::lock_guard<std::mutex> lock(tailOursLock);
    for (auto it = tailOurs.begin(); it != tailOurs.end();)
        if (std::find(keep.begin(), keep.end(), it->first) == keep.end()) {
            tail_ours_bury(it->second);
            it = tailOurs.erase(it);
        } else {
            ++it;
        }
    const uint64_t f = frames.load();
    tailHeapGrave.erase(
        std::remove_if(tailHeapGrave.begin(), tailHeapGrave.end(), [&](const auto& e) { return e.first <= f; }),
        tailHeapGrave.end());
}
std::atomic<bool> tailOursOff{false};  // (the tests' control: no texture of ours, as before)
// A display-referred texture's place in the display tail (display_tail's TailNode).
TailNode tail_node_of(const void* x, const Geometry& g) {
    auto* res = static_cast<ID3D12Resource*>(const_cast<void*>(x));
    if (room_of(res)) return TailNode::kRoom;
    if (!is_live(res)) return TailNode::kNo;
    const D3D12_RESOURCE_DESC d = real_desc(res);
    if (d.Width == 2ull * g.eyeW && d.Height == g.eyeH)
        return tail_ours_can(d) && !tailOursOff.load(std::memory_order_relaxed) ? TailNode::kOurs : TailNode::kNo;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && veil_level(d.Width, d.Height, 2 * g.eyeW, g.eyeH))
        return TailNode::kScaled;
    return TailNode::kSide;
}

// The chain off, at the final pass: whether its input is display-referred (an LDR pass after the tonemap reads the
// tonemap's output: the scene copy can't feed it). If so, its display tail (display_tail) kept for the passes of the
// next frame, which make it again on slice 1 (the first fed from the scene copy); `live`: every tail room's slice 1
// drawn this frame or last, so the final pass reads the rooms' own slice 1. Null (go on), or why it stays single.
const char* final_tail(ID3D12Resource* const* reads, const DXGI_FORMAT* formats, uint32_t n, bool& liveOut) {
    liveOut = false;
    ID3D12Resource* input = nullptr;
    int rank = 0;
    DXGI_FORMAT inputFormat = DXGI_FORMAT_UNKNOWN;
    for (uint32_t i = 0; i < n; ++i)
        if (colour_rank(formats[i]) > rank) rank = colour_rank(formats[i]), input = reads[i], inputFormat = formats[i];
    post.finalInput.store(input, std::memory_order_relaxed);
    Room sceneRoom{};
    ID3D12Resource* scene = post.sceneRoom.load(std::memory_order_relaxed);
    const DXGI_FORMAT sceneFormat =
        scene && room_of(scene, &sceneRoom) ? sceneRoom.format : DXGI_FORMAT_R11G11B10_FLOAT;  // (none yet: HDR)
    std::vector<const void*> found;
    DisplayTail t;
    const bool mismatch = input && scene_feed_mismatch(inputFormat, sceneFormat);
    Geometry g;
    if (mismatch && geometry_now(g)) {
        AcquireSRWLockShared(&graphLock);
        t = display_tail(
            graph, input, [&](const void* x) { return tail_node_of(x, g); },
            [](const void* x) {
                Room r{};
                auto* res = static_cast<ID3D12Resource*>(const_cast<void*>(x));
                return room_of(res, &r) ? r.format : is_live(res) ? real_desc(res).Format : DXGI_FORMAT_UNKNOWN;
            });
        ReleaseSRWLockShared(&graphLock);
        if (!t.why) found = t.rooms;
    } else if (mismatch) {
        t.why = "its input is display-referred while the scene copy is HDR, and no geometry yet";
    }
    tail_ours_keep(found);
    const uint64_t now = frames.load(std::memory_order_relaxed);
    bool changed = false, fresh = !found.empty();
    {
        std::lock_guard<std::mutex> lock(post.tailLock);
        changed = found != post.tailRooms;
        post.tailRooms = found;
        post.tailFrame = now;
        for (const void* r : found) {
            const auto it = post.tailDrawn.find(r);
            fresh = fresh && it != post.tailDrawn.end() && it->second + 1 >= now;
        }
        if (changed)
            for (auto it = post.tailDrawn.begin(); it != post.tailDrawn.end();)
                it = std::find(found.begin(), found.end(), it->first) == found.end() ? post.tailDrawn.erase(it) : ++it;
    }
    // (each change of what the final pass reads, the first one too: a run without a tail says so once)
    static std::atomic<int> saidMismatch{-1};
    if (!changed && found.empty() && saidMismatch.exchange(mismatch ? 1 : 0) != (mismatch ? 1 : 0)) changed = true;
    // (a texture's description for these lines: pointer, size, format, flags, debug name, how it was made)
    const auto named = [&](const void* x) {
        auto* res = static_cast<ID3D12Resource*>(const_cast<void*>(x));
        if (!is_live(res)) return std::string("a texture no longer alive");
        std::string d = describe_read(res, UINT32_MAX);
        const D3D12_RESOURCE_DESC rd = real_desc(res);
        d += std::string(" (") + (room_of(res) ? "a room" : room_verdict_name(room_verdict(rd, 2 * g.eyeW, g.eyeH))) +
             ")";
        return d;
    };
    if (changed && say(kSayTail, 96)) {
        if (found.empty()) {
            logf("d3d12 multiview: post: chain off: no display tail now (the final pass reads %s): %s%s%s",
                 mismatch ? "a display-referred input" : "an HDR input, fed from the scene copy",
                 mismatch ? t.why : "as before", t.blocker ? "; it stops at " : "",
                 t.blocker ? (named(t.blocker) + ": " + tail_node_name(tail_node_of(t.blocker, g))).c_str() : "");
        } else {
            std::string route;
            for (size_t i = 0; i < found.size(); ++i) {
                char one[96];
                std::snprintf(
                    one, sizeof(one), "%s%s %p (fmt %d)", route.empty() ? "" : " <- ",
                    t.kinds[i] == TailNode::kRoom ? "room" : "ours for", found[i],
                    static_cast<int>(real_desc(static_cast<ID3D12Resource*>(const_cast<void*>(found[i]))).Format));
                route += one;
            }
            for (const void* sd : t.sides)
                logf("d3d12 multiview: post: chain off: display tail: side input %s read as it is, not followed",
                     named(sd).c_str());
            logf(
                "d3d12 multiview: post: chain off: the final pass's input %p is display-referred (fmt %d) while the "
                "scene copy is HDR (fmt %d): its display tail %s, first fed from %zu HDR read(s) (%p): its passes made "
                "again on slice 1 from the next frame (the first fed from the scene copy), the final pass reads their "
                "slice 1",
                static_cast<void*>(input), static_cast<int>(inputFormat), static_cast<int>(sceneFormat), route.c_str(),
                t.heads.size(), t.heads.empty() ? nullptr : t.heads[0]);
        }
    }
    if (!mismatch) return nullptr;
    if (t.why) return t.why;
    if (!fresh)
        return "its input is display-referred while the scene copy is HDR, and its display tail's slice 1 isn't drawn "
               "this frame or last (the tail's passes made again from the next frame)";
    liveOut = true;
    return nullptr;
}
// D5: one line each time the game's AA or post path changes as the final pass sees it: the scene colour's samples
// (MSAA on or off) or the final pass's pipeline (a pass added after the tonemap, an AA mode's own resolve).
void note_path(ID3D12PipelineState* pso) {
    Room room{};
    ID3D12Resource* scene = post.sceneRoom.load(std::memory_order_relaxed);
    const int samples = scene && room_of(scene, &room) ? static_cast<int>(room.samples) : 0;
    const void* was = post.pathPso.exchange(pso);
    const int wasSamples = post.pathSamples.exchange(samples);
    if (was == pso && wasSamples == samples) return;
    livePathChanges.fetch_add(1, std::memory_order_relaxed);  // (live eyes: a pass held still may serve now)
    if (!say(kSayPath, 32)) return;
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(pso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    logf(
        "d3d12 multiview: post: the game's AA or post path changed: the scene colour %p at %d sample(s) (was %d), the "
        "final pass pipeline %p %016llx %016llx (was %p)",
        static_cast<void*>(scene), samples, wasSamples, static_cast<void*>(pso),
        static_cast<unsigned long long>(h.first), static_cast<unsigned long long>(h.second), was);
}

constexpr char kVeilResample[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
SamplerState lin : register(s0);
cbuffer C : register(b0) { float4 atlas; float4 e0; float4 e1; float4 inv; float4 size; };
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {
    if (p.x >= (uint)size.x || p.y >= (uint)size.y) return;
    // (size.zw: the area a target UV spans when not the atlas: a focus texture, the focus views over all of it)
    float2 t = size.z > 0 ? size.zw : atlas.xy;
    float2 u = (p + 0.5) / size.xy, uv = u, a = u * t;
    if (a.y < atlas.w && a.x < 2 * atlas.z) {  // a focus view: the eye's pixel it shows (remap_rows' pixel map)
        bool r = a.x >= atlas.z;
        float4 e = r ? e1 : e0;
        float2 k = r ? inv.zw : inv.xy;
        uv = (e.yz + (a - float2(e.x, 0)) * k) / atlas.xy;
    }
    dst[p] = src.SampleLevel(lin, uv, 0);
})";

// The slice probe's compare: each row's words of three copies (slice 0 before and after our dispatch, slice 1 after),
// the differing words counted (R: before != after, slice 0 != slice 1).
constexpr char kProbeCompare[] = R"(
ByteAddressBuffer A : register(t0);
ByteAddressBuffer B : register(t1);
ByteAddressBuffer C : register(t2);
RWByteAddressBuffer R : register(u0);
cbuffer K : register(b0) { uint words; uint pitch; uint rows; uint pad; };
groupshared uint ab, bc;
[numthreads(64, 1, 1)] void main(uint3 g : SV_GroupID, uint t : SV_GroupIndex) {
    if (t == 0) { ab = 0; bc = 0; }
    GroupMemoryBarrierWithGroupSync();
    for (uint w = t; w < words; w += 64) {
        uint o = g.x * pitch + w * 4, a = A.Load(o), b = B.Load(o), c = C.Load(o);
        if (a != b) InterlockedAdd(ab, 1);
        if (b != c) InterlockedAdd(bc, 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (t == 0) { if (ab) R.InterlockedAdd(0, ab); if (bc) R.InterlockedAdd(4, bc); }
})";

bool post_setup() {
    if (post.ready.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(post.setupLock);  // (the game's threads come here at once)
    if (post.pso) return true;
    if (post.tried || !device) return false;
    post.tried = true;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kVeilResample, sizeof(kVeilResample) - 1, "mv12_veil", nullptr, nullptr, "main", "cs_5_0", 0,
                          0, &code, &errors))) {
        log_line("d3d12 multiview: post: our veil resample shader didn't compile: veils keep their passes single");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, ranges};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 20};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(
            rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&post.root))))
        return false;
    pd.pRootSignature = post.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&post.pso)))) return false;
    post.ready.store(true, std::memory_order_release);
    return true;
}

bool probe_setup() {
    if (post.probeReady.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(post.setupLock);
    if (post.probePso) return true;
    if (post.probeTried || !device) return false;
    post.probeTried = true;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kProbeCompare, sizeof(kProbeCompare) - 1, "mv12_probe", nullptr, nullptr, "main", "cs_5_0", 0,
                          0, &code, &errors))) {
        log_line("d3d12 multiview: post: our slice probe's shader didn't compile: no slice probe (stage 1 unchecked)");
        return false;
    }
    D3D12_ROOT_PARAMETER p[5] = {};
    for (UINT i = 0; i < 3; ++i) {
        p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[i].Descriptor = {i, 0};
    }
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[3].Descriptor = {0, 0};
    p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[4].Constants = {0, 0, 4};
    const D3D12_ROOT_SIGNATURE_DESC rd{5, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                            IID_PPV_ARGS(&post.probeRoot))))
        return false;
    pd.pRootSignature = post.probeRoot.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&post.probePso)))) return false;
    post.probeReady.store(true, std::memory_order_release);
    return true;
}

// The game's compute arguments back after our own dispatch (the pipeline too: it is shared with graphics).
std::atomic<bool> staleTablesForTests{false};
std::atomic<uint64_t> staleTablesSkipped{0};

void restore_compute(List* l, const ListState& s) {
    if (s.gamePso) psoOriginal(l, s.gamePso);
    if (!s.computeRoot) return;
    computeRootSigOriginal(l, s.computeRoot);
    for (UINT i = 0; i < 64; ++i) switch (s.computeKind[i]) {
            case 1:  // (a table set under the heaps bound now; one of earlier heaps is stale: not put back)
                if (table_current(s, s.computeTableGen[i])) computeTableOriginal(l, i, {s.computeTables[i]});
                break;
            case 2:
                for (UINT at = 0; at < 64 && s.consts;) {
                    if (!(s.constSet[i] >> at & 1)) {
                        ++at;
                        continue;
                    }
                    UINT n = 0;
                    while (at + n < 64 && (s.constSet[i] >> (at + n) & 1)) ++n;
                    computeConstsOriginal(l, i, n, &s.consts[i * 64 + at], at);
                    at += n;
                }
                break;
            case 3:
                computeCbvOriginal(l, i, s.computeVa[i]);
                break;
            case 4:
                computeSrvOriginal(l, i, s.computeVa[i]);
                break;
            case 5:
                computeUavOriginal(l, i, s.computeVa[i]);
                break;
            default:
                break;
        }
}

}  // namespace impl

void set_stale_tables_for_tests(bool on) {
    impl::staleTablesForTests.store(on, std::memory_order_relaxed);
}
uint64_t stale_tables_skipped_for_tests() {
    return impl::staleTablesSkipped.load(std::memory_order_relaxed);
}

}  // namespace simqvfr::mv12
