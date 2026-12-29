// A queue-probe phase's segment summaries and CSV files (probe_run.h), made after its threads stopped.
#include "probe_log.h"
#include "probe_run.h"

namespace simqvfr::queue_probe {
namespace {

constexpr double kSettleMs = 500;  // the start of a segment is left out of its summary

template <typename T, typename F>
std::vector<double> values_of(const std::vector<T>& items, F value) {
    std::vector<double> out;
    for (const T& item : items) out.push_back(value(item));
    return out;
}

// Our copies' GPU intervals: the part of a game frame's wait they cover is our own, not the runtime's.
std::vector<Interval> copy_intervals(const std::vector<TimedWork>& copies) {
    std::vector<Interval> out;
    for (const TimedWork& work : copies)
        if (work.timed) out.push_back({work.gpuStartMs, work.gpuEndMs});
    return out;
}

// The copy of each display frame (tag = its index) into its record, so the CSV holds both on one clock.
void attach_copies(Run& run) {
    size_t copy = 0;
    for (DisplayFrame& f : run.display) {
        while (copy < run.copies.size() && run.copies[copy].tag < f.index) ++copy;
        if (copy < run.copies.size() && run.copies[copy].tag == f.index) {
            const TimedWork& work = run.copies[copy];
            f.copySubmitMs = work.submitMs;
            f.copyTimed = work.timed;
            f.copyGpuStartMs = work.timed ? work.gpuStartMs : 0;
            f.copyGpuEndMs = work.timed ? work.gpuEndMs : 0;
        }
    }
}

void count_shown(const std::vector<DisplayFrame>& frames, DisplaySummary& out) {
    uint64_t runFrame = 0;
    size_t runLength = 0;
    for (const DisplayFrame& f : frames) {
        if (!f.rendered) continue;
        if (f.gameFrame == runFrame) {
            ++runLength;
            continue;
        }
        out.shownTwice += runLength == 2 ? 1 : 0;
        out.wentBack += f.gameFrame < runFrame ? 1 : 0;
        ++out.gameFramesShown;
        runFrame = f.gameFrame;
        runLength = 1;
    }
}

DisplaySummary summarize_display(const std::vector<DisplayFrame>& frames) {
    DisplaySummary out;
    out.frames = frames.size();
    std::vector<double> margins, copyGpu, copyStart;
    for (size_t i = 0; i < frames.size(); ++i) {
        const DisplayFrame& f = frames[i];
        out.ended += f.endResult >= 0 && f.endEnd > 0 ? 1 : 0;
        out.endFailed += f.endResult < 0 ? 1 : 0;
        out.shouldRender += f.shouldRender ? 1 : 0;
        out.rendered += f.rendered ? 1 : 0;
        out.repeated += f.repeated ? 1 : 0;
        out.blank += f.blank ? 1 : 0;
        if (i > 0) out.missed += missed_slots(frames[i - 1].predictedNs, f.predictedNs, f.periodNs);
        if (f.haveDisplayMs && f.endEnd > 0) margins.push_back(f.displayMs - f.endEnd);
        if (f.copyTimed) {
            copyGpu.push_back(f.copyGpuEndMs - f.copyGpuStartMs);
            copyStart.push_back(f.copyGpuStartMs - f.copySubmitMs);
        }
        out.periodMs = static_cast<double>(f.periodNs) / 1e6;
    }
    count_shown(frames, out);
    auto field = [&](auto member) { return values_of(frames, member); };
    const auto wait = field([](const DisplayFrame& f) { return f.waitEnd - f.waitStart; });
    const auto begin = field([](const DisplayFrame& f) { return f.beginEnd - f.beginStart; });
    const auto acquire = field([](const DisplayFrame& f) { return f.acquireMs; });
    const auto imageWait = field([](const DisplayFrame& f) { return f.imageWaitMs; });
    const auto release = field([](const DisplayFrame& f) { return f.releaseEnd - f.releaseStart; });
    const auto end = field([](const DisplayFrame& f) { return f.endEnd - f.endStart; });
    const auto pickWait = field([](const DisplayFrame& f) { return f.pickWaitMs; });
    out.waitP50 = percentile(wait, 0.5), out.waitP90 = percentile(wait, 0.9);
    out.beginP50 = percentile(begin, 0.5), out.beginP90 = percentile(begin, 0.9);
    out.acquireP50 = percentile(acquire, 0.5), out.acquireP90 = percentile(acquire, 0.9);
    out.imageWaitP50 = percentile(imageWait, 0.5), out.imageWaitP90 = percentile(imageWait, 0.9);
    out.releaseP50 = percentile(release, 0.5), out.releaseP90 = percentile(release, 0.9);
    out.endP50 = percentile(end, 0.5), out.endP90 = percentile(end, 0.9);
    out.pickWaitP90 = percentile(pickWait, 0.9);
    out.copyGpuP50 = percentile(copyGpu, 0.5);
    out.copyStartP90 = percentile(copyStart, 0.9);
    out.haveMargin = !margins.empty();
    out.marginP10 = percentile(margins, 0.1);
    return out;
}

void log_segment(const Segment& s) {
    const WaitSummary& g = s.game;
    const DisplaySummary& d = s.display;
    logf(
        "framegen queue probe: segment %s: game frames %zu (%.1f/s), game queue wait p50/p90/p99 %.2f/%.2f/%.2f max "
        "%.2f ms; after our copy %.2f/%.2f/%.2f ms; held (over 1 ms after our copy) in %.1f%% of frames, %zu of them "
        "in our release/xrEndFrame; %zu of %zu waits over 1 ms were our copy's; game GPU p50 %.2f p90 %.2f ms",
        s.name.c_str(), g.frames, g.framesPerSecond, g.waitP50, g.waitP90, g.waitP99, g.waitMax, g.residualP50,
        g.residualP90, g.residualP99, g.heldShare * 100, g.heldInCalls, g.explainedByCopy, g.waitsOver1Ms, g.gpuP50,
        g.gpuP90);
    if (s.paused) {
        logf("framegen queue probe: segment %s: the runtime's frame loop paused (baseline): no runtime calls, no copy",
             s.name.c_str());
        return;
    }
    logf(
        "framegen queue probe: segment %s: display frames %zu, asked for a picture %zu, shown %zu, repeated %zu, blank "
        "%zu, ended %zu, failed %zu, missed slots %llu, period %.2f ms",
        s.name.c_str(), d.frames, d.shouldRender, d.rendered, d.repeated, d.blank, d.ended, d.endFailed,
        static_cast<unsigned long long>(d.missed), d.periodMs);
    logf(
        "framegen queue probe: segment %s: CPU ms p50/p90: xrWaitFrame %.2f/%.2f, xrBeginFrame %.2f/%.2f, acquire "
        "%.2f/%.2f, image wait %.2f/%.2f, release %.2f/%.2f, xrEndFrame %.2f/%.2f, pick wait p90 %.2f",
        s.name.c_str(), d.waitP50, d.waitP90, d.beginP50, d.beginP90, d.acquireP50, d.acquireP90, d.imageWaitP50,
        d.imageWaitP90, d.releaseP50, d.releaseP90, d.endP50, d.endP90, d.pickWaitP90);
    logf("framegen queue probe: segment %s: game frames shown %zu, of them exactly twice %zu, went back %zu",
         s.name.c_str(), d.gameFramesShown, d.shownTwice, d.wentBack);
    if (s.phase != 'A')
        logf("framegen queue probe: segment %s: our queue's copy GPU p50 %.3f ms, submit to start p90 %.2f ms",
             s.name.c_str(), d.copyGpuP50, d.copyStartP90);
    if (d.haveMargin)
        logf("framegen queue probe: segment %s: xrEndFrame returned %.2f ms before the predicted display time (p10)",
             s.name.c_str(), d.marginP10);
}

const char* segment_of(const std::vector<Segment>& segments, double ms) {
    for (const Segment& segment : segments)
        if (ms >= segment.startMs && ms < segment.endMs) return segment.name.c_str();
    return "between";
}

}  // namespace

void summarize_segments(Run& run, std::vector<Segment>& segments) {
    std::lock_guard<std::mutex> hold(run.recordLock);
    attach_copies(run);
    const std::vector<Interval> copies = copy_intervals(run.copies);
    for (Segment& segment : segments) {
        const double from = segment.startMs + kSettleMs, to = segment.endMs;
        std::vector<GameFrame> game;
        for (const GameFrame& frame : run.game)
            if (frame.submitMs >= from && frame.submitMs < to) game.push_back(frame);
        std::vector<DisplayFrame> display;
        for (const DisplayFrame& frame : run.display)
            if (frame.waitEnd >= from && frame.waitEnd < to) display.push_back(frame);
        segment.game = summarize(game, run.calls, copies);
        segment.display = summarize_display(display);
        log_segment(segment);
    }
}

void write_csv(Run& run, const std::vector<Segment>& segments) {
    std::lock_guard<std::mutex> hold(run.recordLock);
    const std::vector<Interval> copies = copy_intervals(run.copies);
    char name[64];
    std::snprintf(name, sizeof(name), "phase-%c-game.csv", run.phase);
    Csv game;
    game.open(name, game_csv_header());
    for (size_t i = 0; i < run.game.size(); ++i) {
        const GameFrame& f = run.game[i];
        const double ready = f.timed ? frame_ready_ms(run.game, i) : 0;
        const double wait = f.timed ? std::max(0.0, f.gpuStartMs - ready) : 0;
        const double residual = wait > 0 ? uncovered_ms(ready, f.gpuStartMs, copies) : 0;
        const bool inCall = residual > kWaitCountsMs && overlaps(ready, f.gpuStartMs, run.calls);
        game.line(game_csv_row(f, segment_of(segments, f.submitMs), ready, wait, residual, inCall));
    }
    std::snprintf(name, sizeof(name), "phase-%c-display.csv", run.phase);
    Csv display;
    display.open(name, display_csv_header());
    for (size_t i = 0; i < run.display.size(); ++i) {
        const DisplayFrame& f = run.display[i];
        const uint64_t missed = i > 0 ? missed_slots(run.display[i - 1].predictedNs, f.predictedNs, f.periodNs) : 0;
        display.line(display_csv_row(f, segment_of(segments, f.waitEnd), missed));
    }
}

}  // namespace simqvfr::queue_probe
