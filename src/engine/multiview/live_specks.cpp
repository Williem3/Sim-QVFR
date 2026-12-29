// Live eyes under MSAA (engine/d3d12_multiview_specks.h): the veil fix's line, the game's MSAA resolve's output cleared
// outside the region, and the diagnostics' readbacks of the rows at the region's bottom. (recon:
// ace/four-views-msaa-live-specks)
#include "engine/multiview/live_specks.h"
#include "engine/d3d12_multiview_specks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/census.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/logic_post.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <map>

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> liveVeilFix{false}, liveSpecksLog{false};
std::atomic<int> liveResolveClear{0};
bool live_zero_ready(List* l);  // (live_passes.cpp)

namespace {

// ---- the diagnostics: the rows around the region's bottom, their highest value and non-zero texels, in and out ----
constexpr char kSpecksCs[] = R"(
Texture2D<float4> src : register(t0);
RWByteAddressBuffer o : register(u0);
cbuffer K : register(b0) { uint y0; uint rows; uint width; uint insideW; uint insideH; uint slot; uint mip; uint pad; };
[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= rows) return;
    const uint y = y0 + id.y;
    const float4 c = src.Load(int3(id.x, y, mip));
    if (all(c.xyz == 0)) return;
    const float m = max(max(c.x, c.y), c.z);
    const uint at = slot * 32 + ((id.x < insideW && y < insideH) ? 0 : 16);
    uint was;
    o.InterlockedMax(at, asuint(max(m, 0.0)), was);
    o.InterlockedAdd(at + 4, 1, was);
})";
constexpr uint32_t kShots = 3;  // resolve mip 0, resolve mip 1, the veil
const char* const kShotNames[kShots] = {"the MSAA resolve's output mip 0", "the MSAA resolve's output mip 1",
                                        "the veil"};
struct Diag {
    int state = 0;  // 0 not tried, 1 ready, -1 refused
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> buf, rb;
    uint64_t region = 0;  // the region the shots below are for (live_pack)
    uint32_t taken = 0, pending = 0;
    uint64_t at = 0;  // the frame the last shot was recorded in
    struct Shot {
        const void* tex = nullptr;
        uint32_t w = 0, y0 = 0, rows = 0, insideW = 0, insideH = 0, mip = 0;
    } shots[kShots];
};
std::mutex diagLock;
Diag diag;

bool diag_ready(List* l) {
    if (diag.state) return diag.state > 0;
    diag.state = -1;
    Own own;
    ComPtr<ID3D12Device> d;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&d))) ||
        FAILED(D3DCompile(kSpecksCs, sizeof(kSpecksCs) - 1, "mv12_specks", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &code, &errors))) {
        log_line("d3d12 multiview: live specks log: our shader didn't compile: no readbacks");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {1, &range};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[1].Descriptor = {0, 0};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[2].Constants = {0, 0, 8};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&diag.root))))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = diag.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&diag.pso)))) return false;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           kShots * 32,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
    if (FAILED(d->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          IID_PPV_ARGS(&diag.buf))))
        return false;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(d->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&diag.rb))))
        return false;
    diag.state = 1;
    return true;
}
// (diagLock) a new region: the shots taken again.
void diag_region(const LiveEyes& le) {
    const uint64_t r = live_pack(le);
    if (diag.region == r) return;
    diag.region = r;
    diag.taken = diag.pending = 0;
}
std::shared_ptr<HeapRec> tail_heap_of(const ListState& s) {
    std::shared_ptr<HeapRec> heap;
    AcquireSRWLockShared(&descRecordLock);
    for (const auto& h : recHeaps)
        for (UINT i = 0; i < s.heapN; ++i)
            if (h->visible && h->tail && h->heap == s.heaps[i]) heap = h;
    ReleaseSRWLockShared(&descRecordLock);
    return heap;
}
// One shot: rows [bottom - 8, bottom + 8) of `mip` (the region's bottom at that mip) over the texture's width, the
// texture readable by a compute shader now (NON_PIXEL_SHADER_RESOURCE). (diagLock)
void diag_shot(List* l, ListState& s, uint32_t slot, ID3D12Resource* tex, DXGI_FORMAT viewFormat, uint32_t mip,
               const LiveEyes& le) {
    if ((diag.taken >> slot & 1) || !diag_ready(l) || !live_zero_ready(l)) return;
    const D3D12_RESOURCE_DESC d = real_desc(tex);
    const uint32_t w = std::max(1u, static_cast<uint32_t>(d.Width) >> mip), h = std::max(1u, d.Height >> mip);
    const uint32_t bottom =
        std::min(h, (static_cast<uint32_t>(live_move_y(le, d.Height, d.Height)) + (1u << mip) - 1) >> mip);
    const uint32_t right = std::min(
        w, (static_cast<uint32_t>(live_move_x(le, d.Width, static_cast<uint32_t>(d.Width))) + (1u << mip) - 1) >> mip);
    const uint32_t y0 = bottom > 8 ? bottom - 8 : 0, rows = std::min(16u, h - y0);
    const std::shared_ptr<HeapRec> heap = tail_heap_of(s);
    uint32_t at = 0;
    if (!heap || !ring_take(s, heap, 1, at)) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = viewFormat;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D = {0, d.MipLevels ? d.MipLevels : 1u, 0, 0.0f};
    if (!safe_srv(kSiteProbe, tex, &sv)) return;
    const SIZE_T cpu = heap->cpu + static_cast<SIZE_T>(heap->count + at) * heap->step;
    const UINT64 gpu = heap->gpu + static_cast<UINT64>(heap->count + at) * heap->step;
    const uint32_t k[8] = {y0, rows, w, right, bottom, slot, mip, 0};
    {
        Own own;
        srvOriginal(device.Get(), tex, &sv, {cpu});
        if (!diag.taken) {  // (the slots of this region zeroed first: our buffer COMMON -> COPY_DEST -> UAV)
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {diag.buf.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            barrierOriginal(l, 1, &b);
            liveZeroLock.lock();
            ID3D12Resource* zero = liveZero.Get();
            liveZeroLock.unlock();
            if (zero) l->CopyBufferRegion(diag.buf.Get(), 0, zero, 0, kShots * 32);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            barrierOriginal(l, 1, &b);
        }
        psoOriginal(l, diag.pso.Get());
        computeRootSigOriginal(l, diag.root.Get());
        computeTableOriginal(l, 0, {gpu});
        l->SetComputeRootUnorderedAccessView(1, diag.buf->GetGPUVirtualAddress());
        computeConstsOriginal(l, 2, 8, k, 0);
        dispatchOriginal(l, (w + 63) / 64, rows, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {diag.buf.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        barrierOriginal(l, 1, &b);
        l->CopyBufferRegion(diag.rb.Get(), 0, diag.buf.Get(), 0, kShots * 32);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barrierOriginal(l, 1, &b);
    }
    restore_compute(l, s);
    diag.shots[slot] = {tex, w, y0, rows, right, bottom, mip};
    diag.taken |= 1u << slot;
    diag.pending |= 1u << slot;
    diag.at = frames.load(std::memory_order_relaxed);
}

// The resolve's output: cleared once per region change (key 1) or every frame (2), by texture, mip and region.
std::mutex clearLock;
std::map<std::pair<const void*, UINT>, LiveCleared> cleared;
// Each resource made at an address (forget_address): its generation, so one made again there with the same desc after
// a live MSAA switch is cleared again.
std::map<const void*, uint64_t> made;
std::atomic<bool> madeAny{false};
// What the clear decided, said once per texture, region and answer.
void clear_said(const void* tex, const LiveEyes& le, const std::string& what) {
    static std::mutex saidLock;
    static std::map<std::pair<const void*, uint64_t>, std::string> saidWhat;
    {
        std::lock_guard<std::mutex> g(saidLock);
        std::string& was = saidWhat[{tex, live_pack(le)}];
        if (was == what || saidWhat.size() > 256) return;
        was = what;
    }
    logf("d3d12 multiview: live resolve clear: %p, region %ux%u of %ux%u: %s", tex, le.w, le.h, le.launchW, le.launchH,
         what.c_str());
}

}  // namespace

std::atomic<bool> liveResolveKnown{false};
void live_specks_made(const void* resource) {
    if (!madeAny.load(std::memory_order_relaxed)) return;  // (no resolve output followed yet: nothing to count)
    std::lock_guard<std::mutex> g(clearLock);
    if (const auto it = made.find(resource); it != made.end()) ++it->second;  // (only a resolve output's address)
}

void live_veil_said(ID3D12Resource* veil, const LiveEyes& le, bool mapped, const float (&launch)[20],
                    const float (&c)[20]) {
    if (!le.on()) return;
    static std::mutex saidLock;
    static std::map<std::pair<const void*, uint64_t>, int> saidVeil;
    const bool log = liveSpecksLog.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> g(saidLock);
        int& was = saidVeil[{veil, live_pack(le)}];
        const int now = (mapped ? 1 : 2) | (log ? 4 : 0);
        if (was == now || saidVeil.size() > 256) return;
        was = now;
    }
    if (!log)
        return logf("d3d12 multiview: live veil fix: veil %p, region %ux%u of %ux%u: %s", static_cast<void*>(veil),
                    le.w, le.h, le.launchW, le.launchH,
                    mapped
                        ? "each focus view's eye pixel read at its place in the packed region"
                        : "off (ace_multiview_live_veil_fix=0): the focus views read the veil at launch-size places");
    logf(
        "d3d12 multiview: live veil fix: veil %p, region %ux%u of %ux%u (share %.4f x %.4f), %s: eye 0 at (%.2f, %.2f) "
        "x (%.5f, %.5f) -> (%.2f, %.2f) x (%.5f, %.5f); eye 1 at (%.2f, %.2f) x (%.5f, %.5f) -> (%.2f, %.2f) x (%.5f, "
        "%.5f); atlas %.0fx%.0f, focus views %.0fx%.0f",
        static_cast<void*>(veil), le.w, le.h, le.launchW, le.launchH, le.fx(), le.fy(),
        mapped ? "mapped" : "not mapped", launch[5], launch[6], launch[12], launch[13], c[5], c[6], c[12], c[13],
        launch[9], launch[10], launch[14], launch[15], c[9], c[10], c[14], c[15], c[0], c[1], c[2], c[3]);
}

void live_specks_veil(List* l, ListState& s, ID3D12Resource* veil, DXGI_FORMAT format, const LiveEyes& le) {
    if (!liveSpecksLog.load(std::memory_order_relaxed) || !le.on()) return;
    std::lock_guard<std::mutex> g(diagLock);
    diag_region(le);
    diag_shot(l, s, 2, veil, format, 0, le);
}

void live_resolve_after(List* l, ListState& s) {
    const int mode = liveResolveClear.load(std::memory_order_relaxed);
    const bool log = liveSpecksLog.load(std::memory_order_relaxed);
    // (the cheap checks first: the keys, a resolve ever recognised, the list live; then the pipeline's lookup)
    if ((!mode && !log) || ownCalls || !opts.liveEyes || !s.gamePso || !s.computeRoot ||
        !liveResolveKnown.load(std::memory_order_relaxed))
        return;
    LiveEyes le;
    if (!live_list(s, le)) return;  // (the launch size: nothing)
    const std::shared_ptr<const MsaaPipe> pipe = msaa_pipe(s.gamePso);
    if (!pipe || !pipe->shape.found) return;
    // Its output: the view at its UAV binding (u<uavReg>) in the tables bound now.
    const dxil::MsaaResolveShape& r = pipe->shape;
    const std::shared_ptr<const RootShape> shape = shape_of(s.computeRoot);
    MsaaPlaces places;
    if (!shape || msaa_places(*shape, r.msReg, r.depthReg, r.historyReg, r.uavReg, places) || places.param[3] < 0 ||
        places.param[3] >= 64 || !s.computeTables[places.param[3]])
        return clear_said(nullptr, le, "its output's binding isn't found in its tables: left");
    UINT base = 0;
    const std::shared_ptr<HeapRec> heap = heap_at_gpu(s.computeTables[places.param[3]], base);
    ViewRec out{};
    const UINT at = base + places.at[3];
    if (!heap || at >= heap->count || !rec_of(heap->ids[at].load(std::memory_order_relaxed), out) || !out.resource ||
        out.kind != 2)
        return clear_said(nullptr, le, "its output's view wasn't seen made: left");
    ID3D12Resource* tex = out.resource;
    const D3D12_RESOURCE_DESC d = real_desc(tex);
    if (room_of(tex)) return;  // (a room: the rooms' own clear)
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count > 1 || d.DepthOrArraySize != 1 ||
        d.Width != 2ull * le.launchW || d.Height != le.launchH)
        return clear_said(tex, le, "not a single-sampled 2D texture of the eye atlas's size: left");
    const UINT written =
        out.hasDesc && out.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D ? out.uav.Texture2D.MipSlice : 0;
    if (const char* why = live_record_refused(s.renderPass, l->GetType(), LiveRecord::kUavClear))
        return clear_said(tex, le, std::string("not cleared nor read: ") + why);
    if (log) {  // (the diagnostics: mips 0 and 1 before our clear, readable by a compute shader for the read)
        std::lock_guard<std::mutex> g(diagLock);
        diag_region(le);
        for (UINT mip = 0; mip < 2 && mip < std::max<UINT>(1, d.MipLevels); ++mip) {
            D3D12_RESOURCE_STATES st{};
            const bool known = state_in_list(s, tex, mip, st);
            if (!known && mip != written) continue;
            if (!known) st = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;  // (the mip its dispatch just wrote as a UAV)
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {tex, mip, st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            const bool move = st != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE &&
                              !(st & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (move && (st & D3D12_RESOURCE_STATE_GENERIC_READ) && st != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                b.Transition.StateAfter = st | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (move) {
                Own own;
                barrierOriginal(l, 1, &b);
            }
            const DXGI_FORMAT vf = out.hasDesc && out.uav.Format != DXGI_FORMAT_UNKNOWN ? out.uav.Format : d.Format;
            diag_shot(l, s, mip, tex, vf, mip, le);
            if (move) {
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                Own own;
                barrierOriginal(l, 1, &b);
            }
        }
    }
    if (!mode) return;
    const uint64_t region = le.w | static_cast<uint64_t>(le.h) << 32;
    const uint64_t epoch = liveClearEpoch.load(std::memory_order_relaxed);
    // (the texture's generation: each one made at its address counts, and its desc)
    uint64_t gen = d.Width * 1000003ull ^ static_cast<uint64_t>(d.Height) << 20 ^ static_cast<uint64_t>(d.Format) << 8 ^
                   d.MipLevels;
    {
        std::lock_guard<std::mutex> g(clearLock);
        madeAny.store(true, std::memory_order_relaxed);
        gen ^= made[tex] * 0x9E3779B97F4A7C15ull;
    }
    std::string done, skipped;
    ComPtr<ID3D12Device> dev;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) return;
    for (UINT mip = 0; mip < std::max<UINT>(1, d.MipLevels); ++mip) {
        D3D12_RECT rect[2] = {};
        const uint32_t n = live_outside_room(le, static_cast<uint32_t>(d.Width), d.Height, mip, rect);
        if (!n) continue;
        D3D12_RESOURCE_STATES st{};
        bool known = state_in_list(s, tex, mip, st);
        if (!known && mip == written) known = true, st = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (!known) {
            skipped += " " + std::to_string(mip);
            continue;
        }
        {
            std::lock_guard<std::mutex> g(clearLock);
            if (mode == 1 && !live_clear_due(cleared[{tex, mip}], gen, region, epoch)) continue;
        }
        if (!live_zero_ready(l)) return clear_said(tex, le, "not cleared: our buffer of zeros couldn't be made");
        Own own;
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b[0].UAV.pResource = tex;
        b[1].Transition = {tex, mip, st, D3D12_RESOURCE_STATE_COPY_DEST};
        barrierOriginal(l, st == D3D12_RESOURCE_STATE_COPY_DEST ? 1 : 2, b);
        for (uint32_t k = 0; k < n; ++k) {
            const D3D12_RECT& rc = rect[k];
            const UINT w = static_cast<UINT>(rc.right - rc.left), h = static_cast<UINT>(rc.bottom - rc.top);
            if (!w || !h) continue;
            D3D12_RESOURCE_DESC one = d;
            one.Width = w, one.Height = 1, one.MipLevels = 1, one.DepthOrArraySize = 1;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            dev->GetCopyableFootprints(&one, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
            const UINT pitch = fp.Footprint.RowPitch;
            const UINT rows = pitch ? static_cast<UINT>(std::min<uint64_t>(h, (4ull << 20) / pitch)) : 0;
            for (UINT y = 0; rows && y < h; y += rows) {
                D3D12_TEXTURE_COPY_LOCATION dst{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                dst.SubresourceIndex = mip;
                D3D12_TEXTURE_COPY_LOCATION src{liveZero.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                src.PlacedFootprint = {0, {d.Format, w, std::min(rows, h - y), 1, pitch}};
                copyRegionOriginal(l, &dst, static_cast<UINT>(rc.left), static_cast<UINT>(rc.top) + y, 0, &src,
                                   nullptr);
            }
        }
        if (st != D3D12_RESOURCE_STATE_COPY_DEST) {
            std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
            barrierOriginal(l, 1, &b[1]);
        }
        done += " " + std::to_string(mip);
    }
    if (!done.empty() || !skipped.empty())
        clear_said(tex, le,
                   (done.empty() ? std::string("nothing due") : "mip(s)" + done + " cleared outside the region") +
                       (mode == 2 ? " (every frame)" : " (once per region change)") +
                       (skipped.empty() ? std::string()
                                        : "; mip(s)" + skipped + " left: their state isn't known in this list"));
}

void live_specks_frame() {
    std::lock_guard<std::mutex> g(diagLock);
    if (!diag.pending || frames.load(std::memory_order_relaxed) < diag.at + 10 || !diag.rb) return;
    void* m = nullptr;
    const D3D12_RANGE whole{0, kShots * 32};
    if (FAILED(diag.rb->Map(0, &whole, &m)) || !m) return;
    uint32_t v[kShots * 8];
    std::memcpy(v, m, sizeof(v));
    const D3D12_RANGE none{0, 0};
    diag.rb->Unmap(0, &none);
    for (uint32_t i = 0; i < kShots; ++i) {
        if (!(diag.pending >> i & 1)) continue;
        const Diag::Shot& sh = diag.shots[i];
        float inMax = 0, outMax = 0;
        std::memcpy(&inMax, &v[i * 8 + 0], 4);
        std::memcpy(&outMax, &v[i * 8 + 4], 4);
        logf(
            "d3d12 multiview: live specks log: %s %p mip %u, rows %u-%u over %u texels (the region's bottom at %u, its "
            "right at %u): inside highest %g in %u non-zero texel(s), outside highest %g in %u",
            kShotNames[i], sh.tex, sh.mip, sh.y0, sh.y0 + sh.rows - 1, sh.w, sh.insideH, sh.insideW, inMax,
            v[i * 8 + 1], outMax, v[i * 8 + 5]);
    }
    diag.pending = 0;
}

}  // namespace impl

void live_resolve_pipe_for_tests(const void* pso, unsigned ms, unsigned depth, unsigned history, unsigned uav) {
    impl::liveResolveKnown.store(true, std::memory_order_relaxed);
    auto p = std::make_shared<impl::MsaaPipe>();
    p->shape.found = true;
    p->shape.msReg = ms, p->shape.depthReg = depth, p->shape.historyReg = history, p->shape.uavReg = uav;
    AcquireSRWLockExclusive(&impl::msaaPipeLock);
    if (ms == ~0u)
        impl::msaaPipes.erase(pso);
    else
        impl::msaaPipes[pso] = std::move(p);
    ReleaseSRWLockExclusive(&impl::msaaPipeLock);
}

void set_live_specks(bool veilFix, int resolveClear, bool log, const char* veilFrom, const char* clearFrom) {
    resolveClear = std::clamp(resolveClear, 0, 2);
    const bool v0 = impl::liveVeilFix.exchange(veilFix), l0 = impl::liveSpecksLog.exchange(log);
    const int r0 = impl::liveResolveClear.exchange(resolveClear);
    static bool keysSaid = false;
    if (keysSaid && v0 == veilFix && r0 == resolveClear && l0 == log) return;
    keysSaid = true;
    logf(
        "d3d12 multiview: live specks: veil fix %s (ace_multiview_live_veil_fix=%d, %s), resolve clear %s "
        "(ace_multiview_live_resolve_clear=%d, %s), log %s (ace_multiview_live_specks_log=%d), read live",
        veilFix ? "on" : "off", veilFix ? 1 : 0, veilFrom ? veilFrom : "as given",
        resolveClear == 2   ? "every frame"
        : resolveClear == 1 ? "once per region change"
                            : "off",
        resolveClear, clearFrom ? clearFrom : "as given", log ? "on" : "off", log ? 1 : 0);
}
void live_resolve_made_for_tests(const void* resource) {
    impl::live_specks_made(resource);
}
void live_specks_now(bool& veilFix, int& resolveClear, bool& log) {
    veilFix = impl::liveVeilFix.load(), resolveClear = impl::liveResolveClear.load(), log = impl::liveSpecksLog.load();
}

}  // namespace simqvfr::mv12
