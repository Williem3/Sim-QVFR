// Instance doubling: command signatures and the argument copy before a doubled ExecuteIndirect.
#include "engine/multiview/instance_doubling.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/d3d12_multiview_live_veil.h"
#include "engine/multiview/live_specks.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/logic_kept_lookup.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- instance doubling: command signatures, and the argument copy before a doubled ExecuteIndirect ----
SignatureFn signatureOriginal;
SRWLOCK signatureLock = SRWLOCK_INIT;
// One more for each signature recorded (under signatureLock): a thread's kept answers hold while it is unchanged.
std::atomic<uint64_t> signatureGen{0};
bool signature_layout(ID3D12CommandSignature* sig, IndirectLayout& out) {
    // (an ExecuteIndirect looks its signature up several times: the last few answers kept per thread, so the hooks'
    // threads don't take the shared lock and the map each time; a signature made since asks the map again)
    thread_local KeptLookup<ID3D12CommandSignature*, IndirectLayout> kept;
    return kept.get(sig, signatureGen.load(std::memory_order_acquire), out,
                    [](ID3D12CommandSignature* key, IndirectLayout& value, uint64_t& gen) {
                        AcquireSRWLockShared(&signatureLock);
                        const auto it = signatures.find(key);
                        const bool found = it != signatures.end();
                        if (found) value = it->second;
                        gen = signatureGen.load(std::memory_order_relaxed);  // (as of the map read)
                        ReleaseSRWLockShared(&signatureLock);
                        return found;
                    });
}

HRESULT STDMETHODCALLTYPE signatureHook(ID3D12Device* d, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                        ID3D12RootSignature* root, REFIID riid, void** out) {
    const HRESULT hr = signatureOriginal(d, desc, root, riid, out);
    if (FAILED(hr) || !desc || !out || !*out || ownCalls) return hr;
    IndirectLayout l = indirect_layout(*desc);
    l.root = root;
    AcquireSRWLockExclusive(&signatureLock);
    signatures[static_cast<ID3D12CommandSignature*>(*out)] = l;
    signatureGen.fetch_add(1, std::memory_order_release);  // (every thread's kept answers asked again)
    ReleaseSRWLockExclusive(&signatureLock);
    if (say(kSaySignature, 16))
        logf("d3d12 multiview: command signature %p: %s (stride %u B, %u B of arguments, %u argument(s) before it)%s",
             *out,
             l.kind == 1   ? "DRAW"
             : l.kind == 2 ? "DRAW_INDEXED"
                           : "no draw argument",
             l.stride, l.commandBytes, l.before,
             l.kind == 1 || l.kind == 2 ? ": under a twin its commands run from our copy, InstanceCount doubled"
                                        : ": its ExecuteIndirects are left as the game makes them");
    return hr;
}
constexpr uint32_t kArgBlock = 256;
constexpr uint32_t kArgMostBlocks = kArgBlocks / 16;  // one ExecuteIndirect's most (4 MB of arguments)

bool arg_ring_setup() {
    if (argRing.ready.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(argRing.setupLock);
    if (argRing.buffer) return true;
    if (!device) return false;
    Own own;
    auto fail = [](const char* why) {
        logf(
            "d3d12 multiview: doubling: our ExecuteIndirect argument copy not made (%s): stereo ExecuteIndirects stay "
            "as the game makes them (eyes only), doubling stays off while they're drawn",
            why);
        return false;
    };
    if (!argRing.pso) {
        if (argRing.tried) return false;
        argRing.tried = true;
        ComPtr<ID3DBlob> code, errors, blob;
        if (FAILED(D3DCompile(kArgDoubleCs, sizeof(kArgDoubleCs) - 1, "mv12_args", nullptr, nullptr, "main", "cs_5_0",
                              0, 0, &code, &errors)))
            return fail("its shader didn't compile");
        D3D12_ROOT_PARAMETER p[4] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[0].Descriptor = {0, 0};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[1].Descriptor = {1, 0};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[2].Descriptor = {0, 0};
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[3].Constants = {0, 0, 5};
        const D3D12_ROOT_SIGNATURE_DESC rd{4, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
            FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                IID_PPV_ARGS(&argRing.root))))
            return fail("its root signature");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = argRing.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&argRing.pso)))) return fail("its pipeline");
    }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 uint64_t(kArgBlocks) * kArgBlock,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    // (the memory guard refusing: asked again 120 frames on, said by vram_room_for once)
    const uint64_t now = frames.load();
    if (argRing.guardFrame && now < argRing.guardFrame + 120) return false;
    if (!vram_room_for(device.Get(), bd.Width, kVramArgRing)) {
        argRing.guardFrame = now ? now : 1;
        return false;
    }
    if (FAILED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&argRing.buffer))))
        return fail("its buffer");
    argRing.buffer->SetName(L"sim-qvfr multiview argument ring");
    argRing.ring = std::make_shared<HeapRec>();
    argRing.ring->ring.reset(kArgBlocks);
    logf(
        "d3d12 multiview: doubling: our ExecuteIndirect argument ring %u MB (%u-byte blocks, at most %u MB an "
        "ExecuteIndirect, freed as %s), its copy pass ready",
        uint32_t(bd.Width >> 20), kArgBlock, kArgMostBlocks * kArgBlock >> 20,
        opts.ringByFrames ? "frames pass" : "our fence on the game's queue passes them");
    argRing.ready.store(true, std::memory_order_release);
    return true;
}

const char* const kEiLeftWhy[kEiLefts] = {
    "its command signature was made out of our hooks' sight",
    "its command signature has no draw argument",
    "its arguments run past its buffer, or past our copy's limits (4 MB, 65535 groups)",
    "our argument ring is full (the GPU hasn't passed the frames that used it)",
    "our argument ring or its copy pass isn't there (logged)",
    "its argument or count buffer is in a write state (this list's barriers say so)",
};
void ei_left(const ListState& s, int why, bool counted) {
    eiLeft[why].fetch_add(1, std::memory_order_relaxed);
    if (say(kSayLeftAlone, 16))
        logf("d3d12 multiview: doubling: a stereo ExecuteIndirect left as the game made it (eyes only): %s",
             kEiLeftWhy[why]);
    not_doubled(s, kBlockEi, kEiLeftWhy[why], counted, kBlockCauses + why);
}

// A buffer's state for our copy pass: from this list's barriers (an upload heap's GENERIC_READ always), else COMMON
// (D3D12's implicit promotion and decay: a buffer this list never moved is read straight from COMMON, no barrier).
D3D12_RESOURCE_STATES arg_state(const ListState& s, ID3D12Resource* r) {
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS hf{};
    if (SUCCEEDED(r->GetHeapProperties(&hp, &hf)) && hp.Type == D3D12_HEAP_TYPE_UPLOAD)
        return D3D12_RESOURCE_STATE_GENERIC_READ;
    for (const auto& [res, st] : s.argStates)
        if (res == r) return st;
    return D3D12_RESOURCE_STATE_COMMON;
}

// Whether an ExecuteIndirect can be doubled, and how (kEiLefts: yes): its signature's layout, the bytes and groups of
// the copy, the argument and count buffers' states read-only.
int arg_plan(const ListState& s, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args, UINT64 argOffset,
             ID3D12Resource* count, UINT64 countOffset, ArgPlan& plan) {
    if (!max || !args) return kEiNotDraw;  // (nothing drawn)
    bool known = false;
    AcquireSRWLockShared(&signatureLock);
    if (const auto it = signatures.find(sig); it != signatures.end()) plan.lay = it->second, known = true;
    ReleaseSRWLockShared(&signatureLock);
    if (!known) return kEiNoSignature;
    if (plan.lay.kind != 1 && plan.lay.kind != 2) return kEiNotDraw;
    const D3D12_RESOURCE_DESC d = real_desc(args);
    plan.bytes = indirect_bytes(plan.lay, max, d.Width > argOffset ? d.Width - argOffset : 0);
    plan.groups = (uint64_t(max) * (plan.lay.commandBytes / 4) + kArgDoubleGroup - 1) / kArgDoubleGroup;
    plan.blocks = (plan.bytes + kArgBlock - 1) / kArgBlock;
    if (!plan.bytes || plan.blocks > kArgMostBlocks || plan.groups > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
        return kEiTooBig;
    if (!read_only_state(arg_state(s, args)) || (count && !read_only_state(arg_state(s, count)))) return kEiState;
    plan.max = max;
    plan.args = args;
    plan.argOffset = argOffset;
    plan.count = count;
    plan.countOffset = countOffset;
    return kEiLefts;
}

// Before a doubled ExecuteIndirect: its arguments (the game's count of them when it gives a count buffer, at most
// MaxCommandCount, laid out as its signature says) copied into our ring by our compute pass, each InstanceCount doubled;
// StartInstanceLocation and every other argument as the game wrote them. A buffer in a read state of this list's
// barriers gets NON_PIXEL_SHADER_RESOURCE beside it for the pass and its state back after; one this list never moved
// is read from COMMON (no barrier). The game's compute pipeline and arguments are bound again after. False: a blocker
// (the ring full, or none), drawn as the game made it.
bool arg_copy(List* l, ListState& s, const ArgPlan& plan, ID3D12Resource*& copy, UINT64& copyOffset) {
    if (!arg_ring_setup()) {
        ei_left(s, kEiNoRing, true);
        return false;
    }
    uint32_t at = 0;
    if (!ring_take(s, argRing.ring, static_cast<uint32_t>(plan.blocks), at)) {
        ei_left(s, kEiRingFull, true);
        return false;
    }
    ID3D12Resource* ring = argRing.buffer.Get();
    Own own;  // (our calls: the hooks pass them through)
    D3D12_RESOURCE_BARRIER b[3] = {};
    UINT n = 0;
    ID3D12Resource* reads[2] = {plan.args, plan.count != plan.args ? plan.count : nullptr};
    D3D12_RESOURCE_STATES was[2] = {};
    bool moved[2] = {};
    for (int i = 0; i < 2; ++i) {
        if (!reads[i]) continue;
        was[i] = arg_state(s, reads[i]);
        moved[i] = was[i] != D3D12_RESOURCE_STATE_COMMON && !(was[i] & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (moved[i])
            b[n++].Transition = {reads[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, was[i],
                                 was[i] | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    }
    if (s.argRingState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        b[n++].Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, s.argRingState,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    if (n) l->ResourceBarrier(n, b);
    const UINT barriersBefore = n;
    l->SetPipelineState(argRing.pso.Get());
    l->SetComputeRootSignature(argRing.root.Get());
    l->SetComputeRootShaderResourceView(0, plan.args->GetGPUVirtualAddress() + plan.argOffset);
    l->SetComputeRootShaderResourceView(
        1, plan.count ? plan.count->GetGPUVirtualAddress() + plan.countOffset : plan.args->GetGPUVirtualAddress());
    l->SetComputeRootUnorderedAccessView(2, ring->GetGPUVirtualAddress() + uint64_t(at) * kArgBlock);
    const UINT k[5] = {plan.max, plan.lay.stride, plan.lay.commandBytes / 4, plan.lay.instanceOffset / 4,
                       plan.count ? 1u : 0u};
    l->SetComputeRoot32BitConstants(3, 5, k, 0);
    l->Dispatch(static_cast<UINT>(plan.groups), 1, 1);
    argDispatches.fetch_add(1, std::memory_order_relaxed);
    n = 0;
    for (int i = 0; i < 2; ++i)
        if (moved[i])
            b[n++].Transition = {reads[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 was[i] | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, was[i]};
    b[n++].Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
    l->ResourceBarrier(n, b);
    argBarriers.fetch_add(barriersBefore + n, std::memory_order_relaxed);
    s.argRingState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    restore_compute(l, s);
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
    copy = ring;
    copyOffset = uint64_t(at) * kArgBlock;
    argBytes.fetch_add(plan.bytes, std::memory_order_relaxed);
    if (say(kSayArgCopy, 2))
        logf(
            "d3d12 multiview: first stereo ExecuteIndirect doubled: at most %u command(s) of %u B (stride %u, "
            "InstanceCount at +%u, %s) copied from %p+%llu (state 0x%x%s) into our ring, InstanceCount x2",
            plan.max, plan.lay.commandBytes, plan.lay.stride, plan.lay.instanceOffset,
            plan.count ? "the game's count read on the GPU" : "no count buffer", static_cast<void*>(plan.args),
            static_cast<unsigned long long>(plan.argOffset), static_cast<unsigned>(was[0]),
            moved[0] ? ", made readable and put back" : ", read as it is");
    return true;
}
constexpr uint32_t kTableBlock = 256;
constexpr uint32_t kTableBlocks = 16384;  // 4 MB: ~500 runs' tables in flight
constexpr uint32_t kBatchBlocks = (kArgBatchBytes + kTableBlock - 1) / kTableBlock;

bool arg_batch_setup() {
    if (argBatch.ready.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(argBatch.setupLock);
    if (argBatch.ready.load(std::memory_order_acquire)) return true;
    if (argBatch.tried || !device) return false;
    argBatch.tried = true;
    Own own;
    auto fail = [](const char* why) {
        logf(
            "d3d12 multiview: doubling: our batched ExecuteIndirect argument copy not made (%s): one copy before each "
            "ExecuteIndirect (as ace_multiview_ei_batch=0)",
            why);
        return false;
    };
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kArgBatchCs, sizeof(kArgBatchCs) - 1, "mv12_arg_batch", nullptr, nullptr, "main", "cs_5_0", 0,
                          0, &code, &errors)))
        return fail("its shader didn't compile");
    D3D12_ROOT_PARAMETER p[4] = {};
    for (UINT i = 0; i < 3; ++i) {
        p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[i].Descriptor = {i, 0};
    }
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[3].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{4, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                            IID_PPV_ARGS(&argBatch.root))))
        return fail("its root signature");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = argBatch.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&argBatch.pso)))) return fail("its pipeline");
    D3D12_INDIRECT_ARGUMENT_DESC a{};
    a.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    const D3D12_COMMAND_SIGNATURE_DESC sd{kArgBatchHeader, 1, &a, 0};
    if (FAILED(device->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&argBatch.dispatch))))
        return fail("its dispatch's command signature");
    const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 uint64_t(kTableBlocks) * kTableBlock,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    void* mapped = nullptr;
    const D3D12_RANGE none{0, 0};  // (never read back: written only)
    if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                               nullptr, IID_PPV_ARGS(&argBatch.table))) ||
        FAILED(argBatch.table->Map(0, &none, &mapped)) || !mapped)
        return fail("its table buffer");
    argBatch.table->SetName(L"sim-qvfr multiview argument batch tables");
    argBatch.mapped = static_cast<uint8_t*>(mapped);
    argBatch.ring = std::make_shared<HeapRec>();
    argBatch.ring->ring.reset(kTableBlocks);
    logf(
        "d3d12 multiview: doubling: ExecuteIndirect argument copies batched (ace_multiview_ei_batch=1): one "
        "dispatch of ours copies a run of doubled ExecuteIndirects reading the same argument and count buffers (at "
        "most %u a run; "
        "a run ends at a game barrier that may make written arguments readable, a game copy or dispatch, an "
        "ExecuteIndirect not doubled, other buffers), tables in %u MB of upload memory",
        kArgBatchMost, uint32_t(bd.Width >> 20));
    argBatch.ready.store(true, std::memory_order_release);
    return true;
}

// Before a doubled ExecuteIndirect, batched: it joins the list's open run when it reads the same buffers and the run's
// table has room (its arguments copied by the run's dispatch, recorded before the run's first ExecuteIndirect: no
// write to them since, ei_cut); else a run opens here: the buffers made readable as arg_copy makes them, our ring in
// UAV, our dispatch (its groups and entries read from the table when it runs), all put back. 1: copied (the caller
// draws from `copy`); 0: a blocker (ei_left); -1: not for a batch (the caller copies it alone).
int arg_batch(List* l, ListState& s, const ArgPlan& plan, ID3D12Resource*& copy, UINT64& copyOffset) {
    if (!arg_ring_setup()) {
        ei_left(s, kEiNoRing, true);
        return 0;
    }
    if (!arg_batch_setup()) return -1;
    if (plan.argOffset + plan.bytes > UINT32_MAX || (plan.count && plan.countOffset > UINT32_MAX - 4))
        return -1;  // (the table's offsets are 32-bit)
    ListState::EiBatch& run = s.eiBatch;
    if (run.open && (plan.args != run.args || (plan.count && plan.count != run.count))) ei_cut(s, kEiCutBuffers);
    if (run.open && (run.entries >= kArgBatchMost || run.threads + plan.max > kArgBatchThreads)) ei_cut(s, kEiCutFull);
    if (!run.open) {
        uint32_t t = 0;
        if (!ring_take(s, argBatch.ring, kBatchBlocks, t)) return -1;  // (the tables in flight: copied alone)
        const uint64_t timed = prof_begin(l, s);
        ID3D12Resource* ring = argRing.buffer.Get();
        Own own;  // (our calls: the hooks pass them through)
        D3D12_RESOURCE_BARRIER b[3] = {};
        UINT n = 0;
        ID3D12Resource* reads[2] = {plan.args, plan.count != plan.args ? plan.count : nullptr};
        D3D12_RESOURCE_STATES was[2] = {};
        bool moved[2] = {};
        for (int i = 0; i < 2; ++i) {
            if (!reads[i]) continue;
            was[i] = arg_state(s, reads[i]);
            moved[i] =
                was[i] != D3D12_RESOURCE_STATE_COMMON && !(was[i] & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (moved[i])
                b[n++].Transition = {reads[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, was[i],
                                     was[i] | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        }
        if (s.argRingState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            b[n++].Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, s.argRingState,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        if (n) l->ResourceBarrier(n, b);
        const UINT barriersBefore = n;
        const UINT64 tableOffset = uint64_t(t) * kTableBlock;
        run = {true, plan.args, plan.count, argBatch.mapped + tableOffset, 0, 0};
        const uint32_t head[4] = {0, 1, 1, 0};  // (no entry yet: grown as the run's ExecuteIndirects come)
        std::memcpy(run.table, head, sizeof(head));
        l->SetPipelineState(argBatch.pso.Get());
        l->SetComputeRootSignature(argBatch.root.Get());
        l->SetComputeRootShaderResourceView(0, plan.args->GetGPUVirtualAddress());
        l->SetComputeRootShaderResourceView(1, (plan.count ? plan.count : plan.args)->GetGPUVirtualAddress());
        l->SetComputeRootShaderResourceView(2, argBatch.table->GetGPUVirtualAddress() + tableOffset);
        l->SetComputeRootUnorderedAccessView(3, ring->GetGPUVirtualAddress());
        indirectOriginal(l, argBatch.dispatch.Get(), 1, argBatch.table.Get(), tableOffset, nullptr, 0);
        n = 0;
        for (int i = 0; i < 2; ++i)
            if (moved[i])
                b[n++].Transition = {reads[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                     was[i] | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, was[i]};
        b[n++].Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
        l->ResourceBarrier(n, b);
        argBarriers.fetch_add(barriersBefore + n, std::memory_order_relaxed);
        argDispatches.fetch_add(1, std::memory_order_relaxed);
        argBatches.fetch_add(1, std::memory_order_relaxed);
        s.argRingState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        restore_compute(l, s);
        s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
        prof::end(l, timed, prof::kArgCopy);
        if (say(kSayArgBatch, 2))
            logf(
                "d3d12 multiview: a run of batched ExecuteIndirects opened: arguments %p (state 0x%x%s), count %p; "
                "one dispatch of ours before it copies each one's commands into our ring, InstanceCount x2",
                static_cast<void*>(plan.args), static_cast<unsigned>(was[0]),
                moved[0] ? ", made readable and put back" : ", read as it is", static_cast<void*>(plan.count));
    }
    uint32_t at = 0;
    if (!ring_take(s, argRing.ring, static_cast<uint32_t>(plan.blocks), at)) {
        ei_left(s, kEiRingFull, true);
        return 0;
    }
    const ArgBatchEntry e{static_cast<uint32_t>(run.threads),
                          plan.max,
                          plan.lay.stride,
                          plan.lay.commandBytes / 4,
                          plan.lay.instanceOffset / 4,
                          static_cast<uint32_t>(plan.argOffset),
                          at * kArgBlock,
                          plan.count ? static_cast<uint32_t>(plan.countOffset) : 0xffffffffu};
    std::memcpy(run.table + kArgBatchHeader + run.entries * kArgBatchEntry, &e, sizeof(e));
    ++run.entries;
    run.threads += plan.max;
    const uint32_t head[4] = {ei_batch_groups(run.threads), 1, 1, run.entries};
    std::memcpy(run.table, head, sizeof(head));
    copy = argRing.buffer.Get();
    copyOffset = uint64_t(at) * kArgBlock;
    argBytes.fetch_add(plan.bytes, std::memory_order_relaxed);
    return 1;
}

// The veil resampled per focus box into our texture of its size (each mip the game's view reads), on the game's list
// just before the doubled pass reads it. False with `why` (`transient`: a reason that passes, the focus image held).
bool resample_veil(List* l, ListState& s, const ViewRec& rec, const Geometry& g, const std::shared_ptr<HeapRec>& heap,
                   PostVeil*& out, const char*& why, int& transient) {
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return why = "a veil on a list that isn't a direct one", false;
    if (!post_setup()) return why = "our veil resample pipeline isn't there", false;
    if (!is_live(rec.resource)) return why = "a veil whose lifetime we don't follow", false;
    PostVeil* v = nullptr;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        const D3D12_RESOURCE_DESC src = real_desc(rec.resource);
        auto& slot = post.veils[rec.resource];
        if (slot && (slot->made.Width != src.Width || slot->made.Height != src.Height ||
                     slot->made.Format != src.Format || slot->made.MipLevels != src.MipLevels)) {
            logf(
                "d3d12 multiview: post: veil %p changed (%llux%u fmt %d, %u mips -> %llux%u fmt %d, %u mips): ours "
                "made "
                "again, the old one retired",
                static_cast<void*>(rec.resource), static_cast<unsigned long long>(slot->made.Width), slot->made.Height,
                static_cast<int>(slot->made.Format), slot->made.MipLevels, static_cast<unsigned long long>(src.Width),
                src.Height, static_cast<int>(src.Format), src.MipLevels);
            bury(std::move(slot->ours));
            slot.reset();
            bump(kVeilsRetired);
        }
        if (!slot) {
            auto made = std::make_unique<PostVeil>();
            made->source = rec.resource;
            made->made = src;
            made->viewFormat =
                rec.hasDesc && rec.srv.Format != DXGI_FORMAT_UNKNOWN ? rec.srv.Format : readable(src.Format);
            made->mips = src.MipLevels ? src.MipLevels : 1;
            if (is_typeless(made->viewFormat) || !uav_storable(made->viewFormat)) {
                post.veils.erase(rec.resource);
                return why = "a veil whose format takes no typed UAV store", false;
            }
            D3D12_RESOURCE_DESC d = src;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            d.Alignment = 0;
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            Own own;
            const uint64_t bytes = alloc_bytes(device.Get(), d);
            if (!vram_room_for(device.Get(), bytes, kVramVeil)) {
                post.veils.erase(rec.resource);
                return why = "our veil texture left out (memory guard)", false;
            }
            const HRESULT hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, made->state, nullptr,
                                                               IID_PPV_ARGS(&made->ours));
            vram_alive(SUCCEEDED(hr) ? made->ours.Get() : nullptr, kVramVeil, bytes);
            if (FAILED(hr)) {
                post.veils.erase(rec.resource);
                transient = kTrVeilMade;
                return why = "our veil texture refused", false;
            }
            logf(
                "d3d12 multiview: post: veil %p %ux%u fmt %d (%u mip(s), 1/%u of the atlas): resampled per focus box "
                "into ours before each doubled pass that reads it",
                static_cast<void*>(rec.resource), rec.w, rec.h, static_cast<int>(made->viewFormat), made->mips,
                1u << veil_level(rec.w, rec.h, 2 * g.eyeW, g.eyeH));
            bump(kVeilsMade);
            slot = std::move(made);
        }
        v = slot.get();
    }
    uint32_t m0 = 0, n = v->mips;
    if (rec.hasDesc && rec.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
        m0 = rec.srv.Texture2D.MostDetailedMip;
        n = rec.srv.Texture2D.MipLevels == UINT(-1) ? v->mips - std::min(m0, v->mips) : rec.srv.Texture2D.MipLevels;
    }
    n = std::min(n, v->mips > m0 ? v->mips - m0 : 0u);
    if (!n) return why = "a veil view of no mip", false;
    // The source's state in this list: readable by a compute shader, or made so for our dispatch and put back.
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    for (uint32_t m = m0; m < m0 + n; ++m) {
        D3D12_RESOURCE_STATES st{};
        if (!state_in_list(s, rec.resource, m, st)) {
            transient = kTrVeilState;
            return why = "a veil whose state isn't known in this list", false;
        }
        if (st & ~D3D12_RESOURCE_STATE_GENERIC_READ) return why = "a veil in a write state", false;
        if (st == D3D12_RESOURCE_STATE_COMMON) return why = "a veil in the common state", false;
        if (st & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) continue;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {rec.resource, m, st, st | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    }
    uint32_t at = 0;
    if (!ring_take(s, heap, 2 * n, at)) {
        bump(kPostRingFull);
        transient = kTrRing;
        return why = "our heap tail is full (slots still in flight)", false;
    }
    const SIZE_T cpu0 = heap->cpu + static_cast<SIZE_T>(heap->count + at) * heap->step;
    const UINT64 gpu0 = heap->gpu + static_cast<UINT64>(heap->count + at) * heap->step;
    float rows[kRows * 4];
    remap_rows(g, true, rows);
    std::vector<D3D12_SHADER_RESOURCE_VIEW_DESC> svs(n);
    std::vector<D3D12_UNORDERED_ACCESS_VIEW_DESC> uvs(n);
    for (uint32_t i = 0; i < n; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC& sv = svs[i];
        sv.Format = v->viewFormat;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D = {m0 + i, 1, 0, 0.0f};
        D3D12_UNORDERED_ACCESS_VIEW_DESC& uv = uvs[i];
        uv.Format = v->viewFormat;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uv.Texture2D.MipSlice = m0 + i;
        if (!safe_srv(kSiteVeil, rec.resource, &sv) || !safe_uav(kSiteVeil, v->ours.Get(), &uv))
            return why = "safe validation refused a veil view", false;
    }
    D3D12_RESOURCE_BARRIER mine{};
    mine.Transition = {v->ours.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, v->state,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    to.push_back(mine);
    if (!safe_barriers(kSiteVeil, to.data(), to.size())) return why = "safe validation refused a veil barrier", false;
    Own own;
    for (uint32_t i = 0; i < n; ++i) {
        srvOriginal(device.Get(), rec.resource, &svs[i], {cpu0 + static_cast<SIZE_T>(2 * i) * heap->step});
        uavOriginal(device.Get(), v->ours.Get(), nullptr, &uvs[i],
                    {cpu0 + static_cast<SIZE_T>(2 * i + 1) * heap->step});
    }
    barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
    if (liveSpecksLog.load(std::memory_order_relaxed)) {  // ([experiment] ace_multiview_live_specks_log)
        LiveEyes de;
        if (live_list(s, de)) live_specks_veil(l, s, rec.resource, v->viewFormat, de);
    }
    psoOriginal(l, post.pso.Get());
    computeRootSigOriginal(l, post.root.Get());
    // ([experiment] ace_multiview_live_veil_fix) live: each eye's pixel at its place in the packed region
    LiveEyes le;
    const bool liveMap = live_list(s, le) && live_veil_fix_on();  // (le filled either way: the off line too)
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t w = std::max(1u, rec.w >> (m0 + i)), h = std::max(1u, rec.h >> (m0 + i));
        const float* e0 = rows + 8;
        const float* e1 = rows + 16;
        float c[20] = {static_cast<float>(2 * g.eyeW),
                       static_cast<float>(g.eyeH),
                       static_cast<float>(g.focusW),
                       static_cast<float>(g.focusH),
                       e0[0],
                       e0[2],
                       e0[3],
                       0,
                       e1[0],
                       e1[2],
                       e1[3],
                       0,
                       e0[4],
                       e0[5],
                       e1[4],
                       e1[5],
                       static_cast<float>(w),
                       static_cast<float>(h),
                       s.comp ? static_cast<float>(2 * g.focusW) : 0.0f,  // (focus textures: the area
                       s.comp ? static_cast<float>(g.focusH) : 0.0f};     // a target UV spans)
        float launch[20];
        std::memcpy(launch, c, sizeof(c));
        if (liveMap) veil_live_map(c, le.launchW, le.launchH, le.w, le.h);
        if (!i) live_veil_said(rec.resource, le, liveMap, launch, c);  // (once a region and veil; the diagnostics' too)
        computeTableOriginal(l, 0, {gpu0 + static_cast<UINT64>(2 * i) * heap->step});
        computeConstsOriginal(l, 1, 20, c, 0);
        dispatchOriginal(l, (w + 7) / 8, (h + 7) / 8, 1);
    }
    std::swap(mine.Transition.StateBefore, mine.Transition.StateAfter);
    back.push_back(mine);
    barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
    restore_compute(l, s);
    bump(kVeilsResampled);
    out = v;
    return true;
}

void note_post(ID3D12PipelineState* pso, bool dispatch, const char* why, const PassTally& t, const UINT (&groups)[3]) {
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(pso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    // (by its shaders, so a pipeline the game makes again is one line; the pointer only when no hash is known; the
    // groups too: one pipeline's dispatches over different grids are different passes)
    const uint64_t who = h.first || h.second ? h.first * 31 + h.second : reinterpret_cast<uint64_t>(pso);
    const uint64_t key = (who * 1099511628211ull ^ reinterpret_cast<uint64_t>(why)) * 1099511628211ull ^
                         (dispatch ? (uint64_t(groups[0]) << 32 | uint64_t(groups[1]) << 16 | groups[2]) : 0);
    AcquireSRWLockExclusive(&post.sayLock);
    const bool first = post.said.size() < 1024 && post.said.insert(key).second;
    ReleaseSRWLockExclusive(&post.sayLock);
    if (!first) return;
    char other[200] = "";
    if (t.otherUav)
        std::snprintf(other, sizeof(other), "; other UAV %p %llux%u%s", t.otherUavRes,
                      static_cast<unsigned long long>(t.otherUavW), t.otherUavH,
                      t.dummyUav == t.otherUav ? " (all null or 1x1: dummies)" : "");
    // (a dispatch's numthreads and the room UAVs' mips: a mip chain's levels told from a per-eye dispatch)
    uint32_t n[3] = {};
    if (dispatch && threads_of(pso, n)) {
        const size_t at = std::strlen(other);
        std::snprintf(other + at, sizeof(other) - at, "; numthreads %ux%ux%u", n[0], n[1], n[2]);
    }
    if (dispatch && t.roomUav) {
        const size_t at = std::strlen(other);
        std::snprintf(other + at, sizeof(other) - at, "; room UAV mips %u-%u", t.uavMipLo, t.uavMipHi);
    }
    logf(
        "d3d12 multiview: post: pipeline %p %016llx %016llx %s%s: %s (tables: room SRV %u, room UAV %u, veils %u, "
        "hand-backs %u, other SRV %u (atlas-size %u), other UAV %u, not recorded %u, unbounded %u (UAV %u); root UAV "
        "%s; heap indexed %s; targets: room %s, room depth %s, other %s%s)",
        static_cast<void*>(pso), static_cast<unsigned long long>(h.first), static_cast<unsigned long long>(h.second),
        dispatch ? "dispatch " : "full-screen draw",
        dispatch
            ? (std::to_string(groups[0]) + "x" + std::to_string(groups[1]) + "x" + std::to_string(groups[2])).c_str()
            : "",
        why, t.roomSrv, t.roomUav, t.veils, t.hands, t.otherSrv, t.atlasOther, t.otherUav, t.unrecorded, t.unbounded,
        t.unboundedUav, t.rootUav ? "yes" : "no", t.directHeap ? "yes" : "no", t.roomTarget ? "yes" : "no",
        t.roomDepth ? "yes" : "no", t.otherTarget ? "yes" : "no", other);
}

// Slice 1's SRV of a room texture: the game's view as slice 1's while its record is current and fits the live texture;
// else (a stale record: the address holds another texture now; or a view that doesn't fit) made from the live desc.
// Logged once per room texture and cause.
SRWLOCK refitLock = SRWLOCK_INIT;
bool room_slice_view(const ViewRec& rec, D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
    const D3D12_RESOURCE_DESC d = real_desc(rec.resource);
    const bool current = view_record_current(rec.w, rec.h, rec.format, rec.mips, rec.samples, d);
    v = rec.srv;
    const bool sliced = rec.hasDesc && slice_srv(v);
    const char* fault = sliced ? srv_fault(&d, &v, is_typeless(d.Format)) : "not a 2D view";
    if (current && !fault) return true;
    const D3D12_SHADER_RESOURCE_VIEW_DESC game = rec.srv;
    const bool made = room_slice_srv_from_live(d, is_typeless(d.Format), rec.hasDesc ? &game : nullptr,
                                               rec.hasDesc && is_typeless(game.Format), v);
    const uint64_t key = reinterpret_cast<uint64_t>(rec.resource) * 2 + (current ? 1 : 0);
    AcquireSRWLockExclusive(&refitLock);
    const bool first = refitSaid.size() < 64 && refitSaid.insert(key).second;
    ReleaseSRWLockExclusive(&refitLock);
    if (first)
        logf(
            "d3d12 multiview: post: room %p's slice-1 view made from the live texture (%llux%u fmt %d, %u sample(s), "
            "%u mip(s)): %s (recorded: %llux%u fmt %d, %u sample(s), %u mip(s); view dimension %d fmt %d%s%s) -> "
            "dimension %d fmt %d%s",
            static_cast<void*>(rec.resource), static_cast<unsigned long long>(d.Width), d.Height,
            static_cast<int>(d.Format), d.SampleDesc.Count, mip_count(d),
            !current ? "a stale record (the address now holds another texture)" : "the game's view doesn't fit it",
            static_cast<unsigned long long>(rec.w), rec.h, static_cast<int>(rec.format), rec.samples, rec.mips,
            rec.hasDesc ? static_cast<int>(game.ViewDimension) : -1, rec.hasDesc ? static_cast<int>(game.Format) : -1,
            fault ? ": " : "", fault ? fault : "", static_cast<int>(v.ViewDimension), static_cast<int>(v.Format),
            made ? "" : " (none: no typed format; kept single)");
    return made;
}

}  // namespace impl
}  // namespace simqvfr::mv12
