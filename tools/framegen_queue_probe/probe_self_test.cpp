// The queue probe's offline checks (--self-test), none of which loads the OpenXR loader: the wait arithmetic and the
// verdict (probe_stats.h), the CSV rows and the slot hand-over (probe_records.h), the runtime guard (probe_guard.h),
// and on WARP the path phase B takes on the GPU (game queue draws, our queue copies after a CPU fence wait) and the
// timestamps.
// Every rung logs "framegen_queue_probe gate <rung>: ... -> PASS|CHECK (...)" and its control "-> FAIL as it must".
#include "probe_gpu.h"
#include "probe_guard.h"
#include "probe_log.h"
#include "probe_orchestra.h"
#include "probe_records.h"
#include "probe_stats.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace simqvfr::queue_probe {
namespace {

int g_failed = 0;

void gate(const char* rung, bool ok, const char* values, const char* what) {
    logf("framegen_queue_probe gate %s: %s -> %s%s%s", rung, values, ok ? "PASS" : "CHECK (", ok ? "" : what,
         ok ? "" : ")");
    g_failed += ok ? 0 : 1;
}

void control(const char* rung, bool failed, const char* values) {
    logf("framegen_queue_probe gate %s control: %s -> %s", rung, values,
         failed ? "FAIL as it must" : "PASSED (the check can't fail: CHECK)");
    g_failed += failed ? 0 : 1;
}

// Frame 1 is queued behind frame 0 (not held); frame 2 starts 3 ms after its submit, inside our xrEndFrame; frame 3
// waits 3 ms behind our own copy on the GPU.
std::vector<GameFrame> planted_frames() {
    return {
        {0, 0.0, 0.0, 5.0, true}, {1, 1.0, 5.0, 10.0, true}, {2, 20.0, 23.0, 28.0, true}, {3, 40.0, 43.0, 48.0, true}};
}

void rung_wait() {
    const std::vector<Interval> calls = {{20.5, 22.0}};
    const std::vector<Interval> copies = {{39.5, 43.0}};
    const WaitSummary good = summarize(planted_frames(), calls, copies);
    char values[200];
    std::snprintf(values, sizeof(values),
                  "waits_over_1ms=%zu explained_by_copy=%zu held_in_calls=%zu held_share=%.2f max=%.2f",
                  good.waitsOver1Ms, good.explainedByCopy, good.heldInCalls, good.heldShare, good.waitMax);
    gate("wait",
         good.waitsOver1Ms == 2 && good.explainedByCopy == 1 && good.heldInCalls == 1 &&
             std::abs(good.heldShare - 0.25) < 1e-9 && std::abs(good.waitMax - 3.0) < 1e-9,
         values, "planted: a 3 ms wait in our call, a 3 ms wait behind our copy");
    const WaitSummary bad = summarize(planted_frames(), calls, copies, true);
    std::snprintf(values, sizeof(values), "without the previous frame's end: waits_over_1ms=%zu", bad.waitsOver1Ms);
    control("wait", bad.waitsOver1Ms != 2, values);
    const WaitSummary noCopies = summarize(planted_frames(), calls, {});
    std::snprintf(values, sizeof(values), "without our copies: explained_by_copy=%zu held_share=%.2f",
                  noCopies.explainedByCopy, noCopies.heldShare);
    control("wait_copy", !(noCopies.explainedByCopy == 1 && std::abs(noCopies.heldShare - 0.25) < 1e-9), values);
}

OwnQueueInput own_ok() {
    OwnQueueInput own;
    own.tried = own.created = own.setUp = own.ran = 2;
    own.framesTried = own.framesEnded = own.shouldRender = own.shown = 1000;
    return own;
}

WaitSummary waits(double p90, double residualP90, double heldShare, size_t frames = 500) {
    WaitSummary w;
    w.frames = frames;
    w.waitP90 = p90;
    w.residualP90 = residualP90;
    w.heldShare = heldShare;
    return w;
}

LoadResult load_result(WaitSummary paused, WaitSummary presenting) {
    LoadResult load;
    load.name = "load";
    load.havePaused = load.havePresenting = true;
    load.paused = paused;
    load.presenting = presenting;
    return load;
}

// The verdict's cases, each with what it must say. permissive: the control, a verdict that always says
// "accepted" and "no", which the same table must catch.
int verdict_mismatches(bool permissive, std::string& first) {
    OwnQueueInput blank = own_ok();
    blank.shown = 0;
    OwnQueueInput worn = own_ok();
    worn.shouldRender = worn.shown = 0;
    OwnQueueInput refused = own_ok();
    refused.created = refused.setUp = refused.ran = 0;
    refused.framesTried = refused.framesEnded = refused.shouldRender = refused.shown = 0;
    OwnQueueInput noSwapchain = own_ok();
    noSwapchain.setUp = noSwapchain.ran = 0;
    noSwapchain.setupError = "xrCreateSwapchain: XR_ERROR_RUNTIME_FAILURE";
    OwnQueueInput notStarted;
    notStarted.notStarted = "no headset: the runtime says XR_ERROR_FORM_FACTOR_UNAVAILABLE";
    const WaitSummary base = waits(0.2, 0.2, 0.0);
    struct Case {
        const char* what;
        OwnQueueInput own;
        std::vector<LoadResult> loads;
        const char* ownQueue;
        const char* held;
    };
    const std::vector<Case> cases = {
        {"accepted, not held", own_ok(), {load_result(base, waits(0.3, 0.3, 0.0))}, "accepted", "no"},
        {"held by the runtime", own_ok(), {load_result(base, waits(3.5, 3.5, 0.4))}, "accepted", "yes"},
        {"held by our own copy only", own_ok(), {load_result(base, waits(3.5, 0.3, 0.0))}, "accepted", "no"},
        {"long waits, but rare", own_ok(), {load_result(base, waits(1.5, 1.5, 0.02))}, "accepted", "unclear"},
        {"a busy baseline", own_ok(), {load_result(waits(2.0, 2.0, 0.3), waits(2.1, 2.1, 0.3))}, "accepted", "unclear"},
        {"too few frames", own_ok(), {load_result(base, waits(3.5, 3.5, 0.4, 5))}, "accepted", "not measured"},
        {"all frames blank", blank, {}, "unclear", "not measured"},
        {"headset not worn", worn, {}, "not judged", "not measured"},
        {"xrCreateSession refused", refused, {}, "refused", "not measured"},
        {"binding taken, swapchain failed", noSwapchain, {}, "unclear", "not measured"},
        {"no session tried: no headset", notStarted, {}, "not measured", "not measured"},
    };
    int mismatches = 0;
    for (const Case& c : cases) {
        Verdict v = decide(c.own, c.loads);
        if (permissive) v.ownQueue = "accepted", v.held = "no";
        if (v.ownQueue != c.ownQueue || v.held != c.held) {
            if (!mismatches) first = std::string(c.what) + ": " + verdict_line(v);
            ++mismatches;
        }
    }
    return mismatches;
}

void rung_verdict() {
    std::string first;
    const int mismatches = verdict_mismatches(false, first);
    gate("verdict", mismatches == 0, ("cases=11 mismatches=" + std::to_string(mismatches) + " " + first).c_str(),
         "a case decided against its expected verdict");
    const Verdict held = decide(own_ok(), {load_result(waits(0.2, 0.2, 0.0), waits(3.5, 3.5, 0.4))});
    logf("framegen_queue_probe self-test: a held verdict reads: VERDICT: %s", verdict_line(held).c_str());
    first.clear();
    const int permissive = verdict_mismatches(true, first);
    control("verdict", permissive != 0,
            ("a verdict that always says accepted and no: mismatches=" + std::to_string(permissive)).c_str());
}

void rung_missed() {
    constexpr int64_t kPeriodNs = 11111111;
    const uint64_t one = missed_slots(1000000000, 1000000000 + 2 * kPeriodNs, kPeriodNs);
    const uint64_t none = missed_slots(1000000000, 1000000000 + kPeriodNs, kPeriodNs);
    char values[96];
    std::snprintf(values, sizeof(values), "two_periods=%llu one_period=%llu", static_cast<unsigned long long>(one),
                  static_cast<unsigned long long>(none));
    gate("missed", one == 1 && none == 0, values, "one skipped slot planted");
    control("missed", none != 1, "expecting a steady frame to count as a missed slot");
}

// Every column of a CSV row is where its header says: a frame with a planted value per time, read back by name.
std::string column(const std::string& header, const std::string& row, const std::string& name) {
    size_t index = 0, at = 0;
    for (size_t start = 0;; ++index) {
        const size_t comma = header.find(',', start);
        if (header.substr(start, comma - start) == name) break;
        if (comma == std::string::npos) return "";
        start = comma + 1;
    }
    for (size_t i = 0; i < index; ++i) {
        at = row.find(',', at);
        if (at == std::string::npos) return "";
        ++at;
    }
    return row.substr(at, row.find(',', at) - at);
}

void rung_csv() {
    DisplayFrame f;
    f.index = 7;
    f.waitStart = 1.111, f.waitEnd = 2.222, f.beginStart = 3.333, f.beginEnd = 4.444;
    f.releaseStart = 5.555, f.releaseEnd = 6.666, f.endStart = 7.777, f.endEnd = 8.888;
    f.copySubmitMs = 9.111, f.copyGpuStartMs = 10.222, f.copyGpuEndMs = 11.333, f.copyTimed = true;
    const std::string display = display_csv_row(f, "B load 55%", 0);
    GameFrame g{12, 13.111, 14.222, 15.333, true};
    const std::string game = game_csv_row(g, "B load 55%", 13.5, 0.722, 0.25, true);
    const std::string dh = display_csv_header(), gh = game_csv_header();
    const bool counts = csv_fields(dh) == csv_fields(display) && csv_fields(gh) == csv_fields(game);
    const bool values =
        column(dh, display, "begin_start_ms") == "3.333" && column(dh, display, "release_end_ms") == "6.666" &&
        column(dh, display, "end_start_ms") == "7.777" && column(dh, display, "copy_submit_ms") == "9.111" &&
        column(dh, display, "copy_gpu_start_ms") == "10.222" && column(dh, display, "copy_gpu_end_ms") == "11.333" &&
        column(gh, game, "gpu_start_ms") == "14.222" && column(gh, game, "residual_wait_ms") == "0.250";
    char text[200];
    std::snprintf(text, sizeof(text), "display columns %zu/%zu, game columns %zu/%zu, planted values read back %d",
                  csv_fields(dh), csv_fields(display), csv_fields(gh), csv_fields(game), values ? 1 : 0);
    gate("csv", counts && values, text, "a column is not where its header says");
    control("csv", column(dh, display, "copy_gpu_end_ms") != "10.222", "copy_gpu_end_ms read as the start's value");
}

// The hand-over of game frames between the game thread and the presenter (probe_records.h).
void rung_slots() {
    SlotState slots[3];
    slots[0] = {5, 50, 40, false, false};  // newest
    slots[1] = {4, 40, 41, false, true};   // the presenter has it
    slots[2] = {3, 30, 35, false, false};  // oldest: the game's
    const int forGame = slot_for_game(slots, 3, 0);
    const bool freeWhenDone = slot_free_to_draw(slots[2], 35), busyBefore = !slot_free_to_draw(slots[2], 34);
    SlotState late[3] = {{6, 60, 0, false, false}, {5, 50, 0, false, false}, {4, 40, 0, true, false}};
    const int fallback = slot_newest_done(late, 3, 55);  // frame 6 not done yet, frame 4 being drawn
    char text[160];
    std::snprintf(text, sizeof(text), "game takes %d, copy done %d, copy not done %d, presenter falls back to %d",
                  forGame, freeWhenDone ? 1 : 0, busyBefore ? 1 : 0, fallback);
    gate("slots", forGame == 2 && freeWhenDone && busyBefore && fallback == 1, text,
         "game: the oldest free slot; presenter: the newest done");
    slots[1].inUse = false;
    slots[1].frame = 2;  // now the oldest, and free
    control("slots", slot_for_game(slots, 3, 0) != 2, "once the shown slot is free and oldest, the game must take it");
}

// Low 16 bits of the pattern's frame number, from its faint blocks along the top-left: brighter than the background
// for 1 (RGBA8, green channel; the background is read near the bottom-right corner, away from the bar and digits).
uint32_t decode_frame(const std::vector<uint32_t>& pixels, uint32_t width) {
    const size_t height = pixels.size() / width;
    const uint32_t background = (pixels[(height - 20) * width + width - 20] >> 8) & 0xFF;
    uint32_t frame = 0;
    for (uint32_t bit = 0; bit < 16; ++bit)
        if (((pixels[12 * width + bit * 24 + 12] >> 8) & 0xFF) > background) frame |= 1u << bit;
    return frame;
}

bool copy_ok(bool waited, uint32_t frame, uint32_t red, uint32_t green, uint32_t blue, uint32_t expectedFrame) {
    return waited && frame == expectedFrame && red == 26 && green == 166 && blue == 51;
}

bool timestamps_ok(bool have, const TimedWork& work, double beforeSubmit, double afterDone) {
    constexpr double kSlackMs = 1.0;  // the clock calibration's own error
    return have && work.submitMs >= beforeSubmit && work.gpuStartMs >= work.submitMs - kSlackMs &&
           work.gpuEndMs >= work.gpuStartMs && work.gpuEndMs <= afterDone + kSlackMs;
}

void rung_copy(Gpu& gpu) {
    constexpr uint32_t kWidth = 512, kHeight = 256, kFrame = 0xA5C3;
    constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D12Resource> game = gpu.make_texture(kWidth, kHeight, kFormat);
    ComPtr<ID3D12Resource> image = gpu.make_texture(kWidth, kHeight, kFormat);
    if (!game || !image) return gate("copy", false, "textures=missing", "no textures on WARP");
    std::vector<uint32_t> before, after;
    uint32_t width = 0, height = 0;
    gpu.read_rgba8(image.Get(), D3D12_RESOURCE_STATE_COMMON, before, width, height);
    // The game queue draws; our queue copies after a CPU wait on the game's fence, as the presenter does.
    ID3D12GraphicsCommandList* list = gpu.game().begin();
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = game.Get();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    list->ResourceBarrier(1, &barrier);
    Pattern pattern;
    pattern.frame = pattern.motion = kFrame;
    pattern.red = 0.10f, pattern.green = 0.65f, pattern.blue = 0.20f;
    gpu.record_pattern(list, gpu.make_target(game.Get(), kFormat), kFormat, kWidth, kHeight, pattern);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    const uint64_t drawn = gpu.game().submit(1);
    const bool waited = gpu.game().wait_cpu(drawn, 5000);
    list = gpu.own().begin();
    D3D12_RESOURCE_BARRIER copyBarriers[2] = {barrier, barrier};
    copyBarriers[0].Transition = {game.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                                  D3D12_RESOURCE_STATE_COPY_SOURCE};
    copyBarriers[1].Transition = {image.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                                  D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(2, copyBarriers);
    D3D12_TEXTURE_COPY_LOCATION from = {game.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION into = {image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
    for (D3D12_RESOURCE_BARRIER& b : copyBarriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(2, copyBarriers);
    const uint64_t copied = gpu.own().submit(1);
    gpu.own().wait_cpu(copied, 5000);
    gpu.read_rgba8(image.Get(), D3D12_RESOURCE_STATE_COMMON, after, width, height);
    if (after.size() != size_t(kWidth) * kHeight || before.size() != after.size())
        return gate("copy", false, "readback=failed", "no readback");
    const uint32_t frame = decode_frame(after, kWidth);
    const uint32_t background = after[230 * kWidth + 480];
    const uint32_t red = background & 0xFF, green = (background >> 8) & 0xFF, blue = (background >> 16) & 0xFF;
    char values[160];
    std::snprintf(values, sizeof(values), "fence_waited=%d frame=0x%04X background=%u,%u,%u", waited ? 1 : 0, frame,
                  red, green, blue);
    gate("copy", copy_ok(waited, frame, red, green, blue, kFrame), values,
         "frame 0xA5C3 on green (26,166,51) expected");
    std::snprintf(values, sizeof(values), "the same check, expecting frame 0x%04X", kFrame + 1);
    control("copy", !copy_ok(waited, frame, red, green, blue, kFrame + 1), values);
    std::snprintf(values, sizeof(values), "the image before the copy: frame=0x%04X", decode_frame(before, kWidth));
    control("copy_before", !copy_ok(waited, decode_frame(before, kWidth), 0, 0, 0, kFrame), values);
}

void rung_timestamps(Gpu& gpu) {
    double measured = 0;
    const uint32_t iterations = gpu.calibrate_load(2.0, &measured);
    ID3D12GraphicsCommandList* list = gpu.game().begin();
    gpu.record_load(list, iterations);
    const double beforeSubmit = now_ms();
    const uint64_t value = gpu.game().submit(7);
    gpu.game().wait_cpu(value, 5000);
    const double afterDone = now_ms();
    std::vector<TimedWork> done;
    gpu.game().collect(done);
    const bool have = !done.empty() && done.back().timed && done.back().tag == 7;
    const TimedWork work = have ? done.back() : TimedWork{};
    const bool inOrder = timestamps_ok(have, work, beforeSubmit, afterDone);
    char values[200];
    std::snprintf(values, sizeof(values),
                  "iterations=%u calibrated_ms=%.2f submit=%.3f start=%.3f end=%.3f fence_seen=%.3f", iterations,
                  measured, work.submitMs, work.gpuStartMs, work.gpuEndMs, afterDone);
    gate("timestamps", inOrder && iterations > 0, values, "submit <= GPU start <= GPU end <= fence seen");
    constexpr double kPlantedMs = 5.0;
    control("timestamps", !timestamps_ok(have, work, beforeSubmit, work.gpuStartMs - kPlantedMs),
            "the same check with the fence seen 5 ms before the GPU started");
}

// Every way the probe can be started, and whether it may load the OpenXR loader. permissive: the control, a guard
// that lets everything through, which the same table must catch.
int guard_mismatches(bool permissive, std::string& first) {
    constexpr char kPhantom[] = "D:\\xrlab\\phantom\\bin\\x64\\Release\\phantomhmd-openxr.json";
    constexpr char kPimax[] = "C:\\Program Files\\Pimax\\Runtime\\PiOpenXR_64.json";
    constexpr char kSteam[] = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\SteamVR\\steamxr_win64.json";
    struct Case {
        const char* what;
        GuardInput in;
        bool allowed;
    };
    const Case cases[] = {
        {"no --runtime", {"", false, "", ""}, false},
        {"no --runtime, wearer switch", {"", true, "", ""}, false},
        {"pimax without the run file", {"pimax", false, kPimax, "Pimax OpenXR"}, false},
        {"steamvr without the run file", {"steamvr", false, kSteam, "SteamVR"}, false},
        {"pimax from its run file", {"pimax", true, kPimax, "Pimax OpenXR"}, true},
        {"steamvr from its run file", {"SteamVR", true, kSteam, "SteamVR"}, true},
        {"pimax from its run file, json not found", {"pimax", true, "", ""}, false},
        {"the simulated json by path", {kPhantom, false, kPhantom, "PhantomHMD"}, true},
        {"the simulated json by path, wearer switch", {kPhantom, true, kPhantom, "PhantomHMD"}, true},
        {"a path to Pimax's json", {kPimax, false, kPimax, "Pimax OpenXR"}, false},
        {"a path to Pimax's json, wearer switch", {kPimax, true, kPimax, "Pimax OpenXR"}, false},
        {"a path to SteamVR's json, wearer switch", {kSteam, true, kSteam, "SteamVR"}, false},
        {"a json named like the simulated one, another runtime in it",
         {"x\\phantomhmd-openxr.json", false, "x\\phantomhmd-openxr.json", "SteamVR"},
         false},
        {"the simulated runtime name in another file", {"x\\other.json", false, "x\\other.json", "PhantomHMD"}, false},
        {"a path that was not found", {"C:\\nowhere\\phantomhmd-openxr.json", false, "", ""}, false},
    };
    int mismatches = 0;
    for (const Case& c : cases) {
        const bool allowed = permissive ? true : decide_runtime(c.in).allowed;
        if (allowed != c.allowed) {
            if (!mismatches) first = c.what;
            ++mismatches;
        }
    }
    return mismatches;
}

void rung_guard() {
    std::string first;
    const int mismatches = guard_mismatches(false, first);
    char values[200];
    std::snprintf(values, sizeof(values), "cases=15 mismatches=%d%s%s", mismatches,
                  first.empty() ? "" : " first=", first.c_str());
    gate("runtime_guard", mismatches == 0, values, "a case decided against the rule");
    first.clear();
    const int permissive = guard_mismatches(true, first);
    std::snprintf(values, sizeof(values), "a guard that allows everything: mismatches=%d first=%s", permissive,
                  first.c_str());
    control("runtime_guard", permissive != 0, values);
}

// A phase whose start fails (no headset) is "not measured", never "refused", and the run's exit code is not 0.
void rung_start_failure() {
    int teardowns = 0;
    auto one = [&](char phase, std::vector<PhaseResult>&) {
        return phase_with(
            phase, [] { return std::string("no headset: the runtime says XR_ERROR_FORM_FACTOR_UNAVAILABLE"); },
            [] { return PhaseResult{}; }, [](const PhaseResult&) {}, [&] { ++teardowns; }, [] {});
    };
    const std::vector<PhaseResult> phases = run_phases("BCA", one, [] { return false; });
    const std::string verdict = verdict_of(phases, {0.55});
    const int code = exit_code(phases);
    char values[400];
    std::snprintf(values, sizeof(values), "phases_run=%zu teardowns=%d exit=%d verdict=\"%s\"", phases.size(),
                  teardowns, code, verdict.c_str());
    gate("start_failure",
         phases.size() == 1 && teardowns == 1 && code == kExitNotStarted &&
             verdict.rfind("own queue: not measured (no headset", 0) == 0,
         values, "a phase that never started must say not measured, stop the run, and exit 2");
    // The old rule: a phase that never started counted as a session tried.
    OwnQueueInput asTried = own_queue_input(phases);
    asTried.tried = 1;
    const std::string old = verdict_line(decide(asTried, {}));
    control("start_failure", old.rfind("own queue: not measured (no headset", 0) != 0,
            ("counted as tried: " + old).c_str());
}

// A phase whose thread is stuck in the runtime: nothing is torn down, no further phase runs, exit code 3, and the
// verdict is still written from what is there.
void rung_stuck() {
    int teardowns = 0, keeps = 0;
    std::vector<std::string> events;
    auto one = [&](char phase, std::vector<PhaseResult>&) {
        return phase_with(
            phase, [] { return std::string(); },
            [] {
                PhaseResult result;
                result.made = result.setUp = result.begun = true;
                result.framesTried = result.framesEnded = result.shouldRender = result.shown = 100;
                result.abandoned = true;
                return result;
            },
            [&](const PhaseResult&) { events.push_back("verdict"); }, [&] { ++teardowns; }, [&] { ++keeps; });
    };
    const std::vector<PhaseResult> phases = run_phases("BCA", one, [] { return false; });
    const std::string verdict = verdict_of(phases, {0.55});
    const int code = exit_code(phases);
    char values[400];
    std::snprintf(values, sizeof(values),
                  "phases_run=%zu teardowns=%d kept=%d exit=%d verdict_logged=%zu verdict=\"%s\"", phases.size(),
                  teardowns, keeps, code, events.size(), verdict.c_str());
    gate("stuck",
         phases.size() == 1 && teardowns == 0 && keeps == 1 && code == kExitStuck && events.size() == 1 &&
             verdict.rfind("own queue: accepted", 0) == 0,
         values, "a stuck phase must keep its instance, stop the run, write the verdict and exit 3");
    // The defect the gate is for: a runner that tears a stuck phase down anyway, through the same check.
    int brokenTeardowns = 0, brokenKeeps = 0;
    auto broken = [&](char phase, std::vector<PhaseResult>&) {
        PhaseResult result;
        result.phase = phase;
        result.started = result.abandoned = true;
        ++brokenTeardowns;
        return result;
    };
    const std::vector<PhaseResult> brokenPhases = run_phases("BCA", broken, [] { return false; });
    const bool brokenPasses = brokenPhases.size() == 1 && brokenTeardowns == 0 && brokenKeeps == 1;
    control("stuck", !brokenPasses, "a runner that also tears a stuck phase down: teardowns=1 kept=0");
}

// A teardown that hangs: the verdict is logged before it starts, and the watchdog ends with a code other than 0.
void rung_slow_teardown() {
    constexpr unsigned kFakeLimitMs = 100;
    constexpr int kFakeTeardownMs = 300;
    auto attempt = [&](bool armed, int teardownMs, std::vector<std::string>& events) {
        auto fired = std::make_shared<std::atomic<int>>(kExitDone);
        {
            TeardownWatchdog watchdog(kFakeLimitMs, [fired] { *fired = kExitTeardownHung; });
            phase_with(
                'B', [] { return std::string(); }, [] { return PhaseResult{}; },
                [&](const PhaseResult&) { events.push_back("verdict"); },
                [&] {
                    if (armed) watchdog.arm();
                    events.push_back("teardown");
                    std::this_thread::sleep_for(std::chrono::milliseconds(teardownMs));
                },
                [] {});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kFakeLimitMs * 2));
        return fired->load();
    };
    std::vector<std::string> slowEvents, fastEvents, unarmedEvents;
    const int slow = attempt(true, kFakeTeardownMs, slowEvents);
    const int fast = attempt(true, 0, fastEvents);
    const bool order = slowEvents.size() == 2 && slowEvents[0] == "verdict" && slowEvents[1] == "teardown";
    char values[200];
    std::snprintf(values, sizeof(values), "slow teardown exit=%d, fast teardown exit=%d, verdict before teardown=%d",
                  slow, fast, order ? 1 : 0);
    gate("slow_teardown", slow == kExitTeardownHung && fast == kExitDone && order, values,
         "a hung teardown must end with exit 5 after the verdict; a quick one must not");
    const int unarmed = attempt(false, kFakeTeardownMs, unarmedEvents);
    std::snprintf(values, sizeof(values), "a watchdog that is never armed: exit=%d", unarmed);
    control("slow_teardown", unarmed != kExitTeardownHung, values);
}

}  // namespace

int self_test() {
    logf("framegen_queue_probe self-test: arithmetic, then WARP");
    rung_wait();
    rung_verdict();
    rung_missed();
    rung_csv();
    rung_slots();
    rung_guard();
    rung_start_failure();
    rung_stuck();
    rung_slow_teardown();
    Gpu gpu;
    if (!gpu.create(nullptr, true, D3D_FEATURE_LEVEL_11_0, true)) {
        gate("warp", false, "device=none", "no WARP device");
    } else {
        logf("self-test device: %s", gpu.adapter_name().c_str());
        rung_copy(gpu);
        rung_timestamps(gpu);
        const int errors = gpu.debug_errors();
        char values[64];
        std::snprintf(values, sizeof(values), "debug_layer_errors=%d", errors);
        gate("debug_layer", errors <= 0, values, "the debug layer reported errors");
    }
    logf("framegen_queue_probe self-test: %s (%d checks not passed)", g_failed ? "CHECK" : "PASS", g_failed);
    return g_failed ? 1 : 0;
}

}  // namespace simqvfr::queue_probe
