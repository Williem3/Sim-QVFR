// What other files use from pipelines.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"

namespace simqvfr::mv12 {
namespace impl {

// Pipelines by address: a generation each, one more each time a pipeline is made there (pipeline_made_at). Work
// queued for the packing worker carries its pipeline's generation; the worker's results are written only while it
// is still current (WorkGuard, held across the check and the write), never onto a pipeline made since at the address.
uint64_t pipe_gen(const void* pso);
extern std::atomic<uint64_t> libraryComputeLoads;
void work_begin(const void* pso, uint64_t gen);  // (the packing worker, around one work's checks)
void work_end();
struct WorkGuard {
    explicit WorkGuard(const void* pso);
    ~WorkGuard();
    WorkGuard(const WorkGuard&) = delete;
    WorkGuard& operator=(const WorkGuard&) = delete;
    bool ok = true;  // (false: the work's pipeline was let go, another made at its address: write nothing)
};

extern SRWLOCK threadsLock;
extern std::unordered_map<ID3D12PipelineState*, std::array<uint32_t, 3>> computeThreads;
// focus_aa's camera motion: a game's motion-vector packing pass (dxil::camera_motion_encoding), found by structure in
// each compute pipeline's shader on a worker thread (cached by the shader's hash), and the root CBV each of its
// dispatches this frame read its constant buffer from (one per eye).
struct PackingPass {
    dxil::CameraMotionEncoding enc;
};
extern SRWLOCK packingLock;
extern std::unordered_map<const void*, std::shared_ptr<const PackingPass>> packingOf;
extern std::atomic<uint32_t> packingChecked, packingFound;
struct PackingWork {
    const void* pso;
    std::shared_ptr<const std::vector<uint8_t>> cs;
    bool aa = true, cull = false;  // (the same worker: focus_aa's packing pass, focus culling's shapes)
    bool masks = false;            // (focus screen masks: a compute producer recognised, logged)
    bool msaa = false;             // (a compute shader reading a multisampled texture: an MSAA resolve by structure?)
    uint64_t cullSeq = 0;          // (focus culling: its pending reflection, read here unless a dispatch read it first)
    uint64_t gen = 0;              // (its pipeline's generation when queued: pipe_gen)
    bool sky = false;              // (the sky eye fix: a writer of a grid of view rays, by structure)
    // (the sky eye fix: a stereo pipeline whose twin was published, read for a sky at its eye's screen UV: `pso` then
    // a graphics pipeline, cs empty)
    std::shared_ptr<Twin> twin;
    std::shared_ptr<const std::vector<uint8_t>> vs, ps;
};
// (the twin worker, after a stereo twin is published: its shaders read on the packing worker for a sky)
void sky_draw_queue(ID3D12PipelineState* pso, std::shared_ptr<Twin> twin, const std::vector<uint8_t>& vs,
                    const std::vector<uint8_t>& ps);
void cull_check(const void* pso, uint64_t hash, const std::function<const std::string&()>& ir);  // (focus culling)
bool cull_claim(const void* pso, uint64_t seq);
uint64_t cull_pend(const void* pso, const std::shared_ptr<const std::vector<uint8_t>>& cs);
bool cull_deferred();
extern std::mutex packingQueueLock;
extern std::condition_variable packingWake;
extern std::deque<PackingWork> packingQueue;
extern std::unordered_map<uint64_t, std::shared_ptr<const PackingPass>> packingCache;
// Focus screen masks: a compute pass that makes a screen-space mask from depth (an ambient-occlusion pass,
// dxil::compute_producer_shape) has no twin for the focus views: its mask stays the eye's. One line per shader says it
// was recognised and how (the rows its UV is made with tell a per-eye dispatch's offset from a whole-atlas one).
// The producers found, by pipeline (the diagnostics at their dispatches, ao_dispatch): the shape the line names.
struct AoPipe {
    uint64_t hash = 0;
    dxil::ComputeProducerShape shape;
    uint32_t threads[3] = {};
};
extern SRWLOCK aoPipeLock;
extern std::unordered_map<const void*, std::shared_ptr<const AoPipe>> aoPipes;
extern std::atomic<uint32_t> aoPipesN;
inline std::shared_ptr<const AoPipe> ao_pipe(const void* pso) {
    if (!aoPipesN.load(std::memory_order_relaxed)) return nullptr;
    AcquireSRWLockShared(&aoPipeLock);
    std::shared_ptr<const AoPipe> p;
    if (const auto it = aoPipes.find(pso); it != aoPipes.end()) p = it->second;
    ReleaseSRWLockShared(&aoPipeLock);
    return p;
}
extern std::unordered_map<uint64_t, std::shared_ptr<const AoPipe>> maskComputeSeen;
// Focus textures' guard: a full-screen pipeline's pixel shader (no input layout, not stereo: a post or final pass) kept
// with the key on, read once when a set would make its pass again (final_pass_reads), cached per pipeline.
struct CompGuard {
    std::pair<uint64_t, uint64_t> hash{};  // vs, ps
    dxil::FinalPassReads reads;
};
extern SRWLOCK compPsLock;
extern std::unordered_map<const void*, std::shared_ptr<const std::vector<uint8_t>>> compPs;
extern uint64_t compPsBytes;
extern std::unordered_map<const void*, std::shared_ptr<const CompGuard>> compGuards;
std::shared_ptr<const CompGuard> comp_guard(const void* pso);
// MSAA (b): a compute pipeline whose shader reads a multisampled texture, read on the worker: the game's own MSAA
// resolve with history by structure (dxil::msaa_resolve_shape: made again for the focus views), or why not (one line
// per shader).
struct MsaaPipe {
    uint64_t hash = 0;
    dxil::MsaaResolveShape shape;
    uint32_t threads[3] = {};
};
extern SRWLOCK msaaPipeLock;
extern std::unordered_map<const void*, std::shared_ptr<const MsaaPipe>> msaaPipes;
extern std::unordered_map<uint64_t, std::shared_ptr<const MsaaPipe>> msaaSeen;
inline std::shared_ptr<const MsaaPipe> msaa_pipe(const void* pso) {
    AcquireSRWLockShared(&msaaPipeLock);
    std::shared_ptr<const MsaaPipe> p;
    if (const auto it = msaaPipes.find(pso); it != msaaPipes.end()) p = it->second;
    ReleaseSRWLockShared(&msaaPipeLock);
    return p;
}
void cull_forget(const void* pso);  // (focus culling)
inline std::shared_ptr<const PackingPass> packing_of(const void* pso) {
    AcquireSRWLockShared(&packingLock);
    const auto it = packingOf.find(pso);
    std::shared_ptr<const PackingPass> p = it != packingOf.end() ? it->second : nullptr;
    ReleaseSRWLockShared(&packingLock);
    return p;
}
// This frame's dispatches of the packing pass: their constant buffers (root CBV addresses).
struct PackingCapture {
    std::mutex lock;
    uint64_t frame = 0;
    const void* pso = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS va[2] = {};
    uint32_t n = 0;
};
extern PackingCapture packingCapture;
bool aa_auto();
void aa_trace_keep(const D3D12_SHADER_BYTECODE& cs);  // (mv12_aa_trace's compute shaders, below)
inline bool threads_of(ID3D12PipelineState* pso, uint32_t (&n)[3]) {
    AcquireSRWLockShared(&threadsLock);
    const auto it = computeThreads.find(pso);
    const bool found = it != computeThreads.end();
    if (found) std::memcpy(n, it->second.data(), sizeof(n));
    ReleaseSRWLockShared(&threadsLock);
    return found;
}
HRESULT STDMETHODCALLTYPE gfxPsoHook(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid,
                                     void** out);
HRESULT STDMETHODCALLTYPE computePsoHook(ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid,
                                         void** out);
HRESULT STDMETHODCALLTYPE streamPsoHook(ID3D12Device2* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid,
                                        void** out);
HRESULT STDMETHODCALLTYPE libGfxHook(ID3D12PipelineLibrary* lib, LPCWSTR name,
                                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out);
HRESULT STDMETHODCALLTYPE libComputeHook(ID3D12PipelineLibrary* lib, LPCWSTR name,
                                         const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** out);
HRESULT STDMETHODCALLTYPE libStreamHook(ID3D12PipelineLibrary1* lib, LPCWSTR name,
                                        const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out);
int twin_of(ID3D12PipelineState* pso, ID3D12PipelineState*& twin);
// A stereo pipeline's twin refused: why (empty when it has none, or it isn't refused).
inline std::string refused_why(ID3D12PipelineState* pso) {
    std::string why;
    AcquireSRWLockShared(&twinLock);
    if (const auto it = twins.find(pso); it != twins.end() && it->second && it->second->refused.load())
        why = it->second->why;
    ReleaseSRWLockShared(&twinLock);
    return why;
}
ID3D12PipelineState* twin_now(ID3D12PipelineState* pso);

}  // namespace impl
}  // namespace simqvfr::mv12
