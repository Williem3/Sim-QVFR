// The game's pipelines as they are made: compute pipelines noted, the pipeline hooks, a draw's twin looked up.
#include "engine/multiview/pipelines.h"
#include "engine/multiview/live_specks.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/leave_out.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/sky_eye.h"

namespace simqvfr::mv12 {
namespace impl {

// A compute pipeline's thread group size (its CS's PSV0), for cutting its dispatches to the focus views (F1b).
SRWLOCK threadsLock = SRWLOCK_INIT;
SRWLOCK packingLock = SRWLOCK_INIT;
std::atomic<uint32_t> packingChecked{0}, packingFound{0};
bool packingWorker = false;
SRWLOCK aoPipeLock = SRWLOCK_INIT;
std::atomic<uint32_t> aoPipesN{0};
void ao_pipe_set(const void* pso, std::shared_ptr<const AoPipe> p) {
    const WorkGuard current(pso);
    if (!current.ok) return;
    AcquireSRWLockExclusive(&aoPipeLock);
    if (p)
        aoPipes[pso] = std::move(p);
    else
        aoPipes.erase(pso);
    aoPipesN.store(static_cast<uint32_t>(aoPipes.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&aoPipeLock);
}
void mask_compute_check(const void* pso, uint64_t hash, const std::vector<uint8_t>& code,
                        const std::function<const std::string&()>& ir) {
    {
        std::unique_lock<std::mutex> lock(packingQueueLock);
        if (const auto it = maskComputeSeen.find(hash); it != maskComputeSeen.end()) {
            std::shared_ptr<const AoPipe> p = it->second;  // (another pipeline of the same shader: named the same)
            lock.unlock();
            if (p) ao_pipe_set(pso, std::move(p));
            return;
        }
    }
    const std::string& text = ir();
    const dxil::ComputeProducerShape c = text.find("textureStore") != std::string::npos
                                             ? dxil::compute_producer_shape(text)
                                             : dxil::ComputeProducerShape{};
    std::shared_ptr<const AoPipe> pipe;
    if (c.found) {
        auto made = std::make_shared<AoPipe>();
        made->hash = hash;
        made->shape = c;
        psv_numthreads(code.data(), code.size(), made->threads);
        pipe = std::move(made);
    }
    {
        std::lock_guard<std::mutex> lock(packingQueueLock);
        maskComputeSeen[hash] = pipe;
    }
    if (pipe) ao_pipe_set(pso, pipe);
    if (!c.found || !say(kSayMaskCompute, 16)) return;
    std::string rows;
    for (const int r : c.uvRows) rows += (rows.empty() ? "" : ", ") + std::to_string(r);
    uint32_t n[3] = {};
    const bool threads = psv_numthreads(code.data(), code.size(), n);
    logf(
        "d3d12 multiview: screen masks: compute pipeline %p (cs %016llx, %ux%ux%u threads) makes a screen-space mask "
        "from depth (a sample at its thread's UV, cb space%u b%u registers %s; the position rebuilt by the block at "
        "register %d; stored at u%u space%u): no compute producer is made again for the focus views, its mask stays "
        "the eye's",
        pso, static_cast<unsigned long long>(hash), threads ? n[0] : 0, threads ? n[1] : 0, threads ? n[2] : 0,
        c.cbSpace, c.cbReg, rows.c_str(), c.block, c.uavReg, c.uavSpace);
}
// Bounded: the bytecode only until it is read (the answer kept, a few hundred bytes), let go with its pipeline
// (a sentinel), at most kCompPsMost bytes waiting at once (past it a pipeline's isn't kept: refused if made again).
SRWLOCK compPsLock = SRWLOCK_INIT;
uint64_t compPsBytes = 0;                                                             // under compPsLock
constexpr uint64_t kCompPsMost = 16ull << 20;
void comp_ps_forget(const void* pso) {
    AcquireSRWLockExclusive(&compPsLock);
    if (const auto it = compPs.find(pso); it != compPs.end()) compPsBytes -= it->second->size(), compPs.erase(it);
    compGuards.erase(pso);
    ReleaseSRWLockExclusive(&compPsLock);
}
void comp_ps_keep(ID3D12PipelineState* pso, const StreamCopy& stream) {
    if (stream.psAt == SIZE_MAX) return;
    if (stream.layoutAt != SIZE_MAX) {
        D3D12_INPUT_LAYOUT_DESC il{};
        std::memcpy(&il, stream.bytes.data() + stream.layoutAt, sizeof(il));
        if (il.NumElements) return;  // (vertex input: not a full-screen pass)
    }
    const D3D12_SHADER_BYTECODE ps = stream_shader(stream, stream.psAt);
    if (!ps.pShaderBytecode || !ps.BytecodeLength) return;
    const auto* p = static_cast<const uint8_t*>(ps.pShaderBytecode);
    auto bytes = std::make_shared<const std::vector<uint8_t>>(p, p + ps.BytecodeLength);
    AcquireSRWLockExclusive(&compPsLock);
    const bool room = compPsBytes + bytes->size() <= kCompPsMost;
    if (room) {
        if (const auto it = compPs.find(pso); it != compPs.end()) compPsBytes -= it->second->size();
        compPsBytes += bytes->size();
        compPs[pso] = std::move(bytes);
    }
    const size_t n = compPs.size();
    const uint64_t total = compPsBytes;
    ReleaseSRWLockExclusive(&compPsLock);
    if (!room) {
        static std::atomic<bool> fullSaid{false};
        if (!fullSaid.exchange(true))
            logf(
                "d3d12 multiview: focus textures: the guard's kept pixel shaders are at their bound (%zu, %llu KB): a "
                "full-screen pipeline made past it is refused if a set would make its pass again",
                n, static_cast<unsigned long long>(total >> 10));
        return;
    }
    attach_sentinel(pso, kKindCompPs, 0);
}
// The guard's reading of a pipeline: null when its pixel shader wasn't kept (made before the key, or not full-screen).
std::shared_ptr<const CompGuard> comp_guard(const void* pso) {
    std::shared_ptr<const std::vector<uint8_t>> code;
    AcquireSRWLockShared(&compPsLock);
    if (const auto it = compGuards.find(pso); it != compGuards.end()) {
        auto g = it->second;
        ReleaseSRWLockShared(&compPsLock);
        return g;
    }
    if (const auto it = compPs.find(pso); it != compPs.end()) code = it->second;
    ReleaseSRWLockShared(&compPsLock);
    if (!code) return nullptr;
    auto g = std::make_shared<CompGuard>();
    g->hash = pso_hashes(pso);
    std::string error;
    const std::string ir = dxil::disassemble(code->data(), code->size(), &error);
    if (ir.empty())
        g->reads.why =
            "its pixel shader not disassembled (" + (error.empty() ? std::string("no dxcompiler") : error) + ")";
    else
        g->reads = dxil::final_pass_reads(ir);
    const auto& r = g->reads;
    logf(
        "d3d12 multiview: focus textures: guard read pipeline %p (vs %016llx ps %016llx): %s; SV_Position %s, "
        "binding(s): %zu sampled at TEXCOORD, %zu loaded at the pixel (%d load(s)), %zu read otherwise; %d read "
        "through an unknown binding",
        pso, static_cast<unsigned long long>(g->hash.first), static_cast<unsigned long long>(g->hash.second),
        r.why.empty() ? "read" : r.why.c_str(),
        r.readsPosition ? "USED OTHERWISE" : (r.pixelLoads ? "only as loads' pixel" : "not read"), r.direct.size(),
        r.pixel.size(), r.pixelLoads, r.other.size(), r.unknown);
    std::shared_ptr<const CompGuard> done = g;
    AcquireSRWLockExclusive(&compPsLock);
    compGuards[pso] = done;
    if (const auto it = compPs.find(pso); it != compPs.end()) compPsBytes -= it->second->size(), compPs.erase(it);
    ReleaseSRWLockExclusive(&compPsLock);
    return done;
}
SRWLOCK msaaPipeLock = SRWLOCK_INIT;
void msaa_pipe_set(const void* pso, std::shared_ptr<const MsaaPipe> p) {
    const WorkGuard current(pso);
    if (!current.ok) return;
    AcquireSRWLockExclusive(&msaaPipeLock);
    if (p && p->shape.found) liveResolveKnown.store(true, std::memory_order_relaxed);  // (live_specks: its gate)
    if (p)
        msaaPipes[pso] = std::move(p);
    else
        msaaPipes.erase(pso);
    ReleaseSRWLockExclusive(&msaaPipeLock);
}
void msaa_check(const void* pso, uint64_t hash, const std::vector<uint8_t>& code,
                const std::function<const std::string&()>& ir) {
    std::shared_ptr<const MsaaPipe> p;
    {
        std::lock_guard<std::mutex> lock(packingQueueLock);
        if (const auto it = msaaSeen.find(hash); it != msaaSeen.end()) p = it->second;
    }
    if (!p) {
        auto made = std::make_shared<MsaaPipe>();
        made->hash = hash;
        made->shape = dxil::msaa_resolve_shape(ir());
        psv_numthreads(code.data(), code.size(), made->threads);
        p = made;
        {
            std::lock_guard<std::mutex> lock(packingQueueLock);
            msaaSeen[hash] = p;
        }
        const dxil::MsaaResolveShape& r = p->shape;
        // (a shader queued because its PSV0 couldn't say, that reads no Texture2DMS: nothing to say)
        if ((r.found || r.why != "no Texture2DMS read") && say(kSayMsaaShape, 32)) {
            if (r.found)
                logf(
                    "d3d12 multiview: post: msaa: compute pipeline %p (cs %016llx, %ux%ux%u threads) is an MSAA "
                    "resolve "
                    "with history by structure (%u samples; viewport row %d, inverse block %d, previous block %d; t%u "
                    "multisampled, t%u depth, t%u history, u%u output; cb b%u %u bytes): made again for the focus "
                    "views "
                    "while it feeds the final pass",
                    pso, static_cast<unsigned long long>(hash), p->threads[0], p->threads[1], p->threads[2], r.samples,
                    r.offsetRow, r.inverse, r.previous, r.msReg, r.depthReg, r.historyReg, r.uavReg, r.cbReg, r.cbSize);
            else
                logf(
                    "d3d12 multiview: post: msaa: compute pipeline %p (cs %016llx) reads a multisampled texture but "
                    "isn't a resolve the focus views can make again: %s (if it feeds the final pass, (a) our box "
                    "resolve "
                    "stands in)",
                    pso, static_cast<unsigned long long>(hash), r.why.c_str());
        }
    }
    msaa_pipe_set(pso, p);
}
void packing_check(const PackingWork& w) {
    if (w.twin)
        return sky_draw_check(static_cast<ID3D12PipelineState*>(const_cast<void*>(w.pso)), w.twin, *w.vs, *w.ps);
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : *w.cs) h = (h ^ b) * 1099511628211ull;
    std::string disassembly;
    bool disassembled = false;
    const auto ir_of = [&]() -> const std::string& {
        if (!disassembled) disassembly = dxil::disassemble(w.cs->data(), w.cs->size()), disassembled = true;
        return disassembly;
    };
    if (w.cull && cull_claim(w.pso, w.cullSeq)) cull_check(w.pso, h, ir_of);
    if (w.masks) mask_compute_check(w.pso, h, *w.cs, ir_of);
    if (w.msaa) msaa_check(w.pso, h, *w.cs, ir_of);
    if (w.sky) sky_grid_check(w.pso, h, *w.cs, ir_of);
    if (!w.aa) return;
    std::shared_ptr<const PackingPass> found;
    bool cached = false;
    {
        std::lock_guard<std::mutex> lock(packingQueueLock);
        if (const auto it = packingCache.find(h); it != packingCache.end()) found = it->second, cached = true;
    }
    if (!cached) {
        const std::string& ir = ir_of();
        if (ir.find("textureStore") != std::string::npos) {
            auto e = dxil::camera_motion_encoding(ir);
            if (e.found) {
                auto pp = std::make_shared<PackingPass>();
                pp->enc = e;
                found = pp;
            }
        }
        std::lock_guard<std::mutex> lock(packingQueueLock);
        packingCache[h] = found;
    }
    if (found) {
        const WorkGuard current(w.pso);
        if (!current.ok) return;
        AcquireSRWLockExclusive(&packingLock);
        packingOf[w.pso] = found;
        ReleaseSRWLockExclusive(&packingLock);
        if (packingFound.fetch_add(1) < 4)
            logf(
                "d3d12 multiview: focus aa: pipeline %p makes camera motion from depth (cb space %u register %u; "
                "rows %d-%d inverse, %d-%d current, %d-%d previous; factor %.3g,%.3g; y %s; pixel offset row %d)",
                w.pso, found->enc.cbSpace, found->enc.cbReg, found->enc.inverse, found->enc.inverse + 3,
                found->enc.current, found->enc.current + 3, found->enc.previous, found->enc.previous + 3,
                found->enc.factor[0], found->enc.factor[1], found->enc.yNegated ? "negated" : "as is",
                found->enc.pixelOffsetRow);
    }
    packingChecked.fetch_add(1);
}
void packing_push(PackingWork&& work);  // (below)
void sky_draw_queue(ID3D12PipelineState* pso, std::shared_ptr<Twin> twin, const std::vector<uint8_t>& vs,
                    const std::vector<uint8_t>& ps) {
    if (vs.empty() || ps.empty()) return;
    PackingWork w{pso, nullptr, false};
    w.gen = pipe_gen(pso);
    w.twin = std::move(twin);
    w.vs = std::make_shared<const std::vector<uint8_t>>(vs);
    w.ps = std::make_shared<const std::vector<uint8_t>>(ps);
    packing_push(std::move(w));
}
void packing_queue(const void* pso, const D3D12_SHADER_BYTECODE& cs, bool aa, bool cull, bool masks = false,
                   bool msaa = false, bool sky = false) {
    if (!cs.pShaderBytecode || !cs.BytecodeLength) return;
    {
        AcquireSRWLockExclusive(&packingLock);  // (a pipeline made again at an old address: not the old one)
        packingOf.erase(pso);
        ReleaseSRWLockExclusive(&packingLock);
    }
    cull_forget(pso);
    const auto* b = static_cast<const uint8_t*>(cs.pShaderBytecode);
    auto bytes = std::make_shared<const std::vector<uint8_t>>(b, b + cs.BytecodeLength);
    // (focus culling: pending until the worker reads it, or a dispatch of it reads it first; the tests may leave it to
    // the dispatch)
    const uint64_t seq = cull ? cull_pend(pso, bytes) : 0;
    const bool deferred = cull && cull_deferred();
    if (deferred && !aa && !masks && !msaa && !sky) return;
    PackingWork w{pso, std::move(bytes), aa, cull && !deferred, masks, msaa, seq, pipe_gen(pso), sky};
    packing_push(std::move(w));
}
void packing_push(PackingWork&& work) {
    std::lock_guard<std::mutex> lock(packingQueueLock);
    packingQueue.push_back(std::move(work));
    if (!packingWorker) {
        packingWorker = true;
        std::thread([] {
            for (;;) {
                PackingWork w;
                {
                    std::unique_lock<std::mutex> lock(packingQueueLock);
                    packingWake.wait(lock, [] { return !packingQueue.empty(); });
                    w = std::move(packingQueue.front());
                    packingQueue.pop_front();
                }
                try {
                    work_begin(w.pso, w.gen);
                    packing_check(w);
                } catch (...) {
                }
                work_end();
            }
        }).detach();
    }
    packingWake.notify_one();
}
// A pipeline made at an address: the shader hashes and thread counts of an earlier one there let go, on every path and
// whatever the stages and census are (the writers below then set its own where they name it; else none, never the
// earlier one's). One map access per pipeline made, nothing per draw.
std::atomic<bool> forgetOff{false};  // (the tests' control: as before, an earlier pipeline's entry left)
SRWLOCK pipeGenLock = SRWLOCK_INIT;
std::unordered_map<const void*, uint64_t> pipeGen;
std::atomic<bool> claimOff{false};             // (the tests' control: the worker writes whatever was made since)
std::atomic<bool> libStreamComputeOff{false};  // (the tests' control: a compute stream loaded isn't noted, as before)
// Compute pipelines loaded from the game's pipeline library as a stream (LoadPipeline): the pipelines line's count
// (not one of the mod ABI's counters, which are mv12::Count's in order).
std::atomic<uint64_t> libraryComputeLoads{0};
thread_local const void* workPso = nullptr;
thread_local uint64_t workGen = 0;
uint64_t pipe_gen(const void* pso) {
    AcquireSRWLockShared(&pipeGenLock);
    const auto it = pipeGen.find(pso);
    const uint64_t g = it == pipeGen.end() ? 0 : it->second;
    ReleaseSRWLockShared(&pipeGenLock);
    return g;
}
void work_begin(const void* pso, uint64_t gen) {
    workPso = pso, workGen = gen;
}
void work_end() {
    workPso = nullptr, workGen = 0;
}
WorkGuard::WorkGuard(const void* pso) {
    AcquireSRWLockShared(&pipeGenLock);  // (held until the write is done: no pipeline made at the address meanwhile)
    if (pso && pso == workPso && !claimOff.load(std::memory_order_relaxed)) {
        const auto it = pipeGen.find(pso);
        ok = (it == pipeGen.end() ? 0 : it->second) == workGen;
    }
}
WorkGuard::~WorkGuard() {
    ReleaseSRWLockShared(&pipeGenLock);
}
void pipeline_made_at(void* object) {
    if (!object || ownCalls) return;
    AcquireSRWLockExclusive(&pipeGenLock);
    ++pipeGen[object];
    ReleaseSRWLockExclusive(&pipeGenLock);
    if (forgetOff.load(std::memory_order_relaxed)) return;
    auto* pso = static_cast<ID3D12PipelineState*>(object);
    AcquireSRWLockExclusive(&vsHashLock);
    vsHashes.erase(pso);
    ReleaseSRWLockExclusive(&vsHashLock);
    AcquireSRWLockExclusive(&threadsLock);
    computeThreads.erase(pso);
    ReleaseSRWLockExclusive(&threadsLock);
}
void note_compute(void* object, const D3D12_SHADER_BYTECODE& cs) {
    // (a pipeline made at a released one's address isn't it: focus culling's record of the old one goes even while
    // culling is off now, or cs_hash names this one by the old shader: live eyes' rules, the trace, the logs)
    if (object && !ownCalls) cull_forget(object);
    // (and ace_multiview_leave_out's graphics record: its shaders would name this one instead of its cs; the stream
    // route's note_pipeline after this keeps a compute stream's own)
    if (object && !ownCalls) leave_out_forget(object);
    if (object && !ownCalls) mirror_note(cs);
    if (object && !ownCalls && shader_dump_on()) shader_dump_note("cs", cs.pShaderBytecode, cs.BytecodeLength);
    if (object && !ownCalls && opts.liveEyes) live_pipe_note(object, {}, {}, cs);
    if (object && !ownCalls && opts.aaTrace) aa_trace_keep(cs);
    // (focus culling: every compute pipeline's reflection read on the worker while it is on, ace_multiview_focus_cull=1)
    const bool cullOn = focusCullMode.load(std::memory_order_relaxed) == 1;
    // (focus screen masks: a compute mask producer recognised and logged, nothing more; a pipeline made again at an old
    // address isn't the old one until the worker says so)
    if (object && !ownCalls && opts.screenMasks) ao_pipe_set(object, nullptr);
    // (MSAA (b): a shader reading a multisampled texture read on the worker, with the post stage, the chain off)
    const int psvMs = object && !ownCalls && (opts.stages & kStagePost) && !opts.postChain && opts.msaaFocus >= 2
                          ? psv_ms_srv(cs.pShaderBytecode, cs.BytecodeLength)
                          : 0;
    const bool msaa = msaa_shape_wanted(psvMs);
    if (psvMs < 0) {
        static std::atomic<bool> unknownSaid{false};
        if (!unknownSaid.exchange(true))
            log_line(
                "d3d12 multiview: post: msaa: compute shaders whose PSV0 bindings carry no resource kind (records "
                "before version 2) are read on the worker for the MSAA resolve's shape (whether they read a "
                "Texture2DMS is found there)");
    }
    if (object && !ownCalls) msaa_pipe_set(object, nullptr);
    // (the sky eye fix: every compute shader read for a grid of view rays; one made again at an old address isn't it)
    // (only with ace_multiview_sky_eye_log=1: else nothing read for it, the queue as before)
    if (object && !ownCalls) sky_grid_forget(object);
    const bool sky = sky_eye_log_on();
    if (object && !ownCalls && (aa_auto() || cullOn || opts.screenMasks || msaa || sky))
        packing_queue(object, cs, aa_auto(), cullOn, opts.screenMasks, msaa, sky);
    if (!object || ownCalls || !(opts.stages & kStagePost)) return;
    auto* pso = static_cast<ID3D12PipelineState*>(object);
    {  // (the logs name a compute pipeline by its CS, however it was made: a stream's or a library's too)
        uint64_t h = 14695981039346656037ull;
        const auto* p = static_cast<const uint8_t*>(cs.pShaderBytecode);
        for (size_t i = 0; p && i < cs.BytecodeLength; ++i) h = (h ^ p[i]) * 1099511628211ull;
        AcquireSRWLockExclusive(&vsHashLock);
        vsHashes[pso] = {h, 0};
        ReleaseSRWLockExclusive(&vsHashLock);
    }
    uint32_t n[3] = {};
    const bool known = psv_numthreads(cs.pShaderBytecode, cs.BytecodeLength, n);
    AcquireSRWLockExclusive(&threadsLock);
    if (known)
        computeThreads[pso] = {n[0], n[1], n[2]};
    else
        computeThreads.erase(pso);
    ReleaseSRWLockExclusive(&threadsLock);
}

HRESULT STDMETHODCALLTYPE gfxPsoHook(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid,
                                     void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return gfxPsoOriginal(d, desc, riid, out); });
    if (SUCCEEDED(hr) && !ownCalls) bump(kPipelinesMade);
    if (desc && !ownCalls) cached_blob(desc->CachedPSO.CachedBlobSizeInBytes, hr);
    if (SUCCEEDED(hr) && out && *out) pipeline_made_at(*out);
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState)) {
        const std::vector<uint8_t> s = stream_of_desc(*desc);
        note_pipeline(d, *out, s.data(), s.size());
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE computePsoHook(ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid,
                                         void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return computePsoOriginal(d, desc, riid, out); });
    if (SUCCEEDED(hr) && out && *out) pipeline_made_at(*out);
    // (the logs name it by its CS)
    if (SUCCEEDED(hr) && out && *out && desc && (opts.census || opts.stages) && !ownCalls) {
        uint64_t h = 14695981039346656037ull;
        const auto* p = static_cast<const uint8_t*>(desc->CS.pShaderBytecode);
        for (size_t i = 0; p && i < desc->CS.BytecodeLength; ++i) h = (h ^ p[i]) * 1099511628211ull;
        AcquireSRWLockExclusive(&vsHashLock);
        vsHashes[static_cast<ID3D12PipelineState*>(*out)] = {h, 0};
        ReleaseSRWLockExclusive(&vsHashLock);
    }
    if (SUCCEEDED(hr) && out && *out && !ownCalls) erase_twin(static_cast<ID3D12PipelineState*>(*out), 0);
    if (SUCCEEDED(hr) && out && *out && desc) note_compute(*out, desc->CS);
    return hr;
}
HRESULT STDMETHODCALLTYPE streamPsoHook(ID3D12Device2* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid,
                                        void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return streamPsoOriginal(d, desc, riid, out); });
    if (SUCCEEDED(hr) && !ownCalls) bump(kPipelinesMade);
    if (SUCCEEDED(hr) && out && *out) pipeline_made_at(*out);
    if (desc && !ownCalls) {
        StreamCopy look;
        copy_stream(desc->pPipelineStateSubobjectStream, desc->SizeInBytes, look);
        cached_blob(look.cachedBytes, hr);
        if (SUCCEEDED(hr) && out && *out && look.csAt != SIZE_MAX) note_compute(*out, stream_shader(look, look.csAt));
    }
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState))
        note_pipeline(d, *out, desc->pPipelineStateSubobjectStream,
                      desc->SizeInBytes);  // (compute streams: only the erase)
    return hr;
}
HRESULT STDMETHODCALLTYPE libGfxHook(ID3D12PipelineLibrary* lib, LPCWSTR name,
                                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return libGfxOriginal(lib, name, desc, riid, out); });
    library_load(hr, name);
    if (SUCCEEDED(hr) && out && *out) pipeline_made_at(*out);
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState)) {
        ComPtr<ID3D12Device> d;
        if (SUCCEEDED(lib->GetDevice(IID_PPV_ARGS(&d)))) {
            const std::vector<uint8_t> s = stream_of_desc(*desc);
            note_pipeline(d.Get(), *out, s.data(), s.size());
        }
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE libComputeHook(ID3D12PipelineLibrary* lib, LPCWSTR name,
                                         const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return libComputeOriginal(lib, name, desc, riid, out); });
    if (SUCCEEDED(hr) && out && *out) pipeline_made_at(*out);
    if (SUCCEEDED(hr) && out && *out && !ownCalls) erase_twin(static_cast<ID3D12PipelineState*>(*out), 0);
    if (SUCCEEDED(hr) && out && *out && desc) note_compute(*out, desc->CS);
    return hr;
}
HRESULT STDMETHODCALLTYPE libStreamHook(ID3D12PipelineLibrary1* lib, LPCWSTR name,
                                        const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return libStreamOriginal(lib, name, desc, riid, out); });
    library_load(hr, name);
    if (SUCCEEDED(hr) && out && *out) pipeline_made_at(*out);
    // (a compute stream: noted as a made one is, its records of a released pipeline at the address let go; note_pipeline
    // below takes graphics streams only)
    if (SUCCEEDED(hr) && desc && out && *out && !ownCalls && !libStreamComputeOff.load(std::memory_order_relaxed)) {
        StreamCopy look;
        copy_stream(desc->pPipelineStateSubobjectStream, desc->SizeInBytes, look);
        if (look.csAt != SIZE_MAX) {
            libraryComputeLoads.fetch_add(1, std::memory_order_relaxed);
            erase_twin(static_cast<ID3D12PipelineState*>(*out), 0);
            note_compute(*out, stream_shader(look, look.csAt));
        }
    }
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState)) {
        ComPtr<ID3D12Device> d;
        if (SUCCEEDED(lib->GetDevice(IID_PPV_ARGS(&d))))
            note_pipeline(d.Get(), *out, desc->pPipelineStateSubobjectStream, desc->SizeInBytes);
    }
    return hr;
}

// 0: not a stereo game pipeline (or not known); 1: stereo, no twin yet; 2: its twin ready (in `twin`).
int twin_of(ID3D12PipelineState* pso, ID3D12PipelineState*& twin) {
    twin = nullptr;
    if (!pso) return 0;
    AcquireSRWLockShared(&twinLock);
    const auto it = twins.find(pso);
    int state = 0;
    if (it != twins.end() && it->second) {
        twin = it->second->pso.load(std::memory_order_acquire);
        state = twin ? 2 : 1;
    }
    ReleaseSRWLockShared(&twinLock);
    return state;
}

// In a doubling list, a stereo pipeline whose twin is still pending (made since the mode was decided): its twin made
// now on this thread if its job is still queued, else waited for (3 s at most), so the list's eyes all come from
// twins. Null: refused, or not in time (the caller draws it as the game made it and counts the eyes as mixed).
ID3D12PipelineState* twin_now(ID3D12PipelineState* pso) {
    const int64_t t0 = ticks();
    Job job;
    bool took = false;
    {
        std::lock_guard<std::mutex> lock(jobMutex);
        for (auto it = jobs.begin(); it != jobs.end(); ++it)
            if (!it->perEye && it->game == pso) {
                job = std::move(*it);
                jobs.erase(it);
                ++jobsInFlight;
                took = true;
                break;
            }
    }
    if (took) {
        make_twin(job);
        std::lock_guard<std::mutex> lock(jobMutex);
        --jobsInFlight;
    }
    ID3D12PipelineState* twin = nullptr;
    {
        std::unique_lock<std::mutex> lock(twinReadyLock);
        twinReady.wait_for(lock, std::chrono::seconds(3),
                           [&] { return twin_of(pso, twin) != 1 || !refused_why(pso).empty(); });
    }
    const int64_t spent = ticks() - t0;
    twinWaits.fetch_add(1);
    twinWaitTicks.fetch_add(static_cast<uint64_t>(spent));
    if (say(kSayTwinWait, 16))
        logf(
            "d3d12 multiview: doubling: waited %.1f ms on the game's thread for pipeline %p's twin (%s, %s): a "
            "doubling list draws every stereo draw by its twin",
            ms(static_cast<uint64_t>(spent)), static_cast<void*>(pso), took ? "made here" : "made by our thread",
            twin ? "ready" : "not ready: drawn as the game made it");
    return twin;
}

}  // namespace impl

void compute_made_for_tests(void* pso, const D3D12_SHADER_BYTECODE& cs) {
    impl::note_compute(pso, cs);
}
std::pair<uint64_t, uint64_t> pipeline_hashes_for_tests(const void* pso) {
    return impl::pso_hashes(pso);
}
void pipeline_forget_off_for_tests(bool off) {
    impl::forgetOff.store(off, std::memory_order_relaxed);
}
void pipeline_made_for_tests(const void* pso) {
    impl::pipeline_made_at(const_cast<void*>(pso));
}
uint64_t pipeline_gen_for_tests(const void* pso) {
    return impl::pipe_gen(pso);
}
void packing_check_for_tests(const void* pso, const std::vector<uint8_t>& cs, bool msaa, bool sky, uint64_t gen) {
    impl::PackingWork w{pso, std::make_shared<const std::vector<uint8_t>>(cs), false, false, false, msaa, 0, gen, sky};
    impl::work_begin(pso, gen);
    impl::packing_check(w);
    impl::work_end();
}
void library_compute_off_for_tests(bool off) {
    impl::libStreamComputeOff.store(off, std::memory_order_relaxed);
}
uint32_t compute_threads_for_tests(const void* pso) {
    uint32_t n[3] = {};
    return impl::threads_of(static_cast<ID3D12PipelineState*>(const_cast<void*>(pso)), n)
               ? n[0] * 10000 + n[1] * 100 + n[2]
               : 0;
}
void packing_claim_off_for_tests(bool off) {
    impl::claimOff.store(off, std::memory_order_relaxed);
}
bool msaa_pipe_known_for_tests(const void* pso) {
    return impl::msaa_pipe(pso) != nullptr;
}

}  // namespace simqvfr::mv12
