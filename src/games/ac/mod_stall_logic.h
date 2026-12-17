// Assetto Corsa's mod, 0.9.16: the stall watch (ac_stall_watch=1, ini only, off by default). Built with the SDK alone;
// header-only (tests/ac_stall_test.cpp runs it alone). The wall clock inside the mod's own heavier entry points, each a
// named section summed per frame (StallScope: two clock reads a section entry while on, one test of a flag while off).
// A frame whose start comes more than kStallOverMs after the frame before's start says where the mod's own time went.
// Not covered: the per-draw hooks (draw_call_before/after, binds, clears, copies seen) and the core's own work.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "mod_probe_logic.h"

namespace acmod {

inline constexpr double kStallOverMs = 250.0;  // a frame's start to the next's above this: a stall
inline constexpr uint32_t kStallLines = 20;    // stall lines a session, then counted only
inline constexpr int kStallSections = 48;

inline double stall_now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

struct StallWatch {
    bool on = false;
    const char* names[kStallSections] = {};
    int n = 0;
    double frameMs[kStallSections] = {}, maxMs[kStallSections] = {};
    uint32_t entries = 0;  // section entries this frame
    int depth = 0;         // sections open now (a section inside another counts in its own line, once in the sum)
    double topMs = 0;      // this frame's time in the outermost sections
    double lastStartMs = -1, worstMs = 0;
    uint64_t lastFrame = 0;
    uint32_t over = 0, logged = 0;

    void reset() {
        const bool keep = on;
        *this = StallWatch();
        on = keep;
    }
    int id(const char* name) {
        for (int i = 0; i < n; ++i)
            if (names[i] == name || std::strcmp(names[i], name) == 0) return i;
        if (n >= kStallSections) return -1;
        names[n] = name;
        return n++;
    }
    void add(int i, double ms, bool outermost = true) {
        if (outermost) topMs += ms;
        if (i < 0) return;
        frameMs[i] += ms;
        maxMs[i] = (std::max)(maxMs[i], ms);
        ++entries;
    }
    // A frame starts (`sceneFrame` the one starting) at `nowMs`: the frame before's line when it took more than
    // kStallOverMs from its start (empty otherwise, and after kStallLines a session); its sums cleared.
    std::string frame_start(uint64_t sceneFrame, double nowMs) {
        std::string line;
        if (on && lastStartMs >= 0) {
            const double took = nowMs - lastStartMs;
            if (took > kStallOverMs) {
                ++over;
                worstMs = (std::max)(worstMs, took);
                if (logged < kStallLines) {
                    ++logged;
                    std::vector<std::pair<double, int>> order;
                    const double inside = topMs;
                    for (int i = 0; i < n; ++i)
                        if (frameMs[i] > 0) order.emplace_back(frameMs[i], i);
                    std::sort(order.rbegin(), order.rend());
                    std::string top;
                    for (size_t k = 0; k < order.size() && k < 5; ++k)
                        top +=
                            printf_string("%s%s %.1f ms", k ? ", then " : "", names[order[k].second], order[k].first);
                    line = printf_string(
                        "ac stall: scene frame %llu took %.1f ms (start to start); inside the mod's own sections %.1f "
                        "ms "
                        "(the largest, a section inside another counted in both: %s); timed section entries that "
                        "frame: %u (calls into the device context aren't "
                        "counted one by one); not covered: the per-draw hooks and the core's own work (stall %u of the "
                        "session%s)",
                        static_cast<unsigned long long>(lastFrame), took, inside, top.empty() ? "none" : top.c_str(),
                        entries, over, logged == kStallLines ? "; later ones counted only" : "");
                }
            }
        }
        for (int i = 0; i < n; ++i) frameMs[i] = 0;
        entries = 0;
        topMs = 0;
        lastStartMs = nowMs;
        lastFrame = sceneFrame;
        return line;
    }
    // The session's line: the stalls, and the largest single time each section took.
    std::string session_line(unsigned session) const {
        std::vector<std::pair<double, int>> order;
        for (int i = 0; i < n; ++i) order.emplace_back(maxMs[i], i);
        std::sort(order.rbegin(), order.rend());
        std::string each;
        for (const auto& o : order)
            each += printf_string("%s%s %.2f", each.empty() ? "" : ", ", names[o.second], o.first);
        return printf_string(
            "ac stall: session %u ends: %u frames over %.0f ms from start to start (%u logged, the longest %.1f ms); "
            "the "
            "largest single time per section (ms): %s; not covered: the per-draw hooks and the core's own work",
            session, over, kStallOverMs, logged, worstMs, each.empty() ? "none timed" : each.c_str());
    }
};

// A named section: its wall time added to the watch's frame when the scope ends (nothing while the watch is off).
class StallScope {
  public:
    StallScope(StallWatch& w, const char* name) : w_(w.on ? &w : nullptr) {
        if (!w_) return;
        id_ = w_->id(name);
        ++w_->depth;
        t0_ = stall_now_ms();
    }
    ~StallScope() {
        if (!w_) return;
        --w_->depth;
        w_->add(id_, stall_now_ms() - t0_, w_->depth == 0);
    }
    StallScope(const StallScope&) = delete;
    StallScope& operator=(const StallScope&) = delete;

  private:
    StallWatch* w_ = nullptr;
    int id_ = -1;
    double t0_ = 0;
};

}  // namespace acmod
