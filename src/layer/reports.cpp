// What the layer measures and logs: CPU times, pacing (the timed hooks below), load, VRAM, and the session
// summary.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <optional>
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
#include "quad/session_graphics.h"
#include "quad/session_stint.h"
#include "xr.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace {

// The session record's stint (quad/session_stint.h), fed each report window: the window's frame intervals and slow
// frames (report_pacing keeps them before it resets), and when the window began (the menu open in it drops it).
SessionStint stint;
std::vector<float> stintIntervals;
uint64_t stintSlow = 0;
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
    uint64_t slowFrames = 0;
    XrDuration slowestNs = 0;
    uint64_t sessionSlowFrames = 0;
    uint64_t sessionFrames = 0;
};

double report_pacing_snap(PacingSnap& p) {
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
    stintIntervals = p.interval;
    stintSlow = p.slowFrames;
    summary.halfRatePercent = p.sessionFrames
                                  ? 100.0 * static_cast<double>(p.sessionSlowFrames) / static_cast<double>(p.sessionFrames)
                                  : 0;
    summary.fps = mean > 0 ? 1000 / mean : 0;
    summary.frameP50 = at(p.interval, 0.5);
    summary.frameP90 = at(p.interval, 0.9);
    summary.latePercent = 100.0 * static_cast<double>(periods[1] + periods[2] + periods[3]) /
                          static_cast<double>(p.interval.size());
    summary.periodMs = p.periodMs;
    return mean;
}

}  // namespace

double report_pacing() {
    PacingSnap snap;
    snap.interval.swap(pacing.interval);
    snap.wait.swap(pacing.wait);
    snap.periodMs = pacing.periodMs;
    snap.slowFrames = pacing.slowFrames;
    snap.slowestNs = pacing.slowestNs;
    snap.sessionSlowFrames = pacing.sessionSlowFrames;
    snap.sessionFrames = pacing.sessionFrames;
    pacing.slowFrames = 0;
    pacing.slowestNs = 0;
    return report_pacing_snap(snap);
}

// The load line, over the same 900 frames: the whole GPU's busy share (ACE's part) and so its time per frame
// (`frameMs`: the mean interval), ACE's busiest thread and the render thread's share of a core, all ACE's
// threads; and, with the overlay on, what it last showed.
void report_load(double frameMs) {
    int gpuSamples = 0, cpuSamples = 0;
    const GpuLoad gpu = gpu_load_window(gpuSamples);
    const CpuLoad threads = cpu_load_window(cpuSamples);
    summary.gpuBusy = gpu.valid ? gpu.busy : -1;
    summary.gpuMs = gpu.valid ? gpu.busy / 100 * frameMs : -1;
    summary.cpuMs = threads.valid && threads.renderPercent >= 0 ? threads.renderPercent / 100 * frameMs : -1;
    summary.cores = threads.valid ? threads.processPercent / 100 : -1;
    if (!gpu.valid && !threads.valid)
        return;
    char gpuText[192] = "GPU load unknown", cpuText[256] = "threads unknown", shown[256] = "";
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
    OsdSummary s{};
    if (osd_shown(s)) {
        static const char* const kBounds[] = {"unknown", "neither", "CPU", "GPU", "pacing"};
        std::snprintf(shown, sizeof(shown),
                      "; overlay: CPU %.1f ms (%.0f%% headroom%s), GPU %.1f ms%s (%.0f%% headroom), limited by %s",
                      s.cpuFrameMs, s.cpuHeadroom, s.cpuThreadOnPath ? "" : ", busiest thread off the frame's path",
                      s.gpuMs, s.gpuWhole ? " all work" : "", s.gpuHeadroom, kBounds[static_cast<int>(s.bound)]);
    }
    logf("views4 load: %s; %s%s (%d and %d samples)", gpuText, cpuText, shown, gpuSamples, cpuSamples);
    // Every busy thread, not only the busiest: a share of one core each (a thread near 100% limits the frame
    // however idle the other cores are), by ACE's own thread names where it set them.
    const std::vector<ThreadLoad> threadLoads = cpu_load_threads(8);
    summary.threads = threadLoads;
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
// report_gpu_watch; started at the first frame, stopped with the session (gpu_watch_stop).
struct ClockWatch {
    std::mutex mutex;
    std::condition_variable cv;
    std::thread thread;
    bool quit = false;
    unsigned samples = 0, loadSamples = 0, graphicsMin = 0, graphicsMax = 0;
    double graphicsSum = 0, memorySum = 0, loadSum = 0, readMs = 0;
    // A process ending without xrDestroySession: not joined under the loader lock, and never std::terminate.
    ~ClockWatch() {
        if (thread.joinable())
            thread.detach();
    }
} clockWatch;

void clock_watch_run() {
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
        clockWatch.cv.wait_for(lock, std::chrono::seconds(1), [] { return clockWatch.quit; });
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
    uint64_t stintGen = 0;
    bool qvfrMode = false;
    std::string layersBelowCopy;
    int vramRender[2] = {};
    int vramOutput[2] = {};
    bool hasQuadDevice = false;
    IDXGIAdapter3* adapter = nullptr;  // AddRef'd for the worker

    ReportSnap() = default;
    ~ReportSnap() {
        if (adapter)
            adapter->Release();
    }
    ReportSnap(const ReportSnap&) = delete;
    ReportSnap& operator=(const ReportSnap&) = delete;
    ReportSnap(ReportSnap&& o) noexcept
        : msPerTick(o.msPerTick),
          endFrameBelowForParts(o.endFrameBelowForParts),
          partMenu(o.partMenu),
          partOverlay(o.partOverlay),
          partKeyboard(o.partKeyboard),
          partControllers(o.partControllers),
          partGazeLock(o.partGazeLock),
          partActionSync(o.partActionSync),
          partActionRead(o.partActionRead),
          partOptimizer(o.partOptimizer),
          partGameEnd(o.partGameEnd),
          partQvfrEnd(o.partQvfrEnd),
          partDlssEnd(o.partDlssEnd),
          partMvrEnd(o.partMvrEnd),
          partSubmit(o.partSubmit),
          partAtlas(o.partAtlas),
          partChain(o.partChain),
          partCompose(o.partCompose),
          partHelmet(o.partHelmet),
          endFrame(o.endFrame),
          locate(o.locate),
          compose(o.compose),
          pacing(std::move(o.pacing)),
          watch(o.watch),
          menuOpen(o.menuOpen),
          stintGen(o.stintGen),
          qvfrMode(o.qvfrMode),
          layersBelowCopy(std::move(o.layersBelowCopy)),
          hasQuadDevice(o.hasQuadDevice),
          adapter(std::exchange(o.adapter, nullptr)) {
        vramRender[0] = o.vramRender[0];
        vramRender[1] = o.vramRender[1];
        vramOutput[0] = o.vramOutput[0];
        vramOutput[1] = o.vramOutput[1];
    }
    ReportSnap& operator=(ReportSnap&& o) noexcept {
        if (this == &o)
            return *this;
        if (adapter)
            adapter->Release();
        msPerTick = o.msPerTick;
        endFrameBelowForParts = o.endFrameBelowForParts;
        partMenu = o.partMenu;
        partOverlay = o.partOverlay;
        partKeyboard = o.partKeyboard;
        partControllers = o.partControllers;
        partGazeLock = o.partGazeLock;
        partActionSync = o.partActionSync;
        partActionRead = o.partActionRead;
        partOptimizer = o.partOptimizer;
        partGameEnd = o.partGameEnd;
        partQvfrEnd = o.partQvfrEnd;
        partDlssEnd = o.partDlssEnd;
        partMvrEnd = o.partMvrEnd;
        partSubmit = o.partSubmit;
        partAtlas = o.partAtlas;
        partChain = o.partChain;
        partCompose = o.partCompose;
        partHelmet = o.partHelmet;
        endFrame = o.endFrame;
        locate = o.locate;
        compose = o.compose;
        pacing = std::move(o.pacing);
        watch = o.watch;
        menuOpen = o.menuOpen;
        stintGen = o.stintGen;
        qvfrMode = o.qvfrMode;
        layersBelowCopy = std::move(o.layersBelowCopy);
        vramRender[0] = o.vramRender[0];
        vramRender[1] = o.vramRender[1];
        vramOutput[0] = o.vramOutput[0];
        vramOutput[1] = o.vramOutput[1];
        hasQuadDevice = o.hasQuadDevice;
        adapter = std::exchange(o.adapter, nullptr);
        return *this;
    }
};

// Offloads the 900-frame report (thread enumeration, DXGI VRAM query, formatting and logging) off the render thread
// so periodic reports do not cause a single-frame CPU hitch (#196).
struct ReportWorker {
    std::mutex mutex;
    std::condition_variable cv;
    std::thread thread;
    bool quit = false;
    std::optional<ReportSnap> pending;
    ~ReportWorker() {
        if (thread.joinable())
            thread.detach();
    }
} reportWorker;

void report_gpu_watch_snap(GpuWatch& w) {
    {  // the clocks' thread's sums since the last line
        std::lock_guard guard(clockWatch.mutex);
        ClockWatch& c = clockWatch;
        w.clockSamples = c.samples, w.graphicsSum = c.graphicsSum, w.memorySum = c.memorySum;
        w.graphicsMin = c.graphicsMin, w.graphicsMax = c.graphicsMax, w.loadSum = c.loadSum, w.loadSamples = c.loadSamples;
        w.clockMs = c.readMs;
        c.samples = c.loadSamples = c.graphicsMin = c.graphicsMax = 0;
        c.graphicsSum = c.memorySum = c.loadSum = c.readMs = 0;
    }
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

void report_vram_snap(const ReportSnap& snap) {
    if (snap.vramOutput[0] <= 0 || !snap.hasQuadDevice) {  // no census (D3D11 games): this process's use alone
        log_vram_with(snap.adapter, "the last 900 frames");
        return;
    }
    if (!snap.adapter)
        return;
    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    if (FAILED(snap.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
        return;
    const VramCensus c = vram_census(snap.vramRender[0], snap.vramRender[1], snap.vramOutput[0], snap.vramOutput[1]);
    constexpr double kMb = 1024.0 * 1024.0;
    logf("vram: %.0f MB used of %.0f MB; render targets %.0f MB that follow the %dx%d render and %dx%d output "
         "targets (%zu textures), %.0f MB other (%zu)",
         memory.CurrentUsage / kMb, memory.Budget / kMb, c.scaledBytes / kMb, snap.vramRender[0], snap.vramRender[1],
         snap.vramOutput[0], snap.vramOutput[1], c.scaledTextures, c.otherBytes / kMb, c.otherTextures);
    ini_write_later([used = memory.CurrentUsage / kMb, budget = memory.Budget / kMb, scaled = c.scaledBytes / kMb,
                     w = snap.vramOutput[0], h = snap.vramOutput[1]] {
        runtime_info(L"vram_used_mb", std::to_wstring(std::lround(used)));
        runtime_info(L"vram_budget_mb", std::to_wstring(std::lround(budget)));
        runtime_info(L"vram_scaled_mb", std::to_wstring(std::lround(scaled)));
        runtime_info(L"vram_target", std::to_wstring(w) + L"x" + std::to_wstring(h));
    });
}

void write_session_summary_snap(double layerMs, const ReportSnap& snap) {
    stint_key_init();
    stint.add(snap.stintGen, snap.menuOpen,
              {&stintIntervals, summary.periodMs, stintSlow, summary.cpuMs, summary.gpuMs, summary.gpuBusy, summary.cores});
    if (summary.fps <= 0 || !stint.known())
        return;  // nothing new for the record: the last stint's numbers stay
    const StintNumbers st = stint.numbers();
    SessionSummary s = summary;
    s.fps = st.fps;
    s.frameP50 = st.frameP50;
    s.frameP90 = st.frameP90;
    s.latePercent = st.latePercent;
    s.halfRatePercent = st.halfRatePercent;
    s.cpuMs = st.cpuMs;
    s.gpuMs = st.gpuMs;
    s.gpuBusy = st.gpuBusy;
    s.cores = st.cores;
    const wchar_t* limited = s.gpuBusy >= 95                                ? L"GPU"
                             : s.cpuMs >= 0 && s.cpuMs >= 0.9 * s.periodMs ? L"CPU (render thread)"
                             : s.halfRatePercent >= 1                      ? L"Pacing (the runtime ran the game at half rate)"
                             : s.latePercent > 5                           ? L"Pacing (frames late, neither saturated)"
                                                                           : L"Neither (headroom)";
    std::wstring threads;
    for (const ThreadLoad& t : s.threads) {
        if (t.percent < 5)
            break;
        wchar_t item[160];
        _snwprintf_s(item, _TRUNCATE, L"%ls%ls=%.0f", threads.empty() ? L"" : L"|",
                     t.name.empty() ? (L"thread " + std::to_wstring(t.id)).c_str() : t.name.c_str(), t.percent);
        threads += item;
    }
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t time[32];
    swprintf_s(time, L"%04u-%02u-%02u %02u:%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute);
    const std::wstring mode = snap.qvfrMode ? L"QVFR" : L"Off (the game's own two views)";
    double gazeMs = -1;
    {
        std::lock_guard guard(gazeThread.mutex);
        if (gazeThread.lookups)
            gazeMs = gazeThread.lookupMs / gazeThread.lookups;
    }
    wchar_t log[MAX_PATH] = {};
    GetEnvironmentVariableW(L"SIM_QVFR_LOG", log, MAX_PATH);
    const std::wstring profile = cpu_profile_last_report();
    const std::wstring layers(snap.layersBelowCopy.begin(), snap.layersBelowCopy.end());
    ini_write_later([s, st, limited = std::wstring(limited), threads, time = std::wstring(time), mode, gazeMs, layerMs,
                     log = std::wstring(log), profile, layers] {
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
        runtime_info(L"session_limited", limited);
        runtime_info(L"session_threads", threads);
        runtime_info(L"session_gaze_ms", number(gazeMs, 3));
        runtime_info(L"session_layer_ms", number(layerMs, 2));
        runtime_info(L"session_layers_below", layers);
        runtime_info(L"session_log", log);
        runtime_info(L"session_cpu_profile", profile);
    });
}

void run_report(ReportSnap&& snap) {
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
    const double frameMs = report_pacing_snap(snap.pacing);
    gpu_frame_timer_report();  // its own samples: it logs while the overlay collects too
    report_load(frameMs);
    report_vram_snap(snap);
    report_gpu_watch_snap(snap.watch);
    write_session_summary_snap(layerMs, snap);
    gaze_thread_report(frameMs * kCpuReportFrames / 1000);
    gaze_hold_report();
}

void report_worker_run() {
    std::unique_lock lock(reportWorker.mutex);
    for (;;) {
        reportWorker.cv.wait(lock, [] { return reportWorker.quit || reportWorker.pending.has_value(); });
        if (!reportWorker.pending.has_value()) {
            if (reportWorker.quit)
                break;
            continue;
        }
        ReportSnap snap = std::move(*reportWorker.pending);
        reportWorker.pending.reset();
        lock.unlock();
        run_report(std::move(snap));
        lock.lock();
    }
}

void report_worker_stop() {
    {
        std::lock_guard guard(reportWorker.mutex);
        reportWorker.quit = true;
        reportWorker.cv.notify_all();
    }
    if (reportWorker.thread.joinable())
        reportWorker.thread.join();
    std::lock_guard guard(reportWorker.mutex);
    reportWorker.pending.reset();
    reportWorker.quit = false;
}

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

void gpu_watch_stop() {
    report_worker_stop();
    {
        std::lock_guard guard(clockWatch.mutex);
        clockWatch.quit = true;
        clockWatch.cv.notify_all();
    }
    if (clockWatch.thread.joinable())
        clockWatch.thread.join();
    std::lock_guard guard(clockWatch.mutex);
    clockWatch.quit = false;
}

void gpu_watch_frame() {
    GpuWatch& w = gpuWatch;
    if (!clockWatch.thread.joinable()) {  // the clocks' own thread (not on the game's)
        std::lock_guard guard(clockWatch.mutex);
        clockWatch.quit = false;
        clockWatch.thread = std::thread(clock_watch_run);
    }
    if (++w.frames % 30 != 0)
        return;
    const int64_t s0 = qpc_now();
    if (IDXGIAdapter3* adapter = vram_adapter()) {
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, system{};
        if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) {
            adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &system);
            constexpr double kMb = 1024.0 * 1024.0;
            const double used = local.CurrentUsage / kMb, budget = local.Budget / kMb, sys = system.CurrentUsage / kMb;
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

    snap.pacing.interval.swap(pacing.interval);
    snap.pacing.wait.swap(pacing.wait);
    snap.pacing.periodMs = pacing.periodMs;
    snap.pacing.slowFrames = pacing.slowFrames;
    snap.pacing.slowestNs = pacing.slowestNs;
    snap.pacing.sessionSlowFrames = pacing.sessionSlowFrames;
    snap.pacing.sessionFrames = pacing.sessionFrames;
    pacing.slowFrames = 0;
    pacing.slowestNs = 0;

    snap.watch = gpuWatch;
    const uint64_t watchFrames = gpuWatch.frames;
    gpuWatch = GpuWatch{};
    gpuWatch.frames = watchFrames;

    snap.menuOpen = stintWindowStart == 0 || menu.visible || menu.hideAt >= stintWindowStart;
    stintWindowStart = qpc_now();
    snap.stintGen = stintGeneration.load(std::memory_order_relaxed);
    snap.qvfrMode = experiment.views4 || experiment.ownQvfr;
    snap.layersBelowCopy = layersBelow;

    game->qvfr_target_sizes(snap.vramRender, snap.vramOutput);
    snap.hasQuadDevice = quad.device != nullptr;
    if (IDXGIAdapter3* adapter = vram_adapter()) {
        adapter->AddRef();
        snap.adapter = adapter;
    }

    if (!reportWorker.thread.joinable()) {
        std::lock_guard guard(reportWorker.mutex);
        reportWorker.quit = false;
        reportWorker.thread = std::thread(report_worker_run);
    }
    {
        std::lock_guard guard(reportWorker.mutex);
        reportWorker.pending = std::move(snap);
    }
    reportWorker.cv.notify_one();
}

// A game in src/games, by its exe: anywhere else the layer passes through.
bool is_game_process() { return games::current_game() != nullptr; }

}  // namespace simqvfr::layer
