// What the threads of one queue-probe phase share (probe_phases.cpp), and the summary and CSV files made from it
// afterwards (probe_summary.cpp).
#pragma once

#include "probe_phases.h"
#include "probe_records.h"
#include "probe_session.h"

#include <condition_variable>
#include <deque>
#include <mutex>

namespace simqvfr::queue_probe {

constexpr int kSlots = 3;
constexpr double kDefaultPeriodMs = 1000.0 / 90;

struct WaitRecord {
    XrFrameState state{XR_TYPE_FRAME_STATE};
    double start = 0, end = 0;
};

// A game frame's textures, one per eye; its hand-over state is Run::slots.
struct SlotTextures {
    ComPtr<ID3D12Resource> eye[2];
    D3D12_CPU_DESCRIPTOR_HANDLE target[2] = {};
};

struct Run {
    Xr& xr;
    Gpu& gpu;
    Session& session;
    char phase;
    std::atomic<bool> stop{false};
    std::atomic<bool> stopWaits{false};  // the helper ends first: a wait whose frame never begins can block for good
    std::atomic<bool> paused{false};
    std::atomic<uint32_t> iterations{0};
    std::atomic<double> periodMs{kDefaultPeriodMs};
    std::atomic<DWORD> waitThread{0}, frameThread{0}, gameThread{0};
    std::atomic<uint64_t> framesTried{0}, framesEnded{0}, beginsFailed{0}, shouldRender{0}, shown{0}, slotBusy{0};
    std::atomic<bool> loggedError{false};

    std::mutex recordLock;
    std::vector<DisplayFrame> display;
    std::vector<GameFrame> game;
    std::vector<Interval> calls;    // our release and xrEndFrame calls, CPU
    std::vector<TimedWork> copies;  // our queue's copies, tag = display frame index

    std::mutex waitLock;
    std::condition_variable waitReady;
    std::deque<WaitRecord> waits;
    uint64_t ticks = 0;

    std::mutex slotLock;
    SlotTextures textures[kSlots];
    SlotState slots[kSlots];
    int newest = -1;

    Run(Xr& x, Gpu& g, Session& s, char p) : xr(x), gpu(g), session(s), phase(p) {}

    void error_once(const char* what, XrResult result);
};

// Each segment's summary (logged), from what the threads recorded; then the per-frame CSV files.
void summarize_segments(Run& run, std::vector<Segment>& segments);
void write_csv(Run& run, const std::vector<Segment>& segments);

}  // namespace simqvfr::queue_probe
