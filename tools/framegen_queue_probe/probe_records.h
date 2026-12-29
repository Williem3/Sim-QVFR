// What the queue probe records per frame and how its threads hand game frames over, without D3D12 or OpenXR, so
// --self-test can check them: the display frame's times, the CSV rows (absolute times on one clock, so a run can be
// judged again from its files), and the slot rules of phases B and C.
#pragma once

#include "probe_stats.h"

#include <cstdint>
#include <cstdio>
#include <string>

namespace simqvfr::queue_probe {

// One display frame: the runtime calls around it and our copy, on the probe's clock (probe_log.h).
struct DisplayFrame {
    uint64_t index = 0;
    double waitStart = 0, waitEnd = 0, beginStart = 0, beginEnd = 0;
    double acquireMs = 0, imageWaitMs = 0, releaseStart = 0, releaseEnd = 0, endStart = 0, endEnd = 0;
    double pickWaitMs = 0, displayMs = 0;  // displayMs: the predicted display time on the same clock
    bool haveDisplayMs = false;
    int64_t predictedNs = 0, periodNs = 0;
    bool shouldRender = false, rendered = false, repeated = false, blank = false;
    int32_t endResult = 0;  // XrResult
    uint64_t gameFrame = 0;
    int slot = -1, newestSlot = -1;  // the slot shown, and the newest one when the presenter looked
    bool newestDone = false;         // the newest was done within the pick budget
    double copySubmitMs = 0, copyGpuStartMs = 0, copyGpuEndMs = 0;
    bool copyTimed = false;
};

// A game frame kept for the presenter (the textures live beside it, in probe_phases.cpp).
struct SlotState {
    uint64_t frame = 0, gameFence = 0, readFence = 0;
    bool writing = false, inUse = false;
};

// The game draws into the oldest slot that is not the newest, not shown or picked by the presenter, and not being
// drawn. -1 when there is none (with 3 slots there always is one).
inline int slot_for_game(const SlotState* slots, int count, int newest) {
    int slot = -1;
    for (int i = 0; i < count; ++i)
        if (i != newest && !slots[i].inUse && !slots[i].writing && (slot < 0 || slots[i].frame < slots[slot].frame))
            slot = i;
    return slot;
}

// Only once our copy out of it is done; otherwise the game skips that frame (and counts it).
inline bool slot_free_to_draw(const SlotState& slot, uint64_t ownCompleted) {
    return ownCompleted >= slot.readFence;
}

// The presenter's fallback when the newest frame is late: the newest one the game queue has finished.
inline int slot_newest_done(const SlotState* slots, int count, uint64_t gameCompleted) {
    int slot = -1;
    for (int i = 0; i < count; ++i) {
        const SlotState& candidate = slots[i];
        if (candidate.writing || candidate.frame == 0 || candidate.gameFence > gameCompleted) continue;
        if (slot < 0 || candidate.frame > slots[slot].frame) slot = i;
    }
    return slot;
}

inline size_t csv_fields(const std::string& line) {
    size_t fields = line.empty() ? 0 : 1;
    for (char c : line) fields += c == ',' ? 1 : 0;
    return fields;
}

inline const char* display_csv_header() {
    return "index,segment,wait_start_ms,wait_end_ms,begin_start_ms,begin_end_ms,release_start_ms,release_end_ms,"
           "end_start_ms,end_end_ms,predicted_display_ms,period_ms,should_render,acquire_ms,image_wait_ms,end_result,"
           "game_frame,shown,repeated,blank,pick_wait_ms,missed_slots,slot,newest_slot,newest_done,copy_submit_ms,"
           "copy_gpu_start_ms,copy_gpu_end_ms,copy_timed";
}

inline std::string display_csv_row(const DisplayFrame& f, const char* segment, uint64_t missed) {
    char row[768];
    std::snprintf(
        row, sizeof(row),
        "%llu,%s,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%.3f,%.3f,%d,%llu,%d,%d,%d,%.3f,%llu,%d,"
        "%d,%d,%.3f,%.3f,%.3f,%d",
        static_cast<unsigned long long>(f.index), segment, f.waitStart, f.waitEnd, f.beginStart, f.beginEnd,
        f.releaseStart, f.releaseEnd, f.endStart, f.endEnd, f.haveDisplayMs ? f.displayMs : 0.0,
        static_cast<double>(f.periodNs) / 1e6, f.shouldRender ? 1 : 0, f.acquireMs, f.imageWaitMs,
        static_cast<int>(f.endResult), static_cast<unsigned long long>(f.gameFrame), f.rendered ? 1 : 0,
        f.repeated ? 1 : 0, f.blank ? 1 : 0, f.pickWaitMs, static_cast<unsigned long long>(missed), f.slot,
        f.newestSlot, f.newestDone ? 1 : 0, f.copySubmitMs, f.copyGpuStartMs, f.copyGpuEndMs, f.copyTimed ? 1 : 0);
    return row;
}

inline const char* game_csv_header() {
    return "frame,segment,submit_ms,gpu_start_ms,gpu_end_ms,ready_ms,wait_ms,residual_wait_ms,gpu_ms,timed,"
           "held_in_our_call";
}

// ready, wait and residual as summarize() computes them (probe_stats.h).
inline std::string game_csv_row(const GameFrame& f, const char* segment, double ready, double wait, double residual,
                                bool heldInCall) {
    char row[384];
    std::snprintf(row, sizeof(row), "%llu,%s,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d",
                  static_cast<unsigned long long>(f.number), segment, f.submitMs, f.gpuStartMs, f.gpuEndMs, ready, wait,
                  residual, f.gpuEndMs - f.gpuStartMs, f.timed ? 1 : 0, heldInCall ? 1 : 0);
    return row;
}

}  // namespace simqvfr::queue_probe
