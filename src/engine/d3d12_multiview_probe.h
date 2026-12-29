// Dispatch probes (SqvfrD3D12MultiView::set_dispatch_probes): a diagnostic a mod opts into. Once a second the next
// dispatch of each compute shader it names has a few values read back on the game's own list, with no wait and no
// state of the game's changed: its cbuffer rows as the game wrote them (and as the eyes' dispatch read them under
// live eyes' rules), a buffer's first 16 bytes right before it, a texel of R32_FLOAT textures right after it. Our own
// compute shaders read them through root views and a heap-tail table (no barrier on the game's resources but UAV
// barriers), into our buffer and then our readback; the shots go to the mod's callback once they are back (8 frames
// on). Shaders are known by their hash with the post stage on (kStagePost: the logs' names for compute pipelines).
// (recon: ace/four-views-live-exposure)
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace simqvfr::mv12 {

inline constexpr uint32_t kProbeNone = 0xffffffffu;
inline constexpr uint32_t kProbesMost = 16;
struct DispatchProbe {
    uint64_t shader = 0;  // FNV-1a 64 of the compute shader's bytecode
    uint32_t space = 0;
    uint32_t cbvReg = 0, cbvRows = 0;                 // b<cbvReg>: rows 1-4 (0 none)
    uint32_t uavBefore = kProbeNone;                  // u<n>: a buffer's first 16 bytes, before the dispatch
    uint32_t uavAfter[2] = {kProbeNone, kProbeNone};  // u<n>: texel (0, 0) of an R32_FLOAT texture, after it
};
// What a shot holds: bit 0 the rows, 1 the buffer before, 2 / 3 the textures after.
inline constexpr uint32_t kProbeGotRows = 1, kProbeGotBefore = 2, kProbeGotAfter0 = 4, kProbeGotAfter1 = 8;
struct DispatchProbeShot {
    uint32_t probe = 0;  // its index in the probes given
    uint64_t frame = 0;
    uint32_t launchW = 0, launchH = 0, liveW = 0, liveH = 0;  // the list's region (live 0: the launch size)
    uint32_t finer = 0;                                       // k of the list's finer mip (0 none)
    uint32_t groups[3] = {};                                  // as dispatched (after the region's cut)
    uint32_t got = 0;
    uint32_t game[16] = {}, eyes[16] = {};
    uint32_t before[4] = {};
    uint32_t after[2][4] = {};
};
using DispatchProbeFn = std::function<void(const std::vector<DispatchProbeShot>&)>;
// The probes (replacing any before; none: off) and who gets the shots (called on the frame's thread). The probes
// taken (at most 16, a bad one refused and logged).
int32_t set_dispatch_probes(const std::vector<DispatchProbe>& probes, DispatchProbeFn fn);
// (the tests) rounds armed, shots delivered, our reads that were refused (and why, the last)
void dispatch_probe_counts(uint64_t& rounds, uint64_t& shots, uint64_t& refused);

// Our slot's layout in the probe buffer (256 bytes): rows 0-63, before 64-79, after 80-83 and 96-99, markers 240
// (before) and 244 (after): the round's serial, written last by our dispatch.
inline constexpr uint32_t kProbeSlot = 256, kProbeBeforeAt = 64, kProbeAfterAt[2] = {80, 96}, kProbeMarkBefore = 240,
                          kProbeMarkAfter = 244;
// A slot read back into a shot: what its markers say was written this round (`wantedGpu`: the bits our dispatches were
// to write; `cpuRows`: rows taken on the CPU, root constants).
inline void probe_unpack(const uint32_t* slot, uint32_t serial, uint32_t wantedGpu, DispatchProbeShot& shot) {
    const bool before = slot[kProbeMarkBefore / 4] == serial, after = slot[kProbeMarkAfter / 4] == serial;
    if (before && (wantedGpu & kProbeGotRows)) {
        for (uint32_t i = 0; i < 16; ++i) shot.game[i] = slot[i];
        shot.got |= kProbeGotRows;
    }
    if (before && (wantedGpu & kProbeGotBefore)) {
        for (uint32_t i = 0; i < 4; ++i) shot.before[i] = slot[kProbeBeforeAt / 4 + i];
        shot.got |= kProbeGotBefore;
    }
    for (uint32_t t = 0; t < 2; ++t)
        if (after && (wantedGpu & (kProbeGotAfter0 << t))) {
            shot.after[t][0] = slot[kProbeAfterAt[t] / 4];
            shot.got |= kProbeGotAfter0 << t;
        }
}

}  // namespace simqvfr::mv12
