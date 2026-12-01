// Frame latency over a window (the bridge's 15 s summaries; the layer's own paths with the bridge off): each kind's
// samples (ns), their median, 95th percentile and maximum, as one log text. Latency here is the slot's display time
// (the runtime's predicted display) less the start of the frame whose content it shows, both in the runtime's clock
// (layer/xr_clock.h converts ours): the game's xrWaitFrame return for a frame shown as rendered (sync, the full rate,
// fixed 2x's real frames), its frame start (xrBeginFrame) for the bridge's free-running slots. A pushed slot's
// content is moved forward by its push, so its effective latency (logged as "pushed") is that less the push.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace simqvfr::layer {

class LatencyStats {
public:
    // The kinds, in the order they are logged; their names in the log and the CSV.
    enum Kind { Sync, Fresh, Pushed, Repeated, Push, Real, Generated, kKinds };
    static const char* name(Kind k) {
        static const char* names[kKinds] = {"sync", "fresh", "pushed", "repeated", "push", "real", "generated"};
        return names[k];
    }
    void add(Kind k, int64_t ns) {
        if (ns > -1'000'000'000 && ns < 10'000'000'000)  // (a clock jump or an unconverted time: not a sample)
            samples_[k].push_back(ns);
    }
    bool empty() const {
        for (const auto& s : samples_)
            if (!s.empty())
                return false;
        return true;
    }
    struct Figures {
        size_t n = 0;
        double p50 = 0, p95 = 0, max = 0;  // ms
    };
    Figures figures(Kind k) const {
        Figures f;
        std::vector<int64_t> v = samples_[k];
        f.n = v.size();
        if (v.empty())
            return f;
        std::sort(v.begin(), v.end());
        const auto at = [&](double q) { return static_cast<double>(v[std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())))]) / 1e6; };
        f.p50 = at(0.50);
        f.p95 = at(0.95);
        f.max = static_cast<double>(v.back()) / 1e6;
        return f;
    }
    // "fresh p50 31.2, p95 35.0, max 40.1 ms (1021); pushed ..." for the kinds with samples.
    std::string text() const {
        std::string out;
        char part[128];
        for (int k = 0; k < kKinds; ++k) {
            const Figures f = figures(static_cast<Kind>(k));
            if (!f.n)
                continue;
            std::snprintf(part, sizeof(part), "%s%s p50 %.2f, p95 %.2f, max %.2f ms (%zu)", out.empty() ? "" : "; ",
                          name(static_cast<Kind>(k)), f.p50, f.p95, f.max, f.n);
            out += part;
        }
        return out;
    }
    void clear() {
        for (auto& s : samples_)
            s.clear();
    }

private:
    std::vector<int64_t> samples_[kKinds];
};

}  // namespace simqvfr::layer
