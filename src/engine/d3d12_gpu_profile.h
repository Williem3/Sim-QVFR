// The D3D12 multi-view service's GPU profile ([experiment] mv12_gpu_profile=1, off by default; a diagnostic): where the
// service's GPU time goes.
//  - Timestamps (a query heap of ours) around each piece of our work in the game's direct lists and in focus_aa's
//    deferred list, and around each game direct list (reset to close): summed per frame, logged once a second.
//    Resolved by a small list of ours on the session's queue three frames later, read three frames after that when our
//    fence has passed: never a wait. A pair resolved before its list ran (submitted late) is left out as stale.
//  - The A/B phases (d3d12_gpu_profile_logic.h): an automatic cycle of six phases, latched by each list at its reset,
//    logged at each switch with the last phase's GPU time and fps, and a summary at the end.
//  - Pipeline statistics ([experiment] mv12_gpu_profile_stats=1, off by default): one query a game direct list (VS
//    invocations, primitives in and out of the clipper, PS invocations): the doubled draws' geometry against the
//    phase without them.
#pragma once

#include <d3d12.h>

#include <cstdint>

#include "d3d12_gpu_profile_logic.h"

namespace simqvfr::mv12::prof {

struct Config {
    bool stats = false;
    bool splitPhases = false;  // P4 and P5 in the cycle (mv12_gpu_profile_split_phases=1: they mix the eyes)
    bool maskPhase = false;    // P6 in the cycle (mv12_gpu_profile_mask_phase=1: the focus screen masks off)
    uint32_t startAfterS = 60, phaseS = 20, cycles = 2, settleS = 3;
};

// At the session: the query heaps, readbacks and our resolve list on `queue` (made under the service's own-calls scope).
// False with the reason logged.
bool start(ID3D12Device* device, ID3D12CommandQueue* queue, const Config& config);
void stop();  // (the tests: everything let go; a later start begins again)
bool on();

// A pair on a direct list (not inside a render pass: the caller's): `begin`'s token (0: none, nothing recorded), then
// `end` with it and its section. A token from a slot already reused is dropped (counted).
uint64_t begin(ID3D12GraphicsCommandList* list);
void end(ID3D12GraphicsCommandList* list, uint64_t token, Section section);
// The game list's pipeline statistics query (mv12_gpu_profile_stats): begun after its reset, ended before its close.
uint64_t stats_begin(ID3D12GraphicsCommandList* list);
void stats_end(ID3D12GraphicsCommandList* list, uint64_t token);

// Each frame (xrEndFrame): the service's counts for the log, whether the focus views are on (the cycle starts after),
// the time now (ms). The phase the lists reset from now on latch.
struct Extras {
    uint64_t doubled = 0, doubledIndirect = 0, perEye = 0;  // running totals
    bool focusOn = false;
};
Phase frame(const Extras& extras, uint64_t nowMs);
Phase phase();
void test_phase(int p);  // (the tests: the phase lists latch, profile on or off; -1: the profile's own)

// (the tests) what was read so far.
struct Counts {
    uint64_t frames = 0, slotsRead = 0, pairsRead = 0, stale = 0, late = 0, full = 0, droppedEnds = 0, lines = 0,
             switches = 0, statsRead = 0;
    double sectionMs[kSections] = {};
    uint64_t sectionN[kSections] = {};
    bool summary = false;
};
Counts counts();

}  // namespace simqvfr::mv12::prof
