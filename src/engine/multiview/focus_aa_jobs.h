// What other files use from focus_aa_jobs.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"

namespace simqvfr::mv12 {
namespace impl {

void job_shift(const AaJob& j, FocusAaInputs& a);
// camera_motion's origins: the shift the frame's focus depth was drawn with (its jobs' slot), per eye.
inline void cam_shift_from(const std::vector<AaJob>& frameJobs) {
    camShiftOn = false;
    std::memset(camShift, 0, sizeof(camShift));
    for (const AaJob& j : frameJobs) {
        FocusAaInputs a;
        job_shift(j, a);
        camShift[j.eye & 1][0] = a.coreShift[0], camShift[j.eye & 1][1] = a.coreShift[1];
        camShiftOn = camShiftOn || a.coreShift[0] != 0.0f || a.coreShift[1] != 0.0f;
    }
}
extern std::mutex aaJobLock;
extern std::vector<AaJob> aaJobs;
extern std::atomic<uint32_t> aaJobCount;
extern std::atomic<uint64_t> aaSpliced, aaSpliceDropped;
extern std::atomic<uint64_t> aaDeferredLists, aaFinalsDone, aaFinalsRefused;
extern std::atomic<uint64_t> aaShownAa[2], aaShownPlain[2];
inline void aa_shown(bool left, bool right) {
    (left ? aaShownAa : aaShownPlain)[0].fetch_add(1, std::memory_order_relaxed);
    (right ? aaShownAa : aaShownPlain)[1].fetch_add(1, std::memory_order_relaxed);
}
void aa_queue(const AaJob& j);
void aa_forget_jobs(const void* resource);
void aa_drop_jobs(const void* list);

// focus_aa for `eye` on `l`, its inputs `in` (traced to their room textures), the result into `out`'s slice 1 when it
// is a room texture (`outState` its state now, -1: as this list's barriers left it), else into the room texture the
// colour input came from (the final pass reads that slice 1 while the post chain is off), in the state this list's
// barriers left it in (never another). Once per eye and list; the game's state put back after.
void ghost_upscaler(List* l, ListState& s, ID3D12Resource* const (&in)[3], ID3D12Resource* out);  // (below)
void aa_close(List* l);
extern std::mutex aaWhyLock;
extern std::vector<std::pair<std::string, uint64_t>> aaWhy;
inline void aa_count(const char* why) {
    std::lock_guard<std::mutex> lock(aaWhyLock);
    for (auto& [w, n] : aaWhy)
        if (w == why) return void(++n);
    if (aaWhy.size() < 32) aaWhy.emplace_back(why, 1);
}
void camera_log();
void aa_sites_log();
int aa_arm(const FocusAaInputs& in);

// A state this list's barriers left a subresource in (UINT_MAX: all of it): false when they never named it.
inline bool state_in_list(const ListState& s, ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out) {
    return list_state(s.states, s.splitOpen, r, sub, out) == ListStateIs::kKnown;
}
// A split barrier begun on it in this list and not ended: no state of it is known (our work refuses).
inline bool state_in_flight(const ListState& s, ID3D12Resource* r, UINT sub) {
    D3D12_RESOURCE_STATES unused{};
    return list_state(s.states, s.splitOpen, r, sub, unused) == ListStateIs::kInFlight;
}

}  // namespace impl
}  // namespace simqvfr::mv12
