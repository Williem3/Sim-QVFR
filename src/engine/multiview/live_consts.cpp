// Live eyes' constants: the eyes' calls read a patched copy of the game's constants.
#include "engine/multiview/live_consts.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/focus_frame.h"
#include "engine/multiview/live_gpu_time.h"
#include "engine/multiview/live_ahead.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- live eyes' constants (d3d12_multiview_live_consts.h): the eyes' calls read a patched copy, the focus the game's ----

SRWLOCK liveRulesLock = SRWLOCK_INIT;
std::atomic<uint64_t> liveRulesGen{0};                   // 0: no rules (nothing patched, nothing looked up)
constexpr size_t kLiveTwinRoots = 4;
SRWLOCK livePipesLock = SRWLOCK_INIT;
std::atomic<uint64_t> livePipeGeneration{0}, livePipesDropped{0};
void live_pipe_forget(const void* pso, uint64_t generation) {
    AcquireSRWLockExclusive(&livePipesLock);
    if (const auto it = livePipes.find(pso); it != livePipes.end() && it->second.generation == generation) {
        livePipes.erase(it);
        livePipesDropped.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&livePipesLock);
}
// The copies of ours: one buffer a list type (direct, compute) of 256-byte slots, a ring freed as the core's heap-tail
// ring is (ring_take: taken while its list is recorded, stamped at its submission with our fence on that queue, or by
// frames with ace_multiview_ring_by_frames=1, given back at a reset unsubmitted): a list submitted late or a GPU
// frames behind never has its copies written over.
constexpr uint64_t kLiveRingFrames = 8, kLiveSliceBytes = 512 * 1024;  // (the buffer: 4 MB, as the 8 slices were)
constexpr uint32_t kLiveSlotBytes = 256;
constexpr uint32_t kLiveRingSlots = static_cast<uint32_t>(kLiveRingFrames * kLiveSliceBytes / kLiveSlotBytes);
constexpr UINT kLivePatchConsts = 8 + 2 * kLiveMaxOps;  // (the factors, rows, count; two words an op)
std::atomic<int> liveGpuState{0};  // 0 not tried, 1 ready, -1 refused (logged)
// Counters (each second's line), the sticky hold a pass the region can't serve sets (until the share is asked again),
// the tests' control.
std::atomic<uint64_t> liveCopies{0}, liveCopyBytes{0}, liveBoundCalls{0}, liveConstWords{0}, liveRoomShort{0};
std::atomic<int> liveSticky{0};  // a LiveHold (as int), 0 none
std::atomic<uint64_t> liveStickyShader{0};
std::atomic<uint64_t> liveStillAt{0};      // (live_context when a hold that holds still was set; 0: another hold)
std::atomic<uint64_t> livePathChanges{0};  // (the game's AA or post path changes: note_path)
// Slice-1 mode: the key, whether this frame's live region is served without focus textures (live_ask), and the
// context a one-call stereo draw met it in (0: none; live_shared).
std::atomic<bool> liveSlice1Key{true}, liveSlice1Now{false}, liveStickyOneCall{false};
std::atomic<uint64_t> liveSlice1OneCallAt{0};
uint64_t live_context_now() {
    return live_context(liveAtlasSig.load(std::memory_order_relaxed), livePathChanges.load(std::memory_order_relaxed),
                        liveRulesGen.load(std::memory_order_relaxed));
}
std::atomic<bool> liveControl{false};

constexpr char kLivePatchShader[] = R"(
cbuffer Src : register(b0) { uint4 src[4096]; };
cbuffer P : register(b1) { float fx; float fy; float rx; float ry; uint rows; uint nOps; uint2 pad; uint4 ops[12]; };
RWByteAddressBuffer dst : register(u0);
uint value(uint b, float f, uint type) {
    if (type == 0) return asuint(asfloat(b) * f);
    if (type == 3) return asuint(floor(asfloat(b) * f + 0.5));
    if (type == 1) return asuint(int(floor(float(asint(b)) * f + 0.5)));
    return uint(floor(float(b) * f + 0.5));
}
uint pick(uint4 v, uint c) { return c == 0 ? v.x : c == 1 ? v.y : c == 2 ? v.z : v.w; }
uint add(uint b, float c, uint s) {
    precise float p = c * asfloat(s);
    precise float r = asfloat(b) + p;
    return asuint(r);
}
uint source(uint b, uint op, uint2 o, uint j) {
    const uint4 s = src[o.y & 0xfff];
    const uint sc = (o.y >> 14) & 7;
    const uint v = pick(s, sc == 4 ? j : sc);
    if (op == 9) return v;
    const float f = op == 7 ? fx : fy, r = op == 7 ? rx : ry;
    const uint k = (o.y >> 12) & 3;
    const float c = k == 0 ? f - 1.0 : k == 1 ? 1.0 - f : k == 2 ? 1.0 - r : r - 1.0;
    return add(b, c, v);
}
[numthreads(64, 1, 1)] void main(uint i : SV_DispatchThreadID) {
    if (i >= rows) return;
    uint4 v = src[i];
    for (uint k = 0; k < nOps; ++k) {
        const uint4 q = ops[k >> 1];
        const uint2 o = (k & 1) ? q.zw : q.xy;
        const uint op = (o.x >> 16) & 255, type = o.x >> 24, comps = (o.x >> 12) & 15;
        if ((o.x & 0xfff) != i || op == 0 || op == 6 || op > 9) continue;
        if (op >= 7) {
            if (comps & 1) v.x = source(v.x, op, o, 0);
            if (comps & 2) v.y = source(v.y, op, o, 1);
            if (comps & 4) v.z = source(v.z, op, o, 2);
            if (comps & 8) v.w = source(v.w, op, o, 3);
            continue;
        }
        const float f = op == 1 ? fx : op == 2 ? fy : op == 3 ? rx : op == 4 ? ry : fx * fy;
        if (comps & 1) v.x = value(v.x, f, type);
        if (comps & 2) v.y = value(v.y, f, type);
        if (comps & 4) v.z = value(v.z, f, type);
        if (comps & 8) v.w = value(v.w, f, type);
    }
    dst.Store4(i * 16, v);
})";

// Our patch pipeline and buffers, once (on the first patched call; a refusal is logged and the launch size held).
bool live_gpu_ready(List* l) {
    const int st = liveGpuState.load(std::memory_order_acquire);
    if (st) return st > 0;
    std::lock_guard<std::mutex> lock(liveGpuLock);
    if (liveGpuState.load()) return liveGpuState.load() > 0;
    Own own;
    ComPtr<ID3D12Device> d;
    ComPtr<ID3DBlob> code, errors, blob;
    const char* why = nullptr;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&d))))
        why = "no device";
    else if (FAILED(D3DCompile(kLivePatchShader, sizeof(kLivePatchShader) - 1, "mv12_live_patch", nullptr, nullptr,
                               "main", "cs_5_0", 0, 0, &code, &errors)))
        why = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "its shader didn't compile";
    if (!why) {
        D3D12_ROOT_PARAMETER p[3] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[0].Descriptor = {0, 0};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[1].Constants = {1, 0, kLivePatchConsts};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[2].Descriptor = {0, 0};
        const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
            FAILED(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                          IID_PPV_ARGS(&livePatchRoot))))
            why = "its root signature was refused";
        pd.pRootSignature = livePatchRoot.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (!why && FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&livePatchPso))))
            why = "its pipeline was refused";
        const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     kLiveRingFrames * kLiveSliceBytes,
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        for (int t = 0; t < 2 && !why; ++t) {
            if (FAILED(d->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&livePatchBuf[t]))))
                why = "its buffers couldn't be made";
            livePatchRing[t] = std::make_shared<HeapRec>();
            livePatchRing[t]->ring.reset(kLiveRingSlots);
        }
    }
    if (why) {
        logf("d3d12 multiview: live eyes: constants: our patch can't be made (%s): the launch size holds", why);
        liveGpuState.store(-1, std::memory_order_release);
        return false;
    }
    logf(
        "d3d12 multiview: live eyes: constants: our patch ready (a copy a game address and list, a ring of %llu KB a "
        "list type freed %s)",
        static_cast<unsigned long long>(kLiveRingFrames * kLiveSliceBytes / 1024),
        opts.ringByFrames ? "8 frames after its submission" : "as our fence on the game's queue passes it");
    liveGpuState.store(1, std::memory_order_release);
    return true;
}
std::shared_ptr<const std::vector<uint8_t>> live_code_kept(uint64_t hash, const D3D12_SHADER_BYTECODE& b) {
    std::lock_guard<std::mutex> lock(liveCodeLock);
    auto& kept = liveCode[hash];
    if (!kept) {
        const auto* c = static_cast<const uint8_t*>(b.pShaderBytecode);
        kept = std::make_shared<const std::vector<uint8_t>>(c, c + b.BytecodeLength);
    }
    return kept;
}
std::atomic<uint64_t> liveDeclaredOnWorker{0}, liveDeclaredOnRender{0};
std::atomic<bool> liveDeclaredWorkerOff{false};  // (the tests' control: every read on the render thread, as before)
uint64_t live_declared_key(uint64_t hash, uint32_t space, uint32_t reg) {
    return hash ^ (static_cast<uint64_t>(space << 16 | (reg & 0xffff)) * 0x9e3779b97f4a7c15ull);
}
// One disassembly for every cbuffer of `keys` (space << 16 | reg) not known yet, each kept and said.
void live_declared_read(uint64_t hash, const std::vector<uint8_t>& code, const std::vector<uint32_t>& keys,
                        bool worker) {
    std::vector<uint32_t> want;
    {
        std::lock_guard<std::mutex> lock(liveDeclaredLock);
        for (const uint32_t k : keys)
            if (!liveDeclared.count(live_declared_key(hash, k >> 16, k & 0xffff))) want.push_back(k);
    }
    if (want.empty()) return;
    std::string error;
    const auto t0 = std::chrono::steady_clock::now();
    const std::string ir = dxil::disassemble(code.data(), code.size(), &error);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    (worker ? liveDeclaredOnWorker : liveDeclaredOnRender).fetch_add(1, std::memory_order_relaxed);
    for (const uint32_t k : want) {
        const uint32_t space = k >> 16, reg = k & 0xffff;
        const uint32_t rows = ir.empty() ? 0 : cbuffer_declared_rows(ir, space, reg);
        logf(
            "d3d12 multiview: live eyes: constants: shader %016llx declares cbuffer b%u space%u as %u row(s)%s%s (read "
            "in %.1f ms %s)",
            static_cast<unsigned long long>(hash), reg, space, rows, ir.empty() ? ": not disassembled: " : "",
            ir.empty() ? (error.empty() ? "no dxcompiler" : error.c_str()) : "", ms,
            worker ? "on the worker, as its pipeline was made"
                   : "on the render thread: the worker hadn't reached it yet");
        std::lock_guard<std::mutex> lock(liveDeclaredLock);
        liveDeclared[live_declared_key(hash, space, reg)] = rows;
    }
}
bool liveDeclWorker = false;
void live_declared_queue(uint64_t hash, std::shared_ptr<const std::vector<uint8_t>> code, std::vector<uint32_t> keys) {
    if (!code || keys.empty() || liveDeclaredWorkerOff.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(liveDeclQueueLock);
    liveDeclQueue.push_back({hash, std::move(code), std::move(keys)});
    if (!liveDeclWorker) {
        liveDeclWorker = true;
        std::thread([] {
            for (;;) {
                LiveDeclWork w;
                {
                    std::unique_lock<std::mutex> lock(liveDeclQueueLock);
                    liveDeclWake.wait(lock, [] { return !liveDeclQueue.empty(); });
                    w = std::move(liveDeclQueue.front());
                    liveDeclQueue.pop_front();
                }
                try {
                    live_declared_read(w.hash, *w.code, w.keys, true);
                } catch (...) {
                }
            }
        }).detach();
    }
    liveDeclWake.notify_one();
}
uint32_t live_declared_rows(const LiveShader& sh, uint32_t space, uint32_t reg) {
    if (!sh.code) return 0;
    const uint64_t key = live_declared_key(sh.hash, space, reg);
    {
        std::lock_guard<std::mutex> lock(liveDeclaredLock);
        if (const auto it = liveDeclared.find(key); it != liveDeclared.end()) return it->second;
    }
    live_declared_read(sh.hash, *sh.code, {space << 16 | (reg & 0xffff)}, false);
    std::lock_guard<std::mutex> lock(liveDeclaredLock);
    const auto it = liveDeclared.find(key);
    return it != liveDeclared.end() ? it->second : 0;
}
// A pipeline made: its shaders' hashes and CBV bindings (live eyes on only).
void live_pipe_note(const void* pso, const D3D12_SHADER_BYTECODE& vs, const D3D12_SHADER_BYTECODE& ps,
                    const D3D12_SHADER_BYTECODE& cs) {
    LivePipe p;
    AcquireSRWLockShared(&liveRulesLock);
    const auto rules = liveRules;
    ReleaseSRWLockShared(&liveRulesLock);
    const auto add = [&](const D3D12_SHADER_BYTECODE& b, uint32_t stage) {
        if (!b.pShaderBytecode || !b.BytecodeLength) return;
        LiveShader& sh = p.sh[p.n++];
        sh.hash = live_hash(b.pShaderBytecode, b.BytecodeLength);
        sh.stage = stage;
        sh.cbvsKnown = psv_cbvs(b.pShaderBytecode, b.BytecodeLength, sh.cbvs);
        // (its bytecode kept when a rule patches a cbuffer it binds: the size its reflection declares bounds our copy
        // where the buffer's allocation wasn't seen made: live_copy)
        if (!rules || !sh.cbvsKnown) return;
        std::vector<uint32_t> keys;  // (the cbuffers rules patch: their declared rows read on the worker now)
        for (const LiveRule& r : *rules)
            if ((r.stage & stage) && (!r.shader || r.shader == sh.hash) && r.op != kLiveKeep && r.op != kLiveHold &&
                std::find(sh.cbvs.begin(), sh.cbvs.end(), r.space << 16 | (r.reg & 0xffff)) != sh.cbvs.end()) {
                if (!sh.code) sh.code = live_code_kept(sh.hash, b);
                const uint32_t k = r.space << 16 | (r.reg & 0xffff);
                if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
            }
        live_declared_queue(sh.hash, sh.code, std::move(keys));
    };
    if (cs.pShaderBytecode) {
        add(cs, kLiveStageCs);
        // (its bytecode kept only when a DIVISOR rule names it: its eyes' twin is made from it)
        if (rules && p.n)
            for (const LiveRule& r : *rules)
                if (r.op == kLiveDivisor && r.shader == p.sh[0].hash) {
                    const auto* b = static_cast<const uint8_t*>(cs.pShaderBytecode);
                    p.cs = std::make_shared<const std::vector<uint8_t>>(b, b + cs.BytecodeLength);
                    break;
                }
    } else {
        add(vs, kLiveStageVs);
        add(ps, kLiveStagePs);
    }
    p.generation = livePipeGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t gen = p.generation;
    AcquireSRWLockExclusive(&livePipesLock);
    livePipes[pso] = std::move(p);
    ReleaseSRWLockExclusive(&livePipesLock);
    // (dropped with the pipeline: the map holds the pipelines alive now, not every one ever made)
    attach_sentinel(static_cast<ID3D12Object*>(const_cast<void*>(pso)), kKindLivePipe, gen);
}
// The plan of the pipeline bound in this list for the root signature bound (cached in the list and the pipeline).
const LivePlan* live_plan_of(ListState& s, bool compute) {
    const uint64_t gen = liveRulesGen.load(std::memory_order_acquire);
    ID3D12RootSignature* root = compute ? s.computeRoot : s.gfxRoot;
    if (!s.liveK) s.liveK = std::make_unique<LiveConstsList>();
    LiveConstsList& k = *s.liveK;
    if (k.pso == s.gamePso && k.root == root && k.gen == gen) return k.plan.get();
    k.pso = s.gamePso;
    k.root = root;
    k.gen = gen;
    k.plan.reset();
    AcquireSRWLockShared(&livePipesLock);
    const auto it = livePipes.find(s.gamePso);
    const bool cached = it != livePipes.end() && it->second.planRoot == root && it->second.planGen == gen;
    if (cached) k.plan = it->second.plan;
    LivePipe pipe;
    const bool known = it != livePipes.end();
    if (known && !cached) pipe = it->second;
    ReleaseSRWLockShared(&livePipesLock);
    if (cached || !known) return k.plan.get();
    std::shared_ptr<const std::vector<LiveRule>> rules;
    AcquireSRWLockShared(&liveRulesLock);
    rules = liveRules;
    ReleaseSRWLockShared(&liveRulesLock);
    const std::shared_ptr<const RootShape> shape = root ? shape_of(root) : nullptr;
    auto plan = std::make_shared<LivePlan>(rules ? live_plan(*rules, pipe.sh, pipe.n, shape.get()) : LivePlan{});
    if (plan->known && !plan->hold && !plan->params.empty())
        logf("d3d12 multiview: live eyes: constants: pipeline %p (%s %016llx): %zu parameter(s) patched for the eyes",
             static_cast<const void*>(s.gamePso), compute ? "cs" : "shader",
             static_cast<unsigned long long>(plan->shader), plan->params.size());
    k.plan = plan;
    AcquireSRWLockExclusive(&livePipesLock);
    if (const auto at = livePipes.find(s.gamePso); at != livePipes.end()) {
        at->second.planRoot = root;
        at->second.planGen = gen;
        at->second.plan = plan;
    }
    ReleaseSRWLockExclusive(&livePipesLock);
    return k.plan.get();
}
uint64_t live_buffer_left(D3D12_GPU_VIRTUAL_ADDRESS va, uint8_t* heap = nullptr);  // (below)
// Our copy of `src` for this list and parameter (the patch recorded here, at the eyes' first call that reads it: on the
// GPU at the same point the game's call reads the game's, so it sees the values the game's call sees, whenever and
// however the game wrote them). Reused for later eye calls of the list until a copy in it writes that buffer again
// (live_written). 0: refused here (the hold set and named), or no room left in our ring (counted; the launch size
// held next).
D3D12_GPU_VIRTUAL_ADDRESS live_copy(List* l, ListState& s, bool compute, D3D12_GPU_VIRTUAL_ADDRESS src,
                                    const LiveParam& p, const LiveEyes& le) {
    LiveConstsList& k = *s.liveK;
    for (const LiveConstsList::Use& u : k.uses)
        if (u.src == src && u.param == &p) return u.dst;
    const uint64_t shader = k.plan ? k.plan->shader : 0;
    if (const char* why = live_record_refused(s.renderPass, l->GetType(), LiveRecord::kPatch)) {
        live_hold_pass(LiveHold::kPass, shader, why);
        return 0;
    }
    // (the patch reads p.rows rows at src: never past the game's buffer; a shorter one patched as far as it goes when
    // every row a rule names lies in it)
    uint8_t heap = 0;  // (its heap type, 0: not known; only a buffer seen made, with its whole range)
    uint64_t left = live_buffer_left(src, &heap);
    uint32_t declared = 0;
    if (!left) {  // (a buffer not seen made: bounded by what the bound shaders declare, which the game must back)
        AcquireSRWLockShared(&livePipesLock);
        const auto it = livePipes.find(s.gamePso);
        LiveShader sh[2];
        uint32_t n = 0;
        if (it != livePipes.end())
            for (n = 0; n < it->second.n; ++n) sh[n] = it->second.sh[n];
        ReleaseSRWLockShared(&livePipesLock);
        const uint32_t key = p.space << 16 | (p.reg & 0xffff);
        for (uint32_t i = 0; i < n; ++i)
            if (std::find(sh[i].cbvs.begin(), sh[i].cbvs.end(), key) != sh[i].cbvs.end())
                declared = std::max(declared, live_declared_rows(sh[i], p.space, p.reg));
        left = uint64_t{declared} * 16;
        if (declared) {
            static std::atomic<int> declSaid{0};
            if (declSaid.fetch_add(1) < 8)
                logf(
                    "d3d12 multiview: live eyes: constants: pipeline %p: cbuffer b%u space%u's buffer wasn't seen "
                    "made: our copy reads the %u row(s) its shader declares (the game backs those)",
                    static_cast<const void*>(s.gamePso), p.reg, p.space, declared);
        }
    }
    uint32_t rows = static_cast<uint32_t>(std::min<uint64_t>(p.rows, left / 16));
    for (const LiveOp& o : p.ops)
        if (o.row >= rows || (live_op_reads_row(o.op) && o.srcRow >= rows)) rows = 0;
    if (!rows) {
        live_hold_pass(LiveHold::kPass, shader,
                       left ? "its constant buffer is shorter than the rows its rules patch"
                            : "its constant buffer's allocation isn't known (a buffer not seen made while live eyes "
                              "were on) nor the size its shader declares: our patch would read past it");
        return 0;
    }
    if (!live_gpu_ready(l)) return 0;
    const uint32_t slots = (rows * 16 + kLiveSlotBytes - 1) / kLiveSlotBytes;
    const LiveFactors fa = live_factors(le.launchW, le.launchH, le.w, le.h);
    uint32_t c[kLivePatchConsts] = {};
    std::memcpy(c + 0, &fa.fx, 4);
    std::memcpy(c + 1, &fa.fy, 4);
    std::memcpy(c + 2, &fa.rx, 4);
    std::memcpy(c + 3, &fa.ry, 4);
    c[4] = rows;
    c[5] = static_cast<uint32_t>(std::min<size_t>(p.ops.size(), kLiveMaxOps));
    for (uint32_t i = 0; i < c[5]; ++i) {
        c[8 + 2 * i] = p.ops[i].packed();
        c[9 + 2 * i] = p.ops[i].packedSource();
    }
    // ([experiment] ace_multiview_live_patch_ahead: an upload heap's source patched in our list before the game's)
    if (D3D12_GPU_VIRTUAL_ADDRESS ahead = 0; live_ahead_patch(l, s, src, heap, rows, c, slots, ahead)) {
        if (k.plans.empty() || k.plans.back() != k.plan) k.plans.push_back(k.plan);
        k.uses.push_back({src, ahead, &p, rows});
        liveCopies.fetch_add(1, std::memory_order_relaxed);
        liveCopyBytes.fetch_add(uint64_t{rows} * 16, std::memory_order_relaxed);
        return ahead;
    }
    if (k.type < 0) k.type = l->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE ? 1 : 0;
    uint32_t at = 0;
    if (!ring_take(s, livePatchRing[k.type], slots, at)) {
        liveRoomShort.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    ID3D12Resource* buf = livePatchBuf[k.type].Get();
    const D3D12_GPU_VIRTUAL_ADDRESS dst = buf->GetGPUVirtualAddress() + uint64_t{at} * kLiveSlotBytes;
    const uint32_t timed = lg_begin(l);  // (live gpu time: the patch, from the end of the work before it)
    {
        Own own;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {buf, 0,
                        k.state == 2 ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_COMMON,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        l->ResourceBarrier(1, &b);
        l->SetPipelineState(livePatchPso.Get());
        l->SetComputeRootSignature(livePatchRoot.Get());
        l->SetComputeRootConstantBufferView(0, src);
        l->SetComputeRoot32BitConstants(1, kLivePatchConsts, c, 0);
        l->SetComputeRootUnorderedAccessView(2, dst);
        l->Dispatch((rows + 63) / 64, 1, 1);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        l->ResourceBarrier(1, &b);
        k.state = 2;
    }
    lg_patch_end(l, timed);
    restore_compute(l, s);  // (the game's pipeline and compute arguments back)
    if (!compute && s.boundTwin) psoOriginal(l, s.boundTwin);
    if (k.plans.empty() || k.plans.back() != k.plan) k.plans.push_back(k.plan);
    k.uses.push_back({src, dst, &p, rows});
    liveCopies.fetch_add(1, std::memory_order_relaxed);
    liveCopyBytes.fetch_add(uint64_t{rows} * 16, std::memory_order_relaxed);
    return dst;
}
// A copy in this list wrote [va, va + bytes) of a buffer: our copies made from it are made again at the next eye call
// (one copy per address and list would give later eye calls the values from before the write). A compute shader's
// UAV write into a constant buffer between two eye calls of one list isn't seen (none in ACE's passes).
std::atomic<uint64_t> liveCopiesStale{0};
void live_written(ListState& s, ID3D12Resource* dst, UINT64 offset, UINT64 bytes) {
    live_ahead_written(s, dst, offset, bytes);  // (the patches' source line: a default-heap source written in its list)
    if (!s.liveK || s.liveK->uses.empty() || !dst) return;
    const D3D12_GPU_VIRTUAL_ADDRESS va = dst->GetGPUVirtualAddress();  // (0: a texture)
    if (!va) return;
    if (bytes == UINT64_MAX) bytes = dst->GetDesc().Width - std::min<UINT64>(offset, dst->GetDesc().Width);
    const D3D12_GPU_VIRTUAL_ADDRESS lo = va + offset, hi = lo + bytes;
    auto& uses = s.liveK->uses;
    const size_t was = uses.size();
    uses.erase(std::remove_if(uses.begin(), uses.end(),
                              [&](const LiveConstsList::Use& u) { return u.src < hi && u.src + u.rows * 16ull > lo; }),
               uses.end());
    liveCopiesStale.fetch_add(was - uses.size(), std::memory_order_relaxed);
}
SRWLOCK liveBufLock = SRWLOCK_INIT;
// Each buffer's heap type by the start of its liveBufs range (the patches ahead: live_ahead.cpp), forgotten with it.
std::unordered_map<D3D12_GPU_VIRTUAL_ADDRESS, uint8_t> liveBufHeaps;
void live_buffer_forget(const void* buffer, uint64_t va) {
    AcquireSRWLockExclusive(&liveBufLock);
    if (const auto it = liveBufs.find(va); it != liveBufs.end() && it->second.buffer == buffer) {
        liveBufs.erase(it);
        liveBufHeaps.erase(va);
    }
    ReleaseSRWLockExclusive(&liveBufLock);
}
// (liveBufLock held) [lo, hi) taken by a newer buffer: every range it overlaps forgotten.
void live_buffer_clear(D3D12_GPU_VIRTUAL_ADDRESS lo, D3D12_GPU_VIRTUAL_ADDRESS hi) {
    auto it = liveBufs.lower_bound(lo);
    if (it != liveBufs.begin() && std::prev(it)->second.end > lo) --it;
    while (it != liveBufs.end() && it->first < hi) liveBufHeaps.erase(it->first), it = liveBufs.erase(it);
}
void live_buffer_made(void* out, const D3D12_RESOURCE_DESC* desc) {
    if (!opts.liveEyes || !out || !desc || desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !desc->Width) return;
    ComPtr<ID3D12Resource> r;
    if (FAILED(static_cast<IUnknown*>(out)->QueryInterface(IID_PPV_ARGS(&r)))) return;
    const D3D12_GPU_VIRTUAL_ADDRESS lo = r->GetGPUVirtualAddress(), hi = lo + desc->Width;
    if (!lo) return;
    // (its heap type kept only with its sentinel: a type never forgotten could be read for a newer buffer at its
    // address; its range as before either way)
    const bool watched = attach_sentinel(r.Get(), kKindLiveBuf, lo);
    AcquireSRWLockExclusive(&liveBufLock);
    live_buffer_clear(lo, hi);
    liveBufs[lo] = {hi, r.Get()};
    if (watched) liveBufHeaps[lo] = 0;  // (watched: its type told next, live_buffer_heap)
    ReleaseSRWLockExclusive(&liveBufLock);
}
void live_buffer_heap(void* out, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE type) {
    if (!opts.liveEyes || !out || !desc || desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !desc->Width) return;
    ComPtr<ID3D12Resource> r;
    if (FAILED(static_cast<IUnknown*>(out)->QueryInterface(IID_PPV_ARGS(&r)))) return;
    const D3D12_GPU_VIRTUAL_ADDRESS lo = r->GetGPUVirtualAddress();
    AcquireSRWLockExclusive(&liveBufLock);
    if (const auto it = liveBufs.find(lo); lo && it != liveBufs.end() && it->second.buffer == r.Get())
        if (const auto h = liveBufHeaps.find(lo); h != liveBufHeaps.end())
            h->second = static_cast<uint8_t>(type);  // (a range live_buffer_made watches)
    ReleaseSRWLockExclusive(&liveBufLock);
}
uint64_t live_buffer_left(D3D12_GPU_VIRTUAL_ADDRESS va, uint8_t* heap) {
    uint64_t left = 0;
    if (heap) *heap = 0;
    AcquireSRWLockShared(&liveBufLock);
    auto it = liveBufs.upper_bound(va);
    if (it != liveBufs.begin() && (--it)->second.end > va) {
        left = it->second.end - va;
        if (heap)
            if (const auto h = liveBufHeaps.find(it->first); h != liveBufHeaps.end()) *heap = h->second;
    }
    ReleaseSRWLockShared(&liveBufLock);
    return left;
}

std::atomic<uint64_t> liveTwinDispatches{0};
// The eyes' twin of a compute pipeline whose plan carries DIVISOR edits (made at its first live dispatch, on the
// game's thread: once, logged), or null with the reason (the launch size then holds).
ID3D12PipelineState* live_twin(List* l, ListState& s, const LivePlan& plan, const char*& why) {
    why = nullptr;
    std::shared_ptr<const std::vector<uint8_t>> code;
    AcquireSRWLockShared(&livePipesLock);
    const auto it = livePipes.find(s.gamePso);
    if (it != livePipes.end()) {
        for (const auto& [root, made] : it->second.twins)
            if (root == s.computeRoot) {  // (tried with this root signature: made or refused)
                ID3D12PipelineState* t = made.Get();
                ReleaseSRWLockShared(&livePipesLock);
                if (!t) why = "its twin couldn't be made (the line above)";
                return t;
            }
        code = it->second.cs;
        if (it->second.twins.size() >= kLiveTwinRoots) code = nullptr, why = "its twins: more root signatures than 4";
    }
    ReleaseSRWLockShared(&livePipesLock);
    if (why) return nullptr;
    if (!code) {
        why = "its bytecode wasn't kept (made before the rules were given)";
        return nullptr;
    }
    const dxil::DxcStatus& dxc = dxil::dxc_load();
    dxil::Options o;
    o.transform = dxil::Transform::kDivisorFromRow;
    o.hash = dxc.validator ? dxil::Hash::kValidator : dxil::Hash::kBypass;
    o.divRow = static_cast<int>(plan.edits[0].row);
    o.divSrcRow = static_cast<int>(plan.edits[0].srcRow);
    for (const LiveOp& e : plan.edits)
        if (static_cast<int>(e.row) == o.divRow && static_cast<int>(e.srcRow) == o.divSrcRow)
            o.divComps |= e.components;
    ComPtr<ID3D12PipelineState> twin;
    std::string err;
    if (plan.edits.size() > 1 && o.divComps != (plan.edits[0].components | plan.edits[1].components))
        err = "divisor edits from more than one row";
    else if (!dxc.compiler)
        err = "no dxcompiler.dll (" + dxc.error + ")";
    if (err.empty()) {
        const dxil::Result r = dxil::rewrite(code->data(), code->size(), o);
        ComPtr<ID3D12Device> d;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = s.computeRoot;
        pd.CS = {r.container.data(), r.container.size()};
        Own own;
        if (!r.error.empty())
            err = "the edit: " + r.error;
        else if (!s.computeRoot || FAILED(l->GetDevice(IID_PPV_ARGS(&d))) ||
                 FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&twin))))
            err = "its pipeline was refused";
        else
            logf(
                "d3d12 multiview: live eyes: constants: pipeline %p (cs %016llx): its eyes' twin made (%s), used only "
                "while live",
                static_cast<const void*>(s.gamePso), static_cast<unsigned long long>(plan.shader), r.notes.c_str());
    }
    if (!err.empty())
        logf("d3d12 multiview: live eyes: constants: pipeline %p (cs %016llx): its eyes' twin can't be made (%s)",
             static_cast<const void*>(s.gamePso), static_cast<unsigned long long>(plan.shader), err.c_str());
    AcquireSRWLockExclusive(&livePipesLock);
    if (const auto at = livePipes.find(s.gamePso); at != livePipes.end() && at->second.twins.size() < kLiveTwinRoots)
        at->second.twins.emplace_back(s.computeRoot, twin);
    ReleaseSRWLockExclusive(&livePipesLock);
    if (!twin) why = "its twin couldn't be made (the line above)";
    return twin.Get();
}
// Before an eye call (a draw into room targets, or a dispatch): each parameter the bound pipeline's plan patches given
// our copy (root CBV) or the patched words (root constants). A plan that holds (a rule says so, or its cbuffer can't be
// reached) holds the launch size from the next frame on.
void live_bind(List* l, ListState& s, bool compute, const LiveEyes& le, LiveBound& b) {
    const LivePlan* plan = live_plan_of(s, compute);
    if (!plan || !plan->known) {
        if (!compute) live_unknown_draw(s);
        return;
    }
    if (plan->hold) return live_hold_pass(LiveHold::kPass, plan->shader, plan->why.c_str());
    if (compute && !plan->edits.empty()) {  // (its eyes run our edited twin: made first, or the launch size held)
        const char* why = nullptr;
        b.twin = live_twin(l, s, *plan, why);
        if (!b.twin) return live_hold_pass(LiveHold::kPass, plan->shader, why);
    }
    const LiveFactors fa = live_factors(le.launchW, le.launchH, le.w, le.h);
    Own own;
    for (const LiveParam& p : plan->params) {
        if (b.n >= 8) break;
        LiveBound::Param& o = b.p[b.n];
        o.index = p.index;
        o.kind = p.kind;
        if (p.kind == kLiveParamCbv) {
            const D3D12_GPU_VIRTUAL_ADDRESS src =
                compute ? (s.computeKind[p.index] == 3 ? s.computeVa[p.index] : 0) : s.gfxCbv[p.index];
            if (!src) {
                static std::atomic<int> unboundSaid{0};
                if (unboundSaid.fetch_add(1) < 4)
                    logf(
                        "d3d12 multiview: live eyes: constants: pipeline %p: root parameter %u (a CBV its rules patch) "
                        "not bound as one at an eye call: not patched",
                        static_cast<const void*>(s.gamePso), p.index);
                continue;
            }
            const D3D12_GPU_VIRTUAL_ADDRESS dst = live_copy(l, s, compute, src, p, le);
            if (!dst) {
                if (liveGpuState.load(std::memory_order_relaxed) < 0)
                    live_hold_pass(LiveHold::kPass, plan->shader, "our patch couldn't be made (the line above)");
                else
                    live_hold_pass(LiveHold::kConstRoom, plan->shader,
                                   "no room left in our ring for its patched copy (the GPU behind)");
                continue;
            }
            if (compute)
                l->SetComputeRootConstantBufferView(p.index, dst);
            else
                l->SetGraphicsRootConstantBufferView(p.index, dst);
            if (liveControl.load(std::memory_order_relaxed) && !compute) grp_param(s, p.index, kParamCbv, dst);
            o.va = src;
            ++b.n;
            continue;
        }
        // Root constants: the words the ops name, as the game set them, patched.
        const uint32_t* set = compute ? s.consts.get() : s.gfxConsts.get();
        const uint64_t setBits = compute ? s.constSet[p.index] : s.gfxConstSet[p.index];
        if (!set) continue;
        uint32_t lo = 64, hi = 0;
        for (const LiveOp& op : p.ops)
            for (uint32_t c = 0; c < 4; ++c)
                if (op.components >> c & 1) lo = std::min(lo, op.row * 4 + c), hi = std::max(hi, op.row * 4 + c + 1);
        if (lo >= hi || hi > 64 || hi - lo > kLiveMaxOps * 4)
            return live_hold_pass(LiveHold::kPass, plan->shader,
                                  "its patched root constants lie past 64 words, span more than 96, or name none");
        uint32_t words[64];
        std::memcpy(words, &set[p.index * 64], sizeof(words));
        for (uint32_t w = lo; w < hi; ++w)
            if (!(setBits >> w & 1))
                return live_hold_pass(LiveHold::kPass, plan->shader, "a root constant it patches was never set");
        for (const LiveOp& op : p.ops)  // (an add's or a copy's source words, as the game set them)
            for (uint32_t c = 0; c < 4 && live_op_reads_row(op.op); ++c)
                if ((op.components >> c & 1) &&
                    !(setBits >> std::min(63u, op.srcRow * 4 + (op.srcComp == kLiveSameComp ? c : op.srcComp)) & 1))
                    return live_hold_pass(LiveHold::kPass, plan->shader, "a root constant it reads was never set");
        std::memcpy(o.words, &words[lo], (hi - lo) * 4);
        live_apply(p.ops, words, 64, fa);
        if (compute)
            l->SetComputeRoot32BitConstants(p.index, hi - lo, &words[lo], lo);
        else
            l->SetGraphicsRoot32BitConstants(p.index, hi - lo, &words[lo], lo);
        o.at = lo;
        o.n = hi - lo;
        liveConstWords.fetch_add(hi - lo, std::memory_order_relaxed);
        ++b.n;
    }
    if (b.twin && b.n < plan->params.size()) b.twin = nullptr;  // (its patched values missing: not the twin either)
    if (b.n) liveBoundCalls.fetch_add(1, std::memory_order_relaxed);
}
// After it: the game's own values back for whatever comes next (the focus views' calls read them).
void live_unbind(List* l, bool compute, const LiveBound& b) {
    if (!b.n || liveControl.load(std::memory_order_relaxed)) return;
    Own own;
    for (uint32_t i = 0; i < b.n; ++i) {
        const LiveBound::Param& o = b.p[i];
        if (o.kind == kLiveParamCbv) {
            if (compute)
                l->SetComputeRootConstantBufferView(o.index, o.va);
            else
                l->SetGraphicsRootConstantBufferView(o.index, o.va);
        } else if (compute) {
            l->SetComputeRoot32BitConstants(o.index, o.n, o.words, o.at);
        } else {
            l->SetGraphicsRoot32BitConstants(o.index, o.n, o.words, o.at);
        }
    }
}

}  // namespace impl

int live_ahead_heap_for_tests(uint64_t va, uint64_t bytes) {
    uint8_t heap = 0;
    return impl::live_buffer_left(va, &heap) >= bytes ? heap : 0;
}
void live_buffer_note_for_tests(uint64_t va, uint64_t bytes, int heapType) {
    AcquireSRWLockExclusive(&impl::liveBufLock);
    impl::live_buffer_clear(va, va + bytes);
    impl::liveBufs[va] = {va + bytes, nullptr};
    impl::liveBufHeaps[va] = static_cast<uint8_t>(heapType);
    ReleaseSRWLockExclusive(&impl::liveBufLock);
}

}  // namespace simqvfr::mv12
