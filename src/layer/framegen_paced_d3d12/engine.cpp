// The D3D12 paced frame generator: the session on our queue, the game's frame calls answered in the runtime's place, the
// conditions and the log. See engine.h; state.h names the other parts.
//
// Ported from AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/frame_trace.h"

#include <dxgi1_4.h>

#include <cmath>
#include <cstdio>
#include <utility>

#include "engine/d3d12_multiview.h"
#include "engine/multiview/framegen_lease.h"
#include "layer/framegen_paced_d3d12/memory.h"
#include "layer/framegen_paced_d3d12/state.h"
#include "layer/state.h"
#include "probe/gpu_load.h"
#include "quad/menu_panel.h"
#include "quad/osd.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

State& g = *new State;
std::atomic<bool> abandoned{false};
std::atomic<uint64_t> shownTotal{0};
std::atomic<uint64_t> picturesTotal{0};
std::atomic<int64_t> warpGpuNs{0};
std::atomic<uint64_t> refreshRestarts{0};

namespace {

std::function<void()> endFrameHoldForTests;  // (between the frame's slots taken and its hand-over)

constexpr size_t kPendingMax = 8;
constexpr double kLogMs = 1000;             // the log's window: one line a second
constexpr int64_t kHoldNs = 2'000'000'000;  // xrBeginFrame for a free stand-in at most; then the game goes on
constexpr int kMismatchLogs = 5;
constexpr double kMemoryShare = 0.85;  // of the card's budget: the stand-ins only below it
constexpr DWORD kGameCopiesMs = 2000;  // the session's end: the game's queue done with our copies of the inputs
constexpr int64_t kUnseenGraceNs = 250'000'000;  // after the runtime asks for pictures again: the game's first frames
constexpr int64_t kEndLimitNs = 5'000'000'000;   // the session's end, all its waits together

std::mutex settingsMutex;
Settings now;
std::atomic<int> framesPerGameFrame{1};
std::atomic<uint64_t> gameTotal{0};
std::atomic<int64_t> refreshNs{0};
std::atomic<int> mismatchLogs{0};
std::atomic<unsigned> inputLogged{0};  // a bit for each picture::Input that was logged
std::atomic<uint64_t> releasedBusy{0};
std::atomic<double> testGpuMs{kGpuFromLoad};
std::atomic<bool> gpuLoadAsked{false};  // the GPU's load sampled for Automatic this session (probe/gpu_load.h)
std::atomic<Block> blockNow{Block::Off};
std::atomic<bool> copyAtLaunch{false};
std::atomic<int> beginHoldForTestsMs{0};
std::atomic<int> imageHoldForTestsMs{0};
// The waiting thread's cycles to time (QueryThreadCycleTime): 0 not yet, below 0 not plausible (its wall time then).
std::atomic<double> cyclesPerNs{0};

uint64_t thread_cycles() {
    ULONG64 c = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &c) ? c : 0;
}

// Once a process: a thread's cycles against QPC over a short spin of this thread (all its time on the CPU). Microsoft
// says the cycles aren't meant as time; they count at a constant rate on today's CPUs, so the rate is checked.
void calibrate_cycles() {
    double none = 0;
    if (cyclesPerNs.load() != 0) return;
    // The highest of three spins: one the scheduler took the CPU from counts too few cycles, which would overstate every
    // CPU time after it.
    double rate = 0;
    for (int i = 0; i < 3; ++i) {
        const uint64_t c0 = thread_cycles();
        const int64_t t0 = clock_ns();
        while (clock_ns() - t0 < 2'000'000) {
        }
        const uint64_t c1 = thread_cycles();
        const int64_t t1 = clock_ns();
        if (t1 > t0 && c1 > c0) rate = std::max(rate, (double)(c1 - c0) / (double)(t1 - t0));
    }
    const bool plausible = rate > 0.3 && rate < 8.0;  // (0.3 to 8 GHz)
    if (!cyclesPerNs.compare_exchange_strong(none, plausible ? rate : -1)) return;
    if (plausible)
        logf(
            "framegen paced d3d12: automatic: a waiting thread's CPU time from its cycle count (%.3f GHz, the highest "
            "of three 2 ms calibrations)",
            rate);
    else
        logf(
            "framegen paced d3d12: automatic: a thread's cycle count isn't plausible as time here (%.3f GHz, the "
            "highest of three 2 ms calibrations): a waiting thread's wall time counts as its work instead",
            rate);
}
constexpr double kShowEveryMs = 1000;  // a reason that comes and goes: at most a line a second
std::atomic<bool> runtimeKept{false};  // a runtime session kept at its end (the instance is kept with it)  // the picture's objects let go with the game's queue not past our copies

double now_ms() {
    return ms_of(clock_ns());
}

bool copy_layer(const XrCompositionLayerBaseHeader& from, Kept::Layer& to) {
    switch (from.type) {
        case XR_TYPE_COMPOSITION_LAYER_PROJECTION:
            to.projection = reinterpret_cast<const XrCompositionLayerProjection&>(from);
            to.views.assign(to.projection.views, to.projection.views + to.projection.viewCount);
            for (auto& v : to.views) v.next = nullptr;
            to.projection.views = to.views.data();
            return true;
        case XR_TYPE_COMPOSITION_LAYER_QUAD:
            to.quad = reinterpret_cast<const XrCompositionLayerQuad&>(from);
            return true;
        case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR:
            to.cylinder = reinterpret_cast<const XrCompositionLayerCylinderKHR&>(from);
            return true;
        case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR:
            to.equirect = reinterpret_cast<const XrCompositionLayerEquirect2KHR&>(from);
            return true;
        default:
            return false;
    }
}

void picture_broke(Session& s, const char* where) {
    if (!s.pictureBroken.exchange(true))
        logf(
            "framegen paced d3d12: ERROR: an exception in the picture (%s): its lock may be held; no generated "
            "pictures for this session, every frame shown as drawn",
            where);
}

void say(Block b, int changes) {
    char more[64] = "";
    if (changes > 1) std::snprintf(more, sizeof(more), " (after %d changes in a second)", changes);
    if (b == Block::NoVectors && copyAtLaunch)
        logf(
            "framegen paced d3d12: %s (framegen_mode was copy at launch: the mod makes no vectors until the game "
            "restarts)%s",
            block_text(b), more);
    else if (b == Block::NoImage || b == Block::NoVectors)
        logf("framegen paced d3d12: %s (the last frame: %s)%s", block_text(b), why_text(g.pictureWhy), more);
    else
        logf("framegen paced d3d12: %s%s", block_text(b), more);
}

// show()'s held line: the reason now, once its second has passed, if it isn't the one last logged. Under g.m.
void flush_reason() {
    const double at = now_ms();
    if (!g.showChanges || at - g.showLoggedMs < kShowEveryMs) return;
    if (g.shown != g.showLogged) {
        g.showLoggedMs = at;
        say(g.shown, g.showChanges);
        g.showLogged = g.shown;
    }
    g.showChanges = 0;
}

// A change of the reason, logged; one that comes back within a second waits for the next second (log_window).
void show(Block b) {
    if (b == g.shown) return;
    g.shown = b;
    const double at = now_ms();
    ++g.showChanges;
    if (at - g.showLoggedMs < kShowEveryMs) return;
    g.showLoggedMs = at;
    say(b, std::exchange(g.showChanges, 0));
    g.showLogged = b;
}

// The settings of Automatic, live.
void configure_automatic(const Settings& c) {
    if (g.belowPercent == c.belowPercent && g.headroomPercent == c.headroomPercent) return;
    g.belowPercent = c.belowPercent;
    g.headroomPercent = c.headroomPercent;
    g.automatic.belowShare = c.belowPercent / 100.0;
    g.automatic.headroomShare = c.headroomPercent / 100.0;
    g.automatic.settings_changed();
}

// Before a frame of the game. Under g.m.
void settle() {
    if (g.windowMs == 0) g.windowMs = now_ms();
    const Settings set = settings();
    configure_automatic(set);
    Guards c;
    c.wanted = set.on;
    c.failed = abandoned;
    c.memory = g.memory;
    c.started = g.realTime != 0;
    c.warps = picture_settings().warps;
    const bool hold = g.faults.ownRateNever;  // (the planted defect: 2x whatever the picture's inputs)
    c.broken = g.pictureBroken && !hold;
    c.image = hold || g.pictureReady || g.pictureMissing != Input::NoImage;
    c.vectors = hold || g.pictureReady;
    c.fullRate = set.automatic && g.automatic.now() == Automatic::Mode::Full;
    const Block b = decide(c);
    blockNow = b;
    show(b);
    g.armed = b == Block::None;
    g.windowOn |= g.armed;
    framesPerGameFrame = g.armed ? 2 : 1;
    log_window();
}

// The frame's swapchains. Under g.m. A layer on a swapchain that was never released (or not ours) is left out, the
// others shown. False: one was left out.
bool take_uses(Session& s, Frame& f) {
    std::vector<XrSwapchain> missing;
    f.kept.each_chain([&](XrSwapchain h) {
        const ChainPtr c = s.of(h);
        if (!c || !c->shared || c->released < 0) missing.push_back(h);
    });
    if (!missing.empty()) {
        if (g.faults.blankOnMissing) {  // the planted defect: the whole frame blank
            f.kept.layers.clear();
            f.kept.relink();
            return false;
        }
        f.kept.drop_layers(
            [&](XrSwapchain h) { return std::find(missing.begin(), missing.end(), h) != missing.end(); });
    }
    f.kept.each_chain([&](XrSwapchain h) {
        const ChainPtr c = s.of(h);
        if (std::none_of(f.uses.begin(), f.uses.end(), [&](const Frame::Use& u) { return u.chain == c; }))
            f.uses.push_back({c, c->released, c->images[c->released].content});
    });
    return missing.empty();
}

// What the session's stand-ins will take, from what the layer knows now (memory.h).
SessionShape shape_now() {
    SessionShape s;
    s.nativeW = quad.nativeW;
    s.nativeH = quad.nativeH;
    s.maxW = quad.maxW;
    s.maxH = quad.maxH;
    s.outputDensityMax = experiment.outputDensityMax.load(std::memory_order_relaxed);
    s.focusFraction = experiment.focusFraction;
    s.focusY = experiment.focus_y();
    const Views4Layout& l = experiment.views4Layout;
    s.outer = l.outer;
    s.focus = l.focus;
    s.focusHeight = l.focusHeight;
    s.cropWidth = l.cropWidth;
    s.cropHeight = l.cropHeight;
    s.fixedOutput = experiment.fixedOutput;
    s.focusLayer = experiment.focusLayer;
    s.composed = experiment.views4Compose || experiment.replayCompose;
    s.panelW = kPanelWidth;
    s.panelH = kPanelHeight;
    s.osdW = kOsdImageWidth;
    s.osdH = kOsdHeight;
    s.images = kImages;
    s.warps = picture_settings().warps;
    return s;
}

// A frame of the game for Automatic (layer/framegen_paced/automatic.h), as the D3D11 engine feeds it: its interval
// (xrEndFrame to xrEndFrame), its CPU need (that interval less the time it was held to its pace) and its GPU time.
// `busy` the GPU's load now (percent, every process, its busiest engine; -1 not read): times the interval, less our
// warp's own GPU time at 2x (it goes at the full rate), as the core engine takes it. Never 0 for a time not known: the
// whole interval then, so 2x stays. Under g.m.
void feed_automatic(Session& s, int64_t at, double busy) {
    const int64_t last = std::exchange(g.lastEndNs, at), held = std::exchange(g.heldNs, 0);
    const Settings c = settings();
    if (!c.automatic || g.faults.ignoreAutomatic || !g.pictureReady || !last || !picture_settings().warps) return;
    const int64_t period = s.pace.period(), interval = at - last;
    const double testMs = testGpuMs;
    int64_t gpu = 0;
    const char* source = "the tests' own";
    if (g.faults.gpuIgnored) {  // (the planted defect)
        gpu = 1'000'000;
    } else if (testMs >= 0) {
        gpu = (int64_t)(testMs * 1e6);
    } else if (testMs == kGpuFromLoad && busy >= 0) {
        gpu = (int64_t)(busy / 100.0 * (double)interval) - (g.armed ? warpGpuNs.load() : 0);
        source = "the GPU's load (every process, its busiest engine) over the frame's interval, less our warp's own";
    }
    const bool unknown = gpu <= 0;
    if (unknown) {
        if (!std::exchange(g.gpuUnknownLogged, true))
            logf(
                "framegen paced d3d12: automatic: the game's GPU time not known (%s): counted as its whole interval, "
                "so 2x stays until it is",
                testMs == kGpuFromLoad ? "the GPU's load not read" : "not given");
        gpu = g.faults.zeroGpuUnknown ? 0 : interval;
    } else if (!std::exchange(g.gpuSourceLogged, true)) {
        logf("framegen paced d3d12: automatic: the game's GPU time from %s (%.2f ms now)", source, ms_of(gpu));
    }
    FrameCalls calls;
    calls.intervalNs = interval;
    calls.split = g.needWaitThread && g.needWaitThread != GetCurrentThreadId();
    calls.heldNs = held;
    calls.waitWorkNs = g.waitWorkNs;
    calls.waitCpuNs = g.waitCpuNs;
    calls.waitHoldNs = g.waitHoldNs;
    if (g.faults.noWaitCpu) calls.waitCpuNs = calls.waitWorkNs = -1;  // (the planted defect: no floor by its CPU)
    calls.renderNs = g.needBeginThread == GetCurrentThreadId() && g.beginCallNs > last ? at - g.beginCallNs : -1;
    calls.renderHeldNs = g.renderHeldNs;
    const int64_t cpuNs = g.faults.summedHolds ? std::max<int64_t>(0, interval - held)
                          : g.faults.wallWaitWork && calls.split
                              ? std::max<int64_t>({0, calls.waitWorkNs, render_own(calls)})  // (the rule before)
                              : cpu_need(calls);
    // (a stall, a load or the gap before a session's first frames, is no frame for Automatic: nor for the need's line)
    const bool stall = (double)interval > Automatic::kStallPeriods * (double)period;
    if (calls.split && !stall) {
        ++g.need.split;
        if (calls.waitCpuNs >= 0) g.need.waitCpuSum += calls.waitCpuNs, ++g.need.waitCpus;
        g.need.renderOwnSum += std::max<int64_t>(0, render_own(calls));
        g.need.waitHoldSum += std::max<int64_t>(0, calls.waitHoldNs);
        g.need.renderHeldSum += calls.renderHeldNs;
        if (g.gapNs >= 0) g.need.gapSum += g.gapNs, ++g.need.gaps;
        if (!std::exchange(g.splitLogged, true))
            logf(
                "framegen paced d3d12: automatic: split threads (the game waits on %lu, ends on %lu): its need the "
                "largest of the waiting thread's CPU time, the rendering thread's own time and the interval less the "
                "larger of the two threads' holds",
                (unsigned long)g.needWaitThread, (unsigned long)GetCurrentThreadId());
    }
    if (!stall) g.need.add(cpuNs, gpu, unknown);
    const Automatic::Switch sw = g.automatic.frame(at, period, interval, cpuNs, gpu);
    if (!sw.happened) return;
    if (sw.to == Automatic::Mode::Full)
        logf(
            "framegen paced d3d12: automatic: to the full rate: the game needs %.2f ms on the CPU and %.2f ms on the "
            "GPU (90%% of its frames), under %.2f ms",
            sw.cpuMs, sw.gpuMs, ms_of(g.automatic.return_need_ns()));
    else
        logf("framegen paced d3d12: automatic: to 2x: the game held %.0f%% of the refresh, under %d%%",
             100 * sw.delivered, g.belowPercent);
}

}  // namespace

std::atomic<double> testBudgetMb{0}, testUsedMb{0};

void set_memory_for_tests(double budgetMb, double usedMb) {
    testBudgetMb = budgetMb;
    testUsedMb = usedMb;
}

bool card_memory(ID3D12Device* device, double& usedMb, double& budgetMb) {
    if (testBudgetMb > 0) {
        budgetMb = testBudgetMb;
        usedMb = testUsedMb + (g.s ? (double)g.s->memoryBytes / 1e6 : 0);
        return true;
    }
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter3> adapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))))
        return false;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || !info.Budget) return false;
    usedMb = (double)info.CurrentUsage / 1e6;
    budgetMb = (double)info.Budget / 1e6;
    return true;
}

namespace {}  // namespace

Settings settings() {
    std::lock_guard lock(settingsMutex);
    return now;
}

void set_settings(const Settings& to) {
    std::lock_guard lock(settingsMutex);
    now = to;
}

void set_faults(const Faults& f) {
    std::lock_guard lock(g.m);
    g.faults = f;
}

Faults faults() {
    std::lock_guard lock(g.m);
    return g.faults;
}

void forget_abandoned_for_tests() {
    abandoned = false;
}

void set_game_gpu_for_tests(double ms) {
    testGpuMs = ms;
}

void set_end_frame_hold_for_tests(std::function<void()> hold) {
    endFrameHoldForTests = std::move(hold);
}

uint64_t refresh_restarts_for_tests() {
    return refreshRestarts;
}

// As the D3D11 engine's (layer/framegen_paced/engine.cpp): copies asked for (framegen_paced_picture=copy, or
// framegen_mode=copy) stay at 2x; generated pictures go back to the game's own rate while they can't be made.
Block decide(const Guards& c) {
    if (!c.wanted) return Block::Off;
    if (c.failed) return Block::Failed;
    if (c.warps && c.broken) return Block::Broken;
    if (!c.memory) return Block::NoMemory;
    if (!c.started) return Block::Starting;
    if (!c.warps) return Block::None;
    if (!c.image) return Block::NoImage;
    if (!c.vectors) return Block::NoVectors;
    return c.fullRate ? Block::FullRate : Block::None;
}

const char* block_text(Block b) {
    switch (b) {
        case Block::None:
            return "on: the game at half the refresh, each of its frames shown twice";
        case Block::Off:
            return "off ([experiment] framegen=0): the game's frames are shown as they are";
        case Block::Starting:
            return "waiting for the session's first frame";
        case Block::Failed:
            return "off until the game restarts: the runtime did not give a frame call back";
        case Block::NoMemory:
            return "off: not enough graphics memory for frame generation; the game at its own rate";
        case Block::Broken:
            return "off until the game restarts: the generated pictures could not be made; the game at its own rate";
        case Block::NoImage:
            return "waiting for composed eyes (a menu, loading); the game at its own rate";
        case Block::NoVectors:
            return "waiting for the mod's motion vectors; the game at its own rate";
        case Block::FullRate:
            return "automatic: the game holds the refresh, nothing is generated";
    }
    return "off";
}

void set_api(const Api& api) {
    std::lock_guard lock(g.m);
    const PFN_xrGetDisplayRefreshRateFB rate = g.api.displayRate;
    g.api = api;
    if (!g.api.displayRate) g.api.displayRate = rate;
}

void set_display_rate(PFN_xrGetDisplayRefreshRateFB get) {
    {
        std::lock_guard lock(g.m);
        g.api.displayRate = get;
    }
    logf("framegen paced d3d12: the display's rate %s",
         get ? "from the runtime (XR_FB_display_refresh_rate, enabled by the game): a refresh change to a whole "
               "multiple of the period is taken once the runtime says so"
             : "not known (the game didn't enable XR_FB_display_refresh_rate): a refresh change to a whole multiple "
               "of the period (2x, 3x) is not taken");
}

void reason_for_tests(Block b) {
    std::lock_guard lock(g.m);
    if (b == g.shown) {
        flush_reason();
        return;
    }
    show(b);
}

void set_begin_hold_for_tests(int ms) {
    beginHoldForTestsMs = ms;
}

void set_image_hold_for_tests(int ms) {
    imageHoldForTestsMs = ms;
}

int image_hold_for_tests() {
    return imageHoldForTestsMs;
}

// A hold of ours in xrWaitSwapchainImage (chains.cpp). Under g.m.
void image_held(int64_t ns) {
    if (g.faults.imageHoldUncounted) return;  // (the planted defect)
    g.heldNs += ns;
    if (GetCurrentThreadId() == g.needBeginThread) g.renderHeldNs += ns;
}

void set_copy_at_launch(bool on) {
    copyAtLaunch = on;
}

SessionPtr own(XrSession session) {
    std::lock_guard lock(g.m);
    return g.s && g.s->h == session ? g.s : nullptr;
}
SessionPtr own() {
    std::lock_guard lock(g.m);
    return g.s;
}

void log_window(bool always) {
    flush_reason();
    const double at = now_ms();
    const double sec = (at - g.windowMs) / 1000.0;
    if (sec * 1000 < kLogMs && !always) return;
    g.windowMs = at;
    const bool on = std::exchange(g.windowOn, false);
    const Stats s = std::exchange(g.stats, Stats{});
    if (!s.refreshes && !s.game) return;
    {  // (the frame trace's CSV row: framegen_paced_d3d12_frame_trace)
        trace::EngineSecond e;
        e.seconds = sec;
        e.gameFps = sec > 0 ? (double)s.game / sec : 0;
        e.fresh = s.fresh;
        e.again = s.again;
        e.heldPaceMs = s.interval.average();
        e.heldBeginMs = s.held.average();
        e.twoX = on;
        const Block b = block_now();
        e.framegen = !settings().on                                                     ? "off"
                     : b == Block::Failed || b == Block::NoMemory || b == Block::Broken ? "off for the session"
                                                                                        : "on";
        const PictureSettings p = picture_settings();
        e.mode = !p.warps ? "copy" : p.interpolate ? "interpolate" : "extrapolate";
        trace::engine_second(e);
    }
    using U = unsigned long long;
    logf(
        "framegen paced d3d12: %s, %.1f s: game %llu frames (%.1f/s), refreshes %llu: new %llu, again %llu, empty "
        "%llu, "
        "headset off %llu, lost %llu, gaps %llu; late %llu, never shown %llu, records not matching %llu",
        on ? "each frame twice" : "the game's own rate", sec, (U)s.game, (double)s.game / sec, (U)s.refreshes,
        (U)s.fresh, (U)s.again, (U)s.empty, (U)s.unseenRefreshes, (U)s.lost, (U)s.gaps, (U)s.late, (U)s.unseen,
        (U)s.mismatched);
    logf(
        "framegen paced d3d12: the game: held to its pace %.2f / %.2f ms, held in begin %.2f / %.2f, longest image "
        "wait "
        "%.2f ms; the presenter: pick wait %.2f / %.2f, copy CPU %.2f / %.2f, GPU %.2f / %.2f, our queue submit to "
        "start "
        "%.2f / %.2f ms, xrBeginFrame %.2f / %.2f, xrEndFrame %.2f / %.2f (average / longest); refused %llu, discarded "
        "%llu, copies failed %llu, stand-ins drawn again before their copy %llu, layers held for an image not ready %llu, stand-ins handed out "
        "past the wait's limit %llu; game queue waits %llu",
        s.interval.average(), ms_of(s.interval.max), s.held.average(), ms_of(s.held.max), ms_of(s.imageWait.max),
        s.pickWait.average(), ms_of(s.pickWait.max), s.copyCpu.average(), ms_of(s.copyCpu.max), s.copyGpu.average(),
        ms_of(s.copyGpu.max), s.queueDelay.average(), ms_of(s.queueDelay.max), s.begin.average(), ms_of(s.begin.max),
        s.end.average(), ms_of(s.end.max), (U)s.endErrors, (U)s.discarded, (U)s.copyFailed, (U)s.wentBack,
        (U)s.heldBack, (U)s.handedOut, (U)s.gameWaits);
    const Automatic::Time t = g.automatic.take_time();
    const Need need = std::exchange(g.need, Need{});
    if (settings().automatic && t.twoXSeconds + t.fullSeconds > 0)
        logf(
            "framegen paced d3d12: automatic: %.1f s at 2x, %.1f s at the full rate, %d changes; the game's need, %u "
            "frames: CPU %.2f / %.2f ms, GPU %.2f / %.2f ms (average / longest; not known in %u, counted as the "
            "interval), the full rate under %.2f ms; split threads %u (averages: the waiting thread's CPU %.2f (not "
            "known in %u), the "
            "rendering thread's own %.2f, held waiting %.2f / rendering %.2f, from our xrBeginFrame's release to the "
            "next xrWaitFrame %.2f ms)",
            t.twoXSeconds, t.fullSeconds, t.switches, need.frames, need.frames ? ms_of(need.cpuSum) / need.frames : 0.0,
            ms_of(need.cpuMax), need.frames ? ms_of(need.gpuSum) / need.frames : 0.0, ms_of(need.gpuMax), need.unknown,
            ms_of(g.automatic.return_need_ns()), need.split,
            need.waitCpus ? ms_of(need.waitCpuSum) / need.waitCpus : 0.0, need.split - need.waitCpus,
            need.split ? ms_of(need.renderOwnSum) / need.split : 0.0,
            need.split ? ms_of(need.waitHoldSum) / need.split : 0.0,
            need.split ? ms_of(need.renderHeldSum) / need.split : 0.0,
            need.gaps ? ms_of(need.gapSum) / need.gaps : 0.0);
    if (s.moved || s.tooLate || s.warpNotReady || s.eyesNotDrawn || s.noInputs || s.pastLimit)
        logf(
            "framegen paced d3d12: pictures: moved on %llu (back %llu); the picture before kept, or the frame shown as "
            "drawn: too late in the refresh %llu, the warp not ready %llu, eyes not drawn %llu, frames without their "
            "inputs %llu, too far past their slot %llu",
            (U)s.moved, (U)s.movedBack, (U)s.tooLate, (U)s.warpNotReady, (U)s.eyesNotDrawn, (U)s.noInputs,
            (U)s.pastLimit);
    if (g.s)
        logf("framegen paced d3d12: threads: waits on %lu, begins and ends on %lu, images on %lu; lead %d slots",
             g.s->waitThread, g.s->beginThread, g.s->imageThread, g.s->pace.lead());
}

// ---------------------------------------------------------------- the session

bool create_session(XrInstance instance, XrSystemId system, const XrSessionCreateInfo* info, XrSession* session,
                    const char*& why) {
    session_gone();
    const XrGraphicsBindingD3D12KHR* binding = nullptr;
    if (info && info->next &&
        static_cast<const XrBaseInStructure*>(info->next)->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR)
        binding = static_cast<const XrGraphicsBindingD3D12KHR*>(info->next);
    why = !binding || !binding->device || !binding->queue ? "the game is not Direct3D 12"
          : !g.api.complete()                             ? "the runtime lacks a function it needs"
          : abandoned                                     ? block_text(Block::Failed)
                                                          : nullptr;
    if (why) return false;
    if (binding->queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        why = "the game's queue in the binding is not a DIRECT one";
        return false;
    }
    // The memory check (design section 6): the stand-ins of every swapchain the session will have, against 85% of the
    // card's budget less what is used. Refused: today's engine, and no frame generation (hooks.cpp).
    const std::vector<ChainPlan> plan = plan_session(shape_now());
    const double plannedMb = (double)plan_bytes(plan) / 1e6;
    double usedMb = 0, budgetMb = 0;
    if (card_memory(binding->device, usedMb, budgetMb)) {
        const double freeMb = kMemoryShare * budgetMb - usedMb;
        const bool fits = plannedMb <= freeMb;
        logf(
            "framegen paced d3d12: memory at the start: %s; 4 bytes a texel (a guess: the formats come later); the "
            "game's "
            "other swapchains not known (a guess: none); "
            "%.0f MB planned, %.0f MB free (%.0f%% of the budget %.0f MB less %.0f used): %s",
            plan_text(plan).c_str(), plannedMb, freeMb, 100 * kMemoryShare, budgetMb, usedMb,
            fits ? "fits" : "not enough");
        if (!fits) {
            why = "not enough graphics memory";
            return false;
        }
    } else {
        logf("framegen paced d3d12: memory at the start: %s; %.0f MB planned; the driver gives no budget",
             plan_text(plan).c_str(), plannedMb);
    }
    (void)system;
    calibrate_cycles();
    const auto s = std::make_shared<Session>();
    s->device = binding->device;
    s->gameQueue = binding->queue;
    s->plannedBytes = plan_bytes(plan);
    if (!s->ours.open(binding->device, why) || !s->gameFence.open(binding->device)) {
        if (!why) why = "the game queue's fence could not be made";
        return false;
    }
    XrGraphicsBindingD3D12KHR ours = *binding;
    ours.queue = s->ours.get();
    XrSessionCreateInfo ci = *info;
    ci.next = &ours;
    XrResult r = XR_SUCCESS;
    {
        const mv12::OwnScope own;  // (the runtime's own objects on the game's device: never the game's)
        r = g.api.createSession(instance, &ci, session);
    }
    if (XR_FAILED(r)) {
        logf("framegen paced d3d12: the runtime refused our own queue in the session binding (%d)", (int)r);
        why = "the runtime refused our own queue in the session binding";
        return false;
    }
    s->h = *session;
    logf("framegen paced d3d12: session on our own queue (DIRECT, high priority) on the game's device");
    trace::start(binding->device, binding->queue, s->ours.get());  // (only for a session the runtime took)
    mv12::set_framegen_takes_live_eyes(true);  // live eyes: the core's input rings of a new size made on threads of theirs
    std::lock_guard lock(g.m);
    g.s = s;
    g.memory = true;
    return true;
}

bool owns(XrSession session) {
    return own(session) != nullptr;
}

void session_begun(XrSession session) {
    std::vector<FramePtr> retired;  // destroyed after the lock
    std::lock_guard lock(g.m);
    const SessionPtr s = g.s;
    if (!s || s->h != session || s->thread.joinable()) return;
    if (s->ours.failed() || s->lost) {
        s->lost = true;
        return;
    }
    // A presenter left behind in the runtime (stop) may still be inside its xrWaitFrame, xrBeginFrame or xrEndFrame: a
    // second one would call the runtime out of order. The session ends instead, cleanly.
    if (s->abandoned && !g.faults.restartAbandoned) {
        s->lost = true;
        logf(
            "framegen paced d3d12: the session begun again, but its presenter never came back from the runtime: no "
            "second one; its frame calls answer XR_ERROR_SESSION_LOST");
        return;
    }
    if (!s->withheld.empty()) s->retire_withheld(s->gameFence.done(), retired);
    s->quit = false;
    ++s->generation;
    s->running = true;
    s->error = XR_SUCCESS;
    s->waited.clear();
    s->inOpen = false;
    if (!g.faults.noEndReset) {  // begun again (the headset off and on): a later end gets its whole limit again
        s->endUntilNs = 0;
        s->endKeep = false;
    }
    s->thread = std::thread(present, s);
}

void session_ending(XrSession session) {
    trace::session_ended();
    stop(own(session), "xrEndSession");
    framesPerGameFrame = 1;
}

DWORD end_left(Session& s, DWORD oldMs) {
    {
        std::lock_guard lock(g.m);
        if (g.faults.oldEndWaits) return oldMs;
    }
    const int64_t at = clock_ns();
    int64_t none = 0;
    s.endUntilNs.compare_exchange_strong(none, at + kEndLimitNs);
    return (DWORD)std::min<int64_t>(oldMs, std::max<int64_t>(0, (s.endUntilNs.load() - at) / 1'000'000));
}

bool session_gone() {
    const SessionPtr s = own();
    if (!s) return false;
    // The end's time from its first wait (xrEndSession's stop), else from here.
    const int64_t until = s->endUntilNs.load();
    const int64_t endFrom = until ? until - kEndLimitNs : clock_ns();
    mv12::set_framegen_takes_live_eyes(false);  // (also stops the core's ring makers)
    stop(s, "the end of the session");
    bool alone;
    {
        std::lock_guard lock(g.m);
        alone = !s->abandoned && !s->ending;
        if (s->ending) s->endKeep = true;
    }
    bool idle = true;
    if (alone) {
        idle = s->ours.close_within(end_left(*s, 2000));
        bury(*s, g.api, true, true);
    }
    {
        std::lock_guard lock(g.m);
        log_window(true);
        g.s = nullptr;
        if (alone) g.released = s;
        g.armed = false;
        g.realTime = 0;
        g.pictureReady = g.pictureBroken = false;
        g.pictureMissing = Input::NoImage;
        g.pictureWhy = Why::NoComposedEyes;
        g.lastEndNs = g.heldNs = 0;
        g.needWaitThread = g.needBeginThread = 0;
        g.waitReturnNs = g.beginCallNs = g.renderHeldNs = g.beginReturnNs = 0;
        g.waitReturnCycles = 0;
        g.waitWorkNs = g.waitCpuNs = g.waitHoldNs = g.gapNs = -1;
        g.splitLogged = false;
        g.automatic = Automatic{};  // a new session starts at 2x, without the last one's wait before the full rate
        g.belowPercent = g.headroomPercent = 0;
        g.gpuUnknownLogged = g.gpuSourceLogged = false;
        g.unconfirmedLogged = false;
        gpuLoadAsked = false;
        warpGpuNs = 0;
        framesPerGameFrame = 1;
    }
    // The picture's objects (an abandoned presenter may still use them: they stay). The game's queue may still have our
    // copies of the inputs: their allocators go once it is past them.
    bool early = false;
    {
        std::lock_guard lock(g.m);
        early = g.faults.releaseEarly;
    }
    // The warp maker (it holds the session while it runs), within what is left.
    const auto maker_done = [&] { return s->warpBuilt.load() != 1 && !s->sizesMaking.load(); };
    bool maker = maker_done();
    bool forever = false;
    {
        std::lock_guard lock(g.m);
        forever = g.faults.makerWaitForever;
    }
    while (forever && !maker) {  // (the planted defect: the join without a limit it replaces)
        Sleep(10);
        maker = maker_done();
    }
    for (const int64_t makerUntil = clock_ns() + (int64_t)end_left(*s, 3000) * 1'000'000;
         !maker && clock_ns() < makerUntil;) {
        Sleep(10);
        maker = maker_done();
    }
    if (alone) {
        // The planted defect is counted where it would free the objects, then waits all the same: freeing objects the
        // GPU still uses would take the test's device with it.
        if (early && s->gameFence.done() < s->gameFence.last()) ++releasedBusy;
        const bool copied = s->gameFence.wait(s->gameFence.last(), end_left(*s, (DWORD)kGameCopiesMs));
        // Implicit xrDestroySession can still own live swapchains. Keep the actual images and frames,
        // not just the session shell, until both queues have retired. Drop picture leases outside g.m.
        std::deque<FramePtr> gone;
        std::vector<ChainPtr> chains;
        bool retired;
        {
            std::lock_guard lock(g.m);
            retired = s->retire_frames(idle, copied, gone, chains);
        }
        if (retired) {
            gone.clear();
            if (!s->pictureBroken) mv12::framegen_leases_end();
        }
        if (!retired || !maker) {
            s->endKeep = true;
            logf(
                "framegen paced d3d12: the session's end: still in use after %.0f ms (our queue idle %d, the game's "
                "queue past our copies %d, the warp maker done %d, swapchains kept %d): its objects are kept with it, "
                "not freed",
                ms_of(clock_ns() - endFrom), (int)idle, (int)copied, (int)maker, (int)!s->goneChains.empty());
        } else if (s->pictureBroken)
            log_line("framegen paced d3d12: picture: its objects are kept at the session's end (its lock may be held)");
        else if (!protect("picture release", [&] {
                     if (s->gameFence.done() < s->gameFence.last()) ++releasedBusy;
                     release_picture(s->picture);
                 }))
            picture_broke(*s, "the session's end");
    }
    if (s->endKeep) new SessionPtr(s);  // left with what still uses it
    logf("framegen paced d3d12: the session's end took %.0f ms (its waits together at most %.0f ms from the first)",
         ms_of(clock_ns() - endFrom), ms_of(kEndLimitNs));
    const bool keep = !alone || (s->endKeep && (!idle || !s->goneChains.empty() || !s->chains.empty()));
    if (keep) runtimeKept = true;
    return keep;
}

bool runtime_session_kept() {
    {
        std::lock_guard lock(g.m);
        if (g.faults.forgetKept) return false;
    }
    return runtimeKept;
}

bool our_queue_for_tests(uint64_t& done, uint64_t& sent) {
    const SessionPtr s = own();
    if (!s) return false;
    done = s->ours.done();
    sent = s->ours.sent();
    return true;
}

uint64_t released_while_busy_for_tests() {
    return releasedBusy;
}

bool picture_lock_held_for_tests() {
    const SessionPtr s = own();
    if (!s) return false;
    if (!s->picture.m.try_lock()) return true;
    s->picture.m.unlock();
    return false;
}

bool picture_broken_for_tests() {
    const SessionPtr s = own();
    return s && s->pictureBroken;
}

void session_released() {
    trace::stop();  // (also where the session ended without xrEndSession)
    std::lock_guard lock(g.m);
    g.released = nullptr;
}

// ---------------------------------------------------------------- the game's frame calls

XrResult wait_frame(XrSession session, XrFrameState* state) {
    trace::wait_call();
    const SessionPtr s = own(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (s->lost) return XR_ERROR_SESSION_LOST;
    if (!state) return XR_ERROR_VALIDATION_FAILURE;
    const int64_t callNs = clock_ns();
    const uint64_t callCycles = thread_cycles();
    std::unique_lock lock(g.m);
    settle();
    s->waitThread = GetCurrentThreadId();
    // The waiting thread's own work since its last wait returned, its CPU time and its wall time (a new waiting thread:
    // not known yet); from our xrBeginFrame's last release on the rendering thread to this call.
    const bool same = g.needWaitThread == s->waitThread && g.waitReturnNs;
    const double perNs = cyclesPerNs.load();
    g.waitWorkNs = same ? callNs - g.waitReturnNs : -1;
    g.waitCpuNs = same && perNs > 0 && g.waitReturnCycles && callCycles >= g.waitReturnCycles
                      ? (int64_t)((double)(callCycles - g.waitReturnCycles) / perNs)
                      : -1;
    g.gapNs = g.beginReturnNs && g.beginReturnNs > g.waitReturnNs ? callNs - g.beginReturnNs : -1;
    const int every = g.armed ? 2 : 1;
    int hold = every;
    if (const bool between = picture_settings().interpolate; between != std::exchange(s->lastInterpolate, between))
        if (g.faults.switchHoldsGame) hold = 3 * every;  // (the planted defect)
    const int64_t from = clock_ns();
    const auto generation = s->generation;
    s->changed.wait(lock, [&] {
        return s->stopping() || generation != s->generation || XR_FAILED(s->error) || !s->running ||
               s->pace.ready(hold);
    });
    if (s->lost || g.s != s) return XR_ERROR_SESSION_LOST;
    if (s->quit || generation != s->generation) return XR_ERROR_SESSION_NOT_RUNNING;
    if (XR_FAILED(s->error)) return s->error;
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    Session::Started f;
    // Picture Perfect: each frame due a slot later, the slot before it showing it moved back half a step.
    f.at = s->pace.start(every, g.armed && picture_settings().interpolate);
    s->lastDue = f.at.due;
    g.heldNs += clock_ns() - from;
    g.waitReturnNs = clock_ns();
    g.waitHoldNs = g.waitReturnNs - callNs;  // (the lock's wait in it too: ours)
    g.waitReturnCycles = thread_cycles();
    g.needWaitThread = s->waitThread;
    f.shouldRender = s->shouldRender;
    f.startNs = clock_ns();
    f.beforeNs = std::exchange(s->lastStartNs, f.startNs);
    if (g.faults.sharedRecord) {
        s->in = f;  // the planted defect: a wait ahead of the game's xrEndFrame overwrites its frame's record
    } else {
        s->waited.push_back(f);
        if (s->waited.size() > kPendingMax) s->waited.pop_front();
    }
    g.stats.interval.add(clock_ns() - from);
    refreshNs = s->pace.period();
    state->predictedDisplayTime = f.at.time;
    state->predictedDisplayPeriod = s->pace.period();
    state->shouldRender = f.shouldRender ? XR_TRUE : XR_FALSE;
    trace::wait_return();
    return XR_SUCCESS;
}

XrResult begin_frame(XrSession session) {
    const SessionPtr s = own(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (s->lost) return XR_ERROR_SESSION_LOST;
    trace::begin_call();
    struct Returned {  // (every return of the call: the trace's begin return)
        ~Returned() { trace::begin_return(); }
    } returned;
    const int64_t callNs = clock_ns();
    std::unique_lock lock(g.m);
    if (XR_FAILED(s->error)) return s->error;
    if (s->lost || g.s != s) return XR_ERROR_SESSION_LOST;
    if (s->quit || !s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    const auto generation = s->generation;
    s->beginThread = GetCurrentThreadId();
    g.needBeginThread = s->beginThread;  // (the rendering thread's span starts here, its holds since counted apart)
    g.beginCallNs = callNs;
    g.renderHeldNs = clock_ns() - callNs;  // (the lock's wait: ours, not the game's)
    if (!g.faults.sharedRecord) {
        if (s->waited.empty()) return XR_ERROR_CALL_ORDER_INVALID;
        s->in = s->waited.front();
        s->waited.pop_front();
    }
    ++s->beginSerial;
    s->inOpen = true;
    if (g.faults.holdInImageWait) return XR_SUCCESS;
    // Every swapchain gets a free stand-in before the game draws (design section 1): its image calls never hold, and
    // no lock of the layer's is held here.
    const int64_t from = clock_ns();
    const auto all_free = [&] {
        if (s->stopping() || !s->running || generation != s->generation || XR_FAILED(s->error)) return true;
        const uint64_t ours = s->ours.done();
        return std::all_of(s->chains.begin(), s->chains.end(), [&](const ChainPtr& c) {
            // An early successful wait already gave this game frame its write.
            return !c->shared || (c->acquired >= 0 && c->images[c->acquired].writing) ||
                   (c->images.size() < 2 && g.memory) ||
                   free_stand_in(s->stand_ins(*c, !g.memory && !g.faults.holdCopied), ours, g.faults.noReadCheck) >= 0;
        });
    };
    while (!all_free() && clock_ns() - from < kHoldNs) s->changed.wait_for(lock, std::chrono::milliseconds(1));
    if (const int ms = beginHoldForTestsMs.load(); ms && !s->stopping()) {
        lock.unlock();
        Sleep((DWORD)ms);
        lock.lock();
    }
    if (s->lost || g.s != s) return XR_ERROR_SESSION_LOST;
    if (s->quit || !s->running || generation != s->generation) return XR_ERROR_SESSION_NOT_RUNNING;
    if (XR_FAILED(s->error)) return s->error;
    // Our hold, not the game's work: Automatic takes it off the frame's interval as the pace's (the D3D11 engine's
    // image wait, chains.cpp, likewise).
    if (!g.faults.beginHoldUncounted) {
        g.heldNs += clock_ns() - from;
        g.renderHeldNs += clock_ns() - from;
    }
    g.beginReturnNs = clock_ns();
    g.stats.held.add(clock_ns() - from);
    return XR_SUCCESS;
}

XrResult end_frame(XrSession session, const XrFrameEndInfo* info) {
    SessionPtr s;
    uint64_t generation, serial;
    {
        std::lock_guard lock(g.m);
        s = g.s;
        if (!s || s->h != session || !info) return XR_ERROR_HANDLE_INVALID;
        if (s->lost) return XR_ERROR_SESSION_LOST;
        if (XR_FAILED(s->error)) return s->error;
        if (s->quit || !s->running) return XR_ERROR_SESSION_NOT_RUNNING;
        if (!s->inOpen || s->ending || s->claimedBegin == s->beginSerial) return XR_ERROR_CALL_ORDER_INVALID;
        generation = s->generation;
        serial = s->claimedBegin = s->beginSerial;
    }
    trace::end_call();
    struct Ended {  // (every return of the call)
        ~Ended() { trace::end_return(); }
    } ended;
    const FramePtr f = std::make_shared<Frame>();
    f->pictureBroken = s->pictureBrokenShared;
    const bool holdBeforeCopy = s->holdBeforeCopyForTests.exchange(false);
    const bool holdAfterSignal = s->holdAfterSignalForTests.exchange(false);
    if (holdBeforeCopy && endFrameHoldForTests) endFrameHoldForTests();
    bool whole = f->kept.copy(*info);
    bool armed = false, render = false, memory = true;
    int64_t shiftedAt = 0, unseenNs = 0;
    {
        std::lock_guard lock(g.m);  // (the presenter moves `in` to a fresh pace's slots at a refresh change)
        if (XR_FAILED(s->error)) return s->error;
        if (s->lost || g.s != s) return XR_ERROR_SESSION_LOST;
        if (s->quit || !s->running || generation != s->generation) return XR_ERROR_SESSION_NOT_RUNNING;
        if (!s->inOpen || serial != s->beginSerial || s->ending) return XR_ERROR_CALL_ORDER_INVALID;
        const Session::Started in = s->in;
        shiftedAt = s->shifted;
        s->inOpen = false;
        f->at = in.at;
        f->stepNs = in.beforeNs > 0 ? in.startNs - in.beforeNs : 0;
        armed = g.armed;
        render = in.shouldRender;
        memory = g.memory;
        const int64_t at = clock_ns();
        unseenNs = render ? s->unseenNs : at;
        f->keepsPicture =
            !info->layerCount && (g.faults.keepOnEmpty || !render || (unseenNs && at - unseenNs < kUnseenGraceNs));
        if (info->displayTime != in.at.time) {
            ++g.stats.mismatched;
            if (mismatchLogs++ < kMismatchLogs)
                logf("framegen paced d3d12: a frame's record does not match: ended for %lld, begun for %lld",
                     (long long)info->displayTime, (long long)in.at.time);
        }
        whole &= take_uses(*s, *f);
        s->ending = f;
        s->endingGeneration = generation;
    }
    if (!holdBeforeCopy && !holdAfterSignal && endFrameHoldForTests) endFrameHoldForTests();
    if (!whole) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            logf(
                "framegen paced d3d12: a frame has a layer that is left out (another type, or a swapchain never "
                "released); its other layers are shown");
    }
    // The picture's inputs, with no lock of the engine's held (picture.h's order). Its copies of a mod's own textures go
    // on the game's queue before the Signal below, which marks them done.
    bool ignoreBroken = false;
    std::vector<FramePtr> retired;
    {
        std::lock_guard lock(g.m);
        ignoreBroken = g.faults.ignoreBroken;
        if (!s->withheld.empty()) s->retire_withheld(s->gameFence.done(), retired);
    }
    retired.clear();  // return completed slots before taking the next picture's inputs
    const bool wanted =
        picture_settings().warps && memory && settings().on && (!s->pictureBroken || ignoreBroken);
    Input input = Input::Ready;
    bool taken = false, tried = false;  // (tried: inputs asked for, counted when not complete)
    PictureHistory staged;
    if (wanted && render && f->kept.info.layerCount) {
        tried = true;
        for (const Frame::Use& u : f->uses) f->pictureUses.push_back({u.chain.get(), u.image});
        const auto p = std::make_shared<FramePicture>();
        bool raise = false;
        {
            std::lock_guard lock(g.m);
            raise = std::exchange(g.faults.throwInPicture, false);
        }
        taken = protect("picture inputs", [&] {
            if (raise) {  // the planted defect: an exception with the picture's lock held
                s->picture.m.lock();
                RaiseException(0xE0000001, 0, 0, nullptr);
            }
            input = take_picture(s->picture, s->device.Get(), s->gameQueue.Get(), s->ours.fence(), f->kept,
                                 f->pictureUses, f->at.time, armed, *p, &staged);
        });
        if (!taken) {
            input = Input::NoImage;
            picture_broke(*s, "its inputs at xrEndFrame");
        }
        if (input == Input::Ready) f->picture = p;  // else its leases go now, with nothing read
        if (input != Input::Ready && !(inputLogged.fetch_or(1u << (int)input) & (1u << (int)input)))
            logf("framegen paced d3d12: picture: a frame shown as the game drew it, the first for this reason: %s",
                 input_text(input));
    }
    // Automatic's GPU time: the GPU's load, sampled from the first frame it is on (probe/gpu_load.h; the layer runs it
    // with four views already, and stops it at the session's end).
    double busy = -1;
    if (settings().automatic && testGpuMs.load() == kGpuFromLoad) {
        const GpuLoad load = gpu_load_latest();
        if (load.valid) {
            busy = load.busy;
        } else if (!gpuLoadAsked.exchange(true)) {
            const LUID luid = s->device->GetAdapterLuid();
            gpu_load_start(static_cast<uint32_t>(luid.HighPart), luid.LowPart);
        }
    }
    // The game's queue gets this Signal (and the copies above, with their own) and nothing else. take_picture stays
    // before it: its copies of the mod's textures must be on the game's queue ahead of the Signal that marks the frame
    // drawn, so a frame the presenter takes (game fence passed) has its inputs copied too.
    f->done = s->gameFence.signal(s->signalFaultForTests.exchange(false) ? nullptr : s->gameQueue.Get());
    if (!f->done) {
        log_line("framegen paced d3d12: game Signal failed: frame withheld, copies kept with the session");
        std::lock_guard lock(g.m);
        s->ending.reset();
        s->fail_session(XR_ERROR_RUNTIME_FAILURE, f);
        return s->error;
    }
    trace::end_signal(s->gameFence.fence(), f->done);
    if (holdAfterSignal && endFrameHoldForTests) endFrameHoldForTests();
    FramePtr gone;  // let go after g.m (its picture's leases: mv12's lock)
    // Publish history and frame together. A fault may have stranded the picture's lock.
    std::unique_lock picture(s->picture.m, std::defer_lock);
    if ((!tried || taken) && (!s->pictureBroken || ignoreBroken)) picture.lock();
    std::unique_lock lock(g.m);
    s->ending.reset();
    s->changed.notify_all();
    if (g.s != s || s->stopping() || !s->running || generation != s->generation || XR_FAILED(s->error)) {
        s->withheld.push_back(f);
        if (s->lost || g.s != s) return XR_ERROR_SESSION_LOST;
        return XR_FAILED(s->error) ? s->error : XR_ERROR_SESSION_NOT_RUNNING;
    }
    const bool off = std::exchange(s->pictureWanted, wanted) && !wanted;
    const bool valid = picture.owns_lock() && (!s->pictureBroken || ignoreBroken);
    if (valid && taken) static_cast<PictureHistory&>(s->picture) = staged;
    if (off && valid) s->picture.forget_inputs();
    s->unseenNs = unseenNs;
    for (const auto& use : f->uses) use.chain->published = use.image;
    ++gameTotal;
    // A refresh change since the slots were taken: the frame in the fresh pace's slots too.
    if (const int64_t shift = s->shifted - shiftedAt; shift && !g.faults.endFrameShiftOff)
        framegen_paced_d3d12::shift_frame(f->at, shift);
    g.realTime = f->at.time;
    g.pictureReady = valid && s->picture.ready;
    g.pictureBroken = !valid || s->picture.broken;
    g.pictureMissing = valid ? s->picture.missing : Input::NoImage;
    g.pictureWhy = valid ? s->picture.why : Why::NoComposedEyes;
    if (picture.owns_lock()) picture.unlock();
    feed_automatic(*s, clock_ns(), busy);
    ++g.stats.game;
    g.stats.noInputs += tried && input != Input::Ready;
    s->pending.push_back(f);
    if (s->pending.size() > kPendingMax) {
        gone = std::move(s->pending.front());
        s->pending.pop_front();
        ++g.stats.unseen;
    }
    const XrResult result = std::exchange(s->refused, XR_SUCCESS);
    lock.unlock();
    if (off) log_line("framegen paced d3d12: picture: inputs no longer taken (turned off, or graphics memory short)");
    return result;
}

void Kept::relink() {
    headers.clear();
    for (Layer& l : layers) {
        if (l.header.type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            l.projection.views = l.views.data();
            l.projection.viewCount = (uint32_t)l.views.size();
        }
        if (l.header.next) l.header.next = &l.scaleBias;
        headers.push_back(&l.header);
    }
    info.layerCount = (uint32_t)headers.size();
    info.layers = headers.data();
}

bool Kept::copy(const XrFrameEndInfo& from) {
    info = from;
    info.next = nullptr;
    layers.clear();
    layers.reserve(from.layerCount);
    headers.clear();
    bool all = true;
    for (uint32_t i = 0; i < from.layerCount; ++i) {
        const XrCompositionLayerBaseHeader* src = from.layers[i];
        Layer& l = layers.emplace_back();
        if (!src || !copy_layer(*src, l)) {
            layers.pop_back();
            all = false;
            continue;
        }
        l.header.next = nullptr;
        for (auto* n = static_cast<const XrBaseInStructure*>(src->next); n; n = n->next)
            if (n->type == XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR) {
                l.scaleBias = *reinterpret_cast<const XrCompositionLayerColorScaleBiasKHR*>(n);
                l.scaleBias.next = nullptr;
                l.header.next = &l.scaleBias;
            }
        headers.push_back(&l.header);
    }
    info.layerCount = (uint32_t)headers.size();
    info.layers = headers.data();
    return all;
}

// ---------------------------------------------------------------- for the overlay

int frames_per_game_frame() {
    return framesPerGameFrame;
}

void totals(uint64_t& frames, uint64_t& shown) {
    frames = gameTotal;
    shown = shownTotal;
}

uint64_t pictures_shown() {
    return picturesTotal;
}

Block block_now() {
    return blockNow;
}

bool refresh_changed(Session& s, int64_t time, int64_t period, int64_t& shift) {
    const int64_t was = s.pace.period();
    shift = 0;
    if (g.faults.naiveRestart) {  // (the planted defect: the frames in flight left with the old slots)
        s.pace = Pace{};
        s.pace.tick(time, period);
    } else {
        shift = framegen_paced_d3d12::restart_pace(s.pace, time, period, s.lastDue, g.armed ? 2 : 1);
    }
    s.shifted += shift;
    const auto carry = [&](Pace::Frame& f) { framegen_paced_d3d12::shift_frame(f, shift); };
    for (Session::Started& w : s.waited) carry(w.at);
    carry(s.in.at);
    const auto carry_frame = [&](Frame& f) {
        carry(f.at);
        if (f.ready) f.ready = std::max<int64_t>(1, f.ready + shift);
    };
    for (const FramePtr& p : s.pending) carry_frame(*p);
    if (s.current) carry_frame(*s.current);
    if (s.lastDue) s.lastDue += shift;
    // Automatic keeps the same rule as the pace: it starts over at 2x with its settings, its threads' figures afresh.
    if (!g.faults.automaticKept) g.automatic = Automatic{};  // (the planted defect: left as it was)
    g.needWaitThread = g.needBeginThread = 0;
    g.waitWorkNs = g.waitCpuNs = g.waitHoldNs = g.gapNs = -1;
    g.belowPercent = g.headroomPercent = 0;
    g.lastEndNs = g.heldNs = 0;
    refreshNs = period;
    ++refreshRestarts;
    logf(
        "framegen paced d3d12: the headset's refresh changed: %.2f ms (%.1f Hz) for %.1f s, the pace had %.2f ms: "
        "a fresh pace from this refresh on, the frames in flight kept in their order (slots %+lld); Automatic "
        "starts over at 2x",
        ms_of(period), 1000.0 / ms_of(period), (double)RefreshWatch::kLastingNs / 1e9, ms_of(was), (long long)shift);
    return true;
}

void refresh_unconfirmed(int64_t to, int64_t paced, double rateHz) {
    if (std::exchange(g.unconfirmedLogged, true)) return;
    char said[48] = "";
    if (rateHz > 0) std::snprintf(said, sizeof(said), "the runtime says %.1f Hz", rateHz);
    const char* rate = rateHz > 0 ? said
                                  : "the runtime doesn't say its display's rate (XR_FB_display_refresh_rate not "
                                    "enabled by the game)";
    logf(
        "framegen paced d3d12: the runtime's period %.2f ms for %.1f s, %.0f times the pace's %.2f ms, and %s: taken "
        "for frames shown every other refresh (a late presenter, motion smoothing), the pace kept (once a session)",
        ms_of(to), (double)RefreshWatch::kLastingNs / 1e9, std::round((double)to / (double)paced), ms_of(paced), rate);
}

double refresh_ms() {
    return ms_of(refreshNs);
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
