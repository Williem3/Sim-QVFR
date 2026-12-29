// What other files use from mask_producers.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::mutex aaTraceLock;
extern std::unordered_map<uint64_t, std::string> aaTraceBytes;
extern std::unordered_set<uint64_t> aaTraceSaved;
extern std::unordered_set<const void*> aaTraceNamed, aaTraceDone;
inline void aa_trace_named(const void* pso) {
    std::lock_guard<std::mutex> lock(aaTraceLock);
    aaTraceNamed.insert(pso);
}

// Each producer's dispatches per frame (by the frame they were recorded in), and its own log state.
struct AoCount {
    const void* pso = nullptr;
    uint64_t hash = 0, frame = 0;
    uint32_t cur = 0, least = 0, most = 0, framesSeen = 0;
    uint64_t logFrame = 0;  // the frame its dispatches are named in (one of its first kAoFrames)
    uint32_t framesLogged = 0;
    SeenOnce<uint64_t, 4> uavs;  // its UAV signatures named lately
};
extern std::mutex aoLock;
extern std::vector<AoCount> aoCounts;
void ao_frame();
extern std::set<std::pair<uint64_t, uint64_t>> producerShaders;
bool msaa_setup();
struct MaskMsDepth {
    std::mutex lock;
    ComPtr<ID3D12Resource> tex;  // R32_FLOAT, both focus views wide, at rest in kSceneRest
    UINT w = 0, h = 0;
};
extern MaskMsDepth maskMs;
extern std::atomic<uint64_t> maskDepthFills, maskDepthRefused;
// [experiment] ace_msaa_depth_fill_own_list: after a dispatch that wrote the depth room from the multisampled depth,
// that room's slice 1 filled in the same list (census.cpp, after the game's dispatch).
extern std::atomic<bool> depthFillOwnList;
void depth_fill_own_list(List* l, ListState& s);
bool mask_producer_begin(List* l, ListState& s, const MaskInfo& m, MaskSwaps& sw, const char*& why);
void mask_refused(ListState& s, bool counted);
// The GPU profile's P6 (mv12_gpu_profile_mask_phase=1): a producer left to the eye as a refused one is (its readers
// suspended this frame and until it is drawn again), not counted as refused; said once a run.
inline void mask_phase_skip(ListState& s) {
    mask_refused(s, false);
    static std::atomic<bool> skipSaid{false};
    if (!skipSaid.exchange(true))
        logf(
            "d3d12 multiview: gpu profile: P6: mask producer %p not made again into its focus view (the phase without "
            "focus screen masks: its readers read the eye masks until it is drawn again)",
            static_cast<void*>(s.gamePso));
}

}  // namespace impl
}  // namespace simqvfr::mv12
