// The D3D12 paced frame generator's frame trace ([experiment] framegen_paced_d3d12_frame_trace=1, off by default): where
// a game's frame spends its time between our frame calls, to name what it waits on when the hold of ours is gone (AC
// EVO: about 31 ms a frame at 2x in one state, 18 in another). Measures only: every call passes through as it was.
// Per frame of the game: our xrWaitFrame's return, its xrBeginFrame call and return, its first and last
// ExecuteCommandLists on its queue, its xrEndFrame call, when its queue reached that first submission and when it passed
// the frame's end (fence values, stamped on a thread of the trace's), its desktop Present (in, out, thread, sync interval,
// flags), and our presenter's last xrEndFrame return (the phase against our refresh). This file: the records and their
// arithmetic (tests/framegen_paced_d3d12_test.cpp); frame_trace.cpp: the hooks and the log.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

namespace simqvfr::layer::framegen_paced_d3d12::trace {

struct FrameRecord {
    int64_t waitCall = 0, waitReturn = 0;     // our xrWaitFrame for this frame (the pacer's thread)
    int64_t beginCall = 0, beginReturn = 0;   // its xrBeginFrame
    // Its ExecuteCommandLists from our xrWaitFrame's return to the pacer's next call, any thread, any queue but ours
    // (0 none); `elsewhere` of them not on the binding's queue
    int64_t firstSubmit = 0, lastSubmit = 0;
    int64_t firstDirect = 0;  // its first on the game's direct queue (where the GPU start is Signalled)
    int submits = 0, elsewhere = 0;
    int inFlight =
        -1;  // its frames ended before whose GPU end its queue hadn't passed at its xrBeginFrame (-1 not known)
    int64_t endCall = 0;                    // its xrEndFrame
    int64_t gpuStart = 0, gpuEnd = 0;       // its queue reached the first submission; passed the frame's end
    int64_t nextWaitCall = 0;               // the pacer's next xrWaitFrame call
    int64_t prevGpuEnd = 0;                 // the frame before's gpuEnd (0 not known)
    int64_t presenterEnd = 0;               // our presenter's last xrEndFrame return before beginCall
    int64_t presentIn = 0, presentOut = 0;  // its desktop Present (the last one in the frame; 0 none)
    int presents = 0, syncInterval = -1;
    uint32_t presentFlags = 0;
    uint32_t waitThread = 0, renderThread = 0, presentThread = 0;
};

// The frame's segments in ms, -1 where an end isn't known.
struct Segments {
    double waitToBegin = -1;     // our xrWaitFrame's return to its xrBeginFrame call: the game's own stage
    double waitToSubmit = -1;    // our xrWaitFrame's return to its first submission (before or after its begin)
    double submitToEnd = -1;     // its last submission to its xrEndFrame call
    double endToWait = -1;       // its xrEndFrame call to the pacer's next xrWaitFrame call
    double queueLag = -1;        // its first submission on its direct queue to that queue reaching it (busy before)
    double gpuAfterEnd = -1;     // its xrEndFrame call to its queue passing the frame's end
    double gpu = -1;             // its queue from the first submission reached to the frame's end passed
    double prevGpuToBegin = -1;  // the frame before's GPU end to this xrBeginFrame call (small: a CPU after its GPU)
    double inSlot = -1;          // its xrBeginFrame call after our presenter's last xrEndFrame return
    double presentBlocked = -1;  // its desktop Present, in to out
    double inFlight = -1;        // its frames in flight at its xrBeginFrame
    double beginToEnd = -1;      // its xrBeginFrame call to its xrEndFrame call
};

inline double ms_between(int64_t from, int64_t to) {
    return from > 0 && to > 0 ? (double)(to - from) / 1e6 : -1;
}

inline Segments segments_of(const FrameRecord& f) {
    Segments s;
    s.waitToBegin = ms_between(f.waitReturn, f.beginCall);
    s.waitToSubmit = ms_between(f.waitReturn, f.firstSubmit);
    s.submitToEnd = ms_between(f.lastSubmit, f.endCall);
    s.endToWait = ms_between(f.endCall, f.nextWaitCall);
    s.queueLag = ms_between(f.firstDirect, f.gpuStart);
    s.gpuAfterEnd = ms_between(f.endCall, f.gpuEnd);
    s.gpu = ms_between(f.gpuStart, f.gpuEnd);
    s.prevGpuToBegin = f.prevGpuEnd > 0 && f.beginCall > 0 ? (double)(f.beginCall - f.prevGpuEnd) / 1e6 : -1;
    s.inSlot = ms_between(f.presenterEnd, f.beginCall);
    s.presentBlocked = ms_between(f.presentIn, f.presentOut);
    s.inFlight = f.inFlight;
    s.beginToEnd = ms_between(f.beginCall, f.endCall);
    return s;
}

// A second's frames: each segment's average over the frames that have it.
class Summary {
  public:
    void add(const FrameRecord& f) {
        const Segments s = segments_of(f);
        ++frames_;
        const double v[kCount] = {s.waitToBegin, s.waitToSubmit,   s.submitToEnd, s.endToWait,
                                  s.queueLag,    s.gpuAfterEnd,    s.gpu,         s.prevGpuToBegin,
                                  s.inSlot,      s.presentBlocked, s.inFlight,    s.beginToEnd};
        if (f.inFlight >= 0) ++inFlightOf_[std::min(f.inFlight, 3)];
        elsewhere_ += f.elsewhere;
        for (int i = 0; i < kCount; ++i)
            if (v[i] >= 0 || (i == kPrevGpu && f.prevGpuEnd > 0)) sum_[i] += v[i], ++n_[i];
        presents_ += f.presents;
        if (f.presents && f.syncInterval >= 0) sync_ = f.syncInterval;
    }
    int frames() const { return frames_; }
    // -1: no frame had it.
    double average(int i) const { return n_[i] ? sum_[i] / n_[i] : -1; }
    std::string text() const {
        const auto ms = [&](int i) {
            char b[16];
            if (!n_[i]) return std::string("not known");
            std::snprintf(b, sizeof(b), "%.2f", average(i));
            return std::string(b);
        };
        char sync[24] = "no Present";
        if (presents_) std::snprintf(sync, sizeof(sync), "%d calls, sync %d", presents_, sync_);
        char flight[80];
        std::snprintf(flight, sizeof(flight), "%s (0: %d, 1: %d, 2: %d, 3 or more: %d)", ms(10).c_str(), inFlightOf_[0],
                      inFlightOf_[1], inFlightOf_[2], inFlightOf_[3]);
        return std::to_string(frames_) + " frames: wait return to begin call " + ms(0) +
               " ms, wait return to first submit " + ms(1) + ", last submit to end " + ms(2) + ", end to next wait " +
               ms(3) + "; the game's GPU: its queue " + ms(4) + " after its first submit, done " + ms(5) +
               " after the end call (" + ms(6) + " busy), the frame before's GPU done to this begin " + ms(7) +
               "; this begin " + ms(8) + " after our xrEndFrame return; its Present " + ms(9) + " ms blocked (" + sync +
               "); its frames in flight at its begin " + flight + "; submissions not on the binding's queue " +
               std::to_string(elsewhere_) + "; begin to end " + ms(11);
    }
    // The CSV's columns of it (csv_header's order): the frames, each average (empty: not known), the frames in flight
    // by count, the submissions elsewhere, the presents.
    std::string csv() const {
        std::string out = std::to_string(frames_);
        for (int i = 0; i < kCount; ++i) {
            char b[24] = "";
            if (n_[i]) std::snprintf(b, sizeof(b), "%.3f", average(i));
            out += ",";
            out += b;
        }
        for (const int k : inFlightOf_) out += "," + std::to_string(k);
        return out + "," + std::to_string(elsewhere_) + "," + std::to_string(presents_);
    }
    static const char* csv_header() {
        return "frames,wait_to_begin_ms,wait_to_first_submit_ms,last_submit_to_end_ms,end_to_next_wait_ms,"
               "queue_lag_ms,gpu_done_after_end_ms,gpu_busy_ms,prev_gpu_done_to_begin_ms,begin_after_our_end_ms,"
               "present_blocked_ms,in_flight_avg,begin_to_end_ms,in_flight_0,in_flight_1,in_flight_2,"
               "in_flight_3_or_more,submissions_elsewhere,presents";
    }
    static constexpr int kCount = 12, kPrevGpu = 7;

  private:
    int frames_ = 0, presents_ = 0, sync_ = -1, elsewhere_ = 0;
    int inFlightOf_[4] = {};
    double sum_[kCount] = {};
    int n_[kCount] = {};
};

// One frame of the 64-frame dump, its times in ms after its wait's return.
inline std::string dump_line(uint64_t n, const FrameRecord& f) {
    const double at = (double)f.waitReturn;
    const auto t = [&](int64_t v) {
        char b[16];
        if (!v || !f.waitReturn) return std::string("-");
        std::snprintf(b, sizeof(b), "%.2f", ((double)v - at) / 1e6);
        return std::string(b);
    };
    char head[128];
    std::snprintf(head, sizeof(head), "frame %llu (threads wait %u, render %u, present %u): ", (unsigned long long)n,
                  f.waitThread, f.renderThread, f.presentThread);
    return std::string(head) + "begin " + t(f.beginCall) + "/" + t(f.beginReturn) + " (in flight " +
           std::to_string(f.inFlight) + "), submits " + std::to_string(f.submits) + " (" + std::to_string(f.elsewhere) +
           " elsewhere) " + t(f.firstSubmit) + ".." + t(f.lastSubmit) + ", end " + t(f.endCall) + ", gpu " +
           t(f.gpuStart) + ".." + t(f.gpuEnd) + ", frame before's gpu end " + t(f.prevGpuEnd) + ", present " +
           t(f.presentIn) + ".." + t(f.presentOut) + " (sync " + std::to_string(f.syncInterval) + ", flags " +
           std::to_string(f.presentFlags) + "), next wait " + t(f.nextWaitCall) + ", our end " + t(f.presenterEnd);
}

}  // namespace simqvfr::layer::framegen_paced_d3d12::trace

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Fence;

namespace simqvfr::layer::framegen_paced_d3d12::trace {

// The launch's value of the key: 0 nothing of the trace runs; 1 (or another) the submissions' hooks and the GPU stamps;
// 2 also DXGI's Present and Present1 (a throwaway window and swapchain of ours, made only then).
void set_launch_value(int value);
// The session's device and the game's queue (the binding's): the hooks, its fence and its thread, if the launch asked.
void start(ID3D12Device* device, ID3D12CommandQueue* gameQueue, ID3D12CommandQueue* ourQueue);
void session_ended();  // xrEndSession: the figures said and started afresh; the trace goes on (begun again)
void stop();           // the session gone: its thread ends, the hooks stay (they pass everything through)
// The key's value now (live): 0 records nothing; a new value other than 0 dumps the next 64 frames, one line each (1 ->
// 3, say); a live 2 doesn't add the Present hook the launch didn't make.
void live(int value);
bool on();
// From the engine's frame calls.
void wait_call();
void wait_return();
void begin_call();
void begin_return();
void end_call();
void end_return();  // (the engine's own submissions on the game's queue in between are counted apart)
void end_signal(ID3D12Fence* fence, uint64_t value);  // the frame's end Signal on the game's queue
void presenter_end_return();
// The engine's second (log_window), for the CSV row: its length, the game's frames a second, the refreshes new and shown
// again, our holds (to the pace, in begin), 2x or the game's own rate, frame generation on, the picture's mode.
struct EngineSecond {
    double seconds = 0, gameFps = 0, heldPaceMs = 0, heldBeginMs = 0;
    uint64_t fresh = 0, again = 0;
    bool twoX = false;
    const char* framegen = "off";  // on, off, or "off for the session" (asked for, refused: memory, a failure)
    const char* mode = "";
};
void engine_second(const EngineSecond& e);
// The CSV of this session's seconds (frame-trace-<stamp>.csv beside the log; empty: none).
std::wstring csv_path();
// The trace without the paced engine (trace_wrap.cpp): the session the game's own, its runtime's xrEndFrame returned.
void set_passed_through(bool on);
void runtime_end_return();
int launch_value();
// For the tests (frame_trace_present_test): DXGI's Present hooked as `2` does it (nullptr: done, else why not); the
// recording switched without a session; the presents the hooks recorded.
const char* hook_present_for_tests(ID3D12Device* device);
void set_recording_for_tests(bool on);
uint64_t presents_seen_for_tests();
void* execute_slot_for_tests(ID3D12CommandQueue* q);  // the queue's vtable's ExecuteCommandLists slot now

}  // namespace simqvfr::layer::framegen_paced_d3d12::trace
