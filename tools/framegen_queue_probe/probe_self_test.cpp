// The queue probe's offline checks (--self-test): the wait arithmetic and verdict of probe_stats.h, and on WARP the
// path phase B takes on the GPU (game queue draws, our queue copies after a CPU fence wait) and the timestamps.
// Every rung logs "framegen_queue_probe gate <rung>: ... -> PASS|CHECK (...)" and its control "-> FAIL as it must".
#include "probe_gpu.h"
#include "probe_log.h"
#include "probe_stats.h"

#include <cmath>
#include <string>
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

// Frame 1 is queued behind frame 0 (not held); frame 2 starts 3 ms after its submit, inside our xrEndFrame.
std::vector<GameFrame> planted_frames() {
    return {{0, 0.0, 0.0, 5.0, true}, {1, 1.0, 5.0, 10.0, true}, {2, 20.0, 23.0, 28.0, true}};
}

void rung_wait() {
    const std::vector<CallWindow> calls = {{20.5, 22.0}};
    const WaitSummary good = summarize(planted_frames(), calls);
    char values[160];
    std::snprintf(values, sizeof(values), "waits_over_1ms=%zu in_calls=%zu max=%.2f", good.waitsOver1Ms,
                  good.waitsInCalls, good.waitMax);
    gate("wait", good.waitsOver1Ms == 1 && good.waitsInCalls == 1 && std::abs(good.waitMax - 3.0) < 1e-9, values,
         "one 3 ms wait inside a call was planted");
    const WaitSummary bad = summarize(planted_frames(), calls, true);
    std::snprintf(values, sizeof(values), "without the previous frame's end: waits_over_1ms=%zu", bad.waitsOver1Ms);
    control("wait", bad.waitsOver1Ms != 1, values);
}

LoadResult load_result(double pausedP90, double presentingP90, size_t frames) {
    LoadResult load;
    load.havePaused = load.havePresenting = true;
    load.paused.frames = load.presenting.frames = frames;
    load.paused.waitP90 = pausedP90;
    load.presenting.waitP90 = presentingP90;
    return load;
}

void rung_verdict() {
    const Verdict held = decide(2, 2, 2, 1000, 1000, {load_result(0.2, 3.5, 500), load_result(0.3, 0.4, 500)});
    const Verdict free = decide(2, 2, 2, 1000, 995, {load_result(0.2, 0.6, 500)});
    const Verdict refused = decide(2, 0, 0, 0, 0, {});
    const std::string values = verdict_line(held) + " | " + verdict_line(free) + " | " + verdict_line(refused);
    gate("verdict",
         held.held == "yes" && std::abs(held.heldMs - 3.3) < 1e-9 && held.ownQueue == "accepted" && free.held == "no" &&
             refused.ownQueue == "refused" && refused.held == "not measured",
         values.c_str(), "planted: held 3.3 ms; free 0.4 ms; a refused session");
    const Verdict few = decide(2, 2, 2, 1000, 1000, {load_result(0.2, 3.5, 5)});
    control("verdict", few.held != "yes", ("with 5 frames a load: " + verdict_line(few)).c_str());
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

// Low 16 bits of the pattern's frame number, from its blocks along the top-left (RGBA8, red channel).
uint32_t decode_frame(const std::vector<uint32_t>& pixels, uint32_t width) {
    uint32_t frame = 0;
    for (uint32_t bit = 0; bit < 16; ++bit)
        if ((pixels[12 * width + bit * 24 + 12] & 0xFF) > 128) frame |= 1u << bit;
    return frame;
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
    gate("copy", waited && frame == kFrame && red == 26 && green == 166 && blue == 51, values,
         "frame 0xA5C3 on green (26,166,51) expected");
    std::snprintf(values, sizeof(values), "the image before the copy: frame=0x%04X", decode_frame(before, kWidth));
    control("copy", decode_frame(before, kWidth) != kFrame, values);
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
    constexpr double kSlackMs = 1.0;  // the clock calibration's own error
    const bool inOrder = have && work.submitMs >= beforeSubmit && work.gpuStartMs >= work.submitMs - kSlackMs &&
                         work.gpuEndMs >= work.gpuStartMs && work.gpuEndMs <= afterDone + kSlackMs;
    char values[200];
    std::snprintf(values, sizeof(values),
                  "iterations=%u calibrated_ms=%.2f submit=%.3f start=%.3f end=%.3f fence_seen=%.3f", iterations,
                  measured, work.submitMs, work.gpuStartMs, work.gpuEndMs, afterDone);
    gate("timestamps", inOrder && iterations > 0, values, "submit <= GPU start <= GPU end <= fence seen");
    control("timestamps", !(have && work.gpuEndMs <= beforeSubmit), "the GPU's end placed before its submit");
}

}  // namespace

int self_test() {
    logf("framegen_queue_probe self-test: arithmetic, then WARP");
    rung_wait();
    rung_verdict();
    rung_missed();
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
