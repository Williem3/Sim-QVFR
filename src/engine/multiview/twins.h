// What other files use from twins.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"

namespace simqvfr::mv12 {
namespace impl {

HRESULT STDMETHODCALLTYPE rootHook(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID riid, void** out);
inline bool root_mask_index(ID3D12RootSignature* r, uint32_t& index) {
    if (!r) return false;
    AcquireSRWLockShared(&rootLock);
    const auto it = rootMasks.find(r);
    const bool found = it != rootMasks.end();
    if (found) index = it->second;
    ReleaseSRWLockShared(&rootLock);
    return found;
}
inline bool root_index(ID3D12RootSignature* r, uint32_t& index) {
    if (!r) return false;
    AcquireSRWLockShared(&rootLock);
    const auto it = roots.find(r);
    const bool found = it != roots.end();
    if (found) index = it->second;
    ReleaseSRWLockShared(&rootLock);
    return found;
}

struct Job {
    ID3D12PipelineState* game = nullptr;  // (identity only)
    std::shared_ptr<Twin> twin;
    StreamCopy stream;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12Device2> device;
    std::vector<uint8_t> vs, ps;  // the game's containers (copied)
    bool perEye = false;          // a per-eye pipeline's twin (F1b stage 2)
    bool masks = false;           // focus screen masks: its root signature has our mask table (the rules run)
};
// F1b stage 2: a pipeline whose vertex shader isn't a stereo one, its twin job kept until the game first draws it into
// one eye of the room targets (most never are: shadows, UI). The job's copies count against kPerEyeMostBytes.
struct PerEye {
    Job job;
    std::shared_ptr<Twin> twin;
    bool queued = false;
    size_t bytes = 0;
    int writesUav = -1;  // its VS or PS declares a UAV (PSV0): 1, 0, or -1 not known
};
extern SRWLOCK perEyeLock;
extern std::unordered_map<ID3D12PipelineState*, std::unique_ptr<PerEye>> perEyes;
extern std::atomic<size_t> perEyeBytes;
extern std::mutex jobMutex;
extern std::condition_variable jobWake;
extern std::deque<Job> jobs;
extern uint32_t jobsInFlight;
extern std::atomic<uint64_t> poolBusy, poolBusyAtFirstFrame;
extern std::atomic<uint64_t> queuedHits, queuedMisses;
extern std::atomic<uint64_t> stepRatesDoubled;

void twin_boost_frame();  // (each frame: the workers' priority and the notice while stereo draws wait for twins)
inline size_t queue_length() {
    std::lock_guard<std::mutex> lock(jobMutex);
    return jobs.size();
}

inline std::wstring cache_dir() {
    return opts.cacheDir.empty() ? log_directory() + L"\\dxil-cache" : opts.cacheDir;
}

std::shared_ptr<const dxil::ProjectionPair> projection_of(const std::vector<uint8_t>& vs);  // (focus_aa)
bool aa_auto();
void aa_count(const char* why);    // (focus_aa's per-second tally of why a focus view wasn't done: every exit counts)
uint64_t aaDeferredTicksNow();     // (the deferred list's time so far, below)
uint64_t aaBookTicksNow();         // (... of it, the book and checks)

void aa_drop_jobs(const void* list);    // (focus_aa's work of a list reset before it was submitted)
void aa_drop_finals(const void* list);  // (... and its final pass's capture)
extern std::atomic<uint64_t> recordGenNext;
void aa_forget_jobs(const void* resource);  // (... and of a room texture let go)
bool book_state(ID3D12Resource* r, uint32_t sub, D3D12_RESOURCE_STATES& out, const char*& why);
void aa_fire(List* l, bool draw);  // (focus_aa's armed triggers, below)
void aa_close(List* l);
void aa_sites_log();
// focus_aa: a stereo pipeline whose pixel shader writes motion vectors as k * (current NDC - previous NDC) of two
// clip positions (dxil::velocity_encoding), the current one known from its vertex shader's projection pair: how its
// values become pixels towards the previous frame (the scale per eye pixel; sign by which one is the minuend).
struct Velocity {
    bool found = false;
    float perNdc[2] = {};  // the stored value times perNdc[c] x eye size is eye pixels towards the previous frame
    std::string why;
};
extern SRWLOCK velocityLock;
extern std::unordered_map<const void*, Velocity> velocityOf;
extern std::mutex velocityCacheLock;
extern std::unordered_map<uint64_t, dxil::VelocityEncoding> velocityCache;
inline bool velocity_of(const void* pso, Velocity& out) {
    AcquireSRWLockShared(&velocityLock);
    const auto it = velocityOf.find(pso);
    const bool found = it != velocityOf.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&velocityLock);
    return found && out.found;
}
void masks_register(const Job& job, const MaskInfo& m);  // (focus screen masks: below)
extern std::atomic<bool> mipTwins;
extern std::atomic<float> mipEyes;
extern std::atomic<bool> mipFocusTwins;
extern std::atomic<uint64_t> mipTwinsMade, mipSamples, mipWithout, mipEyeDraws;
extern std::atomic<uint64_t> biasRetried, biasRetryFailed, biasSkipped;
extern std::atomic<bool> biasRefuseForTests, biasRetryOn;
bool write_file(const std::filesystem::path& f, const std::vector<uint8_t>& data);
extern std::atomic<uint64_t> flagTwinsMade, flagTwinsRefused;
extern std::atomic<bool> flagsEyesGame;
void make_twin_now(Job& job);
extern std::mutex twinReadyLock;
extern std::condition_variable twinReady;
inline void make_twin(Job& job) {
    make_twin_now(job);
    if (job.perEye) return;
    stereoPending.fetch_sub(1);
    std::lock_guard<std::mutex> lock(twinReadyLock);
    twinReady.notify_all();
}
int per_eye_twin(ID3D12PipelineState* pso, ID3D12PipelineState*& twin, bool& refused, int& writesUav);
extern std::unordered_set<uint64_t> perEyeSaid;
void per_eye_said(ID3D12PipelineState* pso, int eye, const char* what);

// A pipeline the game made or loaded: what its address held goes; if its vertex shader is a stereo one, a twin job (the
// stream copied now: the game's desc is only valid during its call) and a sentinel that drops the twin with it.
void live_pipe_note(const void* pso, const D3D12_SHADER_BYTECODE& vs, const D3D12_SHADER_BYTECODE& ps,
                    const D3D12_SHADER_BYTECODE& cs);  // (live eyes' constants, below)
void comp_ps_forget(const void* pso);
void comp_ps_keep(ID3D12PipelineState* pso, const StreamCopy& stream);
void note_pipeline(ID3D12Device* device, void* object, const void* stream, size_t size);
void library_load(HRESULT hr, LPCWSTR name);

// A pipeline the game made with its own cached blob (a PSO cache it keeps between launches): taken, or refused (made
// for another desc: with our root signature parameter every blob of a launch without it; the game then compiles).
inline void cached_blob(size_t bytes, HRESULT hr) {
    if (!bytes) return;
    bump(kCachedGiven);
    if (SUCCEEDED(hr)) return;
    bump(kCachedRefused);
    if (say(kSayCached, 4))
        logf("d3d12 multiview: a pipeline's cached blob (%zu B) refused by D3D12 (0x%08lx): the game compiles it again",
             bytes, static_cast<unsigned long>(hr));
}

}  // namespace impl
}  // namespace simqvfr::mv12
