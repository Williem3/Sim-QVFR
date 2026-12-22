// Focus screen masks: a mask's producer drawn for the focus views, and a compute producer's dispatches named.
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/display_tail.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- focus screen masks (opts.screenMasks): a mask's producer drawn for the focus views, its reads pointed there ----
//
// A material's pixel shader reads a screen-space mask (shadows, ambient occlusion) at SV_Position / k through a bindless
// index in a constant buffer. Its focus twin then read the eye's mask at the eye position: the eye's resolution,
// magnified. Here, by structure only:
//  - the producer (dxil::producer_shape: a per-eye full-screen pass rebuilding positions from depth) is made again per
//    eye into its focus view by its per-eye twin (TEXCOORD the eye UV of each focus pixel; its eye-atlas reads mapped to
//    the focus view's own UV, their tables remade with slice-1 views), so the mask's slice 1 holds it at focus
//    resolution;
//  - the material twins' reads (dxil screenMasks) read, in a focus view whose slot is resolved, our table's slot for
//    that index: a slice-1 view of the texture the index names. Which texture: the index's value copied on the GPU at a
//    draw that reads it (never a Map of the game's memory), read back kMaskLag frames later, the heap slot it indexes
//    looked up in the views recorded. Resolved only when it names a room texture our producer twin wrote in the last
//    two frames, the same one two reads in a row; else that slot keeps the eye mask, the line says why.
constexpr uint32_t kMaskTableSlots = kFrames * dxil::kMaskSlots;  // a heap tail's last slots: a table per frame slot
std::atomic<uint64_t> maskBitsNow{0};
std::atomic<uint64_t> maskProducerDraws{0}, maskProducerRefused{0}, maskCopiesMade{0}, maskReadsDone{0},
    maskTableWrites{0}, maskTicks{0};

// A twin made with the rules: its indices known (by table slot), one line.
void masks_register(const Job& job, const MaskInfo& m) {
    std::string text;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        for (const dxil::MaskRead& r : m.reads) {
            // (a slot two indices name, the same register in two buffers or 16 registers apart: one key; each read's
            // own index is compared with the slot's value in the shader, so a read of another value keeps its mask)
            const auto [it, made] = maskKeys.try_emplace(r.slot);
            if (made) it->second.read = r;
            char one[160];
            std::snprintf(one, sizeof(one),
                          "%sthe index at cb space%u b%u register %d.%s -> slot %d (bindless t%u space%u)",
                          text.empty() ? "reads " : ", ", r.cbSpace, r.cbReg, r.reg, mask_comp(r.comp), r.slot,
                          r.srvLower, r.srvSpace);
            text += one;
        }
    }
    if (m.producer) {
        auto list = [](const std::vector<uint32_t>& b) {
            std::string t;
            for (size_t i = 0; i < b.size(); ++i)
                t += (i ? ", t" : "t") + std::to_string(b[i] & 0xffff) + " space" + std::to_string(b[i] >> 16);
            return t.empty() ? std::string("none") : t;
        };
        text += (text.empty() ? "" : "; ") + std::string("is a mask producer: its reads at eye-atlas UV mapped (") +
                list(m.mapped) + "), its other fixed reads left (" + list(m.unmapped) + ")";
    }
    if (m.producer ? say(kSayMaskProducerTwin, 32) : say(kSayMaskTwin, 64))
        logf("d3d12 multiview: screen masks: pipeline %p's %s twin %s", static_cast<void*>(job.game),
             job.perEye ? "per-eye" : "stereo", text.c_str());
}

std::shared_ptr<const MaskInfo> twin_masks(ID3D12PipelineState* game) {
    std::shared_ptr<const MaskInfo> m;
    AcquireSRWLockShared(&twinLock);
    if (const auto it = twins.find(game);
        it != twins.end() && it->second && it->second->pso.load(std::memory_order_acquire))
        m = it->second->masks;
    ReleaseSRWLockShared(&twinLock);
    return m;
}

// The copy of the indices: a dispatch of ours reads them out of the game's buffer by its address (a root CBV).
constexpr char kMaskCopyCs[] = R"(
cbuffer G : register(b0) { uint4 rows[4096]; };
cbuffer I : register(b1) { uint4 code[2]; uint4 stamp; };
RWByteAddressBuffer o : register(u0);
[numthreads(16, 1, 1)] void main(uint i : SV_GroupThreadID) {
    if (i < 8) { const uint c = code[i >> 2][i & 3]; o.Store(i * 4, rows[c >> 2][c & 3]); }
    else if (i == 8) o.Store4(64, stamp);
}
)";

void masks_reset_for(ID3D12Device* d) {
    std::lock_guard<std::mutex> lock(mcap.lock);
    if (mcap.device == d) return;
    if (mcap.readback && mcap.mapped) mcap.readback->Unmap(0, nullptr);
    if (mcap.buffer) bury(std::move(mcap.buffer));
    if (mcap.readback) bury(std::move(mcap.readback));
    mcap.mapped = nullptr;
    mcap.root.Reset();
    mcap.pso.Reset();
    mcap.tried = mcap.ready = false;
    mcap.device = d;
    for (MaskCopy& c : mcap.copies) c = MaskCopy{};
}

bool mask_setup() {  // (under mcap.lock)
    if (mcap.ready || mcap.tried) return mcap.ready;
    mcap.tried = true;
    if (!device) return false;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {1, 0, 12};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           uint64_t(kMaskCopySlots) * kMaskCopyBytes,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    void* m = nullptr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    bool ok = SUCCEEDED(D3DCompile(kMaskCopyCs, sizeof(kMaskCopyCs) - 1, "mv12_masks", nullptr, nullptr, "main",
                                   "cs_5_0", 0, 0, &code, &errors)) &&
              SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) &&
              SUCCEEDED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                     IID_PPV_ARGS(&mcap.root)));
    if (ok) {
        pd.pRootSignature = mcap.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        ok = SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mcap.pso))) &&
             SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&mcap.buffer)));
    }
    if (ok) {
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        ok = SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&mcap.readback))) &&
             SUCCEEDED(mcap.readback->Map(0, nullptr, &m));
    }
    if (!ok) {
        log_line(
            "d3d12 multiview: screen masks: the indices' copy not made (shader, root signature or buffers): every "
            "slot keeps the eye mask");
        return false;
    }
    mcap.mapped = static_cast<const uint8_t*>(m);
    mcap.ready = true;
    return true;
}

// Before a draw of a twin that reads masks (once a frame each): the indices it reads copied out of the game's buffer.
// Never inside a render pass or on a list that isn't a direct one (a later draw this frame takes them).
void mask_capture(List* l, ListState& s, const MaskInfo& m) {
    if (m.reads.empty() || s.renderPass || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !s.gfxRoot) return;
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    if (s.maskCopyFrame != f) {
        s.maskCopyFrame = f;
        s.maskKnownN = 0;
    }
    if (s.maskShapeRoot != s.gfxRoot) {  // (looked up once per root signature bound)
        s.maskShapeRoot = s.gfxRoot;
        s.maskShape = shape_of(s.gfxRoot);
    }
    const std::shared_ptr<const RootShape> shape = s.maskShape;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape || !step) return;
    auto bufferOf = [&](const dxil::MaskRead& r) {  // (the root CBV the index is read from, at this draw)
        for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
            const TableShape& t = shape->params[i];
            if (t.rootCbv && t.cbvReg == r.cbReg && t.cbvSpace == r.cbSpace) return s.gfxCbv[i];
        }
        return D3D12_GPU_VIRTUAL_ADDRESS{0};
    };
    auto known = [&](int slot, D3D12_GPU_VIRTUAL_ADDRESS va) {
        for (uint32_t i = 0; i < s.maskKnownN; ++i)
            if (s.maskKnown[i].slot == slot && s.maskKnown[i].va == va) return true;
        return false;
    };
    bool all = true;  // (every (slot, buffer) it reads taken or tried in this list this frame: nothing to do)
    for (const dxil::MaskRead& r : m.reads) all = all && known(r.slot, bufferOf(r));
    if (all) return;
    const int64_t t0 = ticks();
    struct Want {
        int slot = 0;
        uint32_t code = 0;
        std::shared_ptr<HeapRec> heap;
        UINT start = 0;
    } want[kMaskCopyKeys];
    uint32_t n = 0;
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        for (const dxil::MaskRead& r : m.reads) {
            const auto it = maskKeys.find(r.slot);
            if (it == maskKeys.end() || n == kMaskCopyKeys) continue;
            MaskKey& key = it->second;
            if (key.copiedFrame != f) {
                key.copiedFrame = f;
                key.copiedN = 0;
            }
            if (key.copiedN == std::size(key.copiedFrom)) {  // (enough buffers this frame: the rest wait)
                if (s.maskKnownN < std::size(s.maskKnown)) s.maskKnown[s.maskKnownN++] = {r.slot, bufferOf(r)};
                continue;
            }
            D3D12_GPU_VIRTUAL_ADDRESS at = 0;
            int table = -1;
            UINT desc = 0;
            for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
                const TableShape& t = shape->params[i];
                if (t.rootCbv && t.cbvReg == r.cbReg && t.cbvSpace == r.cbSpace) at = s.gfxCbv[i];
                if (t.table && table < 0 && srv_descriptor(t, r.srvSpace, r.srvLower, desc))
                    table = static_cast<int>(i);
            }
            const char* why = !at ? "its constant buffer isn't a root CBV bound at the draw"
                              : table < 0 || !s.gfxTables[table] ? "its bindless table isn't bound at the draw"
                                                                 : nullptr;
            UINT base = 0;
            std::shared_ptr<HeapRec> heap;
            if (!why && !(heap = heap_at_gpu(s.gfxTables[table] + UINT64{desc} * step, base)))
                why = "its bindless table isn't in a heap we follow";
            auto note = [&] {
                if (!known(r.slot, at) && s.maskKnownN < std::size(s.maskKnown))
                    s.maskKnown[s.maskKnownN++] = {r.slot, at};
            };
            if (why) {
                if (say(kSayMaskCopy, 8))
                    logf(
                        "d3d12 multiview: screen masks: the index at register %d.%s (slot %d) not copied at a draw: %s",
                        r.reg, mask_comp(r.comp), r.slot, why);
                note();
                continue;
            }
            // (a buffer copied from this frame already, by any list: its value is known)
            if (std::find(key.copiedFrom, key.copiedFrom + key.copiedN, at) != key.copiedFrom + key.copiedN) {
                note();
                continue;
            }
            if (va && at != va) continue;  // (one buffer a copy: the next draw takes the rest)
            note();
            va = at;
            want[n++] = {r.slot, static_cast<uint32_t>(r.reg * 4 + r.comp), heap, base};
            key.copied = f;
            key.copiedFrom[key.copiedN++] = at;
        }
    }
    if (!n) return maskTicks.fetch_add(static_cast<uint64_t>(ticks() - t0)), void();
    uint32_t slot = 0;
    {
        std::lock_guard<std::mutex> lock(mcap.lock);
        if (!mask_setup()) return;
        slot = mcap.next++ % kMaskCopySlots;
        MaskCopy& c = mcap.copies[slot];
        c = MaskCopy{};
        c.frame = f;
        c.n = n;
        c.pso = s.gamePso;
        for (uint32_t i = 0; i < n; ++i) {
            c.slot[i] = want[i].slot;
            c.heap[i] = want[i].heap;
            c.start[i] = want[i].start;
        }
    }
    if (s.grp.draws) group_flush(l, s, kGrpOurs);  // (a dispatch and copies of ours in the list)
    uint32_t k[12] = {};
    for (uint32_t i = 0; i < 8; ++i) k[i] = want[i < n ? i : 0].code;
    k[8] = static_cast<uint32_t>(f), k[9] = static_cast<uint32_t>(f >> 32), k[10] = 0x4b53414du;
    {
        Own own;
        l->SetPipelineState(mcap.pso.Get());
        l->SetComputeRootSignature(mcap.root.Get());
        l->SetComputeRootConstantBufferView(0, va);
        l->SetComputeRoot32BitConstants(1, 12, k, 0);
        l->SetComputeRootUnorderedAccessView(2, mcap.buffer->GetGPUVirtualAddress() + uint64_t(slot) * kMaskCopyBytes);
        l->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {mcap.buffer.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        l->ResourceBarrier(1, &b);
        l->CopyBufferRegion(mcap.readback.Get(), uint64_t(slot) * kMaskCopyBytes, mcap.buffer.Get(),
                            uint64_t(slot) * kMaskCopyBytes, kMaskCopyBytes);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
        restore_compute(l, s);
    }
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
    maskCopiesMade.fetch_add(1, std::memory_order_relaxed);
    maskTicks.fetch_add(static_cast<uint64_t>(ticks() - t0));
}

// ---- focus screen masks: a compute mask producer's dispatches named (diagnostics for focus-resolution AO) ----
//
// At each dispatch of a recognised compute producer (mask_compute_check) in the first kAoFrames frames it runs, and
// again when its UAVs change (an AO setting: another texture or size), one line with what it binds, and one for each of
// the kAoFollow compute dispatches after it on its list (its blur isn't recognised). The producer's constant-buffer rows
// (its UV's, and 8, 12, 13 as far as it reads) and its bindless reads' indices are copied on the GPU by a dispatch of
// ours (never a Map of the game's memory: AMD's write-combined upload heaps) and named kMaskLag frames later. Its
// dispatches per frame: a line each second they change.

// A view as recorded: its resource, size, slices, mips and format, and whether it is a room (slice 1 exists; a depth
// room said against the one last bound as a depth target).
std::string ao_texture_text(const ViewRec& rec) {
    if (!rec.resource) return "a null view";
    Room room{};
    const bool isRoom = room_of(rec.resource, &room);
    uint32_t slices = 1;
    int viewDim = -1;
    if (rec.hasDesc && rec.kind == 1) {
        viewDim = static_cast<int>(rec.srv.ViewDimension);
        if (rec.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) slices = rec.srv.Texture2DArray.ArraySize;
    } else if (rec.hasDesc && rec.kind == 2) {
        viewDim = static_cast<int>(rec.uav.ViewDimension);
        if (rec.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) slices = rec.uav.Texture2DArray.ArraySize;
    }
    ID3D12Resource* const depth = lastDepthRoom.load(std::memory_order_relaxed);
    char t[320];
    std::snprintf(t, sizeof(t), "%p dim %d %ux%ux%u mips %u fmt %d view dim %d (%s", static_cast<void*>(rec.resource),
                  static_cast<int>(rec.dim), rec.w, rec.h, isRoom ? 2u : slices, static_cast<unsigned>(rec.mips),
                  static_cast<int>(rec.format), viewDim, isRoom ? "a room: slice 1 exists" : "not a room");
    std::string out = t;
    if (isRoom) {
        std::snprintf(t, sizeof(t), ", its slices %u mips, %s", room.mips,
                      rec.resource == depth ? "the depth room last bound as a depth target"
                                            : "not the depth room last bound as a depth target");
        out += t;
    }
    return out + ")";
}
AoBinds ao_binds(const ListState& s, const AoPipe* pipe, bool text) {
    AoBinds out;
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape) {
        if (text) out.text = "its root signature's shape isn't known";
        return out;
    }
    auto add = [&](const char* t) {
        if (!out.text.empty()) out.text += "; ";
        out.text += t;
    };
    auto sig = [&](uint64_t v) { out.uavSig = (out.uavSig ^ v) * 1099511628211ull; };
    char b[512];
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& t = shape->params[i];
        if (t.type == D3D12_ROOT_PARAMETER_TYPE_CBV || t.type == D3D12_ROOT_PARAMETER_TYPE_SRV ||
            t.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            const D3D12_GPU_VIRTUAL_ADDRESS va = s.computeKind[i] >= 3 ? s.computeVa[i] : 0;
            if (t.type == D3D12_ROOT_PARAMETER_TYPE_UAV) sig(va);
            if (!text) continue;
            const bool cbv = t.type == D3D12_ROOT_PARAMETER_TYPE_CBV;
            std::snprintf(b, sizeof(b), "root %s %c%u space%u va 0x%llx",
                          cbv                                       ? "CBV"
                          : t.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "SRV"
                                                                    : "UAV",
                          cbv                                       ? 'b'
                          : t.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? 't'
                                                                    : 'u',
                          cbv ? t.cbvReg : t.reg, cbv ? t.cbvSpace : t.space, static_cast<unsigned long long>(va));
            add(b);
            continue;
        }
        if (t.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            if (!text) continue;
            std::string v;
            for (uint32_t k = 0; k < t.constants && k < 16; ++k) {
                char one[16];
                if (s.consts && (s.constSet[i] >> k & 1))
                    std::snprintf(one, sizeof(one), " 0x%x", s.consts[i * 64 + k]);
                else
                    std::snprintf(one, sizeof(one), " -");
                v += one;
            }
            std::snprintf(b, sizeof(b), "root constants b%u space%u:%s", t.reg, t.space, v.c_str());
            add(b);
            continue;
        }
        if (!t.table || t.sampler) continue;
        if (!s.computeTables[i]) {
            if (text) {
                std::snprintf(b, sizeof(b), "table (parameter %zu) not set", i);
                add(b);
            }
            continue;
        }
        UINT base = 0;
        const std::shared_ptr<HeapRec> heap = text ? heap_at_gpu(s.computeTables[i], base) : nullptr;
        auto ranges = [&](const std::vector<TableShape::SrvRange>& rs, bool uav) {
            for (const TableShape::SrvRange& r : rs) {
                if (r.count == UINT_MAX || r.count > 16) {  // (bindless: named where it starts, its reads by index)
                    if (!text) continue;
                    std::snprintf(b, sizeof(b),
                                  "%c%u.. space%u: a bindless range of %s descriptors from heap index %u%s",
                                  uav ? 'u' : 't', r.base, r.space,
                                  r.count == UINT_MAX ? "unbounded" : std::to_string(r.count).c_str(),
                                  heap ? base + r.offset : 0u, heap ? "" : " (in a heap we don't follow)");
                    add(b);
                    continue;
                }
                for (uint32_t k = 0; k < r.count; ++k) {
                    DescRecord d{};
                    const bool known = step && census_descriptor(s.computeTables[i] + UINT64{r.offset + k} * step, d);
                    if (uav) {
                        sig(known ? reinterpret_cast<uintptr_t>(d.resource) : 0);
                        sig(known ? uint64_t{d.w} << 32 | d.h : 0);
                    }
                    if (!text) continue;
                    bool sampled = false;
                    if (pipe && !uav)
                        for (const auto& u : pipe->shape.uvReads)
                            sampled = sampled || (!u.bindless && u.space == r.space && u.reg == r.base + k);
                    const bool stored =
                        pipe && uav && pipe->shape.uavSpace == r.space && pipe->shape.uavReg == r.base + k;
                    std::snprintf(b, sizeof(b), "%c%u space%u: %s%s", uav ? 'u' : 't', r.base + k, r.space,
                                  known ? ao_texture_text(d).c_str() : "not recorded",
                                  sampled  ? " [sampled at the thread's UV]"
                                  : stored ? " [stored at the thread's pixel]"
                                           : "");
                    add(b);
                }
            }
        };
        ranges(t.uavRanges, true);
        ranges(t.srvRanges, false);
    }
    if (text && shape->directHeap) add("the heap indexed directly (SM 6.6): its reads aren't in the tables");
    if (text && out.text.empty()) out.text = "nothing bound";
    return out;
}

// The copy of a producer's constant-buffer values: a dispatch of ours reads them out of the game's buffer by its root
// CBV address (each queue type its own buffers: never one resource's state in two queues at once).
constexpr char kAoCopyCs[] = R"(
cbuffer G : register(b0) { uint4 rows[4096]; };
cbuffer I : register(b1) { uint4 code[8]; uint4 stamp; };
RWByteAddressBuffer o : register(u0);
[numthreads(64, 1, 1)] void main(uint i : SV_GroupThreadID) {
    if (i < 32) { const uint c = code[i >> 2][i & 3]; o.Store(i * 4, rows[c >> 2][c & 3]); }
    else if (i == 32) o.Store4(128, stamp);
}
)";

bool ao_setup(AoCap& c) {  // (under aoCapLock)
    if (c.device != device.Get()) {
        if (c.readback && c.mapped) c.readback->Unmap(0, nullptr);
        if (c.buffer) bury(std::move(c.buffer));
        if (c.readback) bury(std::move(c.readback));
        c.mapped = nullptr;
        c.root.Reset();
        c.pso.Reset();
        c.tried = c.ready = false;
        c.device = device.Get();
        for (AoCopy& k : c.copies) k = AoCopy{};
    }
    if (c.ready || c.tried) return c.ready;
    c.tried = true;
    if (!device) return false;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {1, 0, kAoCodes + 4};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           uint64_t(kAoCopySlots) * kAoCopyBytes,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    void* m = nullptr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    bool ok = SUCCEEDED(D3DCompile(kAoCopyCs, sizeof(kAoCopyCs) - 1, "mv12_ao", nullptr, nullptr, "main", "cs_5_0", 0,
                                   0, &code, &errors)) &&
              SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) &&
              SUCCEEDED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                     IID_PPV_ARGS(&c.root)));
    if (ok) {
        pd.pRootSignature = c.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        ok = SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&c.pso))) &&
             SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&c.buffer)));
    }
    if (ok) {
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        ok = SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&c.readback))) &&
             SUCCEEDED(c.readback->Map(0, nullptr, &m));
    }
    if (!ok) {
        log_line(
            "d3d12 multiview: screen masks: ao cb values: the copy not made (shader, root signature or buffers): the "
            "producers' constants aren't named");
        return false;
    }
    c.mapped = static_cast<const uint8_t*>(m);
    c.ready = true;
    return true;
}

// The copy `k` (its rows from its root CBV address) recorded in `l` after the dispatch that read them: a dispatch of
// ours, its readback named kMaskLag frames later (ao_frame). False: our copy isn't made.
bool ao_record(List* l, ListState& s, int capAt, const AoCopy& k, uint64_t f) {
    uint32_t slot = 0;
    ID3D12PipelineState* ourPso = nullptr;
    ID3D12RootSignature* ourRoot = nullptr;
    ID3D12Resource *buffer = nullptr, *readback = nullptr;
    {
        std::lock_guard<std::mutex> lock(aoCapLock);
        AoCap& cap = aoCaps[capAt];
        if (!ao_setup(cap)) return false;
        slot = cap.next++ % kAoCopySlots;
        cap.copies[slot] = k;
        ourPso = cap.pso.Get();
        ourRoot = cap.root.Get();
        buffer = cap.buffer.Get();
        readback = cap.readback.Get();
    }
    uint32_t consts[kAoCodes + 4] = {};
    for (uint32_t i = 0; i < kAoCodes; ++i) consts[i] = k.code[i < k.n ? i : 0];
    consts[kAoCodes] = static_cast<uint32_t>(f);
    consts[kAoCodes + 1] = static_cast<uint32_t>(f >> 32);
    consts[kAoCodes + 2] = 0x4f415153u;
    {
        Own own;
        l->SetPipelineState(ourPso);
        l->SetComputeRootSignature(ourRoot);
        l->SetComputeRootConstantBufferView(0, k.va);
        l->SetComputeRoot32BitConstants(1, kAoCodes + 4, consts, 0);
        l->SetComputeRootUnorderedAccessView(2, buffer->GetGPUVirtualAddress() + uint64_t(slot) * kAoCopyBytes);
        l->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {buffer, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        l->ResourceBarrier(1, &b);
        l->CopyBufferRegion(readback, uint64_t(slot) * kAoCopyBytes, buffer, uint64_t(slot) * kAoCopyBytes,
                            kAoCopyBytes);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
        restore_compute(l, s);
    }
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
    return true;
}
// After a producer's dispatch that is named: its rows and bindless indices copied (one buffer each copy, at most two).
// Null: copied; else why not.
const char* ao_copy(List* l, ListState& s, const AoPipe& pipe) {
    const D3D12_COMMAND_LIST_TYPE type = l->GetType();
    const int capAt = type == D3D12_COMMAND_LIST_TYPE_DIRECT ? 0 : type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? 1 : -1;
    if (capAt < 0) return "not a direct or compute list";
    if (s.renderPass) return "inside a render pass";
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape) return "its root signature's shape isn't known";
    auto rootCbv = [&](uint32_t space, uint32_t reg) {
        for (size_t i = 0; i < shape->params.size() && i < 64; ++i)
            if (shape->params[i].rootCbv && shape->params[i].cbvReg == reg && shape->params[i].cbvSpace == space &&
                s.computeKind[i] == 3)
                return s.computeVa[i];
        return D3D12_GPU_VIRTUAL_ADDRESS{0};
    };
    // (the rows its shader reads: its UV's, and 8, 12, 13 up to the last register it reads; never past its buffer)
    const dxil::ComputeProducerShape& c = pipe.shape;
    int last = c.block + 3;
    for (const int r : c.uvRows) last = std::max(last, r);
    std::vector<int> rows(c.uvRows.begin(), c.uvRows.end());
    for (const int r : {8, 12, 13})
        if (r <= last && std::find(rows.begin(), rows.end(), r) == rows.end()) rows.push_back(r);
    std::sort(rows.begin(), rows.end());
    if (rows.size() > 6) rows.resize(6);
    struct Want {
        uint32_t space, reg;
        AoCopy copy;
    };
    Want want[2];
    uint32_t wantN = 0;
    auto wantOf = [&](uint32_t space, uint32_t reg) -> AoCopy* {
        for (uint32_t i = 0; i < wantN; ++i)
            if (want[i].space == space && want[i].reg == reg) return &want[i].copy;
        if (wantN == 2) return nullptr;
        want[wantN] = {space, reg, AoCopy{}};
        return &want[wantN++].copy;
    };
    if (AoCopy* k = wantOf(c.cbSpace, c.cbReg)) {
        for (const int r : rows)
            for (uint32_t j = 0; j < 4; ++j) k->code[k->n++] = static_cast<uint32_t>(r) * 4 + j;
        k->rows = k->n / 4;
    }
    for (const auto& u : c.uvReads) {
        if (!u.bindless || u.cbRow < 0) continue;
        AoCopy* k = wantOf(u.cbSpace, u.cbReg);
        if (!k || k->n == kAoCodes || k->indexN == kAoIndices) continue;
        AoCopy::Index& x = k->index[k->indexN++];
        x.at = k->n;
        x.space = u.space;
        x.reg = u.reg;
        x.row = u.cbRow;
        x.comp = u.cbComp;
        k->code[k->n++] = static_cast<uint32_t>(u.cbRow) * 4 + static_cast<uint32_t>(u.cbComp);
        for (size_t i = 0; i < shape->params.size() && i < 64 && step; ++i) {  // (the range's first descriptor)
            uint32_t at = 0;
            if (shape->params[i].table && s.computeTables[i] && srv_descriptor(shape->params[i], u.space, u.reg, at)) {
                x.heap = heap_at_gpu(s.computeTables[i] + UINT64{at} * step, x.base);
                break;
            }
        }
    }
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    uint32_t made = 0;
    for (uint32_t w = 0; w < wantN; ++w) {
        AoCopy& k = want[w].copy;
        k.va = rootCbv(want[w].space, want[w].reg);
        if (!k.va || !k.n) continue;
        k.frame = f;
        k.pso = s.gamePso;
        k.hash = pipe.hash;
        k.dispatch = s.dispatchN;
        k.cbSpace = want[w].space;
        k.cbReg = want[w].reg;
        if (!ao_record(l, s, capAt, k, f)) return "the copy isn't made (see its line)";
        ++made;
    }
    return made ? nullptr : "its constant buffer isn't a root CBV set at the dispatch";
}

}  // namespace impl
}  // namespace simqvfr::mv12
