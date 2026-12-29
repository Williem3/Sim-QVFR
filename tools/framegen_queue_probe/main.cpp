// framegen_queue_probe: does an OpenXR runtime accept an XrGraphicsBindingD3D12KHR whose queue is not the one the game
// draws on, and does it then hold up only that queue or the whole device? Stage 0 of the paced frame generator on
// D3D12 (recon: framegen/paced-d3d12-design). It runs by itself for about a minute, three phases (probe_phases.h),
// and writes probe.log and per-frame CSV files into a dated folder. A maintainer's tool: not packaged, not in the
// default build (target framegen_queue_probe).
//
//   framegen_queue_probe.exe [--runtime pimax|steamvr|<runtime json>] [--no-implicit-layers] [--results <folder>]
//                            [--tag <name>] [--loads 6,11] [--seconds 6] [--paused-seconds 3] [--phases ABC]
//                            [--self-test] [--find-runtime]
//
// Changes nothing on the PC: the runtime is named for this process only (XR_RUNTIME_JSON), implicit layers are
// switched off for this process only (their disable_environment variables), the registry is only read.
#include "probe_gpu.h"
#include "probe_log.h"
#include "probe_phases.h"
#include "probe_xr.h"

#include <windows.h>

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
    bool noLayers = false, selfTest = false, help = false, findOnly = false;
    Options options;
};

std::vector<double> parse_loads(const std::string& text) {
    std::vector<double> out;
    size_t at = 0;
    while (at < text.size()) {
        const size_t comma = text.find(',', at);
        const double value = std::atof(text.substr(at, comma - at).c_str());
        if (value > 0 && value < 100) out.push_back(value);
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
            args.options.loadsMs = parse_loads(narrow(argv[++i]));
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
        else if (name == L"--help" || name == L"-h" || name == L"/?")
            args.help = true;
        else {
            std::printf("unknown argument: %s\n", narrow(argv[i]).c_str());
            return false;
        }
    }
    const bool sane = !args.options.loadsMs.empty() && args.options.segmentSeconds >= 1 &&
                      args.options.segmentSeconds <= 60 && args.options.pausedSeconds >= 1 &&
                      args.options.pausedSeconds <= 30;
    if (!sane) std::printf("--loads, --seconds (1-60) or --paused-seconds (1-30) out of range\n");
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

std::vector<uint32_t> calibrate(Gpu& gpu, const Options& options) {
    std::vector<uint32_t> out;
    for (double load : options.loadsMs) {
        double measured = 0;
        const uint32_t iterations = gpu.calibrate_load(load, &measured);
        logf("load %.1f ms: %u iterations measured %.2f ms on the game queue", load, iterations, measured);
        out.push_back(iterations);
    }
    return out;
}

const Segment* find_segment(const std::vector<PhaseResult>& phases, char phase, double load, bool paused) {
    for (const PhaseResult& result : phases)
        if (result.phase == phase)
            for (const Segment& segment : result.segments)
                if (segment.loadMs == load && segment.paused == paused && segment.endMs > segment.startMs)
                    return &segment;
    return nullptr;
}

std::string over(const Segment* segment, double base) {
    if (!segment) return "-";
    char text[32];
    std::snprintf(text, sizeof(text), "%+.2f ms", segment->game.waitP90 - base);
    return text;
}

void final_verdict(const std::vector<PhaseResult>& phases, const Options& options) {
    int tried = 0, created = 0, made = 0;
    uint64_t framesTried = 0, framesEnded = 0, beginsFailed = 0;
    bool abandoned = false;
    for (const PhaseResult& result : phases) {
        if (result.phase == 'A') continue;
        ++tried;
        created += result.made ? 1 : 0;
        made += result.made && result.begun && result.framesTried > 0 ? 1 : 0;
        framesTried += result.framesTried;
        framesEnded += result.framesEnded;
        beginsFailed += result.beginsFailed;
        abandoned = abandoned || result.abandoned;
    }
    std::vector<LoadResult> loads;
    for (double load : options.loadsMs) {
        LoadResult entry;
        entry.loadMs = load;
        const Segment* paused = find_segment(phases, 'B', load, true);
        const Segment* presenting = find_segment(phases, 'B', load, false);
        entry.havePaused = paused != nullptr;
        entry.havePresenting = presenting != nullptr;
        if (paused) entry.paused = paused->game;
        if (presenting) entry.presenting = presenting->game;
        loads.push_back(entry);
        const Segment* a = find_segment(phases, 'A', load, false);
        const Segment* c = find_segment(phases, 'C', load, false);
        const double base = paused ? paused->game.waitP90 : 0;
        logf(
            "framegen queue probe: load %.0f ms: game queue wait p90 over the paused baseline (%.2f ms): A %s, B %s, "
            "C %s; game frames per second: A %.1f, B %.1f (paused %.1f), C %.1f",
            load, base, over(a, base).c_str(), over(presenting, base).c_str(), over(c, base).c_str(),
            a ? a->game.framesPerSecond : 0, presenting ? presenting->game.framesPerSecond : 0,
            paused ? paused->game.framesPerSecond : 0, c ? c->game.framesPerSecond : 0);
    }
    const Verdict verdict = decide(tried, created, made, framesTried, framesEnded, loads);
    logf(
        "framegen queue probe: own queue: %s (%d of %d sessions on our queue ran, %llu of %llu frames ended, "
        "xrBeginFrame failed %llu times%s)",
        verdict.ownQueue.c_str(), made, tried, static_cast<unsigned long long>(framesEnded),
        static_cast<unsigned long long>(framesTried), static_cast<unsigned long long>(beginsFailed),
        abandoned ? ", the frame loop got stuck in the runtime" : "");
    logf("framegen queue probe: game queue held up by the runtime: %s (%.2f ms)", verdict.held.c_str(), verdict.heldMs);
    logf("VERDICT: %s", verdict_line(verdict).c_str());
}

// A layer or runtime that hangs while the instance and the loader are torn down must not keep the window waiting:
// everything is logged and every session ended by then.
void end_watchdog() {
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(kTeardownMs));
        logf(
            "framegen_queue_probe: the OpenXR teardown (a layer or the runtime) did not end in %u ms: ending the "
            "process",
            kTeardownMs);
        log_close();
        TerminateProcess(GetCurrentProcess(), 0);
    }).detach();
}

int run(int argc, wchar_t** argv) {
    Arguments args;
    if (!parse(argc, argv, args) || args.help) {
        std::printf(
            "framegen_queue_probe [--runtime pimax|steamvr|<json>] [--no-implicit-layers] [--results <folder>] "
            "[--tag <name>] [--loads 6,11] [--seconds 6] [--paused-seconds 3] [--phases ABC] [--self-test] "
            "[--find-runtime]\n");
        return args.help ? 0 : 2;
    }
    const std::wstring folder = make_folder(args);
    log_open(folder);
    logf("framegen_queue_probe: results in %s", narrow(folder.c_str()).c_str());
    if (args.selfTest) return self_test();
    if (elevated()) {
        logf(
            "RESULT: not started: this window runs as administrator. Start it from an ordinary window (the OpenXR "
            "loader ignores XR_RUNTIME_JSON for administrators)");
        return 2;
    }
    SetConsoleCtrlHandler(on_console, TRUE);
    if (!choose_runtime(args.runtime)) return 2;
    implicit_layers(args.noLayers);
    if (args.findOnly) {
        logf("framegen_queue_probe: --find-runtime: nothing started");
        return 0;
    }
    Xr xr;
    // Destroyed before xr: the watchdog runs while the instance and the loader are torn down, on every way out.
    struct TeardownWatch {
        ~TeardownWatch() { end_watchdog(); }
    } watch;
    if (!xr_start(xr, exe_folder())) return 2;
    Gpu gpu;
    if (!gpu.create(&xr.adapter, false, xr.minLevel)) {
        logf("RESULT: no Direct3D 12 device on the headset's graphics card");
        return 2;
    }
    logf("graphics card: %s", gpu.adapter_name().c_str());
    const std::vector<uint32_t> iterations = calibrate(gpu, args.options);
    std::vector<PhaseResult> phases;
    for (char phase : args.options.phases) {
        if (phase != 'A' && phase != 'B' && phase != 'C') continue;
        if (cancelled()) break;
        phases.push_back(run_phase(phase, xr, gpu, args.options, iterations));
        if (phases.back().abandoned) break;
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
    const int code = simqvfr::queue_probe::guarded(argc, argv);
    simqvfr::queue_probe::log_close();
    return code;
}
