// The D3D12 multi-view GPU profile's pure parts (d3d12_gpu_profile.h), checked offline
// (tests/d3d12_multiview_gpu_profile_test.cpp): the sections timed, the A/B phase cycle, a timestamp pair's duration and
// its filters, and the phases' summary.
#pragma once

#include <algorithm>
#include <cstdint>

namespace simqvfr::mv12::prof {

// What a timestamp pair measures. The game's lists are timed whole (reset to close: the frame's GPU work, ours inside
// them included); the rest are our own work, inside the game's lists or in focus_aa's deferred list.
enum Section : uint8_t {
    kGameLists,      // each direct list of the game, reset to close
    kDeferredList,   // focus_aa's deferred list, whole (its own list, after the game's submission)
    kUpscale,        // ... focus_aa in it (DLSS or FSR, with its copies)
    kFinalDeferred,  // ... the final pass drawn again in it
    kTailDeferred,   // ... the display tail's passes drawn again in it
    kFinalInList,    // the final pass drawn again in the game's list
    kPost,           // post passes (full-screen draws, dispatches) made again on slice 1 in the game's lists
    kPerEye,         // per-eye draws made again into their focus view
    kMaskProducer,   // focus screen masks' producers made again
    kArgCopy,        // ExecuteIndirect argument copies (our dispatch)
    kSliceCopy,      // the game's copies and resolves between room textures made for slice 1 too
    kAaInputs,       // in the game's lists: focus AA's depth and vectors copies at their passes' ends, in-list AA
    // (each piece of the above on its own)
    kSceneCopy,   // in the game's lists: the scene colour's slice 1 copied at its passes' ends (the final pass's input)
    kMaskPlain,   // a mask that isn't a room: its producer's focus views drawn into our texture (focus only; a room
                  // producer's twin draws its eye and focus view in one draw: kMaskProducer)
    kAaCopyIn,    // deferred: focus AA's inputs copied out of our textures (each eye's rect)
    kAaVectors,   // ... its vectors pass (focus pixels, RG16F)
    kAaEvaluate,  // ... the upscaler itself (the mod's, or FSR)
    kAaHandBack,  // ... its result copied into our scene copy
    kDeferredPrep,  // ... camera motion, the exposure copy, the final pass's read barriers
    kFinalPublish,  // ... the focus image copied for the compositor after the final pass drawn again
    kSections
};
inline constexpr uint8_t kNoSection = 0xFF;

// The live A/B phases (each one's lists latch it at their reset).
enum Phase : uint8_t {
    kP0,  // everything as configured
    kP1,  // focus AA off: no deferred list (the final pass's in-list redraw only)
    kP2,  // no focus views: no doubling, per-eye, post, slice copies (the eyes alone, as stock)
    kP3,  // doubling and per-eye on, post and final redraw off
    // Opt-in (mv12_gpu_profile_split_phases=1): each mixes the game's pipelines and the twins for the eyes in one list,
    // which all or none otherwise never does (an EQUAL depth test across the two sets may fail in them).
    kP4,  // as P3, stereo ExecuteIndirects drawn for the eyes only (their doubling's share: P3 - P4)
    kP5,  // as P3, stereo direct draws drawn for the eyes only (their doubling's share: P3 - P5)
    // Opt-in (mv12_gpu_profile_mask_phase=1): as P0 with the focus screen masks off for the phase, as a refused
    // producer leaves them: producers not made again, their readers read the eye masks (their cost: P0 - P6).
    kP6,
    kPhases
};
inline constexpr uint32_t kBasePhases = 4;  // P0-P3: the cycle without the split phases
// A cycle's phases in order: P0-P3, then P4, P5 when split, then P6 when masks; their count.
inline uint32_t phase_order(bool split, bool masks, uint8_t (&order)[kPhases]) {
    uint32_t n = 0;
    for (uint8_t p = kP0; p <= kP3; ++p) order[n++] = p;
    if (split) order[n++] = kP4, order[n++] = kP5;
    if (masks) order[n++] = kP6;
    for (uint32_t i = n; i < kPhases; ++i) order[i] = kP0;
    return n;
}
inline const char* phase_name(uint32_t p) {
    switch (p) {
        case kP0:
            return "P0 (as configured)";
        case kP1:
            return "P1 (focus AA off)";
        case kP2:
            return "P2 (no focus views: the eyes alone)";
        case kP3:
            return "P3 (doubling on, post and final redraw off)";
        case kP4:
            return "P4 (as P3, stereo ExecuteIndirects eyes only)";
        case kP5:
            return "P5 (as P3, stereo direct draws eyes only)";
        case kP6:
            return "P6 (as P0, focus screen masks off: producers not made again, readers read the eye masks)";
        default:
            return "?";
    }
}
inline bool phase_no_deferred(uint32_t p) {
    return p != kP0 && p != kP6;
}
inline bool phase_no_post(uint32_t p) {
    return p >= kP2 && p <= kP5;
}
inline bool phase_no_masks(uint32_t p) {
    return p == kP6;
}
inline bool phase_eyes_only(uint32_t p) {
    return p == kP2;
}
inline bool phase_ei_eyes_only(uint32_t p) {
    return p == kP4;
}
inline bool phase_draws_eyes_only(uint32_t p) {
    return p == kP5;
}

// The cycle: `startAfterMs` after the focus views are first on, `cycles` rounds of the four phases, `phaseMs` each; a
// phase is measured after its first `settleMs` (lists in flight, the coverage gate's frames). Before and after: P0.
struct PhaseCycle {
    uint64_t startAfterMs = 60000, phaseMs = 20000, settleMs = 3000;
    uint32_t cycles = 2;
    uint64_t begin = 0;  // when phase 0 of cycle 0 begins (once armed)
    bool armed = false;
    uint32_t phases = kBasePhases;                                 // phases a cycle (phase_order's count)
    uint8_t order[kPhases] = {kP0, kP1, kP2, kP3, kP4, kP5, kP6};  // the cycle's phases in order (phase_order)
    int32_t index = -1;  // the phase slot now (-1: before; cycles x phases: done)
    struct Step {
        bool changed = false;  // a new phase slot began at this step
        bool done = false;     // the cycle has ended (at this step or before)
        bool settled = false;  // past the settle time of the slot now (measured)
        int32_t index = -1;
        uint32_t phase = kP0, cycle = 0;
    };
    Step step(uint64_t nowMs, bool ready) {
        Step s;
        if (!armed && ready) armed = true, begin = nowMs + startAfterMs;
        int32_t now = -1;
        uint64_t into = 0;
        if (armed && nowMs >= begin && phaseMs) {
            const uint64_t k = (nowMs - begin) / phaseMs;
            const uint64_t last = static_cast<uint64_t>(cycles) * phases;
            now = static_cast<int32_t>(std::min<uint64_t>(k, last));
            into = (nowMs - begin) % phaseMs;
        }
        s.changed = now != index;
        index = now;
        s.index = now;
        const int32_t total = static_cast<int32_t>(cycles * phases);
        s.done = now >= total;
        if (now >= 0 && now < total) {
            s.phase = order[static_cast<uint32_t>(now % phases)];
            s.cycle = static_cast<uint32_t>(now / phases);
            s.settled = into >= settleMs;
        }
        return s;
    }
};

// A timestamp pair in ms, or false: not both written (0), backwards, older than `floor` (a value resolved before its
// list ran: the query's last use), or longer than `mostMs`.
inline bool pair_ms(uint64_t b, uint64_t e, double msPerTick, uint64_t floor, double mostMs, double& ms) {
    if (!b || !e || e < b || b < floor) return false;
    ms = static_cast<double>(e - b) * msPerTick;
    return ms <= mostMs;
}

// One frame's (one slot's) or a span's sums.
struct Sums {
    double ms[kSections] = {};
    uint64_t n[kSections] = {};
    double spanMs = 0;  // the game lists' first start to last end
    uint32_t slots = 0;
    void add(const Sums& o) {
        for (uint32_t i = 0; i < kSections; ++i) ms[i] += o.ms[i], n[i] += o.n[i];
        spanMs += o.spanMs;
        slots += o.slots;
    }
    double per(uint32_t s) const { return slots ? ms[s] / slots : 0.0; }
    double busy() const { return slots ? (ms[kGameLists] + ms[kDeferredList]) / slots : 0.0; }
    double span() const { return slots ? spanMs / slots : 0.0; }
};

// A phase's measurement (its settled part): the GPU sums of its slots, its frames and their time.
struct PhaseAgg {
    Sums gpu;
    uint64_t frames = 0;
    double ms = 0;
    double fps() const { return ms > 0 ? frames * 1000.0 / ms : 0.0; }
};

// What each part of ours costs, from the phases (ms a frame of GPU busy time; 0 where a phase has no data):
// focus AA = P0 - P1, post and final redraw = P1 - P3, doubling and per-eye = P3 - P2, all of ours = P0 - P2;
// of the doubling, the ExecuteIndirects' share = P3 - P4, the direct draws' = P3 - P5; the focus screen masks = P0 - P6.
struct Verdict {
    double busy[kPhases] = {};
    double aa = 0, post = 0, doubling = 0, all = 0, eiDoubling = 0, drawDoubling = 0, masks = 0;
    bool whole = false;  // every phase of P0-P3 measured
    bool split = false;  // ... and P4, P5 (the split phases)
    bool maskRun = false;  // ... and P6 (the masks' phase)
};
inline Verdict verdict(const PhaseAgg (&p)[kPhases]) {
    Verdict v;
    v.whole = true;
    for (uint32_t i = 0; i < kPhases; ++i) v.busy[i] = p[i].gpu.busy();
    for (uint32_t i = 0; i < kBasePhases; ++i) {
        v.busy[i] = p[i].gpu.busy();
        v.whole = v.whole && p[i].gpu.slots > 0;
    }
    if (!v.whole) return v;
    v.aa = v.busy[kP0] - v.busy[kP1];
    v.post = v.busy[kP1] - v.busy[kP3];
    v.doubling = v.busy[kP3] - v.busy[kP2];
    v.all = v.busy[kP0] - v.busy[kP2];
    v.maskRun = p[kP6].gpu.slots > 0;
    if (v.maskRun) v.masks = v.busy[kP0] - v.busy[kP6];
    v.split = p[kP4].gpu.slots > 0 && p[kP5].gpu.slots > 0;
    if (!v.split) return v;
    v.eiDoubling = v.busy[kP3] - v.busy[kP4];
    v.drawDoubling = v.busy[kP3] - v.busy[kP5];
    return v;
}

}  // namespace simqvfr::mv12::prof
