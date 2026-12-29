// Dispatch probes (engine/d3d12_multiview_probe.h): a round once a second, read back on the game's own lists by our
// compute shaders with no state of the game's changed, handed to the mod once back.
#include "engine/multiview/dispatch_probe.h"
#include "engine/d3d12_multiview_probe.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"

#include <d3dcompiler.h>

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> dprobeArmed{false};
namespace {

// Before (PROBE_AFTER 0): the cbuffer's rows (a root CBV: the game's address) and a buffer's first 16 bytes (a root
// UAV at its view's offset); after (1): texel (0, 0) of two R32_FLOAT textures (a table of ours in the heap's tail).
// Each writes its marker last.
constexpr char kProbeShader[] = R"(
cbuffer P : register(b1) { uint what; uint slot; uint serial; uint rows; };
RWByteAddressBuffer dst : register(u3);
#if PROBE_AFTER
RWTexture2D<float> t0 : register(u1);
RWTexture2D<float> t1 : register(u2);
[numthreads(1, 1, 1)] void main() {
    const uint at = slot * 256;
    if (what & 4) dst.Store(at + 80, asuint(t0[uint2(0, 0)]));
    if (what & 8) dst.Store(at + 96, asuint(t1[uint2(0, 0)]));
    dst.Store(at + 244, serial);
}
#else
cbuffer Src : register(b0) { uint4 src[4]; };
RWByteAddressBuffer game : register(u0);
[numthreads(1, 1, 1)] void main() {
    const uint at = slot * 256;
    if (what & 1)
        for (uint i = 0; i < rows && i < 4; ++i) dst.Store4(at + 16 * i, src[i]);
    if (what & 2) dst.Store4(at + 64, game.Load4(0));
    dst.Store(at + 240, serial);
}
#endif
)";

struct Gpu {
    int state = 0;  // 0 not tried, 1 ready, -1 refused (logged)
    ComPtr<ID3D12RootSignature> root[2];
    ComPtr<ID3D12PipelineState> pso[2];
    ComPtr<ID3D12Resource> buf, rb, dummy;  // ours (UAV), the readback, a constant buffer for an unread b0
};
struct Round {
    bool open = false;
    uint32_t serial = 0;
    uint64_t frame = 0;
    ULONGLONG at = 0;
    uint32_t taken = 0;  // a bit a probe
    DispatchProbeShot shots[kProbesMost];
    uint32_t wanted[kProbesMost] = {};  // the bits our dispatches were to write
    std::vector<LiveOp> ops[kProbesMost];
    LiveFactors fa[kProbesMost];
};
std::mutex lock;  // (everything below)
std::vector<DispatchProbe> defs;
DispatchProbeFn handed;
Gpu gpu;
Round round;
ULONGLONG lastArm = 0;
std::atomic<uint64_t> probeRounds{0}, probeShots{0}, probeRefused{0};
thread_local int now = -1;  // (the probe the dispatch being recorded on this thread took in probe_before)

void say_refused(uint64_t shader, const char* what, const char* why) {
    probeRefused.fetch_add(1, std::memory_order_relaxed);
    static std::mutex saidLock;
    static std::vector<std::pair<uint64_t, const char*>> saidWhy;
    {
        std::lock_guard<std::mutex> g(saidLock);
        for (const auto& p : saidWhy)
            if (p.first == shader && p.second == why) return;
        if (saidWhy.size() >= 32) return;
        saidWhy.push_back({shader, why});
    }
    logf("d3d12 multiview: dispatch probe: cs %016llx: %s not read: %s (once a shader and reason)",
         static_cast<unsigned long long>(shader), what, why);
}
bool gpu_ready(List* l) {
    if (gpu.state) return gpu.state > 0;
    gpu.state = -1;
    Own own;
    ComPtr<ID3D12Device> d;
    const char* why = nullptr;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&d)))) why = "no device";
    for (int a = 0; a < 2 && !why; ++a) {
        ComPtr<ID3DBlob> code, errors, blob;
        const D3D_SHADER_MACRO defsM[] = {{"PROBE_AFTER", a ? "1" : "0"}, {nullptr, nullptr}};
        if (FAILED(D3DCompile(kProbeShader, sizeof(kProbeShader) - 1, "mv12_dispatch_probe", defsM, nullptr, "main",
                              "cs_5_0", 0, 0, &code, &errors))) {
            why = "its shader didn't compile";
            break;
        }
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 1, 0, 0};
        D3D12_ROOT_PARAMETER p[4] = {};
        UINT n = 0;
        p[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[n++].Constants = {1, 0, 4};
        p[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[n++].Descriptor = {3, 0};
        if (a) {
            p[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p[n++].DescriptorTable = {1, &range};
        } else {
            p[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            p[n++].Descriptor = {0, 0};
            p[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            p[n++].Descriptor = {0, 0};
        }
        const D3D12_ROOT_SIGNATURE_DESC rd{n, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
            FAILED(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                          IID_PPV_ARGS(&gpu.root[a])))) {
            why = "its root signature was refused";
            break;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = gpu.root[a].Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&gpu.pso[a])))) why = "its pipeline was refused";
    }
    const UINT64 bytes = uint64_t{kProbesMost} * kProbeSlot;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           bytes,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK}, up{D3D12_HEAP_TYPE_UPLOAD};
    if (!why && FAILED(d->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&gpu.buf))))
        why = "our buffer wasn't made";
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (!why && FAILED(d->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&gpu.rb))))
        why = "our readback wasn't made";
    bd.Width = 256;
    if (!why && FAILED(d->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  nullptr, IID_PPV_ARGS(&gpu.dummy))))
        why = "our constant buffer wasn't made";
    if (why) {
        logf("d3d12 multiview: dispatch probes: our readback can't be made (%s): none read", why);
        return false;
    }
    gpu.state = 1;
    return true;
}
// The view a register of the bound compute tables names (uav: u<reg>, else t<reg>); false: not recorded.
bool view_at(const ListState& s, bool uav, uint32_t space, uint32_t reg, ViewRec& out) {
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    for (size_t i = 0; shape && step && i < shape->params.size() && i < 64; ++i) {
        const TableShape& t = shape->params[i];
        if (!t.table || !s.computeTables[i]) continue;
        for (const TableShape::SrvRange& r : uav ? t.uavRanges : t.srvRanges)
            if (r.space == space && reg >= r.base && (r.count == UINT_MAX || reg - r.base < r.count))
                return census_descriptor(s.computeTables[i] + UINT64{r.offset + (reg - r.base)} * step, out) &&
                       out.resource && out.kind == (uav ? 2 : 1);
    }
    return false;
}
std::shared_ptr<HeapRec> tail_heap(const ListState& s) {
    std::shared_ptr<HeapRec> heap;
    AcquireSRWLockShared(&descRecordLock);
    for (const auto& h : recHeaps)
        for (UINT i = 0; i < s.heapN; ++i)
            if (h->visible && h->tail && h->heap == s.heaps[i]) heap = h;
    ReleaseSRWLockShared(&descRecordLock);
    return heap;
}
uint64_t shader_of(const ListState& s) {
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(s.gamePso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    return h.first;
}
// Ours: our slot copied into the readback after our dispatch wrote it (our buffer only: UAV -> copy -> UAV).
void slot_back(List* l, uint32_t slot) {
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {gpu.buf.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &b);
    l->CopyBufferRegion(gpu.rb.Get(), uint64_t{slot} * kProbeSlot, gpu.buf.Get(), uint64_t{slot} * kProbeSlot,
                        kProbeSlot);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    l->ResourceBarrier(1, &b);
}
// A buffer UAV's address at its view's start; 0: not a buffer view we can read whole 16 bytes of.
D3D12_GPU_VIRTUAL_ADDRESS buffer_va(const ViewRec& v, const char*& why) {
    if (v.dim != D3D12_RESOURCE_DIMENSION_BUFFER || !v.hasDesc || v.uav.ViewDimension != D3D12_UAV_DIMENSION_BUFFER)
        return why = "not a buffer view with its desc recorded", 0;
    const D3D12_BUFFER_UAV& b = v.uav.Buffer;
    UINT64 stride = 0;
    if (b.Flags & D3D12_BUFFER_UAV_FLAG_RAW)
        stride = 4;
    else if (b.StructureByteStride)
        stride = b.StructureByteStride;
    else if (v.uav.Format == DXGI_FORMAT_R32_UINT || v.uav.Format == DXGI_FORMAT_R32_SINT ||
             v.uav.Format == DXGI_FORMAT_R32_FLOAT)
        stride = 4;
    if (!stride) return why = "a typed buffer view not 32 bits", 0;
    if (b.NumElements * stride < 16) return why = "a view shorter than 16 bytes", 0;
    return v.resource->GetGPUVirtualAddress() + b.FirstElement * stride;
}

}  // namespace

void dprobe_before(List* l, ListState& s) {
    now = -1;
    const uint64_t h = shader_of(s);
    if (!h) return;
    std::lock_guard<std::mutex> g(lock);
    if (!round.open) return;
    int at = -1;
    for (size_t i = 0; i < defs.size() && at < 0; ++i)
        if (defs[i].shader == h && !(round.taken >> i & 1)) at = static_cast<int>(i);
    if (at < 0) return;
    if (const char* why = live_record_refused(s.renderPass, l->GetType(), LiveRecord::kPatch))
        return say_refused(h, "its dispatch", why);  // (as live eyes' patches: the next one of the round tried)
    if (!gpu_ready(l)) return;
    const DispatchProbe& p = defs[static_cast<size_t>(at)];
    round.taken |= 1u << at;
    DispatchProbeShot& shot = round.shots[at];
    shot = DispatchProbeShot{};
    shot.probe = static_cast<uint32_t>(at);
    shot.frame = frames.load(std::memory_order_relaxed);
    round.wanted[at] = 0;
    round.ops[at].clear();
    now = at;
    D3D12_GPU_VIRTUAL_ADDRESS cbv = 0, uav = 0;
    ID3D12Resource* before = nullptr;
    if (p.cbvRows) {  // (the game's cbuffer as its dispatch reads it: a root CBV's address, or root constants as set)
        const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
        const char* why = "its cbuffer isn't a root CBV or root constants of its root signature";
        for (size_t i = 0; shape && i < shape->params.size() && i < 64; ++i) {
            const TableShape& t = shape->params[i];
            if (t.rootCbv && t.cbvReg == p.cbvReg && t.cbvSpace == p.space) {
                if (s.computeKind[i] == 3 && s.computeVa[i])
                    cbv = s.computeVa[i], why = nullptr;
                else
                    why = "its root CBV isn't set";
            } else if (t.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && t.reg == p.cbvReg && t.space == p.space &&
                       s.consts) {
                for (uint32_t w = 0; w < 16 && w < p.cbvRows * 4 && w < t.constants; ++w)
                    shot.game[w] = s.consts[i * 64 + w];
                shot.got |= kProbeGotRows;
                why = nullptr;
            }
        }
        if (why) say_refused(h, "its rows", why);
    }
    if (p.uavBefore != kProbeNone) {
        ViewRec v{};
        const char* why = nullptr;
        if (!view_at(s, true, p.space, p.uavBefore, v))
            why = "the register isn't recorded in its tables";
        else
            uav = buffer_va(v, why);
        if (why) say_refused(h, "the buffer before", why);
        before = v.resource;
    }
    const uint32_t what = (cbv ? kProbeGotRows : 0) | (uav ? kProbeGotBefore : 0);
    if (!what) return;
    round.wanted[at] |= what;
    const uint32_t c[4] = {what, static_cast<uint32_t>(at), round.serial, p.cbvRows};
    {
        Own own;
        l->SetPipelineState(gpu.pso[0].Get());
        l->SetComputeRootSignature(gpu.root[0].Get());
        l->SetComputeRoot32BitConstants(0, 4, c, 0);
        l->SetComputeRootUnorderedAccessView(1, gpu.buf->GetGPUVirtualAddress());
        l->SetComputeRootConstantBufferView(2, cbv ? cbv : gpu.dummy->GetGPUVirtualAddress());
        l->SetComputeRootUnorderedAccessView(3, uav ? uav : gpu.buf->GetGPUVirtualAddress());
        // (UAV barriers on the game's buffer around our read, no state change: after its writes before, and before
        // the game's dispatch that resets it, so neither overtakes our read)
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = before;
        if (uav) l->ResourceBarrier(1, &ub);
        l->Dispatch(1, 1, 1);
        if (uav) l->ResourceBarrier(1, &ub);
        slot_back(l, static_cast<uint32_t>(at));
    }
    restore_compute(l, s);  // (the game's pipeline and compute arguments back)
}

void dprobe_after(List* l, ListState& s, UINT x, UINT y, UINT z) {
    const int at = now;
    now = -1;
    if (at < 0) return;
    std::lock_guard<std::mutex> g(lock);
    if (!round.open || static_cast<size_t>(at) >= defs.size()) return;
    const DispatchProbe& p = defs[static_cast<size_t>(at)];
    DispatchProbeShot& shot = round.shots[at];
    shot.groups[0] = x, shot.groups[1] = y, shot.groups[2] = z;
    if (s.liveLatched && s.live.on()) {  // (the region its eyes were drawn with, and the ops its rules gave them)
        shot.launchW = s.live.launchW, shot.launchH = s.live.launchH, shot.liveW = s.live.w, shot.liveH = s.live.h;
        shot.finer = s.liveFinerK;
        LiveFactors fa = live_factors(s.live.launchW, s.live.launchH, s.live.w, s.live.h);
        fa.fine = s.liveFinerK;
        round.fa[at] = fa;
        if (const LivePlan* plan = liveRulesGen.load(std::memory_order_relaxed) ? live_plan_of(s, true) : nullptr)
            for (const LiveParam& q : plan->params)
                if (q.space == p.space && q.reg == p.cbvReg && !plan->hold) round.ops[at] = q.ops;
    }
    ID3D12Resource* tex[2] = {};
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc[2] = {};
    uint32_t what = 0;
    for (int t = 0; t < 2; ++t) {
        if (p.uavAfter[t] == kProbeNone) continue;
        ViewRec v{};
        const char* why = nullptr;
        if (!view_at(s, true, p.space, p.uavAfter[t], v))
            why = "the register isn't recorded in its tables";
        else if (!v.hasDesc || v.uav.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D ||
                 v.uav.Format != DXGI_FORMAT_R32_FLOAT)
            why = "not an R32_FLOAT 2D texture view with its desc recorded";
        else if (!safe_uav(kSiteProbe, v.resource, &v.uav))
            why = "safe validation refused its view";
        if (why) {
            say_refused(shader_of(s), t ? "the second texture after" : "the first texture after", why);
            continue;
        }
        tex[t] = v.resource;
        desc[t] = v.uav;
        what |= kProbeGotAfter0 << t;
    }
    if (!what) return;
    const std::shared_ptr<HeapRec> heap = tail_heap(s);
    uint32_t slot = 0;
    if (!heap || !ring_take(s, heap, 2, slot)) {
        say_refused(shader_of(s), "the textures after",
                    heap ? "our heap tail is full (slots in flight)" : "no heap with a tail of ours set on this list");
        return;
    }
    round.wanted[at] |= what;
    const D3D12_CPU_DESCRIPTOR_HANDLE c0{heap->cpu + static_cast<SIZE_T>(heap->count + slot) * heap->step};
    const UINT64 g0 = heap->gpu + static_cast<UINT64>(heap->count + slot) * heap->step;
    D3D12_RESOURCE_BARRIER ub[2] = {};
    UINT nb = 0;
    const uint32_t c[4] = {what, static_cast<uint32_t>(at), round.serial, 0};
    {
        Own own;
        for (int t = 0; t < 2; ++t) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC none{};
            none.Format = DXGI_FORMAT_R32_FLOAT;
            none.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            const D3D12_CPU_DESCRIPTOR_HANDLE h{c0.ptr + static_cast<SIZE_T>(t) * heap->step};
            uavOriginal(device.Get(), tex[t], nullptr, tex[t] ? &desc[t] : &none, h);
            if (tex[t]) {  // (after the game's dispatch wrote it: a UAV barrier, no state change)
                ub[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                ub[nb++].UAV.pResource = tex[t];
            }
        }
        l->ResourceBarrier(nb, ub);
        l->SetPipelineState(gpu.pso[1].Get());
        l->SetComputeRootSignature(gpu.root[1].Get());
        l->SetComputeRoot32BitConstants(0, 4, c, 0);
        l->SetComputeRootUnorderedAccessView(1, gpu.buf->GetGPUVirtualAddress());
        l->SetComputeRootDescriptorTable(2, {g0});
        l->Dispatch(1, 1, 1);
        l->ResourceBarrier(nb, ub);  // (the game's next write to them after our read)
        slot_back(l, static_cast<uint32_t>(at));
    }
    restore_compute(l, s);
}

void dprobe_frame() {
    std::vector<DispatchProbeShot> out;
    DispatchProbeFn fn;
    {
        std::lock_guard<std::mutex> g(lock);
        if (defs.empty()) return;
        const uint64_t f = frames.load(std::memory_order_relaxed);
        const ULONGLONG t = GetTickCount64();
        if (round.open && round.taken && (f >= round.frame + kRingFrames + 2 || t - round.at > 3000)) {
            // (8 frames on the lists that took it ran; a list not yet run leaves its markers unwritten: not read)
            void* m = nullptr;
            const D3D12_RANGE whole{0, static_cast<SIZE_T>(kProbesMost) * kProbeSlot};
            if (gpu.rb && SUCCEEDED(gpu.rb->Map(0, &whole, &m)) && m) {
                const auto* mapped = static_cast<const uint32_t*>(m);
                for (uint32_t i = 0; i < defs.size(); ++i) {
                    if (!(round.taken >> i & 1)) continue;
                    DispatchProbeShot shot = round.shots[i];
                    probe_unpack(mapped + i * (kProbeSlot / 4), round.serial, round.wanted[i], shot);
                    std::memcpy(shot.eyes, shot.game, sizeof(shot.eyes));
                    if (shot.liveW && (shot.got & kProbeGotRows)) live_apply(round.ops[i], shot.eyes, 16, round.fa[i]);
                    out.push_back(shot);
                }
                const D3D12_RANGE none{0, 0};
                gpu.rb->Unmap(0, &none);
            }
            round.open = false;
            dprobeArmed.store(false, std::memory_order_relaxed);
            fn = handed;
        } else if (round.open && !round.taken && t - round.at > 3000) {  // (none of the shaders ran: tried again)
            round.open = false;
            dprobeArmed.store(false, std::memory_order_relaxed);
        }
        if (!round.open && t - lastArm >= 1000) {
            lastArm = t;
            round.open = true;
            round.serial = round.serial + 1 ? round.serial + 1 : 1;
            round.frame = f;
            round.at = t;
            round.taken = 0;
            probeRounds.fetch_add(1, std::memory_order_relaxed);
            dprobeArmed.store(true, std::memory_order_relaxed);
        }
    }
    if (fn && !out.empty()) {
        probeShots.fetch_add(out.size(), std::memory_order_relaxed);
        fn(out);
    }
}

}  // namespace impl

int32_t set_dispatch_probes(const std::vector<DispatchProbe>& probes, DispatchProbeFn fn) {
    std::vector<DispatchProbe> kept;
    for (size_t i = 0; i < probes.size(); ++i) {
        const DispatchProbe& p = probes[i];
        const char* bad = !p.shader                    ? "no shader"
                          : p.cbvRows > 4              ? "more than 4 rows"
                          : kept.size() >= kProbesMost ? "more than 16 probes"
                                                       : nullptr;
        if (bad) {
            logf("d3d12 multiview: dispatch probes: probe %zu (cs %016llx) refused: %s", i,
                 static_cast<unsigned long long>(p.shader), bad);
            continue;
        }
        kept.push_back(p);
    }
    {
        std::lock_guard<std::mutex> g(impl::lock);
        impl::defs = kept;
        impl::handed = kept.empty() ? DispatchProbeFn{} : std::move(fn);
        impl::round.open = false;
        impl::dprobeArmed.store(false, std::memory_order_relaxed);
    }
    logf(
        "d3d12 multiview: dispatch probes: %zu set (a round once a second, read back on the game's lists, the shots "
        "handed over 10 frames on)",
        kept.size());
    return static_cast<int32_t>(kept.size());
}
void dispatch_probe_counts(uint64_t& r, uint64_t& s, uint64_t& f) {
    r = impl::probeRounds.load(std::memory_order_relaxed);
    s = impl::probeShots.load(std::memory_order_relaxed);
    f = impl::probeRefused.load(std::memory_order_relaxed);
}

}  // namespace simqvfr::mv12
