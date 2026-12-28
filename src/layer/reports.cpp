// What the layer measures and logs: CPU times, pacing (the timed hooks below), load, VRAM, and the session
// summary.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dxgi1_4.h>

#include "engine/nvapi_gpus.h"
#include "games/game.h"
#include "log.h"
#include "probe/cpu_load.h"
#include "probe/cpu_placement.h"
#include "probe/frame_parts.h"
#include "probe/cpu_profile.h"
#include "probe/gpu_frame_timer.h"
#include "probe/gpu_load.h"
#include "probe/vram_census.h"
#include "quad/osd.h"
#include "quad/scene_window.h"
#include "quad/session_graphics.h"
#include "quad/session_stint.h"
#include "xr.h"
#include "layer/layer.h"
#include "layer/report_queue.h"

namespace simqvfr::layer {

namespace {

// The first window of each session and windows containing a menu are excluded from its stint.
int64_t stintWindowStart = 0;

}  // namespace

int64_t qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

XrResult XRAPI_CALL timedEndFrameBelow(XrSession session, const XrFrameEndInfo* info) {
    const int64_t t0 = qpc_now();
    const XrResult r = cpu.realEndFrame(session, info);
    cpu.endFrameBelow.add(qpc_now() - t0);
    return r;
}

XrResult XRAPI_CALL timedLocateViewsBelow(XrSession session, const XrViewLocateInfo* info, XrViewState* state,
                                          uint32_t capacity, uint32_t* countOutput, XrView* views) {
    const int64_t t0 = qpc_now();
    const XrResult r = cpu.realLocateViews(session, info, state, capacity, countOutput, views);
    cpu.locateBelow.add(qpc_now() - t0);
    return r;
}

// The display period ACE's frames are measured against, from xrWaitFrame's predicted one: the shortest over the
// last one or two runs of kCpuReportFrames waits. Varjo's runtime gives ACE a doubled period (22.2 ms at 90 Hz)
// for a few seconds when frames run late, and back; taking that as the budget hid those frames from the late
// count and gave the overlay and the optimizer twice the budget (81 fps, "2.8% late",
// "Neither").
XrDuration pacing_waited(XrDuration predicted) {
    if (predicted <= 0)
        return predicted;
    if (pacing.waits++ % kCpuReportFrames == 0 && pacing.waits > 1) {
        pacing.previousShortestNs = pacing.shortestNs;
        pacing.shortestNs = 0;
    }
    if (!pacing.shortestNs || predicted < pacing.shortestNs)
        pacing.shortestNs = predicted;
    const XrDuration steady =
        pacing.previousShortestNs ? std::min(pacing.shortestNs, pacing.previousShortestNs) : pacing.shortestNs;
    ++pacing.sessionFrames;
    if (2 * predicted >= 3 * steady) {
        ++pacing.slowFrames;
        ++pacing.sessionSlowFrames;
        pacing.slowestNs = std::max(pacing.slowestNs, predicted);
    }
    return steady;
}

namespace {

struct PacingSnap {
    std::vector<float> interval;
    std::vector<float> wait;
    double periodMs = 0;
    uint64_t slowFrames = 0, nonScene = 0;
    XrDuration slowestNs = 0;
    uint64_t sessionSlowFrames = 0;
    uint64_t sessionFrames = 0;
};

double report_pacing_snap(const PacingSnap& p, SessionSummary& result) {
    result = {};
    if (p.interval.empty())
        return 0;
    const auto at = [](std::vector<float> v, double q) {
        if (v.empty())
            return 0.0;
        const size_t k = std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())));
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
        return static_cast<double>(v[k]);
    };
    double sum = 0, longest = 0;
    size_t periods[4] = {};  // 1, 2, 3, 4 or more
    for (const float i : p.interval) {
        sum += i;
        longest = std::max(longest, static_cast<double>(i));
        if (p.periodMs > 0)
            ++periods[std::clamp(static_cast<int>(std::lround(i / p.periodMs)), 1, 4) - 1];
    }
    const double mean = sum / static_cast<double>(p.interval.size());
    std::vector<float> outside;  // ACE's own frame time: the interval less its wait (pairs in order)
    outside.reserve(std::min(p.interval.size(), p.wait.size()));
    for (size_t i = 0; i < p.interval.size() && i < p.wait.size(); ++i)
        outside.push_back(std::max(0.0f, p.interval[i] - p.wait[i]));
    logf("views4 pacing: display period %.2f ms; ACE frame interval p50 %.2f ms, p90 %.2f, max %.2f (%.1f fps over %zu "
         "frames); in xrWaitFrame p50 %.2f ms, p90 %.2f; outside it p50 %.2f ms, p90 %.2f; frames of 1/2/3/4+ display "
         "periods %zu/%zu/%zu/%zu; frame time mean %.2f ms, p95 %.2f",
         p.periodMs, at(p.interval, 0.5), at(p.interval, 0.9), longest, mean > 0 ? 1000 / mean : 0, p.interval.size(),
         at(p.wait, 0.5), at(p.wait, 0.9), at(outside, 0.5), at(outside, 0.9), periods[0], periods[1], periods[2],
         periods[3], mean, at(p.interval, 0.95));
    if (p.slowFrames)
        logf("views4 pacing: the runtime gave %llu of these frames a display period of up to %.2f ms (%.0f fps: half "
             "rate or less, its motion smoothing or reprojection), %.1f%% of the session's",
             static_cast<unsigned long long>(p.slowFrames), static_cast<double>(p.slowestNs) / 1e6,
             1e9 / static_cast<double>(p.slowestNs),
             100.0 * static_cast<double>(p.sessionSlowFrames) / static_cast<double>(p.sessionFrames));
    result.halfRatePercent =
        p.sessionFrames ? 100.0 * static_cast<double>(p.sessionSlowFrames) / static_cast<double>(p.sessionFrames) : 0;
    result.fps = mean > 0 ? 1000 / mean : 0;
    result.frameP50 = at(p.interval, 0.5);
    result.frameP90 = at(p.interval, 0.9);
    result.latePercent =
        100.0 * static_cast<double>(periods[1] + periods[2] + periods[3]) / static_cast<double>(p.interval.size());
    result.periodMs = p.periodMs;
    return mean;
}

PacingSnap take_pacing() {
    std::lock_guard guard(reportWaitMutex);
    PacingSnap snap;
    snap.interval.swap(pacing.interval);
    snap.wait.swap(pacing.wait);
    snap.periodMs = pacing.periodMs;
    snap.slowFrames = pacing.slowFrames;
    snap.nonScene = pacing.scenes.take();
    snap.slowestNs = pacing.slowestNs;
    snap.sessionSlowFrames = pacing.sessionSlowFrames;
    snap.sessionFrames = pacing.sessionFrames;
    pacing.slowFrames = 0;
    pacing.slowestNs = 0;
    return snap;
}

struct LoadSnap {
    int gpuSamples = 0, cpuSamples = 0;
    GpuLoad gpu;
    CpuLoad threads;
    CpuThreadWindow totals;
    OsdSummary shown{};
    bool visible = false;
};

LoadSnap take_load() {
    LoadSnap load;
    load.gpu = gpu_load_window(load.gpuSamples);
    load.threads = cpu_load_window(load.cpuSamples, 1, &load.totals);
    load.visible = osd_shown(load.shown);
    return load;
}

// The load line, over the same 900 frames: the whole GPU's busy share (ACE's part) and so its time per frame
// (`frameMs`: the mean interval), ACE's busiest thread and the render thread's share of a core, all ACE's
// threads; and, with the overlay on, what it last showed.
void report_load_snap(double frameMs, const LoadSnap& load, SessionSummary& result) {
    const auto& gpu = load.gpu;
    const auto& threads = load.threads;
    result.threads.clear();
    result.gpuBusy = gpu.valid ? gpu.busy : -1;
    result.gpuMs = gpu.valid ? gpu.busy / 100 * frameMs : -1;
    result.cpuMs = threads.valid && threads.renderPercent >= 0 ? threads.renderPercent / 100 * frameMs : -1;
    result.cores = threads.valid ? threads.processPercent / 100 : -1;
    result.threadMs = threads.valid ? threads.busiestPercent / 100 * frameMs : -1;
    result.gpuGame = gpu.valid ? gpu.game : -1;
    if (!gpu.valid && !threads.valid)
        return;
    char gpuText[192] = "GPU load unknown", cpuText[256] = "threads unknown", shown[512] = "";
    if (gpu.valid)
        std::snprintf(gpuText, sizeof(gpuText), "GPU %.0f%% busy (%ls engine; game %.0f%%): %.1f ms of GPU per game frame",
                      gpu.busy, gpu.engine.c_str(), gpu.game, gpu.busy / 100 * frameMs);
    if (threads.valid)
        std::snprintf(cpuText, sizeof(cpuText),
                      "busiest game thread %.0f%% of a core (last: %u%s%ls%s), render thread %.0f%%, all threads %.0f%% "
                      "(%d)",
                      threads.busiestPercent, threads.busiestThread, threads.busiestName.empty() ? "" : " \"",
                      threads.busiestName.c_str(), threads.busiestName.empty() ? "" : "\"", threads.renderPercent,
                      threads.processPercent, threads.threads);
    if (load.visible) {
        const OsdSummary& s = load.shown;
        static const char* const kBounds[] = {"unknown", "neither", "CPU", "GPU", "pacing"};
        // The rule that chose the word follows it in parentheses (osd_bound_reason; none for neither / unknown).
        const std::string reason = osd_bound_reason(s);
        std::snprintf(
            shown, sizeof(shown),
            "; overlay: CPU %.1f ms (%.0f%% headroom%s), GPU %.1f ms%s (%.0f%% headroom), limited by %s%s%s%s",
            s.cpuFrameMs, s.cpuHeadroom, s.cpuThreadOnPath ? "" : ", busiest thread off the frame's path", s.gpuMs,
            s.gpuWhole ? " all work" : "", s.gpuHeadroom, kBounds[static_cast<int>(s.bound)],
            reason.empty() ? "" : " (", reason.c_str(), reason.empty() ? "" : ")");
    }
    logf("views4 load: %s; %s%s (%d and %d samples)", gpuText, cpuText, shown, load.gpuSamples, load.cpuSamples);
    // Every busy thread, not only the busiest: a share of one core each (a thread near 100% limits the frame
    // however idle the other cores are), by ACE's own thread names where it set them.
    const std::vector<ThreadLoad> threadLoads = cpu_load_threads(load.totals, 8);
    result.threads = threadLoads;
    std::string list;
    for (const ThreadLoad& t : threadLoads) {
        if (t.percent < 5)
            break;
        char item[160];
        std::snprintf(item, sizeof(item), "%s%ls%s%u %.0f%%", list.empty() ? "" : ", ", t.name.c_str(),
                      t.name.empty() ? "" : " ", t.id, t.percent);
        list += item;
    }
    if (!list.empty())
        logf("views4 threads: %s (of one core each)", list.c_str());
    cpu_placement_report(threadLoads);  // where they ran and what Windows gave the process (read only)
}

}  // namespace

double report_pacing() {
    return report_pacing_snap(take_pacing(), summary);
}

void report_load(double frameMs) {
    report_load_snap(frameMs, take_load(), summary);
}

// The game's adapter (any API), found once.
IDXGIAdapter3* vram_adapter() {
    if (vramAdapter)
        return vramAdapter;
    LUID luid{};
    if (quad.device)
        luid = quad.device->GetAdapterLuid();
    else if (!session_graphics_now().adapter_luid(luid))
        return nullptr;
    IDXGIFactory4* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&vramAdapter))))
            vramAdapter = nullptr;
        factory->Release();
    }
    return vramAdapter;
}

namespace {

void log_vram_with(IDXGIAdapter3* adapter, const char* when) {
    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, system{};
    if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)))
        return;
    adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &system);
    constexpr double kMb = 1024.0 * 1024.0;
    logf("vram: %s: %.0f MB used of a %.0f MB budget (%.0f%%), %.0f MB in system memory", when, local.CurrentUsage / kMb,
         local.Budget / kMb, local.Budget ? 100.0 * local.CurrentUsage / local.Budget : 0.0, system.CurrentUsage / kMb);
}

}  // namespace

// This process's use of the GPU's local memory against the budget Windows gives it, and what it has in system memory:
// over the budget, Windows pages the process's least used allocations out (a freeze while they come back).
void log_vram(const char* when) { log_vram_with(vram_adapter(), when); }

namespace {

// The GPU watch (gpu_watch_frame): every 30th frame this process's video memory against its budget and the GPU's
// clocks and load (NVAPI), summed for the 900-frame line. Over its budget Windows evicts the process's least used
// allocations to system memory (a rise in "in system memory" while over budget) and pages them back when used.
struct GpuWatch {
    uint64_t frames = 0;
    // Last scheduled sample before the report. Keep its target sizes and allocation census together.
    uint64_t sampleFrame = 0;
    double usedMb = 0, budgetMb = 0, systemMb = 0;
    int vramRender[2] = {}, vramOutput[2] = {};
    VramCensus census;
    unsigned samples = 0, overBudget = 0;
    double localSum = 0, localMax = 0, budgetMin = 0, systemMax = 0, systemMin = 0;
    unsigned clockSamples = 0;
    double graphicsSum = 0, memorySum = 0;
    unsigned graphicsMin = 0, graphicsMax = 0;
    double loadSum = 0;
    unsigned loadSamples = 0;
    double clockMs = 0;  // the longest NVAPI clock read (on the watch's own thread)
    double sampleMs = 0;  // the longest video memory sample (on the game's thread)
} gpuWatch;

// The watch's latest video memory sample (MB) and when it was taken (gpu_watch_vram_latest: any thread).
struct VramLatest {
    std::atomic<double> used{0}, budget{0}, system{0};
    std::atomic<int64_t> tick{0};  // qpc_now() when taken (0: none yet)
} vramLatest;

// The driver's clocks read on a thread of the watch's own, once a second: an NVAPI read took up to 10 ms on the game's
// thread (a test run's log; a hitch every 300th frame, every 30th in framegen5-6). Its sums under `mutex`, taken by
// take_clocks; started at the first frame, stopped with the session (gpu_watch_stop).
struct ClockWatch {
    std::mutex mutex;
    std::condition_variable cv;
    std::thread thread;
    bool quit = false;
    unsigned samples = 0, loadSamples = 0, graphicsMin = 0, graphicsMax = 0;
    double graphicsSum = 0, memorySum = 0, loadSum = 0, readMs = 0;
};

void clock_watch_run(ClockWatch& clockWatch) {
    std::unique_lock lock(clockWatch.mutex);
    while (!clockWatch.quit) {
        lock.unlock();
        unsigned graphics = 0, memory = 0;
        int load = -1;
        const int64_t t0 = qpc_now();
        const bool ok = nvapi::gpu_clocks(graphics, memory, load);
        const double ms = (qpc_now() - t0) * cpu.msPerTick;
        lock.lock();
        ClockWatch& c = clockWatch;
        c.readMs = std::max(c.readMs, ms);
        if (ok) {
            c.graphicsSum += graphics;
            c.memorySum += memory;
            c.graphicsMin = c.samples ? std::min(c.graphicsMin, graphics) : graphics;
            c.graphicsMax = std::max(c.graphicsMax, graphics);
            ++c.samples;
            if (load >= 0) {
                c.loadSum += load;
                ++c.loadSamples;
            }
        }
        clockWatch.cv.wait_for(lock, std::chrono::seconds(1), [&] { return clockWatch.quit; });
    }
}

struct SpanSnap {
    uint64_t calls = 0;
    uint64_t ticks = 0;
    uint64_t maxTicks = 0;
    uint64_t belowTicks = 0;
    bool hasBelow = false;
};

struct ReportSnap {
    double msPerTick = 0;
    uint64_t endFrameBelowForParts = 0;
    uint64_t partMenu = 0, partOverlay = 0, partKeyboard = 0, partControllers = 0;
    uint64_t partGazeLock = 0, partActionSync = 0, partActionRead = 0, partOptimizer = 0;
    uint64_t partGameEnd = 0, partQvfrEnd = 0, partDlssEnd = 0, partMvrEnd = 0;
    uint64_t partSubmit = 0, partAtlas = 0, partChain = 0, partCompose = 0, partHelmet = 0;
    SpanSnap endFrame, locate, compose;
    PacingSnap pacing;
    GpuWatch watch;
    bool menuOpen = false;
    uint32_t stintGen = 0;
    uint64_t windowGenerated = 0;
    bool qvfrMode = false;
    std::string layersBelowCopy;
    LoadSnap load;
    double gazeMs = -1;
    SYSTEMTIME captured{};
    std::wstring profile;
};

void take_clocks(ClockWatch& c, GpuWatch& w) {
    std::lock_guard guard(c.mutex);
    w.clockSamples = c.samples, w.graphicsSum = c.graphicsSum, w.memorySum = c.memorySum;
    w.graphicsMin = c.graphicsMin, w.graphicsMax = c.graphicsMax, w.loadSum = c.loadSum, w.loadSamples = c.loadSamples;
    w.clockMs = c.readMs;
    c.samples = c.loadSamples = c.graphicsMin = c.graphicsMax = 0;
    c.graphicsSum = c.memorySum = c.loadSum = c.readMs = 0;
}

void report_gpu_watch_snap(const GpuWatch& w) {
    if (w.samples)
        logf("gpu watch: the last 900 frames (every 30th sampled): video memory %.0f MB on average, %.0f at most, of a "
             "budget down to %.0f MB; over the budget in %u of %u samples; in system memory %.0f-%.0f MB (rising while "
             "over budget: allocations evicted)",
             w.localSum / w.samples, w.localMax, w.budgetMin, w.overBudget, w.samples, w.systemMin, w.systemMax);
    if (w.clockSamples)
        logf("gpu watch: graphics clock %.0f MHz on average (%u-%u), memory %.0f MHz, graphics engine load %s; its own "
             "reads: video memory %.3f ms at most (the game's thread), the clocks %.3f ms at most (their own thread, once "
             "a second)",
             w.graphicsSum / w.clockSamples, w.graphicsMin, w.graphicsMax, w.memorySum / w.clockSamples,
             w.loadSamples ? (std::to_string(static_cast<int>(w.loadSum / w.loadSamples + 0.5)) + "%").c_str() : "unknown",
             w.sampleMs, w.clockMs);
}

void report_vram_snap(const GpuWatch& snap) {
    if (!snap.sampleFrame) return;
    const auto frame = static_cast<unsigned long long>(snap.sampleFrame);
    if (snap.vramOutput[0] <= 0) {
        logf("vram: sample frame %llu: %.0f MB used of a %.0f MB budget (%.0f%%), %.0f MB in system memory", frame,
             snap.usedMb, snap.budgetMb, snap.budgetMb ? 100.0 * snap.usedMb / snap.budgetMb : 0.0, snap.systemMb);
        return;
    }
    const VramCensus& c = snap.census;
    constexpr double kMb = 1024.0 * 1024.0;
    logf(
        "vram: sample frame %llu: %.0f MB used of %.0f MB; render targets %.0f MB that follow the %dx%d render "
        "and %dx%d output targets (%zu textures), %.0f MB other (%zu)",
        frame, snap.usedMb, snap.budgetMb, c.scaledBytes / kMb, snap.vramRender[0], snap.vramRender[1],
        snap.vramOutput[0], snap.vramOutput[1], c.scaledTextures, c.otherBytes / kMb, c.otherTextures);
    ini_write_later([used = snap.usedMb, budget = snap.budgetMb, scaled = c.scaledBytes / kMb, w = snap.vramOutput[0],
                     h = snap.vramOutput[1]] {
        runtime_info(L"vram_used_mb", std::to_wstring(std::lround(used)));
        runtime_info(L"vram_budget_mb", std::to_wstring(std::lround(budget)));
        runtime_info(L"vram_scaled_mb", std::to_wstring(std::lround(scaled)));
        runtime_info(L"vram_target", std::to_wstring(w) + L"x" + std::to_wstring(h));
    });
}

// Only the worker updates its session's stint. Never rewrite the last good record for excluded windows.
void write_session_summary_snap(double layerMs, const ReportSnap& snap, const SessionSummary& result,
                                SessionStint& stint) {
    const bool exclude = scene_window_excluded(snap.menuOpen, snap.pacing.nonScene);
    stint.add(snap.stintGen, exclude,
              {&snap.pacing.interval, result.periodMs, snap.pacing.slowFrames, result.cpuMs, result.gpuMs,
               result.gpuBusy, result.cores, result.threadMs, snap.windowGenerated, result.gpuGame});
    if (snap.pacing.nonScene > 0)
        logf("views4 stint: window skipped (%llu measured frames without a QVFR scene)",
             static_cast<unsigned long long>(snap.pacing.nonScene));
    if (exclude || snap.pacing.interval.empty() || result.fps <= 0 || !stint.known()) return;
    const StintNumbers st = stint.numbers();
    SessionSummary s = result;
    s.fps = st.fps;
    s.frameP50 = st.frameP50;
    s.frameP90 = st.frameP90;
    s.latePercent = st.latePercent;
    s.halfRatePercent = st.halfRatePercent;
    s.cpuMs = st.cpuMs;
    s.gpuMs = st.gpuMs;
    s.gpuBusy = st.gpuBusy;
    s.cores = st.cores;
    // What limits the frame (quad/session_stint.h session_limit): the GPU busy all the time, the render thread near
    // its whole budget (the spinning Physics and eye-tracker threads are not counted: they look busy whatever limits
    // the frame), the runtime's half rate, or late frames with the GPU's time past the budget and the CPU's.
    const SessionLimit limit = session_limit(st);
    const wchar_t* limited = session_limit_text(limit);
    const std::string reason = session_limit_reason(st, limit);
    logf("views4 session: stint %d limited by %ls%s%s%s", st.index, limited, reason.empty() ? "" : " (", reason.c_str(),
         reason.empty() ? "" : ")");
    std::wstring threads;
    for (const ThreadLoad& t : s.threads) {
        if (t.percent < 5)
            break;
        wchar_t item[160];
        _snwprintf_s(item, _TRUNCATE, L"%ls%ls=%.0f", threads.empty() ? L"" : L"|",
                     t.name.empty() ? (L"thread " + std::to_wstring(t.id)).c_str() : t.name.c_str(), t.percent);
        threads += item;
    }
    const SYSTEMTIME& now = snap.captured;
    wchar_t time[32];
    swprintf_s(time, L"%04u-%02u-%02u %02u:%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute);
    const std::wstring mode = snap.qvfrMode ? L"QVFR" : L"Off (the game's own two views)";
    const double gazeMs = snap.gazeMs;
    wchar_t log[MAX_PATH] = {};
    GetEnvironmentVariableW(L"SIM_QVFR_LOG", log, MAX_PATH);
    const std::wstring& profile = snap.profile;
    const std::wstring layers(snap.layersBelowCopy.begin(), snap.layersBelowCopy.end());
    ini_write_later([s, st, limit, limited = std::wstring(limited), threads, time = std::wstring(time), mode, gazeMs,
                     layerMs, log = std::wstring(log), profile, layers] {
        const auto number = [](double v, int digits) {
            if (v < 0)
                return std::wstring();
            wchar_t text[32];
            swprintf_s(text, L"%.*f", digits, v);
            return std::wstring(text);
        };
        runtime_info(L"session_time", time);
        runtime_info(L"session_mode", mode);
        runtime_info(L"session_stint", std::to_wstring(st.index));
        runtime_info(L"session_stint_seconds", number(st.seconds, 0));
        runtime_info(L"session_fps", number(s.fps, 1));
        runtime_info(L"session_frame_p50_ms", number(s.frameP50, 2));
        runtime_info(L"session_frame_p90_ms", number(s.frameP90, 2));
        runtime_info(L"session_late_percent", number(s.latePercent, 1));
        runtime_info(L"session_half_rate_percent", number(s.halfRatePercent, 1));
        runtime_info(L"session_refresh_hz", number(s.periodMs > 0 ? 1000 / s.periodMs : -1, 0));
        runtime_info(L"session_cpu_ms", number(s.cpuMs, 2));
        runtime_info(L"session_gpu_ms", number(s.gpuMs, 2));
        runtime_info(L"session_gpu_busy", number(s.gpuBusy, 0));
        runtime_info(L"session_cpu_cores", number(s.cores, 1));
        runtime_info(L"session_budget_ms", number(st.budgetMs > 0 ? st.budgetMs : -1, 2));
        runtime_info(L"session_gpu_need_ms", number(st.gpuNeedMs, 2));
        runtime_info(L"session_gpu_late", limit == SessionLimit::GpuLate ? L"1" : L"0");
        runtime_info(L"session_limited", limited);
        runtime_info(L"session_threads", threads);
        runtime_info(L"session_gaze_ms", number(gazeMs, 3));
        runtime_info(L"session_layer_ms", number(layerMs, 2));
        runtime_info(L"session_layers_below", layers);
        runtime_info(L"session_log", log);
        runtime_info(L"session_cpu_profile", profile);
    });
}

void run_report(const ReportSnap& snap, SessionStint& stint) {
    {
        const double frames = static_cast<double>(kCpuReportFrames);
        const auto ms = [&](uint64_t ticks) { return static_cast<double>(ticks) * snap.msPerTick / frames; };
        const uint64_t below = snap.endFrameBelowForParts;
        const uint64_t submit = snap.partSubmit;
        logf("views4 end-frame parts, ms per frame: menu %.3f (the overlay's card %.3f, hotkeys and wheel buttons %.3f, "
             "controllers %.3f: the gaze's lock waited for %.3f, the action set synced %.3f, two action states read %.3f; "
             "the optimizer %.3f); the game's frame end %.3f; its QVFR "
             "frame end %.3f (DLSS's %.3f, multi-view's %.3f); submission %.3f, the runtime's xrEndFrame left out (the "
             "views' atlas %.3f, the output image's acquire, wait and release %.3f, the composition %.3f, the helmet "
             "%.3f)",
             ms(snap.partMenu), ms(snap.partOverlay), ms(snap.partKeyboard), ms(snap.partControllers),
             ms(snap.partGazeLock), ms(snap.partActionSync), ms(snap.partActionRead), ms(snap.partOptimizer),
             ms(snap.partGameEnd), ms(snap.partQvfrEnd), ms(snap.partDlssEnd), ms(snap.partMvrEnd),
             ms(submit > below ? submit - below : 0), ms(snap.partAtlas), ms(snap.partChain), ms(snap.partCompose),
             ms(snap.partHelmet));
    }
    const auto formatSpan = [&](const SpanSnap& s, char* out, size_t size) {
        const double per = s.calls ? snap.msPerTick / static_cast<double>(s.calls) : 0;
        if (s.hasBelow)
            std::snprintf(out, size, "%.3f (layer %.3f, below %.3f, max %.3f) x%llu", s.ticks * per,
                          (s.ticks > s.belowTicks ? s.ticks - s.belowTicks : 0) * per, s.belowTicks * per,
                          s.maxTicks * snap.msPerTick, static_cast<unsigned long long>(s.calls));
        else
            std::snprintf(out, size, "%.3f (max %.3f) x%llu", s.ticks * per, s.maxTicks * snap.msPerTick,
                          static_cast<unsigned long long>(s.calls));
    };
    const auto own = [&](const SpanSnap& s) {
        return s.calls ? static_cast<double>(s.ticks > s.belowTicks ? s.ticks - s.belowTicks : 0) * snap.msPerTick /
                             static_cast<double>(s.calls)
                       : 0.0;
    };
    const double layerMs = own(snap.endFrame) + own(snap.locate);
    char end[128], locate[128], compose[128];
    formatSpan(snap.endFrame, end, sizeof(end));
    formatSpan(snap.locate, locate, sizeof(locate));
    formatSpan(snap.compose, compose, sizeof(compose));
    logf("views4 cpu: ms per call over the last %llu frames: xrEndFrame %s; xrLocateViews %s; compose %s",
         static_cast<unsigned long long>(kCpuReportFrames), end, locate, compose);
    SessionSummary result;
    const double frameMs = report_pacing_snap(snap.pacing, result);
    report_load_snap(frameMs, snap.load, result);
    report_vram_snap(snap.watch);
    report_gpu_watch_snap(snap.watch);
    write_session_summary_snap(layerMs, snap, result, stint);
}

// The session owns both threads. Keep the module loaded until they join. A process that omits xrDestroySession
// must never join, detach or destroy state under the loader lock while the workers can still be using it.
struct ReportSession {
    HMODULE module = nullptr;
    ClockWatch clocks;
    FramegenTotals previousFramegen{};  // frame thread only, including excluded and dropped windows
    SessionStint stint;
    ReportQueue<ReportSnap, 4> queue{[this](ReportSnap&& snap) {
        try {
            run_report(snap, stint);
        } catch (...) {
            log_line("views4 report: worker failed to process a window");
        }
    }};
};
ReportSession* reports = nullptr;

}  // namespace

bool gpu_watch_vram_latest(double& usedMb, double& budgetMb, double& systemMb, double& msAgo) {
    const int64_t at = vramLatest.tick.load(std::memory_order_relaxed);
    if (!at)
        return false;
    usedMb = vramLatest.used.load(std::memory_order_relaxed);
    budgetMb = vramLatest.budget.load(std::memory_order_relaxed);
    systemMb = vramLatest.system.load(std::memory_order_relaxed);
    msAgo = static_cast<double>(qpc_now() - at) * cpu.msPerTick;
    return true;
}

void report_session_start() {
    if (reports) return;
    auto session = std::make_unique<ReportSession>();
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&reports),
                            &session->module)) {
        log_line("views4 report: module reference unavailable, background reporting disabled");
        return;
    }
    reports = session.release();
}

void gpu_watch_stop() {
    if (auto* session = std::exchange(reports, nullptr)) {
        ClockWatch& watch = session->clocks;
        {
            std::lock_guard guard(watch.mutex);
            watch.quit = true;
        }
        watch.cv.notify_one();
        session->queue.stop();  // close before joining, with no probe or worker locks held
        if (watch.thread.joinable()) watch.thread.join();
        const HMODULE module = session->module;
        delete session;
        FreeLibrary(module);
    }
    if (vramAdapter) std::exchange(vramAdapter, nullptr)->Release();
    gpuWatch = {};
    vramLatest.tick.store(0, std::memory_order_relaxed);
    stintWindowStart = 0;
    std::lock_guard guard(reportWaitMutex);
    pacing = {};
}

void gpu_watch_frame() {
    GpuWatch& w = gpuWatch;
    if (reports && !reports->clocks.thread.joinable() && !w.frames) {
        try {
            reports->clocks.thread = std::thread(clock_watch_run, std::ref(reports->clocks));
        } catch (...) {
            log_line("gpu watch: unable to start the clock sampler");
        }
    }
    constexpr uint64_t kSampleFrames = 30;
    if (++w.frames % kSampleFrames != 0) return;
    const int64_t s0 = qpc_now();
    if (IDXGIAdapter3* adapter = vram_adapter()) {
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, system{};
        if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) {
            adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &system);
            constexpr double kMb = 1024.0 * 1024.0;
            const double used = local.CurrentUsage / kMb, budget = local.Budget / kMb, sys = system.CurrentUsage / kMb;
            // end_frame increments endFrames after this hook. Sample the census once per report,
            // alongside the existing DXGI query even if session and report counters are offset.
            if (cpu.realEndFrame && endFrames % kCpuReportFrames >= kCpuReportFrames - kSampleFrames) {
                w.sampleFrame = endFrames + 1;
                w.usedMb = used;
                w.budgetMb = budget;
                w.systemMb = sys;
                if (quad.device) {
                    game->qvfr_target_sizes(w.vramRender, w.vramOutput);
                    if (w.vramOutput[0] > 0)
                        w.census = vram_census(w.vramRender[0], w.vramRender[1], w.vramOutput[0], w.vramOutput[1]);
                }
            }
            w.localSum += used;
            w.localMax = std::max(w.localMax, used);
            w.budgetMin = w.samples ? std::min(w.budgetMin, budget) : budget;
            w.systemMax = std::max(w.systemMax, sys);
            w.systemMin = w.samples ? std::min(w.systemMin, sys) : sys;
            w.overBudget += used > budget ? 1 : 0;
            ++w.samples;
            vramLatest.used.store(used, std::memory_order_relaxed);
            vramLatest.budget.store(budget, std::memory_order_relaxed);
            vramLatest.system.store(sys, std::memory_order_relaxed);
            vramLatest.tick.store(qpc_now(), std::memory_order_relaxed);
        }
    }
    w.sampleMs = std::max(w.sampleMs, (qpc_now() - s0) * cpu.msPerTick);
}

void report_cpu_times() {
    ReportSnap snap;
    snap.msPerTick = cpu.msPerTick;
    snap.endFrameBelowForParts = cpu.endFrameBelow.ticks.load(std::memory_order_relaxed);
    snap.partSubmit = frame_part_take(FramePart::submit);
    snap.partMenu = frame_part_take(FramePart::menu);
    snap.partOverlay = frame_part_take(FramePart::overlay);
    snap.partKeyboard = frame_part_take(FramePart::keyboard);
    snap.partControllers = frame_part_take(FramePart::controllers);
    snap.partGazeLock = frame_part_take(FramePart::gazeLock);
    snap.partActionSync = frame_part_take(FramePart::actionSync);
    snap.partActionRead = frame_part_take(FramePart::actionRead);
    snap.partOptimizer = frame_part_take(FramePart::optimizer);
    snap.partGameEnd = frame_part_take(FramePart::gameEnd);
    snap.partQvfrEnd = frame_part_take(FramePart::qvfrEnd);
    snap.partDlssEnd = frame_part_take(FramePart::dlssEnd);
    snap.partMvrEnd = frame_part_take(FramePart::mvrEnd);
    snap.partAtlas = frame_part_take(FramePart::atlas);
    snap.partChain = frame_part_take(FramePart::chain);
    snap.partCompose = frame_part_take(FramePart::compose);
    snap.partHelmet = frame_part_take(FramePart::helmet);

    const auto takeSpan = [](CpuSpan& total, CpuSpan* below) {
        SpanSnap s;
        s.calls = total.calls.exchange(0);
        s.ticks = total.ticks.exchange(0);
        s.maxTicks = total.maxTicks.exchange(0);
        if (below) {
            s.hasBelow = true;
            s.belowTicks = below->ticks.exchange(0);
            below->calls = 0;
            below->maxTicks = 0;
        }
        return s;
    };
    snap.endFrame = takeSpan(cpu.endFrame, &cpu.endFrameBelow);
    snap.locate = takeSpan(cpu.locate, &cpu.locateBelow);
    snap.compose = takeSpan(cpu.compose, nullptr);

    snap.pacing = take_pacing();
    snap.load = take_load();
    GetLocalTime(&snap.captured);
    snap.profile = cpu_profile_last_report();
    // Timer collection touches the graphics context. Reset the gaze counters in this same window too.
    gpu_frame_timer_report();
    {
        std::lock_guard guard(gazeThread.mutex);
        if (gazeThread.lookups) snap.gazeMs = gazeThread.lookupMs / gazeThread.lookups;
    }
    const auto& intervals = snap.pacing.interval;
    const double mean = intervals.empty() ? 0
                                          : std::accumulate(intervals.begin(), intervals.end(), 0.0) /
                                                static_cast<double>(intervals.size());
    gaze_thread_report(mean * kCpuReportFrames / 1000);
    gaze_hold_report();

    snap.watch = gpuWatch;
    if (reports) take_clocks(reports->clocks, snap.watch);
    const uint64_t watchFrames = gpuWatch.frames;
    gpuWatch = GpuWatch{};
    gpuWatch.frames = watchFrames;

    snap.menuOpen = stintWindowStart == 0 || menu.visible || menu.hideAt >= stintWindowStart;
    stintWindowStart = qpc_now();
    stint_key_init();
    snap.stintGen = stintGeneration.load(std::memory_order_relaxed);
    snap.qvfrMode = experiment.views4 || experiment.ownQvfr;
    snap.layersBelowCopy = layersBelow;

    if (!reports) return;
    const FramegenTotals fgNow = framegen_totals();
    const auto& previous = reports->previousFramegen;
    const auto since = [](uint64_t now, uint64_t before) { return now >= before ? now - before : 0; };
    snap.windowGenerated =
        stint_generated(since(fgNow.coreSlots, previous.coreSlots), since(fgNow.pacedGame, previous.pacedGame),
                        since(fgNow.pacedShown, previous.pacedShown));
    reports->previousFramegen = fgNow;
    try {
        if (!reports->queue.submit(std::move(snap)))
            log_line("views4 report: worker queue full, dropping the newest 900-frame window");
    } catch (...) {
        log_line("views4 report: unable to queue the 900-frame window");
    }
}

// A game in src/games, by its exe: anywhere else the layer passes through.
bool is_game_process() { return games::current_game() != nullptr; }

}  // namespace simqvfr::layer
