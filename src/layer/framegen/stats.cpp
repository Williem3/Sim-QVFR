// Frame generation's log lines (layer/framegen/state.h): the stats window's lines, the missed slots and the stalled
// real frames.
#include "layer/framegen/state.h"

#include <algorithm>
#include <cstdio>
#include <string>

#include "log.h"

namespace simqvfr::layer {

namespace framegen_impl {

namespace {

// Per stats window (trim2: 20 a session were all used in loading, so the hitches on track went unnamed).
constexpr int kStallsLogged = 5;
constexpr int64_t kStallWindowNs = 15'000'000'000;

}  // namespace

void log_stats() {
    const FramegenPacer::Stats s = fg.pacer.take_stats();
    const uint64_t slots = s.generated + s.failed;
    const auto ms = [](int64_t ns, uint64_t n) { return n ? static_cast<double>(ns) / 1e6 / static_cast<double>(n) : 0.0; };
    const auto msMax = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
    const double gpuMs = fg.gpu.count ? fg.gpu.sumMs / static_cast<double>(fg.gpu.count) : 0.0;
    logf("framegen: real %llu, generated %llu (%llu after an early wait), missed %llu, pass-through %llu, failed %llu, "
         "joined %llu, not kept %llu; the game's frame interval %.2f ms (longest %.2f); slot between: the game held for "
         "its wait %.2f ms, begun %.2f ms after it returned (longest %.2f), xrBeginFrame %.2f ms (longest %.2f), copy and "
         "xrEndFrame %.2f ms (longest %.2f), then the game's wait %.2f ms; copy CPU %.3f ms, GPU %.3f ms (%llu views "
         "copied, %llu shown from their own chain); missed slots held to their wake-up %llu (%.2f ms, longest %.2f); a "
         "real frame's GPU %.2f ms",
         static_cast<unsigned long long>(s.real), static_cast<unsigned long long>(s.generated),
         static_cast<unsigned long long>(s.early), static_cast<unsigned long long>(s.missed),
         static_cast<unsigned long long>(s.passThrough), static_cast<unsigned long long>(s.failed),
         static_cast<unsigned long long>(s.joined), static_cast<unsigned long long>(s.unkept),
         ms(s.intervalNs, s.intervals), msMax(s.intervalMaxNs), ms(s.firstWaitNs, slots), ms(s.lateNs, slots),
         msMax(s.lateMaxNs), ms(s.beginNs, slots), msMax(s.beginMaxNs), ms(s.endNs, slots), msMax(s.endMaxNs),
         ms(s.secondWaitNs, slots), ms(fg.copyNs, fg.copySlots), gpuMs, static_cast<unsigned long long>(fg.copied),
         static_cast<unsigned long long>(fg.copyFallbacks), static_cast<unsigned long long>(s.throttled),
         ms(s.throttledNs, s.throttled), msMax(s.throttledMaxNs),
         fg.frameGpu.count ? fg.frameGpu.sumMs / static_cast<double>(fg.frameGpu.count) : 0.0);
    fg.frameGpu.sumMs = 0;
    fg.frameGpu.count = 0;
    // The slot's GPU cost by part (the D3D12 backend: ACE), averaged over the slots read back this window; at 2x one slot
    // per real frame, so also the frame generation's own GPU per real frame (ACE's input copies on the game's own list:
    // the mod's 'ace framegen cost' line).
    if (cost.slots) {
        const double n = static_cast<double>(cost.slots);
        std::string parts;
        double sum = 0;
        for (int p = 0; p < kCostParts; ++p) {
            sum += cost.sumMs[p];
            char one[200];
            std::snprintf(one, sizeof(one), "%s%s %.3f ms", p ? "; " : "", kCostPartNames[p], cost.sumMs[p] / n);
            parts += one;
            cost.sumMs[p] = 0;
        }
        logf("framegen cost: GPU per slot (%llu slots read): %s; the parts' sum %.3f ms, first mark to last %.3f ms (the "
             "slot timer above: %.3f); trims %s: counters every %uth pixel (framegen_trim_counts %d), one flush a slot "
             "(framegen_trim_flush %d), the context cleared not guarded (framegen_trim_guard %d)%s",
             static_cast<unsigned long long>(cost.slots), parts.c_str(), sum / n, cost.totalMs / n, gpuMs,
             sweepTrimsOff.load() ? "OFF for the sweep's step" : "as the ini has them", fg.warp.countEvery,
             warpSettings.trimCounts ? 1 : 0, warpSettings.trimFlush ? 1 : 0, warpSettings.trimGuard ? 1 : 0,
             fg.copySlots ? (", CPU in the slot's copy and warp " + std::to_string(ms(fg.copyNs, fg.copySlots)) + " ms").c_str()
                          : "");
        cost.totalMs = 0;
        cost.slots = 0;
    }
    if (fg.stalls)  // stalled real frames (over kStallPeriods refreshes), their own lines the first kStallsLogged a window
        logf("framegen: stalls: %llu real frames over %lld refreshes in this window (longest %.1f ms), %d of them in "
             "detail (the 'framegen: stall' lines, up to %d a window); %llu this session, %d in detail",
             static_cast<unsigned long long>(fg.stalls), static_cast<long long>(kStallPeriods), fg.stallMaxMs,
             fg.stallsWindowLogged, kStallsLogged, static_cast<unsigned long long>(fg.stallsSession), fg.stallsLogged);
    fg.stalls = 0;
    fg.stallsWindowLogged = 0;
    fg.stallWindowNs = fg_qpc_ns();
    fg.stallMaxMs = 0;
    WarpPass& w = fg.warp;
    if (fg.sweep.on && w.warped && !fg.sweep.armed.exchange(true))
        logf("framegen sweep: frame generation running (%llu eyes warped this window): the sweep starts at the next frame",
             static_cast<unsigned long long>(w.warped));
    if (w.warped || w.unwarped) {
        const double sampled = static_cast<double>(w.sampled ? w.sampled : 1);
        logf("framegen: extrapolation: %llu eyes warped (%llu in the output chain itself, %llu with the focus view's own "
             "vectors in its box), %llu copied (no vectors of their frame); of the pixels counted (every %uth) %.1f%% moved, %.1f%% suppressed (the unwarped pixel), %.1f%% at an edge "
             "(two surfaces, each moved with its own push; in the focus box %.1f%% of its %llu counted pixels, outside it %.1f%%), %.1f%% held by the colour check (%llu eyes checked against the "
             "real frame before), %.1f%% the game's UI kept (%llu eyes with its mask); copy and warp GPU %.3f ms a slot",
             static_cast<unsigned long long>(w.warped), static_cast<unsigned long long>(w.inPlace),
             static_cast<unsigned long long>(w.focusWarped), static_cast<unsigned long long>(w.unwarped), w.countEvery,
             100.0 * static_cast<double>(w.moved) / sampled, 100.0 * static_cast<double>(w.suppressed) / sampled,
             100.0 * static_cast<double>(w.edges) / sampled,
             w.focusSampled ? 100.0 * static_cast<double>(w.focusEdges) / static_cast<double>(w.focusSampled) : 0.0,
             static_cast<unsigned long long>(w.focusSampled),
             w.sampled > w.focusSampled ? 100.0 * static_cast<double>(w.edges - std::min(w.edges, w.focusEdges)) /
                                              static_cast<double>(w.sampled - w.focusSampled)
                                        : 0.0,
             100.0 * static_cast<double>(w.held) / sampled,
             static_cast<unsigned long long>(w.checked), 100.0 * static_cast<double>(w.uiHeld) / sampled,
             static_cast<unsigned long long>(w.uiMasked), gpuMs);
        // The reactive mask's hold (a game that gives one: ACE's DLSS bias mask), its own line; once seen, every window.
        if (w.reactiveEyes || w.reactiveSeen) {
            w.reactiveSeen = true;
            const uint64_t outside = w.sampled > w.focusSampled ? w.sampled - w.focusSampled : 0;
            logf("framegen: reactive: %.2f%% of the counted pixels held as reactive (particles, smoke, spray: frame N's own "
                 "pixel %s; in the focus box %.2f%% of its counted pixels, outside it %.2f%%); %llu "
                 "of %llu eyes warped with a mask (%llu with the focus view's own, else the eye's read in the box)%s",
                 100.0 * static_cast<double>(w.reactiveHeld) / sampled, reactive_mode_text().c_str(),
                 w.focusSampled ? 100.0 * static_cast<double>(w.focusReactiveHeld) / static_cast<double>(w.focusSampled) : 0.0,
                 outside ? 100.0 * static_cast<double>(w.reactiveHeld - std::min(w.reactiveHeld, w.focusReactiveHeld)) /
                               static_cast<double>(outside)
                         : 0.0,
                 static_cast<unsigned long long>(w.reactiveEyes), static_cast<unsigned long long>(w.warped),
                 static_cast<unsigned long long>(w.focusReactiveEyes),
                 warpSettings.debug ? "; debug: yellow = held as reactive" : "");
            // The mask's bytes over the counted pixels with a mask, outside the focus box and in it (the commonest 8):
            // which flags the game sets where (framegen_debug_reactive shows them in colour). framegen_diag only.
            for (int b = 0; b < 2 && warpSettings.diag; ++b) {
                uint64_t nonzero = 0;
                for (int v = 1; v < 256; ++v)
                    nonzero += w.maskHist[b][v];
                w.maskHist[b][0] = w.maskCounted[b] > nonzero ? w.maskCounted[b] - nonzero : 0;
            }
            if (warpSettings.diag)
                logf("framegen: reactive mask bytes over the counted pixels: outside the focus box (%llu): %s; in the focus box "
                 "(%llu): %s",
                 static_cast<unsigned long long>(w.maskCounted[0]), warp_mask_top_bytes(w.maskHist[0], w.maskCounted[0], 8).c_str(),
                 static_cast<unsigned long long>(w.maskCounted[1]), warp_mask_top_bytes(w.maskHist[1], w.maskCounted[1], 8).c_str());
        }
        // The glass mask (the scene before and after its translucent layers), its own line; once seen, every window
        // (framegen_diag only).
        if (warpSettings.diag && (w.glassEyes || w.glassSeen)) {
            w.glassSeen = true;
            const auto share = [](uint64_t part, uint64_t whole) {
                return whole ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
            };
            const uint64_t* g = w.glass;
            logf("framegen: glass mask: held %.2f%% of the counted pixels with it in the focus box (%llu), %.2f%% outside "
                 "it (%llu); any glass (value over 0.02) %.2f%% in the box, %.2f%% outside; its mean value %.3f in the box, "
                 "%.3f outside (threshold %.2f); framegen_glass_mode %d (%s); %llu of %llu eyes warped with its inputs "
                 "(%llu with the focus view's own, else the eye's read in the box)%s",
                 share(g[kWarpGlassHeld + 1], g[kWarpGlassCounted + 1]), static_cast<unsigned long long>(g[kWarpGlassCounted + 1]),
                 share(g[kWarpGlassHeld], g[kWarpGlassCounted]), static_cast<unsigned long long>(g[kWarpGlassCounted]),
                 share(g[kWarpGlassAny + 1], g[kWarpGlassCounted + 1]), share(g[kWarpGlassAny], g[kWarpGlassCounted]),
                 g[kWarpGlassCounted + 1] ? static_cast<double>(g[kWarpGlassValueSum + 1]) / 255.0 /
                                                static_cast<double>(g[kWarpGlassCounted + 1])
                                          : 0.0,
                 g[kWarpGlassCounted] ? static_cast<double>(g[kWarpGlassValueSum]) / 255.0 / static_cast<double>(g[kWarpGlassCounted])
                                      : 0.0,
                 warpSettings.glassThreshold, warpSettings.glassMode, glass_mode_text(warpSettings.glassMode),
                 static_cast<unsigned long long>(w.glassEyes), static_cast<unsigned long long>(w.warped),
                 static_cast<unsigned long long>(w.focusGlassEyes),
                 warpSettings.debugReactive ? "; framegen_debug_reactive: cyan = glass (strong where held)" : "");
        }
        // The masks' read-back again in the next window (its line each window).
        for (WarpPass::ReactiveProbe& p : w.reactiveProbe)
            if (!p.pending)
                p.done = false;
        // The head removal check again in the next window; a view with the head still all window said so.
        {
            std::string still;
            for (int v = 0; v < 4; ++v) {
                WarpPass::HeadProbe& p = w.headProbe[v];
                if (!p.done && !p.pending && p.still) {
                    still += (still.empty() ? "" : ", ") + std::to_string(v);
                    p.still = 0;
                }
                if (!p.pending)
                    p.done = false;
            }
            if (!still.empty() && warpSettings.diag)
                logf("framegen: head removal check: views %s not checked this window (the head under 0.2 deg and 2 mm "
                     "between every two real frames)",
                     still.c_str());
        }
        if (fg.coverSlots || fg.coverThenOnTime || fg.coverThenLate)
            logf("framegen: late-frame covers: %llu (a real frame a refresh late, its next slot generated from it too), "
                 "pushed %.2f of a game frame on average; the real frame after them in its slot %llu, later %llu",
                 static_cast<unsigned long long>(fg.coverSlots),
                 fg.coverSlots ? fg.coverFractionSum / static_cast<double>(fg.coverSlots) : 0.0,
                 static_cast<unsigned long long>(fg.coverThenOnTime), static_cast<unsigned long long>(fg.coverThenLate));
        fg.coverSlots = fg.coverThenOnTime = fg.coverThenLate = 0;
        fg.coverFractionSum = 0;
        if (w.headTakenOut || w.headLeftIn)
            logf("framegen: the head's own motion taken out of the game's vectors in %llu views (%llu more carried it, "
                 "the frame before's pose not kept: pushed with it in)",
                 static_cast<unsigned long long>(w.headTakenOut), static_cast<unsigned long long>(w.headLeftIn));
        if (fg.headSlots)
            logf("framegen: the head's motion to the slot drawn by the warp: %.2f deg of turn on average (%.2f at most), "
                 "%.1f mm of move, %llu eyes; the slot's predicted pose submitted",
                 fg.headTurnSum / static_cast<double>(fg.headSlots), fg.headTurnMax,
                 fg.headMoveSum / static_cast<double>(fg.headSlots), static_cast<unsigned long long>(fg.headSlots));
        fg.headTurnSum = fg.headMoveSum = fg.headTurnMax = 0;
        fg.headSlots = 0;
        if (w.fractions)
            logf("framegen: the push's fraction of the vectors: %.3f on average (%.3f-%.3f; 0.5 at half rate, less after a "
                 "long frame)",
                 w.fractionSum / static_cast<double>(w.fractions), w.fractionMin, w.fractionMax);
        // Every pixel still over a whole window of slots: standing still (the pits, a pause), or no vectors made (the
        // framegen3 run: the eyes' slots made again every pass, their vectors zero).
        if (w.warped && w.sampled && !w.moved)
            log_line("framegen: the vectors are zero: no pixel moved over these slots (standing still, or the eyes' "
                     "vectors aren't made: 'lmu dlss: vectors only' lines say how many slots were made)");
    }
    w.warped = w.unwarped = w.sampled = w.suppressed = w.moved = w.edges = w.held = w.checked = w.uiMasked = w.uiHeld = w.inPlace = w.focusWarped = 0;
    w.focusEdges = w.focusSampled = 0;
    w.reactiveEyes = w.focusReactiveEyes = w.reactiveHeld = w.focusReactiveHeld = 0;
    w.maskCounted[0] = w.maskCounted[1] = 0;
    std::memset(w.maskHist, 0, sizeof(w.maskHist));
    std::memset(w.glass, 0, sizeof(w.glass));
    w.glassEyes = w.focusGlassEyes = 0;
    w.headTakenOut = w.headLeftIn = 0;
    w.fractionSum = 0, w.fractionMin = 1, w.fractionMax = 0;
    w.fractions = 0;
    fg.copyNs = 0;
    fg.copySlots = 0;
    fg.copied = fg.copyFallbacks = 0;
    fg.gpu.sumMs = 0;
    fg.gpu.count = 0;
    if (copyBeforeRelease.load(std::memory_order_relaxed)) {
        uint64_t copies = 0, failed = 0, bytes = 0;
        v4d3d11_framegen_copies(copies, failed, bytes);
        logf(
            "framegen: copy before release: %llu copies of our images before their release this window (%llu failed), "
            "%.1f MB held; the slot between reads them",
            static_cast<unsigned long long>(copies), static_cast<unsigned long long>(failed),
            static_cast<double>(bytes) / (1024.0 * 1024.0));
    }
    framegen_d3d12_log_stats();
    if (s.splitSlots || s.splitHeld || s.splitNoSlot || s.splitUnowed)
        logf("framegen: split threads (the game waits on thread %lu, ends on %lu): %llu slots between made on the ending "
             "thread (%llu generated, %llu refused by the runtime, %llu whose state went to the game's next wait: missed or "
             "pass-through); the ending thread's time in a slot %.2f ms (longest %.2f): the runtime's wait %.2f ms "
             "(longest %.2f), begun %.2f ms after it returned (longest %.2f), xrBeginFrame %.2f ms (longest %.2f), warp and "
             "xrEndFrame %.2f ms (longest %.2f); the game's xrWaitFrame held for its slot %llu times, %.2f ms on average "
             "(longest %.2f), let go after %lld ms with no xrEndFrame %llu; frames ended with a slot owed but none made "
             "(not kept, disarmed) %llu; kept frames ended with no slot owed (out of order) %llu",
             static_cast<unsigned long>(fg.waitThread.load()), static_cast<unsigned long>(fg.endThread.load()),
             static_cast<unsigned long long>(s.splitSlots), static_cast<unsigned long long>(s.generated),
             static_cast<unsigned long long>(s.failed), static_cast<unsigned long long>(s.splitHandoffs),
             ms(s.splitSlotNs, s.splitSlots), msMax(s.splitSlotMaxNs), ms(s.firstWaitNs, slots), msMax(s.firstWaitMaxNs),
             ms(s.lateNs, slots), msMax(s.lateMaxNs), ms(s.beginNs, slots), msMax(s.beginMaxNs), ms(s.endNs, slots),
             msMax(s.endMaxNs), static_cast<unsigned long long>(s.splitHeld), ms(s.splitHeldNs, s.splitHeld),
             msMax(s.splitHeldMaxNs), static_cast<long long>(kSplitHoldLimitMs),
             static_cast<unsigned long long>(s.splitLetGo), static_cast<unsigned long long>(s.splitNoSlot),
             static_cast<unsigned long long>(s.splitUnowed));
}

namespace {

constexpr int kMissesLogged = 20;

}  // namespace

void log_miss(const FramegenPacer::Waited& w) {
    // A gap of many periods is a load or a pause, not a missed slot on track: not one of the lines kept for those
    // (all twenty went to the session's load).
    if (fg.missesLogged >= kMissesLogged || w.periodsAhead > 4.5)
        return;
    ++fg.missesLogged;
    const auto ms = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
    char wake[96];
    if (w.wakeKnown)
        std::snprintf(wake, sizeof(wake), "%.2f ms %s its wake-up", ms(w.returnedBeforeWakeNs < 0 ? -w.returnedBeforeWakeNs
                                                                                               : w.returnedBeforeWakeNs),
                      w.returnedBeforeWakeNs < 0 ? "after" : "before");
    else
        std::snprintf(wake, sizeof(wake), "its wake-up not known yet");
    logf("framegen: missed slot %d of %d logged: the runtime's state %.2f periods past the kept frame's; its wait %s "
         "(started %.2f ms after the game's last wait returned, held %.2f ms) came back %s; the game held %.2f ms to "
         "it; the last real frame's GPU %.2f ms",
         fg.missesLogged, kMissesLogged, w.periodsAhead, w.early ? "early, on the worker" : "inline",
         ms(w.startAfterGameNs), ms(w.blockedNs), wake, ms(w.throttledNs), fg.frameGpu.lastMs);
}

namespace {

// A slot between as a stall's line tells it: what it was and what its parts took on the ending thread.
std::string stall_slot_text(FramegenPacer::Kind kind, int64_t lateNs, int64_t beginNs, int64_t endNs, double periodsAhead) {
    const auto ms = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
    char t[240];
    const double period = fg.runtimePeriodNs > 0 ? static_cast<double>(fg.runtimePeriodNs) / 1e6 : 0.0;
    switch (kind) {
    case FramegenPacer::Kind::Generated:
        std::snprintf(t, sizeof(t),
                      "generated, begun %.2f ms after its wait returned (%s), xrBeginFrame %.2f ms, our warp and xrEndFrame "
                      "%.2f ms (the D3D11On12 flush in it)",
                      ms(lateNs), period > 0 && ms(lateNs) > period ? "LATE: over a refresh" : "in time", ms(beginNs),
                      ms(endNs));
        break;
    case FramegenPacer::Kind::Missed:
        std::snprintf(t, sizeof(t), "missed (its state %.2f periods past frame N's: the frame came too late for it)",
                      periodsAhead);
        break;
    case FramegenPacer::Kind::Joined: std::snprintf(t, sizeof(t), "none to make (not kept or disarmed)"); break;
    default: std::snprintf(t, sizeof(t), "passed through (shouldRender false, or a runtime call failed)"); break;
    }
    return t;
}

}  // namespace

// One stalled real frame's line (kStallsLogged a window; then counted for the stats line): where its time went, ours
// against the game's, and the slot between made for it.
void log_stall(const StallSample& s, bool slotTried, bool slotRan, const FramegenPacer::Waited& w) {
    ++fg.stalls;
    ++fg.stallsSession;
    fg.stallMaxMs = std::max(fg.stallMaxMs, s.intervalMs);
    // A window by time too: the stats line runs only while frame generation is armed (Automatic at the full rate isn't).
    if (const int64_t now = fg_qpc_ns(); now - fg.stallWindowNs >= kStallWindowNs) {
        fg.stallWindowNs = now;
        fg.stallsWindowLogged = 0;
    }
    if (fg.stallsWindowLogged >= kStallsLogged)
        return;
    ++fg.stallsWindowLogged;
    ++fg.stallsLogged;
    const std::string before =
        s.before.known ? stall_slot_text(s.before.kind, s.before.lateNs, s.before.beginNs, s.before.endNs, s.before.periodsAhead)
                       : std::string("none made on the ending thread yet");
    const std::string after = slotRan ? stall_slot_text(w.kind, w.lateNs, w.beginNs, w.endNs, w.periodsAhead)
                              : slotTried ? std::string("not made (the runtime's state handed on)")
                              : fg.split  ? std::string("none owed")
                                          : std::string("made at the game's next xrWaitFrame (one thread: not timed here)");
    char vram[160] = "VRAM not sampled yet";
    if (s.vram)
        std::snprintf(vram, sizeof(vram), "VRAM %.0f MB used of a %.0f MB budget (%.0f%%), %.0f MB in system memory (the "
                                          "watch's sample %.0f ms before)",
                      s.vramUsed, s.vramBudget, s.vramBudget > 0 ? 100.0 * s.vramUsed / s.vramBudget : 0.0, s.vramSystem,
                      s.vramAgoMs);
    logf("framegen: stall %d of %d in this window logged (%d this session): the game's frame N-1 -> N %.1f ms (%.1f refreshes) by its xrEndFrames, %.1f "
         "by its frame starts, %.1f by display; its CPU outside xrWaitFrame %.1f ms (held in xrWaitFrame %.2f ms); the "
         "last real frame's GPU %.2f ms, our last slot's copies and warp %.2f ms GPU (both as last read back: a few "
         "frames old; ACE's vector copies run on its own list, inside its GPU time); %s; the slot between before it: %s; "
         "the slot between for it: %s; ours in it: %s",
         fg.stallsWindowLogged, kStallsLogged, fg.stallsLogged, s.intervalMs, s.periods, s.byStartsMs, s.byDisplayMs, s.cpuMs, s.waitMs,
         s.frameGpuMs, s.slotGpuMs, vram, before.c_str(), after.c_str(),
         s.dump && s.ini ? "a capture dump (Ctrl+Alt+F) AND an ini re-read applied"
         : s.dump        ? "a capture dump (Ctrl+Alt+F: our own stall)"
         : s.ini         ? "an ini re-read applied (live settings)"
                         : "no capture dump, no ini re-read");
    if (fg.stallsWindowLogged == kStallsLogged)
        logf("framegen: stalls: %d logged in detail in this window; the rest of it only counted (the stats line)",
             kStallsLogged);
}

}  // namespace framegen_impl

}  // namespace simqvfr::layer
