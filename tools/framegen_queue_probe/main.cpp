// framegen_queue_probe: does an OpenXR runtime accept an XrGraphicsBindingD3D12KHR whose queue is not the one the game
// draws on, and does it then hold up only that queue or the whole device? Stage 0 of the paced frame generator on
// D3D12 (recon: framegen/paced-d3d12-design). It runs by itself for about a minute, three phases (probe_phases.h),
// and writes probe.log and per-frame CSV files into a dated folder. A maintainer's tool: not packaged, not in the
// default build (target framegen_queue_probe).
//
//   framegen_queue_probe.exe --runtime pimax|steamvr|<simulated runtime json> [--wearer-present]
//                            [--no-implicit-layers] [--results <folder>] [--tag <name>] [--loads 55,85] [--seconds 6]
//                            [--paused-seconds 3] [--phases BCA] [--self-test] [--find-runtime]
//
// --loads: the game's GPU load as percent of the headset's refresh (measured at the start of each phase, logged in ms).
//
// It loads the OpenXR loader only for the simulated headset named by its path, or for pimax/steamvr with
// --wearer-present, which only run-pimax.cmd and run-steamvr.cmd pass (probe_guard.h). Never the active runtime.
//
// Changes nothing on the PC: the runtime is named for this process only (XR_RUNTIME_JSON), implicit layers are
// switched off for this process only (their disable_environment variables), the registry is only read.
#include "probe_guard.h"
#include "probe_gpu.h"
#include "probe_log.h"
#include "probe_phases.h"
#include "probe_xr.h"

#include <windows.h>

#include <mmsystem.h>

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwchar>
#include <string>
#include <thread>

namespace simqvfr::queue_probe {

int self_test();

namespace {

constexpr unsigned kTeardownMs = 5000;

struct Arguments {
    std::string runtime, tag;
    std::wstring results;
    bool noLayers = false, selfTest = false, help = false, findOnly = false, wearerPresent = false;
    Options options;
};

std::vector<double> parse_loads(const std::string& text) {
    std::vector<double> out;
    size_t at = 0;
    while (at < text.size()) {
        const size_t comma = text.find(',', at);
        const double value = std::atof(text.substr(at, comma - at).c_str());
        if (value >= 1 && value <= 99) out.push_back(value / 100);  // percent of the refresh
        if (comma == std::string::npos) break;
        at = comma + 1;
    }
    return out;
}

std::string narrow(const wchar_t* text) {
    char out[2048] = {};
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out, sizeof(out) - 1, nullptr, nullptr);
    return out;
}

bool parse(int argc, wchar_t** argv, Arguments& args) {
    for (int i = 1; i < argc; ++i) {
        const std::wstring name = argv[i];
        const bool hasValue = i + 1 < argc;
        if (name == L"--runtime" && hasValue)
            args.runtime = narrow(argv[++i]);
        else if (name == L"--results" && hasValue)
            args.results = argv[++i];
        else if (name == L"--tag" && hasValue)
            args.tag = narrow(argv[++i]);
        else if (name == L"--loads" && hasValue)
            args.options.loadShares = parse_loads(narrow(argv[++i]));
        else if (name == L"--seconds" && hasValue)
            args.options.segmentSeconds = std::atof(narrow(argv[++i]).c_str());
        else if (name == L"--paused-seconds" && hasValue)
            args.options.pausedSeconds = std::atof(narrow(argv[++i]).c_str());
        else if (name == L"--phases" && hasValue)
            args.options.phases = narrow(argv[++i]);
        else if (name == L"--no-implicit-layers")
            args.noLayers = true;
        else if (name == L"--self-test")
            args.selfTest = true;
        else if (name == L"--find-runtime")
            args.findOnly = true;
        else if (name == L"--wearer-present")  // passed only by run-pimax.cmd and run-steamvr.cmd
            args.wearerPresent = true;
        else if (name == L"--help" || name == L"-h" || name == L"/?")
            args.help = true;
        else {
            std::printf("unknown argument: %s\n", narrow(argv[i]).c_str());
            return false;
        }
    }
    const bool sane = !args.options.loadShares.empty() && args.options.segmentSeconds >= 1 &&
                      args.options.segmentSeconds <= 60 && args.options.pausedSeconds >= 1 &&
                      args.options.pausedSeconds <= 30;
    if (!sane)
        std::printf(
            "--loads (percent of the refresh, 1-99), --seconds (1-60) or --paused-seconds (1-30) out of range\n");
    return sane;
}

bool elevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elevation = {};
    DWORD bytes = 0;
    const bool result =
        GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &bytes) && elevation.TokenIsElevated;
    CloseHandle(token);
    return result;
}

std::wstring exe_folder() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring folder = path;
    return folder.substr(0, folder.find_last_of(L"\\/"));
}

std::wstring make_folder(const Arguments& args) {
    std::wstring base = args.results.empty() ? exe_folder() : args.results;
    CreateDirectoryW(base.c_str(), nullptr);
    std::time_t now = std::time(nullptr);
    std::tm local = {};
    localtime_s(&local, &now);
    wchar_t stamp[32];
    std::wcsftime(stamp, 32, L"%Y%m%d-%H%M%S", &local);
    std::wstring tag;
    for (char c : args.tag) tag += static_cast<wchar_t>(c);
    const std::wstring folder = base + L"\\framegen_queue_probe-" + (tag.empty() ? L"" : tag + L"-") + stamp;
    CreateDirectoryW(folder.c_str(), nullptr);
    return folder;
}

BOOL WINAPI on_console(DWORD) {
    cancelled() = true;
    return TRUE;  // the phase ends its session; the process ends after that
}

const Segment* find_segment(const std::vector<PhaseResult>& phases, char phase, size_t load, bool paused) {
    for (const PhaseResult& result : phases)
        if (result.phase == phase)
            for (const Segment& segment : result.segments)
                if (segment.loadIndex == load && segment.paused == paused && segment.endMs > segment.startMs)
                    return &segment;
    return nullptr;
}

std::string over(const Segment* segment, double base) {
    if (!segment) return "-";
    char text[32];
    std::snprintf(text, sizeof(text), "%+.2f ms", segment->game.waitP90 - base);
    return text;
}

OwnQueueInput own_queue_input(const std::vector<PhaseResult>& phases) {
    OwnQueueInput own;
    for (const PhaseResult& result : phases) {
        if (result.phase == 'A') continue;
        ++own.tried;
        own.created += result.made ? 1 : 0;
        own.setUp += result.made && result.setUp ? 1 : 0;
        own.ran += result.begun && result.framesTried > 0 ? 1 : 0;
        own.framesTried += result.framesTried;
        own.framesEnded += result.framesEnded;
        own.shouldRender += result.shouldRender;
        own.shown += result.shown;
        if (own.setupError.empty()) own.setupError = result.setupError;
    }
    return own;
}

void final_verdict(const std::vector<PhaseResult>& phases, const Options& options) {
    std::vector<LoadResult> loads;
    for (size_t load = 0; load < options.loadShares.size(); ++load) {
        LoadResult entry;
        char name[32];
        std::snprintf(name, sizeof(name), "load %.0f%%", options.loadShares[load] * 100);
        entry.name = name;
        const Segment* paused = find_segment(phases, 'B', load, true);
        const Segment* presenting = find_segment(phases, 'B', load, false);
        const Segment* a = find_segment(phases, 'A', load, false);
        const Segment* c = find_segment(phases, 'C', load, false);
        entry.havePaused = paused != nullptr;
        entry.havePresenting = presenting != nullptr;
        entry.haveA = a != nullptr;
        if (paused) entry.paused = paused->game;
        if (presenting) entry.presenting = presenting->game;
        if (a) entry.a = a->game;
        loads.push_back(entry);
        const double base = paused ? paused->game.waitP90 : 0;
        logf(
            "framegen queue probe: %s: game queue wait p90 over the paused baseline (%.2f ms): B %s, C %s, A %s; game "
            "frames per second: B %.1f (paused %.1f), C %.1f, A %.1f",
            name, base, over(presenting, base).c_str(), over(c, base).c_str(), over(a, base).c_str(),
            presenting ? presenting->game.framesPerSecond : 0, paused ? paused->game.framesPerSecond : 0,
            c ? c->game.framesPerSecond : 0, a ? a->game.framesPerSecond : 0);
    }
    const OwnQueueInput own = own_queue_input(phases);
    uint64_t beginsFailed = 0, slotBusy = 0;
    bool abandoned = false;
    for (const PhaseResult& result : phases) {
        beginsFailed += result.phase == 'A' ? 0 : result.beginsFailed;
        slotBusy += result.slotBusy;
        abandoned = abandoned || result.abandoned;
    }
    logf(
        "framegen queue probe: our queue's sessions: %d tried, %d created, %d set up, %d ran; frames ended %llu of "
        "%llu, asked for a picture %llu, shown %llu; xrBeginFrame failed %llu; game frames skipped (copy not done) "
        "%llu%s",
        own.tried, own.created, own.setUp, own.ran, static_cast<unsigned long long>(own.framesEnded),
        static_cast<unsigned long long>(own.framesTried), static_cast<unsigned long long>(own.shouldRender),
        static_cast<unsigned long long>(own.shown), static_cast<unsigned long long>(beginsFailed),
        static_cast<unsigned long long>(slotBusy), abandoned ? "; the frame loop got stuck in the runtime" : "");
    logf("VERDICT: %s", verdict_line(decide(own, loads)).c_str());
}

// Ends the process if the OpenXR teardown (a layer or the runtime) hangs: armed while an instance and the loader are
// torn down, disarmed after. Everything is logged and every session ended by then.
class TeardownWatchdog {
  public:
    TeardownWatchdog() : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~TeardownWatchdog() {
        if (armed_)
            SetEvent(event_);  // the detached thread closes the handle
        else
            CloseHandle(event_);
    }
    TeardownWatchdog(const TeardownWatchdog&) = delete;
    TeardownWatchdog& operator=(const TeardownWatchdog&) = delete;
    void arm() {
        if (armed_ || !event_) return;
        armed_ = true;
        HANDLE event = event_;
        std::thread([event] {
            if (WaitForSingleObject(event, kTeardownMs) == WAIT_TIMEOUT) {
                logf(
                    "framegen_queue_probe: the OpenXR teardown (a layer or the runtime) did not end in %u ms: "
                    "ending the process",
                    kTeardownMs);
                log_close();
                TerminateProcess(GetCurrentProcess(), 0);
            }
            CloseHandle(event);
        }).detach();
    }

  private:
    HANDLE event_;
    bool armed_ = false;
};

// One phase with its own OpenXR instance and Direct3D 12 device, so it starts as a new process would: the runtime
// keeps nothing of ours from the phase before, apart from what its own service remembers (which no new process of
// ours would reset either).
PhaseResult phase_in_fresh_instance(char phase, const Options& options, bool& stop) {
    PhaseResult result;
    result.phase = phase;
    TeardownWatchdog watchdog;
    Xr xr;
    struct ArmOnExit {
        TeardownWatchdog& watchdog;
        ~ArmOnExit() { watchdog.arm(); }
    } arm{watchdog};
    if (!xr_start(xr, exe_folder())) {
        stop = true;
        return result;
    }
    Gpu gpu;
    if (!gpu.create(&xr.adapter, false, xr.minLevel)) {
        logf("RESULT: no Direct3D 12 device on the headset's graphics card");
        stop = true;
        return result;
    }
    logf("graphics card: %s", gpu.adapter_name().c_str());
    result = run_phase(phase, xr, gpu, options);
    stop = result.abandoned;
    return result;
}

int run(int argc, wchar_t** argv) {
    Arguments args;
    if (!parse(argc, argv, args) || args.help) {
        std::printf(
            "framegen_queue_probe --runtime pimax|steamvr|<simulated runtime json> [--wearer-present] "
            "[--no-implicit-layers] [--results <folder>] "
            "[--tag <name>] [--loads 55,85] [--seconds 6] [--paused-seconds 3] [--phases BCA] [--self-test] "
            "[--find-runtime]\n");
        return args.help ? 0 : 2;
    }
    const std::wstring folder = make_folder(args);
    log_open(folder);
    logf("framegen_queue_probe: results in %s", narrow(folder.c_str()).c_str());
    logf(
        "framegen_queue_probe: every time in the log and the CSV files is ms since QueryPerformanceCounter %lld "
        "(%lld per second)",
        static_cast<long long>(clock_origin_qpc()), static_cast<long long>(qpc_frequency()));
    if (args.selfTest) return self_test();
    if (elevated()) {
        logf(
            "RESULT: not started: this window runs as administrator. Start it from an ordinary window (the OpenXR "
            "loader ignores XR_RUNTIME_JSON for administrators)");
        return 2;
    }
    SetConsoleCtrlHandler(on_console, TRUE);
    const RuntimeChoice runtime = resolve_runtime(args.runtime);
    if (args.findOnly) {
        logf("framegen_queue_probe: --find-runtime: nothing started");
        return 0;
    }
    // Before the loader is loaded: a real headset's runtime only from its run file, else the simulated one.
    const GuardDecision guard = decide_runtime({args.runtime, args.wearerPresent, runtime.path, runtime.name});
    if (!guard.allowed) {
        logf("RESULT: not started: %s", guard.why.c_str());
        return 2;
    }
    logf("framegen_queue_probe: runtime allowed: %s", guard.why.c_str());
    use_runtime(runtime);
    implicit_layers(args.noLayers);
    // B first: the question this probe is for is asked of a runtime that has not yet had a session from us.
    std::vector<PhaseResult> phases;
    for (char phase : args.options.phases) {
        if (phase != 'A' && phase != 'B' && phase != 'C') continue;
        if (cancelled()) break;
        bool stop = false;
        phases.push_back(phase_in_fresh_instance(phase, args.options, stop));
        if (stop) break;
    }
    final_verdict(phases, args.options);
    logf("framegen_queue_probe: the log and the per-frame tables are in %s", narrow(folder.c_str()).c_str());
    if (!phases.empty() && phases.back().abandoned) {
        logf(
            "framegen_queue_probe: ending the process now: a thread of ours is still inside the runtime, which ends "
            "the session with the process");
        log_close();
        TerminateProcess(GetCurrentProcess(), 3);
    }
    return 0;
}

int guarded(int argc, wchar_t** argv) {
    __try {
        return run(argc, argv);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        logf("RESULT: the probe crashed (exception 0x%08lX); the runtime ends its session with the process",
             GetExceptionCode());
        return 4;
    }
}

}  // namespace
}  // namespace simqvfr::queue_probe

int wmain(int argc, wchar_t** argv) {
    timeBeginPeriod(1);  // the game thread's paced sleeps in the paused baseline
    const int code = simqvfr::queue_probe::guarded(argc, argv);
    timeEndPeriod(1);
    simqvfr::queue_probe::log_close();
    return code;
}
