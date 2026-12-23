// Frame generation 2x (layer/framegen.h): the layer's side. What the game's xrEndFrame submitted is kept
// (framegen_keep, views4_submit); the runtime's wait for the slot after starts on the layer's worker once the game's
// xrBeginFrame returned (framegen_began); at the game's next xrWaitFrame the slot between is filled with the kept
// frame (framegen_wait, layerWaitFrame): each projection view's image into a swapchain of the layer's own, the
// composed eyes extrapolated half a game frame on along the game's vectors (layer/framegen_warp.h, kWarpShader), the
// other views copied, the other layers (helmet, overlay, menu quads) submitted again as they were.
// Split threads (ACE's D3D12 composition, a game that waits on one thread and ends on another): the slot between is
// made in framegen_real_ended on the ending thread instead, the game's next xrWaitFrame held in framegen_wait until it
// went out (fg.splitCv). The same design as the plain-eyes split threads (feature/framegen-plain-eyes, 6ae77eed).
#include "layer/framegen/state.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "engine/framegen_wanted.h"
#include "games/adapter.h"
#include "log.h"
#include "probe/gpu_load.h"
#include "quad/qvfr_settings.h"
#include "layer/frame_latency.h"

namespace simqvfr::layer {

namespace framegen_impl {

namespace {

constexpr int kSplitSlotsLogged = 5, kSplitLetGoLogged = 10;

// Automatic 2x: whether the game holds the full rate now, so no frame is generated (FramegenAutomatic's decision, made
// once a real frame in framegen_real_ended); framegen_block then idles the pacing (FramegenBlock::AutomaticIdle). Fixed
// 2x: never. The game's thread only.
bool framegen_automatic_idle() {
    return warpSettings.automatic && fg.automatic.mode() == FramegenAutomatic::Mode::Full;
}

// Holds the calling thread until fg_qpc_ns() reads `untilNs`: a high-resolution timer for all but the last
// millisecond, then a spin.
void sleep_until(int64_t untilNs) {
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (;;) {
        const int64_t left = untilNs - fg_qpc_ns();
        if (left <= 0)
            return;
        if (left > 1'500'000 && timer) {
            LARGE_INTEGER due;
            due.QuadPart = -(left - 1'000'000) / 100;  // relative, 100 ns units
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(timer, 50);
            continue;
        }
        YieldProcessor();
    }
}

FramegenPacer::Runtime runtime_for(XrSession session) {
    FramegenPacer::Runtime rt;
    rt.wait = [session](XrFrameState& s) {
        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
        return next.WaitFrame(session, &waitInfo, &s);
    };
    rt.begin = [session] {
        XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
        return next.BeginFrame(session, &beginInfo);
    };
    rt.endGenerated = [session](XrTime displayTime) { return end_generated(session, displayTime); };
    rt.startWait = [session] { fg.early.start(session); };
    rt.joinWait = [](XrFrameState& s, int64_t& returnedNs) { return fg.early.join(s, returnedNs); };
    rt.sleepUntil = sleep_until;
    return rt;
}

// The real frame's GPU time: from the game's xrBeginFrame (begin) to past its xrEndFrame (end). On the game's thread.
void frame_gpu_mark(bool begin) {
    ID3D11Device* device = session_device();
    if (!device)
        return;
    const Fg12Own own(kFg12OwnGpuMark);  // (D3D11On12: the multi-view service passes its D3D12 work through)
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    GpuTiming& g = fg.frameGpu;
    if (begin) {
        if (g.open < 0)
            g.open = gpu_timing_start(g, device, context.Get());
    } else if (g.open >= 0) {
        gpu_timing_end(g, context.Get(), g.open);
        g.open = -1;
    }
    framegen_d3d12_flush();  // D3D12: the timestamp onto the game's queue now, where it marks the frame
}

// Which threads the game waits and ends its frames on, once both are known (on two threads the slots are made on the
// ending one: framegen_threads).
void log_threads_once(DWORD endThread, bool other) {
    if (fg.threadsLogged || !endThread)
        return;
    fg.threadsLogged = true;
    logf("framegen: the game's xrWaitFrame on thread %lu, its xrEndFrame on thread %lu (%s)", GetCurrentThreadId(), endThread,
         other ? "another thread: split threads (slots made on the ending thread)" : "the same thread");
}

// Every kept frame forgotten. Under fg.mutex.
void forget_kept() {
    fg.pacer.drop();
    fg.kept = KeptFrame{};
    fg.candidate = KeptFrame{};
    fg.candidateReady = false;
}

}  // namespace

// Automatic 2x's two thresholds as its lines give them: the kick-in (2x below N% of the refresh, in fps) and the return
// (the full rate's predicted share over belowShare x (1 + headroom), put as the need p90 it takes: a refresh / that).
std::string auto_thresholds_text(double periodMs) {
    const FramegenAutomatic& a = fg.automatic;
    char fps[32] = "", need[48] = "";  // with the refresh known
    if (periodMs > 0) {
        std::snprintf(fps, sizeof(fps), " (%.0f fps)", warpSettings.autoBelowPercent * 10.0 / periodMs);
        std::snprintf(need, sizeof(need), ": the need p90 under %.2f ms", periodMs / a.return_share());
    }
    char text[256];
    std::snprintf(text, sizeof(text), "2x below %d%%%s; the full rate again at a predicted %.0f%% (%d%% x %.2f%s)",
                  warpSettings.autoBelowPercent, fps, 100.0 * a.return_share(), warpSettings.autoBelowPercent,
                  1.0 + a.headroomShare, need);
    return text;
}

// Automatic 2x's settings in effect (the ini's, the menu's or the sweep's), under fg.mutex: a change starts the backoff
// over (FramegenAutomatic::settings_changed), so the new setting is tried after the hold.
void set_automatic(bool automatic, int belowPercent, int headroomPercent) {
    warpSettings.automatic = automatic;
    warpSettings.autoBelowPercent = belowPercent;
    warpSettings.autoHeadroomPercent = headroomPercent;
    fg.automatic.belowShare = belowPercent / 100.0;
    fg.automatic.headroomShare = headroomPercent / 100.0;
    fg.automatic.settings_changed();
}

}  // namespace framegen_impl

// The entry points (layer/layer.h) were outside the single file's anonymous namespace and used its parts as before.
using namespace framegen_impl;

void framegen_real_ended(XrResult result, XrTime displayTime, bool kept) {
    if (!experiment.framegen)
        return;
    std::lock_guard guard(fg.mutex);
    fg.endThread = GetCurrentThreadId();
    kept = kept && fg.candidateReady && XR_SUCCEEDED(result);
    if (kept) {
        std::swap(fg.kept, fg.candidate);
        fg.candidate = KeptFrame{};
    }
    fg.candidateReady = false;
    frame_gpu_mark(false);
    if (XR_SUCCEEDED(result))
        fg.osdReal.fetch_add(1, std::memory_order_relaxed);
    StallSample stall;
    {  // Automatic 2x: this real frame's interval, work and GPU time
        const int64_t now = fg_qpc_ns();
        if (warpSettings.automatic && XR_SUCCEEDED(result) && fg.lastRealEndNs > 0) {
            // The game's needs: CPU by its threads (framegen.h framegen_cpu_need: one thread, its interval less the time
            // it was held in xrWaitFrame, at 2x the pacing's holds; split threads, the larger of the waiting thread's work
            // outside xrWaitFrame and the ending thread's xrBeginFrame to xrEndFrame); GPU, the GPU's busy share of the
            // interval (every process: a full GPU is full whoever fills it) less frame generation's own slot (it goes
            // away at the full rate). framegen18 took the GPU from the real frame's xrBeginFrame to its xrEndFrame and
            // the CPU from the wait's return: 2-3 ms, far under the game's 11-22 ms.
            const int64_t interval = now - fg.lastRealEndNs;
            const DWORD self = GetCurrentThreadId();
            const DWORD waiter = fg.waitThread.load();
            const bool split = waiter && waiter != self;  // the game waits on another thread than this ending one
            // The ending thread's own frame: from its xrBeginFrame (on this thread, after the last real frame ended).
            const int64_t renderWork = fg.beginThread.load() == self && fg.beginNs > fg.lastRealEndNs ? now - fg.beginNs : 0;
            const int64_t waitWork = fg.waitWorkNs.load(std::memory_order_relaxed);
            const int64_t cpuNeed = framegen_cpu_need(split, interval, fg.gameWaitHoldNs.load(std::memory_order_relaxed),
                                                      waitWork, renderWork);
            fg.autoWaitWorkMs = static_cast<double>(waitWork) / 1e6;
            fg.autoRenderWorkMs = static_cast<double>(renderWork) / 1e6;
            fg.autoCpuMs = static_cast<double>(cpuNeed) / 1e6;
            if (split && !fg.autoSplitLogged) {
                fg.autoSplitLogged = true;
                logf("framegen automatic: split threads (waits on %lu, begins %s, ends on %lu): the game's CPU need the "
                     "larger of the waiting thread's work outside xrWaitFrame (%.2f ms now) and the ending thread's "
                     "xrBeginFrame to xrEndFrame (%.2f ms now%s); the frame interval from the ending thread's xrEndFrames; "
                     "late-frame cover %s on split threads; the game's wait held for its slot at most %lld ms",
                     static_cast<unsigned long>(waiter),
                     fg.beginThread.load() == self ? "there too" : "on another thread", static_cast<unsigned long>(self),
                     fg.autoWaitWorkMs, fg.autoRenderWorkMs,
                     renderWork ? "" : ": not known, the frame begun on another thread or before the last end",
                     fg.pacer.cover ? "on" : "off",
                     static_cast<long long>(kSplitHoldLimitMs));
            }
            int64_t gpu = 0;
            fg.autoGpuBusy = -1;
            if (const GpuLoad load = gpu_load_latest(); load.valid) {
                const double slotMs = fg.armed && fg.gpu.lastMs > 0 ? fg.gpu.lastMs : 0.0;
                gpu = std::max<int64_t>(0, static_cast<int64_t>(load.busy / 100.0 * static_cast<double>(interval) - slotMs * 1e6));
                fg.autoGpuBusy = load.busy;
            }
            const FramegenAutomatic::Switch s = fg.automatic.frame(now, fg.runtimePeriodNs, interval, cpuNeed, gpu);
            if (s.happened) {
                const bool toFull = s.to == FramegenAutomatic::Mode::Full;
                char busy[32] = "not read";
                if (fg.autoGpuBusy >= 0)
                    std::snprintf(busy, sizeof(busy), "%.0f%%", fg.autoGpuBusy);
                char delivered[64] = "";
                if (!toFull)
                    std::snprintf(delivered, sizeof(delivered), "; the delivered rate %.0f%% of the refresh",
                                  100.0 * s.deliveredShare);
                char parts[128] = " (one thread)";
                if (split)
                    std::snprintf(parts, sizeof(parts), " (split threads: waiting thread %.2f, ending thread %.2f%s)",
                                  fg.autoWaitWorkMs, fg.autoRenderWorkMs, renderWork ? "" : " not known");
                char predicted[48] = "not read yet";
                if (s.predictedShare >= 0)
                    std::snprintf(predicted, sizeof(predicted), "%.0f%%", 100.0 * s.predictedShare);
                logf("framegen automatic: %s (why: %s; interval p50 %.2f ms, a refresh %.2f ms; need p90 %.2f ms: CPU %.2f, "
                     "GPU %.2f; GPU busy %s%s; the full rate's predicted share %s; the last frame's CPU %.2f ms%s; %s)",
                     toFull ? "2x -> full rate" : "full rate -> 2x", s.why, s.intervalP50Ms, s.periodMs, s.needP90Ms,
                     s.cpuP90Ms, s.gpuP90Ms, busy, delivered, predicted, fg.autoCpuMs, parts,
                     auto_thresholds_text(s.periodMs).c_str());
            }
        }
        // A stalled real frame: what each part took, read now (its line below, with the slot between made for it).
        if (XR_SUCCEEDED(result) && fg.lastRealEndNs > 0 && fg.runtimePeriodNs > 0 &&
            now - fg.lastRealEndNs > kStallPeriods * fg.runtimePeriodNs) {
            const int64_t interval = now - fg.lastRealEndNs;
            stall.on = true;
            stall.intervalMs = static_cast<double>(interval) / 1e6;
            stall.periods = static_cast<double>(interval) / static_cast<double>(fg.runtimePeriodNs);
            stall.byStartsMs = fg.beginNs > fg.previousBeginNs && fg.previousBeginNs > 0
                                   ? static_cast<double>(fg.beginNs - fg.previousBeginNs) / 1e6
                                   : -1;
            stall.byDisplayMs = displayTime > fg.realTime && fg.realTime > 0 ? static_cast<double>(displayTime - fg.realTime) / 1e6 : -1;
            const int64_t hold = fg.gameWaitHoldNs.load(std::memory_order_relaxed);
            stall.waitMs = static_cast<double>(hold) / 1e6;
            stall.cpuMs = static_cast<double>(std::max<int64_t>(0, interval - hold)) / 1e6;
            stall.frameGpuMs = fg.frameGpu.lastMs;
            stall.slotGpuMs = fg.gpu.lastMs;
            stall.before = fg.lastSlot;
            stall.dump = fg.dumpPressNs > fg.lastRealEndNs;
            stall.ini = iniAppliedNs.load(std::memory_order_relaxed) > fg.lastRealEndNs;
            stall.vram = gpu_watch_vram_latest(stall.vramUsed, stall.vramBudget, stall.vramSystem, stall.vramAgoMs);
        }
        if (XR_SUCCEEDED(result))
            fg.lastRealEndNs = now;
        // Its stats window, every 15 s in either state (the pacer's stats line runs only while armed): the time share in
        // each mode, the switches, and what it reads now.
        if (warpSettings.automatic && now - fg.autoLogNs >= 15'000'000'000) {
            if (fg.autoLogNs > 0) {
                const FramegenAutomatic::Time at = fg.automatic.take_time();
                const double total = at.twoXSeconds + at.fullSeconds;
                char busy[32] = "not read";
                if (fg.autoGpuBusy >= 0)
                    std::snprintf(busy, sizeof(busy), "%.0f%%", fg.autoGpuBusy);
                const double predictedNow = fg.automatic.last_predicted_share();
                char predicted[96] = "not read (at the full rate, or the 2x window not full yet)";
                if (predictedNow >= 0)  // at 2x: the need p90 it went on, against the return's need in the line's end
                    std::snprintf(predicted, sizeof(predicted), "%.0f%% (need p90 %.2f ms)", 100.0 * predictedNow,
                                  fg.automatic.last_need_p90_ms());
                logf("framegen automatic: window %.0f s: %.0f%% at 2x (%.1f s), %.0f%% at the full rate (%.1f s), %d "
                     "switches; now %s; interval p50 %.2f ms (a refresh %.2f ms), the last frame's CPU %.2f ms (waiting "
                     "thread %.2f, ending thread %.2f), GPU busy %s; the full rate's predicted share %s; %s",
                     static_cast<double>(now - fg.autoLogNs) / 1e9, total > 0 ? 100.0 * at.twoXSeconds / total : 0.0,
                     at.twoXSeconds, total > 0 ? 100.0 * at.fullSeconds / total : 0.0, at.fullSeconds, at.switches,
                     fg.automatic.mode() == FramegenAutomatic::Mode::Full ? "the full rate" : "2x",
                     fg.automatic.interval_p50_ms(), static_cast<double>(fg.runtimePeriodNs) / 1e6, fg.autoCpuMs,
                     fg.autoWaitWorkMs, fg.autoRenderWorkMs, busy, predicted,
                     auto_thresholds_text(static_cast<double>(fg.runtimePeriodNs) / 1e6).c_str());
            }
            fg.autoLogNs = now;
        }
    }
    if (const int64_t lead = fg.pacer.lead(); lead > 0 && XR_SUCCEEDED(result))
        fg.realAfterWakeMs = static_cast<double>(lead - (displayTime - fg_qpc_ns())) / 1e6;
    if (XR_SUCCEEDED(result) && fg.coverAt > 0) {  // the real frame after a cover: in the slot right after it, or later
        const int64_t period = fg.osdPeriodNs.load(std::memory_order_relaxed);
        if (period > 0 && displayTime - fg.coverAt <= period + period / 2)
            ++fg.coverThenOnTime;
        else
            ++fg.coverThenLate;
        fg.coverAt = 0;
    }
    if (XR_SUCCEEDED(result) && displayTime > fg.realTime) {  // the vectors' span: this frame's and the one before
        fg.previousRealTime = fg.realTime;
        fg.realTime = displayTime;
    }
    fg.pacer.real_ended(result, displayTime, kept);
    // Split threads (framegen.h): the slot between owed for this frame made here, on the ending thread, then the game's
    // xrWaitFrame held for it let go.
    bool slotRan = false, slotTried = false;
    FramegenPacer::Waited slotWaited;
    if (fg.pacer.owed() || (fg.split && (fg.pacer.kept() || fg.pacer.pending()))) {
        FramegenPacer::Waited w;
        const XrTime realTime = displayTime;
        const bool ran = fg.pacer.split_slot(fg.armed && fg.split, runtime_for(fg.session), w);
        fg.kept = KeptFrame{};  // shown, skipped or not owed: the textures it holds let go
        slotTried = true;
        slotRan = ran;
        slotWaited = w;
        if (ran) {  // kept for a stall's line (the slot before the next real frame)
            fg.lastSlot.known = true;
            fg.lastSlot.kind = w.kind;
            fg.lastSlot.lateNs = w.lateNs;
            fg.lastSlot.beginNs = w.beginNs;
            fg.lastSlot.endNs = w.endNs;
            fg.lastSlot.periodsAhead = w.periodsAhead;
        }
        if (ran && w.kind == FramegenPacer::Kind::Generated)
            fg.splitGeneratedTime = w.generatedTime;
        if (ran && fg.splitSlotsLogged < kSplitSlotsLogged) {
            ++fg.splitSlotsLogged;
            const auto ms = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
            char what[200];
            if (w.kind == FramegenPacer::Kind::Generated)
                std::snprintf(what, sizeof(what),
                              "generated at display time %lld (%.2f periods past frame N's): xrBeginFrame %.2f ms, warp "
                              "and xrEndFrame %.2f ms (result %d)",
                              static_cast<long long>(w.generatedTime),
                              fg.runtimePeriodNs > 0 ? static_cast<double>(w.generatedTime - realTime) /
                                                           static_cast<double>(fg.runtimePeriodNs)
                                                     : 0.0,
                              ms(w.beginNs), ms(w.endNs), w.generatedResult);
            else if (w.kind == FramegenPacer::Kind::Missed)
                std::snprintf(what, sizeof(what),
                              "missed (its state %.2f periods past frame N's: the frame came too late for the slot "
                              "after it): that state handed to the game's next xrWaitFrame",
                              w.periodsAhead);
            else if (w.kind == FramegenPacer::Kind::Joined)
                std::snprintf(what, sizeof(what),
                              "no slot to make (the frame not kept, or disarmed): the early wait's state handed to the "
                              "game's next xrWaitFrame");
            else
                std::snprintf(what, sizeof(what),
                              "pass-through (shouldRender false, xrBeginFrame failed, or the wait failed: %d): the "
                              "game's next xrWaitFrame gets the state or waits on its own",
                              w.generatedResult);
            logf("framegen: split slot %d of %d logged (made on thread %lu, the ending thread): frame N (display time "
                 "%lld) ended; the runtime's wait for the slot between held %.2f ms (%s); %s",
                 fg.splitSlotsLogged, kSplitSlotsLogged, static_cast<unsigned long>(GetCurrentThreadId()),
                 static_cast<long long>(realTime), ms(w.firstWaitNs), w.early ? "the early one, joined" : "inline", what);
        }
        fg.splitCv.notify_all();
    }
    if (stall.on)
        log_stall(stall, slotTried, slotRan, slotWaited);
}

void framegen_game_waited(int64_t predictedDisplayPeriod, double waitMs) {
    if (!experiment.framegen)
        return;
    const int64_t now = fg_qpc_ns();
    const int64_t hold = static_cast<int64_t>(waitMs * 1e6);
    // The waiting thread's own work since its wait before returned (Automatic on split threads: framegen_cpu_need).
    const int64_t before = fg.gameWaitReturnNs.exchange(now, std::memory_order_relaxed);
    if (before > 0 && now - hold > before)
        fg.waitWorkNs.store(now - hold - before, std::memory_order_relaxed);
    fg.gameWaitHoldNs.store(hold, std::memory_order_relaxed);
    if (predictedDisplayPeriod > 0)
        fg.runtimePeriodNs = predictedDisplayPeriod;
}

int framegen_auto_below_percent() { return warpSettings.autoBelowPercent; }

double framegen_refresh_hz() {
    const int64_t period = fg.runtimePeriodNs;
    return period > 0 ? 1e9 / static_cast<double>(period) : 0.0;
}

int framegen_osd_mode() {
    if (!experiment.framegen || !warpSettings.automatic)
        return 0;
    return fg.automatic.mode() == FramegenAutomatic::Mode::Full ? 2 : 1;
}

bool framegen_capture_on() { return warpSettings.capture; }

bool framegen_osd(double& realFps, double& totalFps, double& slotGpuMs, double& refreshMs) {
    static uint64_t lastReal = 0, lastGenerated = 0;
    static int64_t lastAt = 0;
    const int64_t now = qpc_now();
    const uint64_t real = fg.osdReal.load(std::memory_order_relaxed);
    const uint64_t generated = fg.osdGenerated.load(std::memory_order_relaxed);
    const double seconds = lastAt ? static_cast<double>(now - lastAt) * cpu.msPerTick / 1000.0 : 0.0;
    const uint64_t realCount = real - lastReal, generatedCount = generated - lastGenerated;
    lastReal = real, lastGenerated = generated, lastAt = now;
    realFps = totalFps = 0;
    slotGpuMs = fg.osdSlotGpuMs.load(std::memory_order_relaxed);
    const int64_t period = fg.osdPeriodNs.load(std::memory_order_relaxed);
    refreshMs = period > 0 ? static_cast<double>(period) / 1e6 : 0.0;
    if (!experiment.framegen || seconds <= 0.05 || seconds > 10 || generatedCount == 0)
        return false;
    realFps = static_cast<double>(realCount) / seconds;
    totalFps = static_cast<double>(realCount + generatedCount) / seconds;
    return true;
}

bool framegen_wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state, bool vectorXr,
                   XrResult& result, double& waitMs) {
    if (!experiment.framegen || !state)
        return false;
    FramegenGuards g;
    g.wanted = true;
    g.cpuSettings = experiment.cpuSettings;
    g.vectors = game && game->framegen_caps().vectors;
    g.composited = experiment.views4 && experiment.views4ComposeD3D11 && game->qvfr_separate_views();
    g.composedD3D12 = !g.composited && framegen_d3d12_composited();
    g.nativeQuad = nativeQuad.active;
    g.turbo = experiment.turbo.load(std::memory_order_relaxed);
    g.vectorXr = vectorXr;
    g.chained = (info && info->next) || state->next;
    g.waitThread = GetCurrentThreadId();
    g.endThread = fg.endThread.load();
    fg.waitThread = g.waitThread;
    g.automatic = warpSettings.automatic;
    g.sweepOff = fg.sweep.off.load();
    g.menuOff = menuOff.load(std::memory_order_relaxed);
    const int64_t entryNs = fg_qpc_ns();  // (split threads: the game's hold for its slot counts from here)
    std::unique_lock guard(fg.mutex);
    fg.session = session;
    // Automatic's decision under the mutex: on split threads the ending thread makes it (framegen_real_ended) while this
    // thread waits.
    g.automaticIdle = framegen_automatic_idle();
    g.failed = fg.pacer.gave_up();
    const FramegenBlock b = framegen_block(g);
    const FramegenThreadChoice threads = framegen_threads(g.waitThread, g.endThread, g.composedD3D12);
    log_threads_once(g.endThread, g.endThread && g.endThread != g.waitThread);
    if (b != fg.shown && b == FramegenBlock::None && g.composedD3D12)
        log_line(framegen_d3d12_log_line());
    if (b != fg.shown) {
        log_line(framegen_log_line(b));
        fg.shown = b;
    }
    fg.armed = b == FramegenBlock::None;
    fg.split = fg.armed && threads.threads == FramegenThreads::Split;
    if (fg.split && !fg.splitLogged) {
        fg.splitLogged = true;
        logf("framegen: split threads: the game waits for frames on thread %lu and ends them on thread %lu: the slot "
             "between is made on the ending thread right after the game's xrEndFrame (the runtime's xrWaitFrame, "
             "xrBeginFrame, the warp, xrEndFrame), the game's next xrWaitFrame held until it is submitted (at most %lld "
             "ms; the slot's wait started early on the layer's worker at the game's xrBeginFrame); %s",
             static_cast<unsigned long>(g.waitThread), static_cast<unsigned long>(g.endThread),
             static_cast<long long>(kSplitHoldLimitMs),
             g.automatic ? "Automatic 2x (its need per thread: the waiting thread's work outside xrWaitFrame, the ending "
                           "thread's xrBeginFrame to xrEndFrame; the full rate disarms live, as the sweep's off step)"
                         : "Fixed 2x");
        if (fg.pacer.cover && !fg.splitCoverLogged) {
            fg.splitCoverLogged = true;
            log_line("framegen: split threads: late-frame cover (framegen_cover=1) on: a refresh-late frame's next slot "
                     "is covered on the ending thread so the game keeps two periods for its next frame");
        }
    }
    // Split threads: a slot between owed (the frame handed out last, armed), or its state handed over: the game's
    // wait goes the split way whatever the decision now (the ending thread finds the slot owed, or the runtime has a
    // wait the game's frame must begin).
    const bool splitPath = fg.split || fg.pacer.owed() || fg.pacer.handoff();
    // Disarmed with an early wait pending: its state is the game's (the runtime has a wait not yet begun).
    if (!fg.armed && !fg.pacer.pending() && !splitPath) {
        if (fg.pacer.kept())
            forget_kept();
        return false;
    }
    const FramegenPacer::Runtime rt = runtime_for(session);
    if (splitPath) {
        // Held until the ending thread made the slot owed for the game's last frame (or let go at the limit: its
        // xrEndFrame isn't coming in step).
        bool letGo = false;
        if (fg.pacer.owed() &&
            !fg.splitCv.wait_for(guard, std::chrono::milliseconds(kSplitHoldLimitMs), [] { return !fg.pacer.owed(); }))
            letGo = true;
        const int64_t heldNs = fg_qpc_ns() - entryNs;
        if (letGo || heldNs > FramegenPacer::kThrottleMinNs)
            fg.pacer.split_held(heldNs, letGo);
        if (letGo && fg.splitLetGoLogged < kSplitLetGoLogged) {
            ++fg.splitLetGoLogged;
            logf("framegen: split threads: the game's xrWaitFrame held %.1f ms for its slot between and the game's "
                 "xrEndFrame for its last frame hadn't come (let go %d of %d logged): the game waits on its own; that "
                 "frame's end makes no slot",
                 static_cast<double>(heldNs) / 1e6, fg.splitLetGoLogged, kSplitLetGoLogged);
        }
        const int64_t t0 = qpc_now();
        FramegenPacer::Waited w;
        result = fg.pacer.split_wait(fg.armed, rt, *state, w);
        waitMs = (qpc_now() - t0) * cpu.msPerTick + static_cast<double>(heldNs) / 1e6;
        if (XR_SUCCEEDED(result) && state->shouldRender && w.kind != FramegenPacer::Kind::PassThrough) {
            const int64_t period = fg.runtimePeriodNs > 0 ? fg.runtimePeriodNs : state->predictedDisplayPeriod;
            const int64_t interpExtra = fg.armed && warpSettings.mode == FramegenMode::Interpolate && period > 0 ? period : 0;
            frame_latency_waited(state->predictedDisplayTime, fg.armed, interpExtra);
        }
        if (fg.splitGeneratedTime > 0 && w.kind == FramegenPacer::Kind::Real && XR_SUCCEEDED(result) &&
            fg.ringCount > 0 && state->predictedDisplayPeriod > 0) {
            // The runtime's next slot after the generated one (the game's): one period on, or a refresh skipped after it.
            Framegen::SlotRecord& r = fg.ring[(fg.ringCount - 1) % Framegen::kRing];
            if (r.slot == fg.splitGeneratedTime)
                r.nextPeriods = static_cast<double>(state->predictedDisplayTime - fg.splitGeneratedTime) /
                                static_cast<double>(state->predictedDisplayPeriod);
        }
        fg.splitGeneratedTime = 0;
        if (w.kind == FramegenPacer::Kind::Missed) {
            log_miss(w);
            Framegen::SlotRecord m;
            m.missed = true;
            m.atMs = static_cast<int64_t>(static_cast<double>(qpc_now()) * cpu.msPerTick);
            m.real = fg.realTime;
            m.previousReal = fg.previousRealTime;
            ring_add(m);
        }
        const FramegenPacer::Stats& s = fg.pacer.stats();
        if (s.real + s.generated + s.missed + s.passThrough >= 900)
            log_stats();
        return true;
    }
    const int64_t t0 = qpc_now();
    FramegenPacer::Waited w;
    result = fg.pacer.wait(fg.armed, rt, *state, w);
    waitMs = (qpc_now() - t0) * cpu.msPerTick;
    // Frame latency: every frame the game renders for the runtime's display time it got (2x's real frames too: the
    // generated slot's wait hands the game the runtime's next state), recorded at its xrBeginFrame.
    if (XR_SUCCEEDED(result) && state->shouldRender && w.kind != FramegenPacer::Kind::PassThrough) {
        const int64_t period = fg.runtimePeriodNs > 0 ? fg.runtimePeriodNs : state->predictedDisplayPeriod;
        const int64_t interpExtra = fg.armed && warpSettings.mode == FramegenMode::Interpolate && period > 0 ? period : 0;
        frame_latency_waited(state->predictedDisplayTime, fg.armed, interpExtra);
    }
    if (w.kind == FramegenPacer::Kind::Generated && fg.ringCount > 0 && w.generatedTime > 0 && state->predictedDisplayPeriod > 0) {
        // The runtime's next slot after the generated one (the game's): one period on, or a refresh skipped after it.
        Framegen::SlotRecord& r = fg.ring[(fg.ringCount - 1) % Framegen::kRing];
        if (r.slot == w.generatedTime)
            r.nextPeriods = static_cast<double>(state->predictedDisplayTime - w.generatedTime) /
                            static_cast<double>(state->predictedDisplayPeriod);
    }
    if (w.kind != FramegenPacer::Kind::Real)
        fg.kept = KeptFrame{};  // shown (or skipped): the textures it holds let go
    if (w.kind == FramegenPacer::Kind::Missed) {
        log_miss(w);
        Framegen::SlotRecord m;
        m.missed = true;
        m.atMs = static_cast<int64_t>(static_cast<double>(qpc_now()) * cpu.msPerTick);
        m.real = fg.realTime;
        m.previousReal = fg.previousRealTime;
        ring_add(m);
    }
    const FramegenPacer::Stats& s = fg.pacer.stats();
    if (s.real + s.generated + s.missed + s.passThrough >= 900)
        log_stats();
    return true;
}

void framegen_began(XrSession session) {
    if (!experiment.framegen)
        return;
    std::lock_guard guard(fg.mutex);
    const DWORD self = GetCurrentThreadId();
    fg.beginThread = self;
    // Split threads: the real frame's GPU time only where the frame also ends (as on plain eyes; the D3D11On12 context
    // is the layer's own, but the timestamps mark the ending thread's frame); the early wait for the slot between starts
    // here too, joined on the ending thread (split_began).
    const bool contextHere = !fg.split || self == fg.endThread.load();
    if (fg.split && !fg.splitBeginLogged) {
        fg.splitBeginLogged = true;
        logf("framegen: split threads: the game begins its frames on thread %lu (%s)", static_cast<unsigned long>(self),
             contextHere ? "the ending thread: the real frame's GPU time measured there"
                         : "not the ending thread: the real frame's GPU time not measured");
    }
    if (contextHere && (fg.armed || framegen_automatic_idle()))  // (Automatic at the full rate: the real frame's GPU time)
        frame_gpu_mark(true);
    fg.previousBeginNs = fg.beginNs;  // the game's frame starts: its simulation's step (gameFraction)
    fg.beginNs = fg_qpc_ns();
    if (fg.previousBeginNs > 0 && fg.beginNs > fg.previousBeginNs)
        fg.beginIntervals.push(fg.beginNs - fg.previousBeginNs);
    if (fg.split)
        fg.pacer.split_began(runtime_for(session));
    else
        fg.pacer.began(fg.armed, runtime_for(session));
}

void framegen_session_ended(XrSession session) {
    frame_latency_end();
    std::lock_guard guard(fg.mutex);
    if (fg.pacer.owed() || fg.pacer.handoff())
        log_line("framegen: split threads: a slot between owed or a state handed over dropped at xrEndSession");
    if (fg.pacer.drain(runtime_for(session)))  // (clears the split threads' owed slot and handover too)
        log_line("framegen: an early wait joined at xrEndSession");
    forget_kept();
    fg.splitCv.notify_all();  // a wait held for its slot goes on its own
}

void framegen_session_destroyed() {
    std::lock_guard guard(fg.mutex);
    if (fg.pacer.pending())
        fg.pacer.drain(runtime_for(XR_NULL_HANDLE));  // only joins the worker's wait
    fg.early.stop();
    const FramegenPacer::Stats& s = fg.pacer.stats();
    if (s.real + s.generated + s.missed + s.passThrough > 0)
        log_stats();
    forget_kept();
    fg.pacer.reset();
    for (OwnChain& c : fg.own)
        if (c.chain)
            next.DestroySwapchain(c.chain);
    fg.own.clear();
    for (Retired& r : fg.retired)
        next.DestroySwapchain(r.chain);
    fg.retired.clear();
    fg.gpu = GpuTiming{};
    fg.frameGpu = GpuTiming{};
    fg.warp = WarpPass{};
    framegen_d3d12_session_destroyed();  // its wrappers and device (fg.warp's views of them gone above)
    fg.missesLogged = 0;
    fg.endThread = 0;
    fg.realTime = fg.previousRealTime = 0;
    fg.beginNs = fg.previousBeginNs = 0;
    fg.beginIntervals.reset();
    fg.frameTimeSourceLogged = false;
    fg.armed = false;
    fg.loggedFirst = false;
    fg.threadsLogged = false;
    fg.eyeRecord[0] = fg.eyeRecord[1] = Framegen::EyeRecord{};
    fg.headLogged = false;
    fg.split = fg.splitLogged = fg.splitCoverLogged = fg.splitBeginLogged = false;
    fg.splitSlotsLogged = fg.splitLetGoLogged = 0;
    fg.splitGeneratedTime = 0;
    fg.stallsLogged = fg.stallsWindowLogged = 0;
    fg.stallWindowNs = 0;
    fg.stalls = fg.stallsSession = 0;
    fg.stallMaxMs = 0;
    fg.lastSlot = Framegen::LastSlot{};
    fg.lastRealEndNs = 0;
    fg.waitThread = fg.beginThread = 0;
    fg.session = XR_NULL_HANDLE;
    fg.splitCv.notify_all();
}

namespace {

// Drops a kept frame (and a candidate) that `match` says shows a handle about to go.
template <class Match>
void drop_matching(Match match) {
    std::lock_guard guard(fg.mutex);
    if (match(fg.kept)) {
        fg.kept = KeptFrame{};
        fg.pacer.drop();
    }
    if (match(fg.candidate)) {
        fg.candidate = KeptFrame{};
        fg.candidateReady = false;
    }
}

}  // namespace

void framegen_swapchain_destroyed(XrSwapchain chain) {
    // ACE's eye chain takes the layer's D3D12 output chain with it (session.cpp): a kept frame showing that goes too.
    const XrSwapchain output = framegen_d3d12_output_of(chain);
    drop_matching([chain, output](const KeptFrame& k) {
        return std::find(k.chains.begin(), k.chains.end(), chain) != k.chains.end() ||
               (output && std::find(k.chains.begin(), k.chains.end(), output) != k.chains.end());
    });
    std::lock_guard guard(fg.mutex);
    framegen_d3d12_chain_destroyed(output ? output : chain);
}

void framegen_space_destroyed(XrSpace space) {
    drop_matching([space](const KeptFrame& k) { return std::find(k.spaces.begin(), k.spaces.end(), space) != k.spaces.end(); });
}

void framegen_copy_for_runtime(const std::string& runtime, bool sharesReleased) {
    const int ini = copyBeforeReleaseIni.load();
    const bool on = ini < 0 ? sharesReleased : ini == 1;
    copyBeforeRelease.store(on);
    if (!experiment.framegen) return;
    // The warp's source is frame N's composed image; a runtime that shares a released image (Varjo's) gives black there.
    logf("framegen: the warp reads %s (runtime %s%s; [experiment] framegen_copy_before_release=%s)",
         on ? "a copy taken before release" : "the released output image",
         runtime.empty() ? "(unknown)" : runtime.c_str(),
         sharesReleased ? ", which shares a released image with its compositor" : "",
         ini < 0    ? "auto"
         : ini == 1 ? "1"
                    : "0");
    if (on && experiment.replayCompose)
        log_line(
            "framegen: copy before release: not on the D3D12 path (ACE's replay compose): its warp still reads "
            "the released output image");
}

bool framegen_copy_before_release() {
    return copyBeforeRelease.load(std::memory_order_relaxed);
}

void framegen_configure(const wchar_t* ini) {
    FramegenWarpSettings w;
    wchar_t modeText[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_mode", L"extrapolate", modeText, 32, ini);
    w.mode = warp_mode_of(modeText);
    w.motionLimitPercent =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_motion_limit", 10, ini)), 1, 50);
    w.suppression = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_suppression", 90, ini)), 0, 100);
    w.debug = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_debug", 0, ini)), 0, 2);
    // framegen_head=1: the head's motion to the slot drawn by the warp (FramegenWarpSettings::head); 0, the default:
    // frame N's pose submitted, the runtime reprojects the head.
    w.head = GetPrivateProfileIntW(L"experiment", L"framegen_head", 0, ini) != 0;
    // framegen_fraction=display: the push's fraction from the display times, else the game's frame starts.
    wchar_t fraction[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_fraction", L"game", fraction, 32, ini);
    w.gameFraction = _wcsicmp(fraction, L"display") != 0;
    // framegen_capture=1: the glitch capture (images of the last ~4 s, written on the frame capture hotkey).
    w.capture = GetPrivateProfileIntW(L"experiment", L"framegen_capture", 0, ini) != 0;
    // framegen_cover=0: a refresh-late real frame's next slot left to the game (before framegen14).
    w.cover = GetPrivateProfileIntW(L"experiment", L"framegen_cover", 1, ini) != 0;
    // framegen_automatic=1: Automatic 2x (FramegenAutomatic); 0 Fixed 2x.
    w.automatic = GetPrivateProfileIntW(L"experiment", L"framegen_automatic", 0, ini) != 0;
    w.autoBelowPercent = ini_int(ini, kFramegenAutoBelow);
    w.autoHeadroomPercent = ini_int(ini, kFramegenAutoHeadroom);
    w.autoCycleSeconds =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_auto_cycle_s", 0, ini)), 0, 600);
    w.reactiveThreshold = framegen_reactive_threshold_ini(ini);
    w.reactiveBits = framegen_reactive_bits_ini(ini);
    w.debugReactive = framegen_debug_reactive_ini(ini);
    w.glassMode = framegen_glass_mode_ini(ini);
    w.glassThreshold = framegen_glass_threshold_ini(ini);
    w.headRemoval = framegen_head_removal_ini(ini);
    w.softBlend = framegen_soft_blend_ini(ini);
    w.disocclusionBg = framegen_disocclusion_bg_ini(ini);
    // framegen_diag=1 (or framegen_debug over 0): the diagnostic lines and their read-backs (FramegenWarpSettings::diag).
    w.diag = w.debug > 0 || GetPrivateProfileIntW(L"experiment", L"framegen_diag", 0, ini) != 0;
    // The D3D12 backend's trims (FramegenWarpSettings::trimCounts and the rest), each on unless its key says 0.
    w.trimCounts = GetPrivateProfileIntW(L"experiment", L"framegen_trim_counts", 1, ini) != 0;
    w.trimFlush = GetPrivateProfileIntW(L"experiment", L"framegen_trim_flush", 1, ini) != 0;
    w.trimGuard = GetPrivateProfileIntW(L"experiment", L"framegen_trim_guard", 1, ini) != 0;
    // framegen_copy_before_release: unset (99) auto, decided per runtime at xrCreateSession; 1 / 0 forced.
    {
        const UINT copyIni = GetPrivateProfileIntW(L"experiment", L"framegen_copy_before_release", 99, ini);
        copyBeforeReleaseIni.store(copyIni == 99 ? -1 : copyIni != 0 ? 1 : 0);
    }
    const bool nativeD3D12 = GetPrivateProfileIntW(L"experiment", L"framegen_d3d12_native", 1, ini) != 0;
    framegen_d3d12_configure(nativeD3D12);
    // framegen_sweep (a test, framegen_sweep_poll): 1 the trims' A/B, 2 the glass hold's (warp_sweep_step), 3 Automatic's
    // settings (warp_sweep_auto_step).
    const int sweepKind =
        warp_sweep_kind_of(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_sweep", 0, ini)));
    const bool sweepOn = sweepKind != 0;
    const int sweepSeconds =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_sweep_seconds", 60, ini)), 10, 600);
    std::lock_guard guard(fg.mutex);
    warpSettings = w;
    fg.sweep.on = sweepOn;
    fg.sweep.kind = sweepKind;
    fg.sweep.steps = warp_sweep_steps(sweepKind);
    fg.sweep.iniAutomatic = w.automatic;
    fg.sweep.iniAutoBelow = w.autoBelowPercent;
    fg.sweep.iniAutoHeadroom = w.autoHeadroomPercent;
    sweepTrimsOff.store(false);
    fg.sweep.stepNs = static_cast<int64_t>(sweepSeconds) * 1'000'000'000;
    fg.sweep.iniHeadRemoval = w.headRemoval;
    fg.sweep.iniSoftBlend = w.softBlend;
    fg.sweep.iniGlassMode = w.glassMode;
    fg.automatic.belowShare = w.autoBelowPercent / 100.0;
    fg.automatic.headroomShare = w.autoHeadroomPercent / 100.0;
    fg.automatic.cycleNs = static_cast<int64_t>(w.autoCycleSeconds) * 1'000'000'000;
    fg.pacer.cover = w.cover && w.mode != FramegenMode::Copy;
    logf("experiment: framegen %s 2x, %s (motion limit %d%% of the view's width, suppression %d, reactive threshold %.2f "
         "(live), debug %d, the head's motion to the slot %s, the push's fraction %s, late-frame cover %s)%s",
         w.automatic ? "Automatic" : "Fixed",
         w.mode == FramegenMode::Copy          ? "the slot between a copy of the last frame"
         : w.mode == FramegenMode::Interpolate ? "Picture Perfect (bidirectional interpolation between N-1 and N)"
                                               : "Lowest Latency (extrapolated half a game frame on)",
         w.motionLimitPercent, w.suppression, w.reactiveThreshold, w.debug,
         w.head ? "drawn by the warp, the slot's predicted pose submitted" : "left to the runtime (frame N's pose)",
         w.gameFraction ? "from the game's frame starts (0.35-0.65)" : "from the display times (0.2-1)",
         w.cover ? "on" : "off",
         w.automatic ? (w.autoCycleSeconds ? " (Automatic: a test cycle, the two states in turn)"
                                           : " (Automatic: the full rate while the game holds it)")
                     : "");
    logf("experiment: framegen's reactive mask: frame N's own pixel %s; debug tint (framegen_debug_reactive) %s",
         reactive_mode_text().c_str(), w.debugReactive ? "on" : "off");
    reactive_legend_log();
    logf("experiment: framegen's glass mask (a game that gives the scene before and after its translucent layers: ACE): "
         "framegen_glass_mode %d, %s; threshold %.2f (framegen_glass_threshold; both live); framegen_debug_reactive "
         "shows it cyan",
         w.glassMode, glass_mode_text(w.glassMode), w.glassThreshold);
    logf("experiment: framegen's head removal (a game whose vectors carry the head's own motion: ACE): "
         "framegen_head_removal %d, %s (live: 0 off, 1 as made, 2 y flipped, 3 x flipped, 4 halved, 5 doubled, 6 the "
         "poses swapped); the head removal check's lines weigh them all once a stats window%s",
         w.headRemoval, kWarpHeadRemovalNames[w.headRemoval],
         w.diag ? "" : " (with framegen_diag=1 or framegen_debug over 0: off now)");
    logf("experiment: framegen_diag %d: the head removal check, the reactive mask's read-back and bytes, the glass line %s",
         w.diag ? 1 : 0, w.diag ? "each stats window" : "off (framegen_diag=1 or framegen_debug over 0 for them)");
    logf("experiment: framegen_warp_soft_blend %d (live): %s; framegen_disocclusion_bg %d (%s)", w.softBlend ? 1 : 0,
         soft_blend_text(w.softBlend), w.disocclusionBg ? 1 : 0,
         w.disocclusionBg ? "disoccluded pixels keep background read(p)" : "disoccluded pixels blend to read(q)");
    logf("experiment: frame generation's trims on the D3D12 backend (ACE; LMU's D3D11 path never): framegen_trim_counts "
         "%d (the warp's counters from every %uth pixel, not every %uth), framegen_trim_flush %d (one D3D11On12 flush a "
         "slot), framegen_trim_guard %d (the context cleared, not saved and restored); the 'framegen cost' line each stats "
         "window",
         w.trimCounts ? 1 : 0, warp_count_every(kWarpCountMaskTrimmed), warp_count_every(kWarpCountMaskDefault),
         w.trimFlush ? 1 : 0, w.trimGuard ? 1 : 0);
    if (sweepKind == kWarpSweepTrims)
        logf("experiment: framegen_sweep 1 (the trims' A/B): %d steps of %d s (framegen_sweep_seconds) from the first stats "
             "window with eyes warped: 1 and 4 frame generation on, every trim on; 2 and 5 on, every trim off (as "
             "ace-framegen-final2); 3 and 6 frame generation off (the baseline); then on with the ini's trims; a headset "
             "notice each step; no capture",
             kWarpSweepSteps, sweepSeconds);
    if (sweepKind == kWarpSweepGlass)
        logf("experiment: framegen_sweep 2: %d steps of %d s (framegen_sweep_seconds) from the first stats window with "
             "eyes warped: 1 frame generation off (real frames only); 2 on, framegen_glass_mode 0 (nothing held); 3 on, "
             "framegen_glass_mode 1 (the glass held); 4 off; 5 as 2; 6 as 3; then step 2 again; head_removal 1 and "
             "soft_blend 1 throughout; a capture %.0f s into each step with frame generation on (files tagged sweepK); "
             "the ini's head removal, soft blend and glass mode left meanwhile",
             kWarpSweepSteps, sweepSeconds, static_cast<double>(warp_sweep_capture_ns(fg.sweep.stepNs)) / 1e9);
    if (sweepKind == kWarpSweepAutomatic) {
        std::string steps;
        for (int k = 1; k <= fg.sweep.steps; ++k) {
            const WarpSweepAuto st = warp_sweep_auto_step(k);
            steps += (k > 1 ? "; " : "") + std::to_string(k) + " below " + std::to_string(st.belowPercent) +
                     "% headroom " + std::to_string(st.headroomPercent) + "%";
        }
        logf("experiment: framegen_sweep 3 (Automatic's settings): %d steps of %d s (framegen_sweep_seconds) from the "
             "first stats window with eyes warped, Automatic on throughout: %s; then the ini's settings again; a headset "
             "notice each step; no capture; the ini's Automatic keys left meanwhile",
             fg.sweep.steps, sweepSeconds, steps.c_str());
    }
    if (w.automatic)
        logf("framegen: Automatic: %s (the return rule: framegen.h FramegenAutomatic)",
             auto_thresholds_text(0).c_str());
}

}  // namespace simqvfr::layer
