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
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/framegen.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/logic_msaa_vectors.h"
#include "engine/multiview/logic_msaa_vectors_log.h"
#include "engine/multiview/msaa_vectors_shader.h"
#include "engine/multiview/msaa_vectors_tests.h"
#include "engine/multiview/object_volumes.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <thread>
#include <vector>

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> mvvResolveSeen{false};  // (the object volumes' gate: a resolve recorded this session)

std::atomic<bool> msaaVectorsOn{false};

namespace {

constexpr int kMvvLists = 3, kMvvProofSlots = 8, kMvvCopyLists = 4;
constexpr uint32_t kMvvStreak = 3;  // proofs in a row read back before vectors are handed
constexpr float kMvvJitterPx = 2;   // the jitter terms' allowance, eye px
constexpr uint32_t kMvvProofBytes = 2 * kMvvProofEyeBytes;
constexpr UINT kMvvCopySlots = kMvvLists * 2 * 3;  // our heap: the vectors pass's tables first, then the copies' (2 x 4)

std::atomic<ID3D12Resource*> mvvRoom{nullptr};  // the depth room the resolve reads (one sample, R32F, mips)
std::atomic<uint32_t> mvvResolved{0};          // the stamp a resolve (its rows and depth copy) was recorded in
std::atomic<uint32_t> mvvCockpitCm{150}, mvvLimitPpm{1000}, mvvCutCm{300}, mvvCutDeg{20};
std::atomic<bool> mvvWatching{false};  // this frame's copies recorded, their lists' submissions counted

// Our passes compiled once, on a thread of their own (D3DCompile at O3 never on the game's threads): 0 not asked,
// 1 compiling, 2 done, 3 failed. The blobs are device-free; everything else is made per device.
std::atomic<int> mvvCompiled{0};
ComPtr<ID3DBlob> mvvRowsBlob, mvvVecBlob, mvvCopyBlob;  // (written before mvvCompiled is 2, read after)
std::atomic<bool> mvvRearm{false};                      // the key just went on: the proofs start afresh
std::atomic<bool> mvvFramegenOffSaid{false}, mvvReadRoomForTests{false};

struct Mvv {
    std::mutex lock;
    ID3D12Device* device = nullptr;  // (identity: the device everything below was made on)
    bool tried = false, ready = false;
    std::string why = "not made yet";
    ComPtr<ID3D12RootSignature> rowsRoot, vecRoot, copyRoot;
    ComPtr<ID3D12PipelineState> rowsPso, vecPso, copyPso;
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
        float drawn[2][2] = {};  // the drawn jitter's change it was made with (before - now, px), each eye's
        bool drawnKnown[2] = {};
    } proofs[kMvvProofSlots];
    uint32_t nextList = 0, nextProof = 0, lastList = 0;
    // Our copies of the depth room's mip 0, one per frame parity, made at the frame's end for `copyRoom` at its size,
    // resting in NON_PIXEL_SHADER_RESOURCE; their descriptors in one of two sets (a new set at each remake).
    ComPtr<ID3D12Resource> copy[2];
    ID3D12Resource* copyRoom = nullptr;  // (identity only, with its generation: a room made again isn't it)
    uint64_t copyRoomGen = 0;
    UINT64 copyW = 0;
    UINT copyH = 0, copySet = 0;
    // A set given up at a remake is used again only once our fence passed a value signalled after it (a second remake
    // within a few frames waits), never while the game's lists that bound it may run.
    bool setPending[2] = {};
    uint32_t setLeft[2] = {};  // (the stamp it was given up in)
    uint64_t setRetire[2] = {};
    // The depth room the latest resolve read (under the lock, with its generation: checked again before any use).
    ID3D12Resource* roomNow = nullptr;
    int inverseRow = -1, previousRow = -1;  // (the resolve's, as last recorded: the object volumes' camera)
    int offsetRow = -1, offsetComp = 0;     // (... its viewport offset: each eye's place in the depth copy)
    bool cutSeen = false;                   // (the last proof read back saw a camera cut: the volumes' line once)
    ComPtr<ID3D12Resource> volKeep[2];      // (each eye's camera vectors kept before the volumes, put back if unproven)
    bool keepSaid = false;                  // (the "no copy" line once a run of them)
    uint64_t roomGen = 0;
    uint32_t roomStamp = 0;  // (the frame it was read in, recorded or refused)
    // This frame's copies: the game's lists they were recorded in, and how often and where each was submitted since.
    struct CopyList {
        const void* list = nullptr;  // (identity only)
        uint64_t gen = 0;            // its recording (ListState::recordGen)
        uint32_t submits = 0;
        const void* queue = nullptr;
        bool otherQueue = false;
    } copyLists[kMvvCopyLists];
    uint32_t copyStamp = 0, copyN = 0, copyEyes = 0;  // (copyEyes: the resolves recorded this frame)
    bool copyOverflow = false;
    // An old device's objects, held until its fence passed their last list (or the device was removed).
    struct Old {
        ComPtr<ID3D12Fence> fence;
        uint64_t last = 0;
        std::vector<ComPtr<IUnknown>> objects;
    };
    std::vector<Old> graveyard;
    // The poses of the frame before (its stamp), each eye's.
    uint32_t wasStamp = 0;
    float wasQ[2][4] = {}, wasP[2][3] = {}, wasTan[2][4] = {};
    // The proofs read back.
    MvvGate gate;
    uint64_t proven = 0, unknown = 0, captures = 0, made = 0, handed = 0, held = 0, notMade = 0;
    float worst = 0;
    MvlReasons unknownWhy, notMadeWhy, heldWhy, secNotMadeWhy;
    uint64_t jitter[5] = {}, secJitter[5] = {};
    uint32_t jitterSaid = 0;  // (each verdict's first line once)
    const char* lastNotMade = nullptr;
    int failuresSaid = 0;
    bool handSaid = false, alignSaid = false;
    SeenOnce<uint64_t, 32> said;
    ULONGLONG secondAt = 0;
    uint64_t secSeen[7] = {};
};
Mvv mvv;
std::atomic<size_t> mvvGraveyardN{0};  // (mvv.graveyard's size, read without the lock)

// A new session's device: everything of the old one let go once its lists ran (never waited for), the proofs afresh.
// (under mvv.lock)
void mvv_reset_for(ID3D12Device* d) {
    {
        std::vector<ComPtr<IUnknown>> held = {mvv.rowsRoot, mvv.vecRoot,   mvv.copyRoot, mvv.rowsPso,
                                              mvv.vecPso,   mvv.copyPso,   mvv.rows,     mvv.proof,
                                              mvv.proofBack, mvv.heap,     mvv.copy[0],  mvv.copy[1]};
        for (const auto& l : mvv.lists) held.push_back(l.a), held.push_back(l.l);
        held.push_back(mvv.volKeep[0]), held.push_back(mvv.volKeep[1]);
        const uint64_t completed = mvv.fence ? mvv.fence->GetCompletedValue() : UINT64_MAX;
        if (mvv.fence && !mvv_old_releasable(completed, mvv.fenceValue)) {
            logf(
                "d3d12 multiview: framegen msaa vectors: the old device's lists not finished (fence %llu of %llu): "
                "its objects held until they are",
                static_cast<unsigned long long>(completed), static_cast<unsigned long long>(mvv.fenceValue));
            mvv.graveyard.push_back({mvv.fence, mvv.fenceValue, std::move(held)});
            mvvGraveyardN.store(mvv.graveyard.size(), std::memory_order_relaxed);
        }
    }
    mvv.rowsRoot.Reset(), mvv.vecRoot.Reset(), mvv.copyRoot.Reset();
    mvv.rowsPso.Reset(), mvv.vecPso.Reset(), mvv.copyPso.Reset();
    mvv.rows.Reset(), mvv.proof.Reset(), mvv.proofBack.Reset(), mvv.heap.Reset(), mvv.fence.Reset();
    mvv.copy[0].Reset(), mvv.copy[1].Reset();
    mvv.volKeep[0].Reset(), mvv.volKeep[1].Reset();
    mvv.copyRoom = nullptr, mvv.copyRoomGen = 0, mvv.copyW = 0, mvv.copyH = 0;
    mvv.copyStamp = mvv.copyN = mvv.copyEyes = 0;
    mvv.roomNow = nullptr, mvv.roomGen = 0, mvv.roomStamp = 0;
    mvv.inverseRow = mvv.previousRow = -1, mvvResolveSeen.store(false);
    for (int i = 0; i < 2; ++i) mvv.setPending[i] = false, mvv.setRetire[i] = 0;
    mvvWatching.store(false);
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

// (under mvv.lock)
void sweep_graveyard() {
    for (auto it = mvv.graveyard.begin(); it != mvv.graveyard.end();)  // (an old device's, once its lists ran)
        if (mvv_old_releasable(it->fence->GetCompletedValue(), it->last)) {
            log_line("d3d12 multiview: framegen msaa vectors: the old device's lists finished: its objects let go");
            it = mvv.graveyard.erase(it);
        } else {
            ++it;
        }
    mvvGraveyardN.store(mvv.graveyard.size(), std::memory_order_relaxed);
}

// (under mvv.lock; at xrEndFrame only, never at the game's recording)
bool mvv_setup() {
    sweep_graveyard();
    if (device.Get() != mvv.device) mvv_reset_for(device.Get());
    if (mvv.ready) return true;
    if (mvv.tried || !device) return false;
    int was = 0;
    if (mvvCompiled.compare_exchange_strong(was, 1)) {
        std::thread([] {
            ComPtr<ID3DBlob> rowsCs, vecCs, copyCs, errors;
            const bool ok =
                SUCCEEDED(D3DCompile(kMvvRowsCs, sizeof(kMvvRowsCs) - 1, "mv12_mvv_rows", nullptr, nullptr, "main",
                                     "cs_5_0", 0, 0, &rowsCs, &errors)) &&
                SUCCEEDED(D3DCompile(kMvvVectorsCs, sizeof(kMvvVectorsCs) - 1, "mv12_mvv_vectors", nullptr, nullptr,
                                     "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vecCs, &errors)) &&
                SUCCEEDED(D3DCompile(kMvvCopyCs, sizeof(kMvvCopyCs) - 1, "mv12_mvv_copy", nullptr, nullptr, "main",
                                     "cs_5_0", 0, 0, &copyCs, &errors));
            mvvRowsBlob = rowsCs, mvvVecBlob = vecCs, mvvCopyBlob = copyCs;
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
    const ComPtr<ID3DBlob> rowsCs = mvvRowsBlob, vecCs = mvvVecBlob, copyCs = mvvCopyBlob;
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
    {  // the depth copy: the game's CBV b0, 4 constants b1, the depth room t0 (table), our copy u0 (table)
        D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
            uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER p[4] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[1].Constants = {1, 0, 4};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[2].DescriptorTable = {1, &srv};
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[3].DescriptorTable = {1, &uav};
        const D3D12_ROOT_SIGNATURE_DESC rd{4, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        blob.Reset();
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
            FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                IID_PPV_ARGS(&mvv.copyRoot))))
            return fail("the depth copy's root signature not made");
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
    pd.pRootSignature = mvv.copyRoot.Get();
    pd.CS = {copyCs->GetBufferPointer(), copyCs->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mvv.copyPso))))
        return fail("the depth copy's pipeline not made");
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, back{D3D12_HEAP_TYPE_READBACK};
    bd.Width = kMvvRowsBufferBytes;  // (after the slots: the object volumes' identity and camera translations)
    if (FAILED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&mvv.rows))))
        return fail("our rows buffer not made");
    bd.Width = kMvvProofBytes + 16;  // (then the object volumes' predicate words: kMvvProofPredicateAt)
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
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kMvvCopySlots + 8,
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
        "d3d12 multiview: framegen msaa vectors: set up (the rows pass and the depth copy at the game's resolve, the "
        "vectors pass at the frame's end on a list of ours; 3 lists, 8 proof slots, our own fence)");
    return true;
}

// The proofs whose list has run (never a wait: a slot not reached stays for the next frame; `done` our fence's
// completed value, never a removed device's). (under mvv.lock)
void read_proofs(uint64_t done) {
    int order[kMvvProofSlots], n = 0;  // (the slots done, by their stamps: the gate takes them in frame order)
    for (int i = 0; i < kMvvProofSlots; ++i)
        if (mvv.proofs[i].pending && mvv_fence_passed(done, mvv.proofs[i].value)) order[n++] = i;
    std::sort(order, order + n, [](int a, int b) { return mvv.proofs[a].stamp < mvv.proofs[b].stamp; });
    for (int k = 0; k < n; ++k) {
        const int i = order[k];
        Mvv::Proof& p = mvv.proofs[i];
        p.pending = false;
        uint32_t w[2][8];  // (per eye: verdict, worst, stamps; the jitter's verdict, the change carried x, y)
        std::memcpy(w, mvv.proofMapped + static_cast<size_t>(i) * kMvvProofBytes, sizeof(w));
        float worst[2], carried[2][2];
        for (int e = 0; e < 2; ++e) {
            std::memcpy(&worst[e], &w[e][1], 4);
            std::memcpy(carried[e], &w[e][5], 8);
            const uint32_t jv = w[e][4] >= 1 && w[e][4] <= 4 ? w[e][4] : 0;
            ++mvv.jitter[jv], ++mvv.secJitter[jv];
            if (jv && !(mvv.jitterSaid >> jv & 1)) {
                mvv.jitterSaid |= 1u << jv;
                char drawn[64] = "not known";
                if (p.drawnKnown[e])
                    std::snprintf(drawn, sizeof(drawn), "%.3f,%.3f px", p.drawn[e][0], p.drawn[e][1]);
                logf(
                    "d3d12 multiview: framegen msaa vectors: jitter: frame stamp %u eye %d: the resolve's matrices "
                    "carry %.3f,%.3f px of change (before - now), the drawn %s: %s",
                    p.stamp, e, carried[e][0], carried[e][1], drawn, mvv_jitter_name(jv));
            }
        }
        const bool ok = w[0][0] == 1 && w[1][0] == 1;
        mvv.worst = std::max({mvv.worst, worst[0], worst[1]});
        mvv_gate_proof(mvv.gate, p.stamp, ok);
        if (ok) {
            ++mvv.proven, ++mvv.secSeen[0];
            mvv.cutSeen = false;
            continue;
        }
        ++mvv.unknown, ++mvv.secSeen[1];
        const uint32_t bits = w[0][0] != 1 ? w[0][0] : w[1][0];
        const bool cut = (bits & 16) != 0;
        if (cut && !mvv.cutSeen && vol_wanted())  // (once a cut: the camera's vectors were put back over the volumes)
            logf(
                "d3d12 multiview: object motion: frame stamp %u: the route saw a camera cut: no volumes, the frame "
                "shown as drawn",
                p.stamp);
        mvv.cutSeen = cut;
        if (cut) vol_cut(p.stamp);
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
    std::string unknown, notMade, held, notMadeNow;
    reasons_text(unknown, mvv.unknownWhy);
    reasons_text(notMade, mvv.notMadeWhy);
    reasons_text(held, mvv.heldWhy);
    reasons_text(notMadeNow, mvv.secNotMadeWhy);
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    logf(
        "d3d12 multiview: framegen msaa vectors: last second: proofs read back %llu proven, %llu NOT (each such frame "
        "shown as drawn); frames made %llu, handed %llu, held back %llu, not made %llu; resolves recorded (rows and depth copied) %llu; worst "
        "term %.3g; since on: not proven by reason: %s; held back by reason: %s; not made by reason: %s; the jitter "
        "by the matrices (eyes): taken out %llu, none carried %llu, not the drawn (kept) %llu, unread %llu; not made "
        "this second by reason: %s",
        u(mvv.secSeen[0]), u(mvv.secSeen[1]), u(mvv.secSeen[2]), u(mvv.secSeen[3]), u(mvv.secSeen[4]),
        u(mvv.secSeen[5]), u(mvv.secSeen[6]), mvv.worst, unknown.c_str(), held.c_str(), notMade.c_str(),
        u(mvv.secJitter[kMvvJitterTaken]), u(mvv.secJitter[kMvvJitterNone]), u(mvv.secJitter[kMvvJitterDiffers]),
        u(mvv.secJitter[kMvvJitterUnread]), notMadeNow.c_str());
    mvv.secNotMadeWhy = MvlReasons{};
    std::fill(std::begin(mvv.secSeen), std::end(mvv.secSeen), 0);
    std::fill(std::begin(mvv.secJitter), std::end(mvv.secJitter), 0);
    mvv.worst = 0;
}

// A reason a frame got no vectors: counted, its first line once. (under mvv.lock)
void not_made(const char* why) {
    ++mvv.notMade, ++mvv.secSeen[5];
    mvv.lastNotMade = why;
    mvv.secNotMadeWhy.add(why);
    if (mvv.notMadeWhy.add(why))
        logf("d3d12 multiview: framegen msaa vectors: a frame NOT made: %s (counted in the per-second line)", why);
}


// Our depth copies for the depth room this frame's resolve read, at its size (made at the frame's end, never at the
// game's recording), their descriptors in the other set once it is free; a frame whose copies are recorded keeps them
// until its own list is made. The room is looked up again by its generation first: one released (or made again at
// the same address) since is never touched. Null: ready. (under mvv.lock)
const char* copies_for(uint32_t now, uint64_t completed) {
    ID3D12Resource* room = mvv.roomNow;
    Room info{};
    if (!room || !room_of(room, &info) || info.generation != mvv.roomGen)
        return "the depth room was released since its resolve (our copies made for the next one)";
    if (mvv.copy[0] && mvv.copyRoom == room && mvv.copyRoomGen == info.generation && mvv.copyW == info.width &&
        mvv.copyH == info.height)
        return nullptr;
    if (mvv.copyStamp == now && mvv.copyN) return nullptr;  // (this frame's are in use: remade at the next end)
    const UINT next = mvv.copySet ^ 1;
    if (mvv.setPending[next] || !mvv_fence_passed(completed, mvv.setRetire[next]))
        return "our depth copies' other descriptor set still bound by lists that may run (a second remake soon after "
               "the first): made once our fence passes them";
    for (auto& c : mvv.copy)
        if (c) bury(std::move(c));  // (let go after the frames that may use it)
    Own own;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = info.width, d.Height = info.height;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R32_FLOAT;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    for (auto& c : mvv.copy)
        if (FAILED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d,
                                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                   IID_PPV_ARGS(&c)))) {
            mvv.copy[0].Reset(), mvv.copy[1].Reset();
            mvv.copyRoom = nullptr, mvv.copyRoomGen = 0;
            return "our depth copy not made (D3D12 refused it)";
        }
    mvv.setPending[mvv.copySet] = true, mvv.setLeft[mvv.copySet] = now;  // (its slots stay for lists in flight)
    mvv.copySet = next;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2DArray.MipLevels = 1;
    sv.Texture2DArray.ArraySize = 1;  // (slice 0, mip 0: the eyes as the game drew them)
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    for (int p = 0; p < 2; ++p) {
        D3D12_CPU_DESCRIPTOR_HANDLE c = mvv.heap->GetCPUDescriptorHandleForHeapStart();
        c.ptr += static_cast<SIZE_T>(kMvvCopySlots + mvv.copySet * 4 + p * 2) * mvv.step;
        srvOriginal(device.Get(), room, &sv, c);
        c.ptr += mvv.step;
        uavOriginal(device.Get(), mvv.copy[p].Get(), nullptr, &uv, c);
    }
    mvv.copyRoom = room, mvv.copyRoomGen = info.generation, mvv.copyW = info.width, mvv.copyH = info.height;
    logf(
        "d3d12 multiview: framegen msaa vectors: our depth copies made for the depth room %p (%llux%u R32F, 2 x %.1f "
        "MB, one per frame parity): copied at its resolve, read at the frame's end",
        static_cast<void*>(room), static_cast<unsigned long long>(info.width), info.height,
        static_cast<double>(info.width) * info.height * 4 / (1024.0 * 1024.0));
    return nullptr;
}
}  // namespace

// At the game's recognised resolve, in its list right after it: its rows into our buffer, and the eye's part of the
// depth room it reads (mip 0) into our copy of this frame's parity. Nothing of the game's moves: the room needs no
// barrier, because the game's resolve has just read it as a shader resource in this list, so it is in (or promoted to)
// a non-pixel shader read state here and every write before it in the list was settled by the game's own barriers;
// a state this list's barriers left that doesn't include that read refuses the copy.
void mvv_resolve(List* l, ListState& s) {
    if (!mvv_on() || ownCalls || !s.gamePso || !is_active() || !device) return;
    const std::shared_ptr<const MsaaPipe> pipe = msaa_pipe(s.gamePso);
    if (!pipe || !pipe->shape.found) return;
    std::lock_guard<std::mutex> lock(mvv.lock);
    // (made at xrEndFrame only: no compile or object made on the game's recording thread)
    if (!mvv.ready || mvv.device != device.Get() || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || s.renderPass)
        return;
    const dxil::MsaaResolveShape& r = pipe->shape;
    const auto refuseFirst = [&](const char* why) {
        if (mvv.said.first(reinterpret_cast<uintptr_t>(why)))
            logf("d3d12 multiview: framegen msaa vectors: the resolve (cs %016llx) NOT recorded: %s",
                 static_cast<unsigned long long>(pipe->hash), why);
    };
    // (the game's heaps put back after ours, its predication seen: the list state hooks follow both)
    if (!aaStateHooked) return refuseFirst("the lists' descriptor heaps and predication not followed yet");
    if (!s.heapN) return refuseFirst("its list's descriptor heaps not seen (set before the hooks went in)");
    if (s.predicated) return refuseFirst("it is predicated (it may not run: our copy after it would)");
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
    uint64_t roomGen = 0;
    for (uint32_t i = 0; i < s.liveReadN && !room; ++i) {
        ID3D12Resource* rd = static_cast<ID3D12Resource*>(const_cast<void*>(s.liveRead[i]));
        Room info{};
        if (rd && room_of(rd, &info) && info.samples == 1 && info.mips > 1 &&
            (info.format == DXGI_FORMAT_R32_FLOAT || info.format == DXGI_FORMAT_R32_TYPELESS))
            room = rd, roomGen = info.generation;
    }
    if (!room) {  // (what it reads, named once: where else the depth could come from)
        std::string reads;
        for (uint32_t i = 0; i < s.liveReadN; ++i) {
            ID3D12Resource* rd = static_cast<ID3D12Resource*>(const_cast<void*>(s.liveRead[i]));
            Room info{};
            const bool isRoom = rd && room_of(rd, &info);
            const D3D12_RESOURCE_DESC d = rd ? real_desc(rd) : D3D12_RESOURCE_DESC{};
            char one[160];
            std::snprintf(one, sizeof(one), "%s%p %llux%u fmt %d %u sample(s) %u mip(s)%s", reads.empty() ? "" : "; ",
                          static_cast<void*>(rd), static_cast<unsigned long long>(d.Width), d.Height,
                          static_cast<int>(d.Format), d.SampleDesc.Count, d.MipLevels, isRoom ? " (a room)" : "");
            reads += one;
        }
        if (mvv.said.first(0x7eadULL))
            logf(
                "d3d12 multiview: framegen msaa vectors: the resolve (cs %016llx) NOT recorded: it reads no one-sample "
                "R32F depth room with mips; it reads %s",
                static_cast<unsigned long long>(pipe->hash), reads.empty() ? "nothing recorded" : reads.c_str());
        return;
    }
    Geometry g;
    if (!geometry_now(g) || !g.eyeW) return refuse("no eye size yet");
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    const uint32_t packed = static_cast<uint32_t>(r.offsetRow) | static_cast<uint32_t>(r.inverse) << 8 |
                            static_cast<uint32_t>(r.previous) << 16 | (r.yUp ? 1u : 0u) << 24;
    const float half = g.eyeW * 0.5f;
    uint32_t k[4] = {stamp, packed, n | static_cast<uint32_t>(r.offsetComp) << 8, 0};
    std::memcpy(&k[3], &half, 4);
    if (mvvRoom.exchange(room) != room)  // (our copies made for it at the frame's end)
        logf(
            "d3d12 multiview: framegen msaa vectors: the resolve (cs %016llx) reads the depth room %p; its rows %d "
            "(viewport, from component %d), %d (inverse), %d (previous) of %u, NDC y %s, recorded at each resolve",
            static_cast<unsigned long long>(pipe->hash), static_cast<void*>(room), r.offsetRow, r.offsetComp, r.inverse,
            r.previous, n, r.yUp ? "up" : "down");
    mvv.roomNow = room, mvv.roomGen = roomGen, mvv.roomStamp = stamp;
    mvv.inverseRow = r.inverse, mvv.previousRow = r.previous, mvv.offsetRow = r.offsetRow, mvv.offsetComp = r.offsetComp;
    mvvResolveSeen.store(true, std::memory_order_relaxed);
    if (mvv.copyRoom != room || mvv.copyRoomGen != roomGen || !mvv.copy[0] || !mvv.copyRoot)
        return refuse("our depth copy isn't made for this depth room at its size yet (made at the frame's end)");
    D3D12_RESOURCE_STATES st{};
    if (state_in_flight(s, room, 0)) return refuse("a split barrier on the depth room begun and not ended in its list");
    if (state_in_list(s, room, 0, st) && !(st & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
        return refuse("its list left the depth room in a state without the non-pixel shader read");
    if (mvv.copyStamp != stamp) mvv.copyStamp = stamp, mvv.copyN = mvv.copyEyes = 0, mvv.copyOverflow = false;
    ++mvv.copyEyes;
    bool listed = false;
    for (uint32_t i = 0; i < mvv.copyN; ++i)
        listed = listed || (mvv.copyLists[i].list == l && mvv.copyLists[i].gen == s.recordGen);
    if (!listed) {
        if (mvv.copyN == kMvvCopyLists) {
            mvv.copyOverflow = true;
        } else {
            mvv.copyLists[mvv.copyN++] = {l, s.recordGen, 0, nullptr, false};
        }
    }
    mvvWatching.store(true, std::memory_order_relaxed);
    const int parity = static_cast<int>(stamp & 1);
    const uint32_t kc[4] = {static_cast<uint32_t>(r.offsetRow) | static_cast<uint32_t>(r.offsetComp) << 8, g.eyeW,
                            g.eyeH, 0};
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
    // (the depth copy: ours moves to UAV and back; the room is read as it is)
    b.Transition = {mvv.copy[parity].Get(), 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    barrierOriginal(l, 1, &b);
    ID3D12DescriptorHeap* heaps[] = {mvv.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    psoOriginal(l, mvv.copyPso.Get());
    computeRootSigOriginal(l, mvv.copyRoot.Get());
    computeCbvOriginal(l, 0, s.computeVa[cbParam]);
    computeConstsOriginal(l, 1, 4, kc, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = mvv.heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(kMvvCopySlots + mvv.copySet * 4 + parity * 2) * mvv.step;
    computeTableOriginal(l, 2, gpu);
    gpu.ptr += mvv.step;
    computeTableOriginal(l, 3, gpu);
    dispatchOriginal(l, (g.eyeW + 7) / 8, (g.eyeH + 7) / 8, 1);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    barrierOriginal(l, 1, &b);
    restore_after_ours(l, s);  // (the game's heaps, pipeline, root arguments and tables as they were)
    mvvResolved.store(stamp, std::memory_order_relaxed);
    ++mvv.captures, ++mvv.secSeen[6];
}

void mvv_submitted(const void* q, UINT n, ID3D12CommandList* const* cmds) {
    if (!mvvWatching.load(std::memory_order_relaxed) || !cmds) return;
    std::lock_guard<std::mutex> lock(mvv.lock);
    for (uint32_t c = 0; c < mvv.copyN; ++c) {
        Mvv::CopyList& e = mvv.copyLists[c];
        for (UINT i = 0; i < n; ++i) {
            if (cmds[i] != e.list) continue;
            uint64_t gen = 0;
            AcquireSRWLockShared(&listLock);
            if (const auto it = lists.find(reinterpret_cast<List*>(cmds[i])); it != lists.end() && it->second)
                gen = it->second->recordGen;
            ReleaseSRWLockShared(&listLock);
            if (gen != e.gen) continue;  // (recorded again since: not the recording that holds the copy)
            if (e.submits++ && e.queue != q) e.otherQueue = true;
            if (!e.queue) e.queue = q;
        }
    }
}

ComPtr<ID3D12Resource> mvv_rows_for_log(int& inverseRow, uint32_t stamp) {
    std::lock_guard<std::mutex> lock(mvv.lock);
    inverseRow = -1;
    // (this device's rows, written by a resolve of this very frame: else an old frame's camera, or an old device's)
    if (mvv.inverseRow < 0 || !mvv.rows || mvv.device != device.Get() || mvv.roomStamp != stamp ||
        mvvResolved.load(std::memory_order_relaxed) != stamp)
        return nullptr;
    inverseRow = mvv.inverseRow;
    return mvv.rows;
}

void mvv_room_released(const void* r) {
    ID3D12Resource* was = static_cast<ID3D12Resource*>(const_cast<void*>(r));
    mvvRoom.compare_exchange_strong(was, nullptr);  // (the logs' own; the copies go by the room's generation)
}

void mvv_sweep_old() {
    if (!mvvGraveyardN.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(mvv.lock);
    sweep_graveyard();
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
    // ([experiment] ace_object_motion: read-backs taken in, the next frame's draws armed; let go when the route stops)
    vol_frame(static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1),
              mvv_on() && is_active() && device && queue);
    if (msaaVectorsOn.load(std::memory_order_relaxed) && !opts.framegen) {
        mvvRearm.store(true);  // (the proofs afresh once frame generation is on)
        mvv_sweep_old();
        if (!mvvFramegenOffSaid.exchange(true))
            log_line(
                "d3d12 multiview: framegen msaa vectors: frame generation's inputs provider is off (its own 'framegen: "
                "inputs provider' line says why): nothing recorded or made");
        return;
    }
    if (!mvv_on() || !is_active() || !device || !queue) return mvv_sweep_old();  // (the key off: old objects still go)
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
    if (mvvRearm.exchange(false)) mvv.gate = MvvGate{};  // (the key just went on: the proofs afresh)
    // (the lists' heaps and predication followed: our copy needs both; put in again if another switch took them out)
    if (!aaStateHooked && aaListVtable) {
        const bool stateOn = aa_state_hooks(true);
        if (mvv.said.first(stateOn ? 0x5ea70001ULL : 0x5ea70000ULL))
            logf("d3d12 multiview: framegen msaa vectors: the list state hooks %s (the game's heaps put back after our "
                 "copy)",
                 stateOn ? "on" : "NOT on: no copy, no vectors");
    }
    if (!mvv_setup()) return;
    const uint64_t completed = mvv.fence->GetCompletedValue();
    if (mvv_device_removed(completed))
        return not_made("the device was removed (our fence answers UINT64_MAX): no proof read, nothing made");
    read_proofs(completed);
    second();
    {  // (a value after every game list submitted so far on our queue: a descriptor set given up frees once passed)
        const uint64_t marker = ++mvv.fenceValue;
        {
            Own own;
            queue->Signal(mvv.fence.Get(), marker);
        }
        for (int i = 0; i < 2; ++i)
            if (mvv.setPending[i] && now > mvv.setLeft[i]) mvv.setPending[i] = false, mvv.setRetire[i] = marker;
    }
    Geometry g;
    if (mvvResolved.load(std::memory_order_relaxed) != now || mvv.copyStamp != now || !mvv.copyN) {
        if (mvv.roomStamp == now)  // (a resolve of this frame read it: our copies for it, ready by the next)
            if (const char* why = copies_for(now, completed)) return not_made(why);
        return not_made("no resolve of this frame recorded (its rows and depth copy)");
    }
    if (mvv.copyEyes < 2) return not_made("both eyes' resolves not recorded this frame (one eye's depth would be old)");
    ID3D12Resource* room = mvv.roomNow;
    if (wasStamp != now - 1) return not_made("the poses of the frame before not kept (a frame without this path)");
    // (our copies belong to this frame only if every list holding them was submitted once, on our queue, and that call
    // returned before ours: then they run before ours)
    mvvWatching.store(false, std::memory_order_relaxed);
    if (mvv.copyOverflow) return not_made("this frame's copies in more lists than we follow (4)");
    for (uint32_t c = 0; c < mvv.copyN; ++c) {
        const Mvv::CopyList& e = mvv.copyLists[c];
        if (!e.submits) return not_made("a list holding this frame's depth copy not submitted by the frame's end");
        if (e.submits > 1) return not_made("a list holding this frame's depth copy submitted more than once");
        if (e.otherQueue || e.queue != queue.Get())
            return not_made("a list holding this frame's depth copy submitted on another queue than ours");
    }
    ID3D12Resource* depthIn = mvvReadRoomForTests.load(std::memory_order_relaxed) ? room : mvv.copy[now & 1].Get();
    if (!geometry_now(g) || !g.eyeW || !g.eyeH) return not_made("no eye size yet");
    Mvv::Lst& L = mvv.lists[mvv.nextList];
    const uint32_t listAt = mvv.nextList;
    const uint32_t proofAt = mvv.nextProof;
    if (!mvv_fence_passed(completed, L.value)) return not_made("our lists still in flight (none free; never waited for)");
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
    // The drawn jitter's change between the frames (render px, before - now), where the drawn projection's offsets are
    // known: taken out of the camera's vectors only where the matrices carry that same change (the pass reads it).
    float jitterChange[2][2] = {};
    bool drawnKnown[2] = {};
    {
        std::lock_guard<std::mutex> p(proj.seqLock);
        const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
        for (int e = 0; e < 2; ++e) {
            float jn[2], jb[2];
            if (proj.fgSeq[e].at(f, jn) && proj.fgSeq[e].at(f - 1, jb)) {
                jitterChange[e][0] = jb[0] - jn[0], jitterChange[e][1] = jb[1] - jn[1];
                drawnKnown[e] = true;
            }
        }
    }
    if (!(drawnKnown[0] && drawnKnown[1]) && mvv.said.first(0x6a17))
        log_line(
            "d3d12 multiview: framegen msaa vectors: the drawn jitter not known (no projection read): the matrices' "
            "own jitter is only reported, nothing taken out of the vectors");
    const bool volumesOn = vol_wanted();  // ([experiment] ace_object_motion: read once for this recording)
    if (!volumesOn)  // (the key off: the kept copies let go after the frames that may use them)
        for (ComPtr<ID3D12Resource>& k : mvv.volKeep)
            if (k) vram_unmade(kVramFramegen, alloc_bytes(device.Get(), k->GetDesc())), bury(std::move(k));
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
            // ([experiment] ace_object_motion: the volumes draw into the motion: a render target too)
            const D3D12_RESOURCE_FLAGS uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            const D3D12_RESOURCE_FLAGS motionFlags =
                volumesOn ? uav | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : uav;
            if (!fg_texture(en.motion, w, h, DXGI_FORMAT_R16G16_FLOAT, rest, motionFlags) ||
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
        D3D12_RESOURCE_BARRIER to[7] = {}, back[7] = {};
        UINT nb = 0;
        const auto pair = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b2) {
            to[nb].Transition = {r, 0, a, b2};
            back[nb++].Transition = {r, 0, b2, a};
        };
        // (our depth copy rests in NON_PIXEL_SHADER_RESOURCE: read as it is)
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
            srvOriginal(device.Get(), depthIn, &sv, c);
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
            mvv_cut_limits(k, mvvCutCm.load() * 0.01f, static_cast<float>(mvvCutDeg.load()), jitterChange[e],
                           drawnKnown[e]);
            cl->SetComputeRoot32BitConstants(0, kMvvConsts, &k, 0);
            cl->SetComputeRootDescriptorTable(2, gpu);
            gpu.ptr += mvv.step;
            cl->SetComputeRootDescriptorTable(3, gpu);
            cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        }
        cl->ResourceBarrier(nb, back);
        // ([experiment] ace_object_motion: the moving draws' volumes over the camera's vectors, an eye at a time; the
        // proof below reads its own buffer, not the motion)
        if (volumesOn && mvv.inverseRow >= 0 && mvv.previousRow >= 0) {
            const bool drawing = vol_drawing();  // (read once: a switch mid-frame takes the next frame)
            for (int e = 0; e < 2; ++e) {
                if (!termsKnown[e]) continue;  // (the depth's terms: the volumes' points)
                FgEntry& en = fg.views[e].ring[at[e]];
                VolCall vc;
                vc.list = cl, vc.eye = e, vc.now = now;
                vc.motion = en.motion.Get(), vc.depth = depthIn, vc.rows = mvv.rows.Get();
                vc.rect[2] = static_cast<int>(w), vc.rect[3] = static_cast<int>(h);
                vc.terms[0] = terms[e][0], vc.terms[1] = terms[e][1];
                const uint32_t slotAt = (static_cast<uint32_t>(e) * 2 + (now & 1)) * kMvvSlotBytes + 16;
                vc.nowOffset = slotAt + 16 * static_cast<uint32_t>(mvv.inverseRow + 4);
                vc.beforeOffset = slotAt + 16 * static_cast<uint32_t>(mvv.previousRow);
                vc.identityOffset = kMvvIdentityAt;
                vc.cameraOffset = kMvvCameraAt + (static_cast<uint32_t>(e) * 2 + (now & 1)) * 64;
                vc.fence = mvv.fence.Get(), vc.fenceValue = mvv.fenceValue + 1;  // (the value this list signals, below)
                vc.cockpitM = cockpit, vc.roomGen = mvv.roomGen;
                // (a frame the route shows as drawn, a camera cut among its reasons, keeps the camera's vectors: they
                // are kept before the volumes and put back when the eye's proof word says not proven, one source,
                // the route's own decision. apply() itself runs whole: its self-test and probe copies stay.)
                const bool keep = drawing && fg_texture(mvv.volKeep[e], w, h, DXGI_FORMAT_R16G16_FLOAT,
                                                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
                // (no copy to put back, the memory short: this eye gets no volume, said once a run of them)
                if (drawing && !keep && !std::exchange(mvv.keepSaid, true))
                    logf("d3d12 multiview: object motion: frame stamp %u eye %d: no copy of the camera's vectors made "
                         "(memory): no volumes for the eye",
                         now, e);
                if (keep) mvv.keepSaid = false;
                vc.mayDraw = keep;  // (the mode as read once this frame, and a copy kept)
                if (keep) vol_keep(cl, en.motion.Get(), mvv.volKeep[e].Get());
                vol_apply(vc);
                if (keep)
                    vol_put_back(cl, en.motion.Get(), mvv.volKeep[e].Get(), mvv.proof.Get(),
                                 kMvvProofPredicateAt + static_cast<UINT64>(e) * 8, D3D12_RESOURCE_STATE_COPY_SOURCE);
            }
            vol_after(cl, now, mvv.rows.Get(), kMvvRowsBytes, static_cast<uint32_t>(mvv.inverseRow), mvv.offsetRow,
                      mvv.offsetComp, mvv.roomGen);
        }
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
    const uint64_t value = ++mvv.fenceValue;
    L.value = value;
    Mvv::Proof& slot = mvv.proofs[proofAt];
    slot = Mvv::Proof{};
    slot.value = value, slot.stamp = now, slot.pending = true;
    std::memcpy(slot.drawn, jitterChange, sizeof(slot.drawn));
    slot.drawnKnown[0] = drawnKnown[0], slot.drawnKnown[1] = drawnKnown[1];
    mvv.nextList = (listAt + 1) % kMvvLists;
    mvv.nextProof = (proofAt + 1) % kMvvProofSlots;
    mvv.lastList = listAt;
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
    vol_submitted(queue.Get(), now);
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
            "the camera, the head's motion in; depth R32F %s; after %u proofs in a row): the focus views get none "
            "(moved by the eye's vectors)",
            now, w, h,
            termsKnown[0] && termsKnown[1] ? "with the drawn projection's terms" : "without terms (not handed)",
            kMvvStreak);
}

MsaaVectorsTestCounts msaa_vectors_counts_for_tests() {
    using namespace impl;
    std::lock_guard<std::mutex> lock(mvv.lock);
    MsaaVectorsTestCounts c;
    c.made = mvv.made, c.handed = mvv.handed, c.held = mvv.held, c.notMade = mvv.notMade;
    c.proven = mvv.proven, c.unknown = mvv.unknown, c.captures = mvv.captures;
    std::copy(std::begin(mvv.jitter), std::end(mvv.jitter), c.jitter);
    c.lastList = mvv.lastList;
    c.lastNotMade = mvv.lastNotMade;
    c.graveyard = mvv.graveyard.size();
    reasons_text(c.notMadeReasons, mvv.notMadeWhy);
    return c;
}
bool msaa_vectors_resolve_known_for_tests(const void* pso) {
    const std::shared_ptr<const impl::MsaaPipe> p = impl::msaa_pipe(pso);
    return p && p->shape.found;
}
void msaa_vectors_read_room_for_tests(bool on) {
    impl::mvvReadRoomForTests.store(on);
}

}  // namespace simqvfr::mv12
