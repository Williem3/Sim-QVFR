// [experiment] framegen_msaa_vectors: frame generation's eye vectors under the game's MSAA. See msaa_vectors.h.
// (recon: framegen/ace-msaa-vectors)
#include "engine/multiview/msaa_vectors.h"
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
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/framegen.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/logic_msaa_vectors.h"
#include "engine/multiview/logic_msaa_vectors_log.h"
#include "engine/multiview/msaa_vectors_shader.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <thread>

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> msaaVectorsOn{false};

namespace {

constexpr int kMvvLists = 3, kMvvProofSlots = 8;
constexpr uint32_t kMvvStreak = 3;  // proofs in a row read back before vectors are handed
constexpr float kMvvJitterPx = 2;   // the jitter terms' allowance, eye px
constexpr uint32_t kMvvProofBytes = 32;

std::atomic<ID3D12Resource*> mvvRoom{nullptr};  // the depth room the resolve reads (one sample, R32F, mips)
// stamps: resolve seen; the room written (known), maybe written (a dispatch's writes not all known) or aliased after it
std::atomic<uint32_t> mvvResolved{0}, mvvDirty{0}, mvvMaybe{0}, mvvAliased{0};
std::atomic<uint64_t> mvvUnknownWrites{0};  // dispatches after the resolve whose writes weren't all known
std::atomic<uint32_t> mvvCockpitCm{150}, mvvLimitPpm{1000}, mvvCutCm{300}, mvvCutDeg{20};

// Our passes compiled once, on a thread of their own (D3DCompile at O3 never on the game's threads): 0 not asked,
// 1 compiling, 2 done, 3 failed. The blobs are device-free; everything else is made per device.
std::atomic<int> mvvCompiled{0};
ComPtr<ID3DBlob> mvvRowsBlob, mvvVecBlob;  // (written before mvvCompiled is 2, read after)
std::atomic<bool> mvvRearm{false};         // the key just went on: the proofs start afresh

struct Mvv {
    std::mutex lock;
    ID3D12Device* device = nullptr;  // (identity: the device everything below was made on)
    bool tried = false, ready = false;
    std::string why = "not made yet";
    ComPtr<ID3D12RootSignature> rowsRoot, vecRoot;
    ComPtr<ID3D12PipelineState> rowsPso, vecPso;
    ComPtr<ID3D12Resource> rows, proof, proofBack;
    const uint8_t* proofMapped = nullptr;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT step = 0;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;
    struct Lst {
        ComPtr<ID3D12CommandAllocator> a;
        ComPtr<ID3D12GraphicsCommandList> l;
        uint64_t value = 0;
    } lists[kMvvLists];
    struct Proof {
        uint64_t value = 0;
        uint32_t stamp = 0;
        bool pending = false;
    } proofs[kMvvProofSlots];
    uint32_t nextList = 0, nextProof = 0;
    // The poses of the frame before (its stamp), each eye's.
    uint32_t wasStamp = 0;
    float wasQ[2][4] = {}, wasP[2][3] = {}, wasTan[2][4] = {};
    // The proofs read back.
    MvvGate gate;
    uint64_t proven = 0, unknown = 0, captures = 0, made = 0, handed = 0, held = 0, notMade = 0;
    float worst = 0;
    MvlReasons unknownWhy, notMadeWhy, heldWhy;
    int failuresSaid = 0;
    bool handSaid = false, alignSaid = false;
    SeenOnce<uint64_t, 32> said;
    ULONGLONG secondAt = 0;
    uint64_t secSeen[7] = {};
};
Mvv mvv;

// A new session's device: everything of the old one let go (its lists ran on its own queue), the proofs afresh.
// (under mvv.lock)
void mvv_reset_for(ID3D12Device* d) {
    mvv.rowsRoot.Reset(), mvv.vecRoot.Reset(), mvv.rowsPso.Reset(), mvv.vecPso.Reset();
    mvv.rows.Reset(), mvv.proof.Reset(), mvv.proofBack.Reset(), mvv.heap.Reset(), mvv.fence.Reset();
    for (auto& l : mvv.lists) l = Mvv::Lst{};
    for (auto& p : mvv.proofs) p = Mvv::Proof{};
    mvv.proofMapped = nullptr;
    mvv.fenceValue = 0;
    mvv.nextList = mvv.nextProof = 0;
    mvv.tried = mvv.ready = false;
    mvv.why = "not made yet";
    mvv.wasStamp = 0;
    mvv.gate = MvvGate{};
    mvv.handSaid = false;
    mvvRoom.store(nullptr);
    if (mvv.device && d != mvv.device)
        logf(
            "d3d12 multiview: framegen msaa vectors: a new device (%p, was %p): our objects made again, the proofs "
            "start afresh",
            static_cast<void*>(d), static_cast<void*>(mvv.device));
    mvv.device = d;
}

// (under mvv.lock; at xrEndFrame only, never at the game's recording)
bool mvv_setup() {
    if (device.Get() != mvv.device) mvv_reset_for(device.Get());
    if (mvv.ready) return true;
    if (mvv.tried || !device) return false;
    int was = 0;
    if (mvvCompiled.compare_exchange_strong(was, 1)) {
        std::thread([] {
            ComPtr<ID3DBlob> rowsCs, vecCs, errors;
            const bool ok =
                SUCCEEDED(D3DCompile(kMvvRowsCs, sizeof(kMvvRowsCs) - 1, "mv12_mvv_rows", nullptr, nullptr, "main",
                                     "cs_5_0", 0, 0, &rowsCs, &errors)) &&
                SUCCEEDED(D3DCompile(kMvvVectorsCs, sizeof(kMvvVectorsCs) - 1, "mv12_mvv_vectors", nullptr, nullptr,
                                     "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vecCs, &errors));
            mvvRowsBlob = rowsCs, mvvVecBlob = vecCs;
            mvvCompiled.store(ok ? 2 : 3);
        }).detach();
        log_line("d3d12 multiview: framegen msaa vectors: our passes compiling on a thread of their own");
        return false;
    }
    if (was == 1) return false;  // (still compiling: no frame waits for it)
    mvv.tried = true;
    Own own;
    const auto fail = [](const char* why) {
        mvv.why = why;
        logf("d3d12 multiview: framegen msaa vectors: NOT set up: %s (no vectors on this device)", why);
        return false;
    };
    if (was != 2) return fail("our passes didn't compile");
    const ComPtr<ID3DBlob> rowsCs = mvvRowsBlob, vecCs = mvvVecBlob;
    ComPtr<ID3DBlob> errors, blob;
    {  // the rows pass: the game's CBV b0, 4 constants b1, our buffer u0
        D3D12_ROOT_PARAMETER p[3] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[1].Constants = {1, 0, 4};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
            FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                IID_PPV_ARGS(&mvv.rowsRoot))))
            return fail("the rows pass's root signature not made");
    }
    {  // the vectors pass: b0 constants, t0 our rows (root), t1 the depth (table), u0-u1 the ring (table), u2 proof
        D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0},
            uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
        D3D12_ROOT_PARAMETER p[5] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants = {0, 0, kMvvConsts};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[2].DescriptorTable = {1, &srv};
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[3].DescriptorTable = {1, &uav};
        p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[4].Descriptor = {2, 0};
        const D3D12_ROOT_SIGNATURE_DESC rd{5, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        blob.Reset();
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
            FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                IID_PPV_ARGS(&mvv.vecRoot))))
            return fail("the vectors pass's root signature not made");
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = mvv.rowsRoot.Get();
    pd.CS = {rowsCs->GetBufferPointer(), rowsCs->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mvv.rowsPso))))
        return fail("the rows pass's pipeline not made");
    pd.pRootSignature = mvv.vecRoot.Get();
    pd.CS = {vecCs->GetBufferPointer(), vecCs->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mvv.vecPso))))
        return fail("the vectors pass's pipeline not made");
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, back{D3D12_HEAP_TYPE_READBACK};
    bd.Width = kMvvRowsBytes;
    if (FAILED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&mvv.rows))))
        return fail("our rows buffer not made");
    bd.Width = kMvvProofBytes;
    if (FAILED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&mvv.proof))))
        return fail("our proof buffer not made");
    bd.Width = static_cast<UINT64>(kMvvProofBytes) * kMvvProofSlots;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    void* at = nullptr;
    if (FAILED(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&mvv.proofBack))) ||
        FAILED(mvv.proofBack->Map(0, nullptr, &at)))
        return fail("our proof read-back not made");
    mvv.proofMapped = static_cast<const uint8_t*>(at);
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kMvvLists * 2 * 3,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&mvv.heap)))) return fail("our descriptor heap not made");
    mvv.step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&mvv.fence))))
        return fail("our fence not made");
    for (auto& l : mvv.lists) {
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&l.a))) ||
            FAILED(
                device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, l.a.Get(), nullptr, IID_PPV_ARGS(&l.l))))
            return fail("our lists not made");
        l.l->Close();
    }
    mvv.ready = true;
    mvv.why.clear();
    log_line(
        "d3d12 multiview: framegen msaa vectors: set up (the rows pass at the game's resolve, the vectors pass at the "
        "frame's end on a list of ours; 3 lists, 8 proof slots, our own fence)");
    return true;
}

// The proofs whose list has run (never a wait: a slot not reached stays for the next frame). (under mvv.lock)
void read_proofs() {
    const uint64_t done = mvv.fence ? mvv.fence->GetCompletedValue() : 0;
    int order[kMvvProofSlots], n = 0;  // (the slots done, by their stamps: the gate takes them in frame order)
    for (int i = 0; i < kMvvProofSlots; ++i)
        if (mvv.proofs[i].pending && done >= mvv.proofs[i].value) order[n++] = i;
    std::sort(order, order + n, [](int a, int b) { return mvv.proofs[a].stamp < mvv.proofs[b].stamp; });
    for (int k = 0; k < n; ++k) {
        const int i = order[k];
        Mvv::Proof& p = mvv.proofs[i];
        p.pending = false;
        uint32_t w[2][4];
        std::memcpy(w, mvv.proofMapped + static_cast<size_t>(i) * kMvvProofBytes, sizeof(w));
        float worst[2];
        std::memcpy(&worst[0], &w[0][1], 4);
        std::memcpy(&worst[1], &w[1][1], 4);
        const bool ok = w[0][0] == 1 && w[1][0] == 1;
        mvv.worst = std::max({mvv.worst, worst[0], worst[1]});
        mvv_gate_proof(mvv.gate, p.stamp, ok);
        if (ok) {
            ++mvv.proven, ++mvv.secSeen[0];
            continue;
        }
        ++mvv.unknown, ++mvv.secSeen[1];
        const uint32_t bits = w[0][0] != 1 ? w[0][0] : w[1][0];
        const bool fresh = mvv.unknownWhy.add(mvv_unknown_name(bits));
        if (fresh || mvv.failuresSaid < 8) {
            ++mvv.failuresSaid;
            logf(
                "d3d12 multiview: framegen msaa vectors: frame stamp %u NOT proven: eye 0 %s (worst term %.3g, stamps "
                "%u/%u), eye 1 %s (worst %.3g, stamps %u/%u): its pixels got the head's own motion (shown as drawn)",
                p.stamp, w[0][0] == 1 ? "proven" : mvv_unknown_name(w[0][0]), worst[0], w[0][2], w[0][3],
                w[1][0] == 1 ? "proven" : mvv_unknown_name(w[1][0]), worst[1], w[1][2], w[1][3]);
        }
    }
}

void reasons_text(std::string& out, const MvlReasons& t) {
    for (int i = 0; i < kMvlReasons && t.why[i]; ++i) {
        char one[220];
        std::snprintf(one, sizeof(one), "%s%llu \"%s\"", i ? ", " : "", static_cast<unsigned long long>(t.n[i]),
                      t.why[i]);
        out += one;
    }
    if (t.overflow) out += " (and others)";
    if (out.empty()) out = "none";
}

// The per-second line. (under mvv.lock)
void second() {
    const ULONGLONG ms = GetTickCount64();
    if (!mvv.secondAt) mvv.secondAt = ms;
    if (ms - mvv.secondAt < 1000) return;
    mvv.secondAt = ms;
    std::string unknown, notMade, held;
    reasons_text(unknown, mvv.unknownWhy);
    reasons_text(notMade, mvv.notMadeWhy);
    reasons_text(held, mvv.heldWhy);
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    logf(
        "d3d12 multiview: framegen msaa vectors: last second: proofs read back %llu proven, %llu NOT (each such frame "
        "shown as drawn); frames made %llu, handed %llu, held back %llu, not made %llu; resolves recorded %llu; worst "
        "term %.3g; since on: not proven by reason: %s; held back by reason: %s; not made by reason: %s; dispatches "
        "after a resolve with writes not all known: %llu",
        u(mvv.secSeen[0]), u(mvv.secSeen[1]), u(mvv.secSeen[2]), u(mvv.secSeen[3]), u(mvv.secSeen[4]),
        u(mvv.secSeen[5]), u(mvv.secSeen[6]), mvv.worst, unknown.c_str(), held.c_str(), notMade.c_str(),
        u(mvvUnknownWrites.load()));
    std::fill(std::begin(mvv.secSeen), std::end(mvv.secSeen), 0);
    mvv.worst = 0;
}

// A reason a frame got no vectors: counted, its first line once. (under mvv.lock)
void not_made(const char* why) {
    ++mvv.notMade, ++mvv.secSeen[5];
    if (mvv.notMadeWhy.add(why))
        logf("d3d12 multiview: framegen msaa vectors: a frame NOT made: %s (counted in the per-second line)", why);
}

}  // namespace

void mvv_dispatch_after(const ListState& s) {
    if (ownCalls) return;
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    if (mvvResolved.load(std::memory_order_relaxed) != stamp) return;  // (before this frame's resolve: its chain)
    ID3D12Resource* room = mvvRoom.load(std::memory_order_relaxed);
    if (!s.writesKnown) {  // (it may have written the room unseen: refused like a known write)
        mvvUnknownWrites.fetch_add(1, std::memory_order_relaxed);
        mvvMaybe.store(stamp, std::memory_order_relaxed);
    }
    for (uint32_t i = 0; i < s.liveWroteN; ++i)
        if (room && s.liveWrote[i] == room) mvvDirty.store(stamp, std::memory_order_relaxed);
}

void mvv_wrote_body(const void* r) {
    if (ownCalls) return;
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    if (mvvResolved.load(std::memory_order_relaxed) == stamp && r == mvvRoom.load(std::memory_order_relaxed))
        mvvDirty.store(stamp, std::memory_order_relaxed);
}

// The depth room's last submitted write (deferred_capture's sequence; 0: none seen).
uint64_t room_write_seq(const void* room) {
    AcquireSRWLockShared(&closedLock);
    const auto it = roomWriteSeq.find(room);
    const uint64_t v = it == roomWriteSeq.end() ? 0 : it->second;
    ReleaseSRWLockShared(&closedLock);
    return v;
}
// Why the depth room may no longer be this frame's (null: it is). (no lock)
const char* room_stale(uint32_t now) {
    if (mvvDirty.load(std::memory_order_relaxed) == now)
        return "the depth room written again after the resolve (a copy, clear, target or dispatch; the next frame's?)";
    if (mvvMaybe.load(std::memory_order_relaxed) == now)
        return "a dispatch after the resolve whose writes weren't all known (it may have written the depth room)";
    if (mvvAliased.load(std::memory_order_relaxed) == now)
        return "an aliasing barrier named the depth room after the resolve";
    return nullptr;
}

void mvv_aliasing(const D3D12_RESOURCE_BARRIER& b) {
    if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_ALIASING) return;
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    if (mvvResolved.load(std::memory_order_relaxed) != stamp) return;
    ID3D12Resource* room = mvvRoom.load(std::memory_order_relaxed);
    const bool any = !b.Aliasing.pResourceBefore && !b.Aliasing.pResourceAfter;
    if (room && (any || b.Aliasing.pResourceBefore == room || b.Aliasing.pResourceAfter == room))
        mvvAliased.store(stamp, std::memory_order_relaxed);
}

void mvv_resolve(List* l, ListState& s) {
    if (!mvv_on() || ownCalls || !s.gamePso || !is_active() || !device) return;
    const std::shared_ptr<const MsaaPipe> pipe = msaa_pipe(s.gamePso);
    if (!pipe || !pipe->shape.found) return;
    std::lock_guard<std::mutex> lock(mvv.lock);
    // (made at xrEndFrame only: no compile or object made on the game's recording thread)
    if (!mvv.ready || mvv.device != device.Get() || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || s.renderPass)
        return;
    const dxil::MsaaResolveShape& r = pipe->shape;
    const std::shared_ptr<const RootShape> shape = shape_of(s.computeRoot);
    int cbParam = -1;
    for (size_t i = 0; shape && i < shape->params.size() && i < 64; ++i) {
        const TableShape& ts = shape->params[i];
        if (ts.rootCbv && ts.cbvReg == r.cbReg && ts.cbvSpace == r.cbSpace && s.computeKind[i] == 3)
            cbParam = static_cast<int>(i);
    }
    const uint32_t n = std::min<uint32_t>((r.cbSize + 15) / 16, 32);
    const auto refuse = [&](const char* why) {
        if (mvv.said.first(reinterpret_cast<uintptr_t>(why)))
            logf("d3d12 multiview: framegen msaa vectors: the resolve (cs %016llx) NOT recorded: %s",
                 static_cast<unsigned long long>(pipe->hash), why);
    };
    if (cbParam < 0 || !s.computeVa[cbParam]) return refuse("its constant buffer isn't a root CBV we saw bound");
    if (s.computeVa[cbParam] & 255) return refuse("its root CBV's address isn't 256-byte aligned");
    if (r.offsetRow < 0 || r.inverse < 0 || r.previous < 0 || static_cast<uint32_t>(r.offsetRow) >= n ||
        static_cast<uint32_t>(r.inverse) + 4 > n || static_cast<uint32_t>(r.previous) + 4 > n || r.offsetComp < 0 ||
        r.offsetComp > 2)
        return refuse("its viewport, inverse or previous rows are past its constant buffer's 32 rows");
    ID3D12Resource* room =
        nullptr;  // (the depth it reads: one sample, R32F, with mips: the game's depth for its passes)
    for (uint32_t i = 0; i < s.liveReadN && !room; ++i) {
        ID3D12Resource* rd = static_cast<ID3D12Resource*>(const_cast<void*>(s.liveRead[i]));
        Room info{};
        if (rd && room_of(rd, &info) && info.samples == 1 && info.mips > 1 &&
            (info.format == DXGI_FORMAT_R32_FLOAT || info.format == DXGI_FORMAT_R32_TYPELESS))
            room = rd;
    }
    if (!room) return refuse("it reads no one-sample R32F depth room with mips");
    Geometry g;
    if (!geometry_now(g) || !g.eyeW) return refuse("no eye size yet");
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    const uint32_t packed = static_cast<uint32_t>(r.offsetRow) | static_cast<uint32_t>(r.inverse) << 8 |
                            static_cast<uint32_t>(r.previous) << 16 | (r.yUp ? 1u : 0u) << 24;
    const float half = g.eyeW * 0.5f;
    uint32_t k[4] = {stamp, packed, n | static_cast<uint32_t>(r.offsetComp) << 8, 0};
    std::memcpy(&k[3], &half, 4);
    if (mvvRoom.exchange(room) != room)
        logf(
            "d3d12 multiview: framegen msaa vectors: the resolve (cs %016llx) reads the depth room %p; its rows %d "
            "(viewport, from component %d), %d (inverse), %d (previous) of %u, NDC y %s, recorded at each resolve",
            static_cast<unsigned long long>(pipe->hash), static_cast<void*>(room), r.offsetRow, r.offsetComp, r.inverse,
            r.previous, n, r.yUp ? "up" : "down");
    D3D12_RESOURCE_BARRIER b{};
    Own own;
    psoOriginal(l, mvv.rowsPso.Get());
    computeRootSigOriginal(l, mvv.rowsRoot.Get());
    computeCbvOriginal(l, 0, s.computeVa[cbParam]);
    computeConstsOriginal(l, 1, 4, k, 0);
    b.Transition = {mvv.rows.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    barrierOriginal(l, 1, &b);
    computeUavOriginal(l, 2, mvv.rows->GetGPUVirtualAddress());
    dispatchOriginal(l, 1, 1, 1);
    b.Transition = {mvv.rows.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON};
    barrierOriginal(l, 1, &b);
    restore_compute(l, s);  // (the game's pipeline, root and arguments as they were)
    mvvResolved.store(stamp, std::memory_order_relaxed);
    ++mvv.captures, ++mvv.secSeen[6];
}

}  // namespace impl

void set_msaa_vectors(bool on, uint32_t cockpitCm, uint32_t limitPpm, uint32_t cutCm, uint32_t cutDeg) {
    limitPpm = limitPpm ? limitPpm : 1;
    const bool changed = (impl::mvvCockpitCm.exchange(cockpitCm) != cockpitCm) |
                         (impl::mvvLimitPpm.exchange(limitPpm) != limitPpm) |
                         (impl::mvvCutCm.exchange(cutCm) != cutCm) | (impl::mvvCutDeg.exchange(cutDeg) != cutDeg);
    if (changed && on && impl::msaaVectorsOn.load())
        logf(
            "d3d12 multiview: framegen msaa vectors: now the cockpit nearer than %u cm, the proof's limit %u ppm, a "
            "camera cut past %u cm or %u degrees a frame",
            cockpitCm, limitPpm, cutCm, cutDeg);
    if (on && !impl::msaaVectorsOn.load()) impl::mvvRearm.store(true);
    if (impl::msaaVectorsOn.exchange(on) == on) return;
    if (!on) return log_line("d3d12 multiview: framegen msaa vectors off (framegen_msaa_vectors=0)");
    logf(
        "d3d12 multiview: framegen msaa vectors ON (framegen_msaa_vectors=1; NOT proven for this game: its resolve's "
        "rows taken as a row-vector inverse view-projection of the frame and the frame before's view-projection; each "
        "frame checked on the GPU, last frame's inverse x this frame's previous within %.3g of the identity, %.0f eye "
        "px on the jitter terms; cockpit nearer than %u cm by the head alone; a camera cut past %u cm or %u degrees a "
        "frame shown as drawn)",
        impl::mvvLimitPpm.load() * 1e-6, static_cast<double>(impl::kMvvJitterPx), cockpitCm, cutCm, cutDeg);
}

void msaa_vectors_frame(const MsaaVectorsEye (&eyes)[2]) {
    using namespace impl;
    if (!mvv_on() || !is_active() || !device || !queue) return;
    const uint32_t now = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    std::unique_lock<std::mutex> lock(mvv.lock);
    const uint32_t wasStamp = mvv.wasStamp;
    float wasQ[2][4], wasP[2][3], wasTan[2][4];
    std::memcpy(wasQ, mvv.wasQ, sizeof(wasQ));
    std::memcpy(wasP, mvv.wasP, sizeof(wasP));
    std::memcpy(wasTan, mvv.wasTan, sizeof(wasTan));
    for (int e = 0; e < 2; ++e) {  // (this frame's poses: the frame before's for the next)
        std::memcpy(mvv.wasQ[e], eyes[e].q, sizeof(eyes[e].q));
        std::memcpy(mvv.wasP[e], eyes[e].p, sizeof(eyes[e].p));
        std::memcpy(mvv.wasTan[e], eyes[e].tan, sizeof(eyes[e].tan));
    }
    mvv.wasStamp = now;
    if (mvvRearm.exchange(false)) mvv.gate = MvvGate{};  // (the key just went on: proofs afresh)
    if (!mvv_setup()) return;
    read_proofs();
    second();
    ID3D12Resource* room = mvvRoom.load(std::memory_order_relaxed);
    Geometry g;
    D3D12_RESOURCE_STATES st{};
    const char* stateWhy = nullptr;
    if (mvvResolved.load(std::memory_order_relaxed) != now) return not_made("no resolve of this frame recorded");
    if (wasStamp != now - 1) return not_made("the poses of the frame before not kept (a frame without this path)");
    if (!room) return not_made("no depth room known");
    if (const char* stale = room_stale(now)) return not_made(stale);
    const uint64_t seqBefore = room_write_seq(room);
    if (!closed_state_on_queue(room, 0, queue.Get(), st, stateWhy) || stateWhy)
        return not_made(stateWhy ? stateWhy : "no closed list left the depth room a state");
    if (!geometry_now(g) || !g.eyeW || !g.eyeH) return not_made("no eye size yet");
    Mvv::Lst& L = mvv.lists[mvv.nextList];
    const uint32_t listAt = mvv.nextList;
    const uint32_t proofAt = mvv.nextProof;
    const uint64_t done = mvv.fence->GetCompletedValue();
    if (done < L.value) return not_made("our lists still in flight (none free; never waited for)");
    if (mvv.proofs[proofAt].pending) return not_made("our proof slots all in flight (never waited for)");
    const uint32_t w = g.eyeW, h = g.eyeH;
    const bool allowed = mvv_gate_allowed(mvv.gate, kMvvStreak, now);
    float terms[2][2] = {};
    bool termsKnown[2] = {};  // (the drawn projection's: the warp's own distance, as framegen_view hands them)
    {
        std::lock_guard<std::mutex> p(proj.seqLock);
        for (int e = 0; e < 2; ++e) {
            termsKnown[e] = proj.termsKnown[e];
            terms[e][0] = static_cast<float>(proj.terms[e][0]), terms[e][1] = static_cast<float>(proj.terms[e][1]);
        }
    }
    // The jitter's change between the frames (render px, before - now), where the drawn projection's offsets are known:
    // the camera's vectors from jittered matrices carry it, the game's own (an upscaler's) never do.
    float jitterChange[2][2] = {};
    bool jitterKnown = true;
    {
        std::lock_guard<std::mutex> p(proj.seqLock);
        const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
        for (int e = 0; e < 2; ++e) {
            float jn[2], jb[2];
            if (proj.fgSeq[e].at(f, jn) && proj.fgSeq[e].at(f - 1, jb))
                jitterChange[e][0] = jb[0] - jn[0], jitterChange[e][1] = jb[1] - jn[1];
            else
                jitterKnown = false;
        }
    }
    if (!jitterKnown && mvv.said.first(0x6a17))
        log_line(
            "d3d12 multiview: framegen msaa vectors: the drawn jitter not known (no projection read): vectors keep "
            "the jitter's change between frames, if the game's matrices are jittered");
    int at[2] = {-1, -1};
    {
        std::lock_guard<std::mutex> f(fg.lock);
        if (fg_shed_check()) return not_made("the memory guard sheds (frame generation's rings let go)");
        for (int e = 0; e < 2; ++e) {
            FgView& v = fg.views[e];
            at[e] = fg_entry_for_copy(v);
            if (at[e] < 0) return not_made("every ring entry is leased by the frame generator (none free)");
            FgEntry& en = v.ring[at[e]];
            en.tag.made = false;
            const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            const D3D12_RESOURCE_FLAGS uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (!fg_texture(en.motion, w, h, DXGI_FORMAT_R16G16_FLOAT, rest, uav) ||
                !fg_texture(en.depth, w, h, DXGI_FORMAT_R32_FLOAT, rest, uav))
                return not_made("a ring texture of ours not made (the memory guard, or a format D3D12 refused)");
            if (en.reactive) {
                vram_unmade(kVramFramegen, alloc_bytes(device.Get(), en.reactive->GetDesc()));
                bury(std::move(en.reactive));
            }
        }
        Own own;
        L.a->Reset();
        L.l->Reset(L.a.Get(), nullptr);
        ID3D12GraphicsCommandList* cl = L.l.Get();
        const bool moveRoom = (st & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
        D3D12_RESOURCE_BARRIER to[7] = {}, back[7] = {};
        UINT nb = 0;
        const auto pair = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b2) {
            to[nb].Transition = {r, 0, a, b2};
            back[nb++].Transition = {r, 0, b2, a};
        };
        // (a read state keeps its bits; a write state, the game's UAV say, moves to a read alone and back)
        const D3D12_RESOURCE_STATES read =
            (st & ~D3D12_RESOURCE_STATE_GENERIC_READ)
                ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                : static_cast<D3D12_RESOURCE_STATES>(st | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (moveRoom) pair(room, st, read);
        pair(mvv.rows.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        to[nb].Transition = {mvv.proof.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        back[nb++].Transition = {mvv.proof.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                 D3D12_RESOURCE_STATE_COPY_SOURCE};
        for (int e = 0; e < 2; ++e) {
            FgEntry& en = fg.views[e].ring[at[e]];
            pair(en.motion.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            pair(en.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        cl->ResourceBarrier(nb, to);
        ID3D12DescriptorHeap* heaps[] = {mvv.heap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetPipelineState(mvv.vecPso.Get());
        cl->SetComputeRootSignature(mvv.vecRoot.Get());
        cl->SetComputeRootShaderResourceView(1, mvv.rows->GetGPUVirtualAddress());
        cl->SetComputeRootUnorderedAccessView(4, mvv.proof->GetGPUVirtualAddress());
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2DArray.MipLevels = 1;
        sv.Texture2DArray.ArraySize = 1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        const float cockpit = mvvCockpitCm.load() * 0.01f, limit = mvvLimitPpm.load() * 1e-6f;
        for (int e = 0; e < 2; ++e) {
            FgEntry& en = fg.views[e].ring[at[e]];
            const uint32_t base = (listAt * 2 + e) * 3;
            D3D12_CPU_DESCRIPTOR_HANDLE c = mvv.heap->GetCPUDescriptorHandleForHeapStart();
            c.ptr += static_cast<SIZE_T>(base) * mvv.step;
            srvOriginal(device.Get(), room, &sv, c);
            c.ptr += mvv.step;
            uv.Format = DXGI_FORMAT_R16G16_FLOAT;
            uavOriginal(device.Get(), en.motion.Get(), nullptr, &uv, c);
            c.ptr += mvv.step;
            uv.Format = DXGI_FORMAT_R32_FLOAT;
            uavOriginal(device.Get(), en.depth.Get(), nullptr, &uv, c);
            D3D12_GPU_DESCRIPTOR_HANDLE gpu = mvv.heap->GetGPUDescriptorHandleForHeapStart();
            gpu.ptr += static_cast<UINT64>(base) * mvv.step;
            const MvvHead head = mvv_head(eyes[e].q, eyes[e].p, wasQ[e], wasP[e]);
            MvvConsts k = mvv_consts(now, static_cast<uint32_t>(e), true, termsKnown[e], w, h, cockpit, kMvvJitterPx,
                                     limit, terms[e], eyes[e].tan, wasTan[e], head);
            mvv_cut_limits(k, mvvCutCm.load() * 0.01f, static_cast<float>(mvvCutDeg.load()), jitterChange[e]);
            cl->SetComputeRoot32BitConstants(0, kMvvConsts, &k, 0);
            cl->SetComputeRootDescriptorTable(2, gpu);
            gpu.ptr += mvv.step;
            cl->SetComputeRootDescriptorTable(3, gpu);
            cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        }
        cl->ResourceBarrier(nb, back);
        cl->CopyBufferRegion(mvv.proofBack.Get(), static_cast<UINT64>(proofAt) * kMvvProofBytes, mvv.proof.Get(), 0,
                             kMvvProofBytes);
        D3D12_RESOURCE_BARRIER rest{};
        rest.Transition = {mvv.proof.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
        cl->ResourceBarrier(1, &rest);
        cl->Close();
        for (int e = 0; e < 2; ++e) {  // (its tags now; handed only once our list is submitted, below)
            FgView& v = fg.views[e];
            FgEntry& en = v.ring[at[e]];
            en.w = w, en.h = h;
            en.tag.frame = frames.load(std::memory_order_relaxed) + 1;
            en.tag.seq = ++v.seq;
            en.tag.reset = false;
            en.projFrame = en.tag.frame;
            en.density[0] = en.density[1] = 1;
            en.reactiveBits = 0;
            std::memset(en.base, 0, sizeof(en.base));
            en.formats[0] = en.oursFormats[0] = DXGI_FORMAT_R32_FLOAT;
            en.formats[1] = en.oursFormats[1] = DXGI_FORMAT_R16G16_FLOAT;
            en.formats[2] = en.oursFormats[2] = 0;
            en.depthStaged = false;
            en.reactiveWhy = "none under the game's MSAA";
            en.scaled = false;
            en.scale[0] = en.scale[1] = 1;
            en.frameMs = 0;
        }
    }
    // (looked at again right before the submission: a write recorded or submitted while ours was recorded refuses it;
    // the list is left closed, never run, and made again next frame)
    const char* lateStale = room_stale(now);
    if (!lateStale && room_write_seq(room) != seqBefore)
        lateStale = "a list writing the depth room was submitted while ours was recorded";
    if (lateStale) return not_made(lateStale);
    const uint64_t value = ++mvv.fenceValue;
    L.value = value;
    mvv.proofs[proofAt] = {value, now, true};
    mvv.nextList = (listAt + 1) % kMvvLists;
    mvv.nextProof = (proofAt + 1) % kMvvProofSlots;
    ++mvv.made, ++mvv.secSeen[2];
    const ComPtr<ID3D12GraphicsCommandList> run = L.l;
    const ComPtr<ID3D12Fence> fence = mvv.fence;
    const bool firstHand = allowed && !mvv.handSaid;
    mvv.handSaid |= allowed;
    if (allowed) {
        ++mvv.handed, ++mvv.secSeen[3];
    } else {
        ++mvv.held, ++mvv.secSeen[4];
        mvv.heldWhy.add(mvv_gate_why(mvv.gate, kMvvStreak, now));
    }
    lock.unlock();  // (no lock of ours across the submission)
    {
        Own own;
        ID3D12CommandList* ours[] = {run.Get()};
        queue->ExecuteCommandLists(1, ours);
        queue->Signal(fence.Get(), value);
    }
    if (!allowed) return;
    {
        std::lock_guard<std::mutex> f(fg.lock);
        for (int e = 0; e < 2; ++e) {
            FgView& v = fg.views[e];
            v.ring[at[e]].tag.made = true;
            v.next = (at[e] + 1) % kFgRing;
            v.lastMade = v.ring[at[e]].tag.frame;
            ++fg.eyeCopies, ++fg.secEye;
        }
    }
    if (firstHand)
        logf(
            "d3d12 multiview: framegen msaa vectors: first frame handed (stamp %u, %ux%u an eye, RG16F render px by "
            "the "
            "camera, the head's motion in; depth R32F %s; after %u proofs in a row): the focus views get none (moved "
            "by the eye's vectors)",
            now, w, h,
            termsKnown[0] && termsKnown[1] ? "with the drawn projection's terms" : "without terms (not handed)",
            kMvvStreak);
}

}  // namespace simqvfr::mv12
