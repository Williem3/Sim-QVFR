// Offline check of the performance overlay (quad/osd.h): frame rate, pacing and headroom from frame
// times, which processor limits the frame, the rows' states, the [osd] round trip, and that the card
// draws with rounded, see-through corners.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <vector>

#include <windows.h>

#include "layer/report_queue.h"
#include "probe/cpu_load.h"
#include "quad/osd.h"
#include "quad/scene_window.h"
#include "quad/session_stint.h"
#include "test_util.h"

using namespace simqvfr;

namespace {

OsdInput steady(double intervalMs, double cpuMs, double gpuMs, double periodMs = 11.111) {
    OsdInput in;
    in.periodMs = periodMs;
    in.gpuMs = gpuMs;
    for (int i = 0; i < 45; ++i)
        in.frames.push_back({intervalMs, cpuMs});
    return in;
}

const OsdRow* row(const std::vector<OsdRow>& rows, const wchar_t* label) {
    for (const OsdRow& r : rows)
        if (r.label == label)
            return &r;
    return nullptr;
}

// A card's pixels as a bitmap to look at: RGBA over a dark grey (the card is see-through).
void save_card(const wchar_t* path, const std::vector<uint32_t>& pixels, int width = kOsdWidth) {
    FILE* f = _wfopen(path, L"wb");
    if (!f)
        return;
    const int w = width, h = static_cast<int>(pixels.size() / width);
    BITMAPFILEHEADER file{0x4D42, static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + w * h * 4), 0, 0,
                          sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
    BITMAPINFOHEADER info{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    fwrite(&file, sizeof(file), 1, f);
    fwrite(&info, sizeof(info), 1, f);
    for (const uint32_t p : pixels) {
        const double a = (p >> 24) / 255.0;
        const auto over = [a](uint32_t c) { return static_cast<uint8_t>(c * a + 40 * (1 - a)); };
        const uint8_t bgra[4] = {over((p >> 16) & 0xff), over((p >> 8) & 0xff), over(p & 0xff), 255};
        fwrite(bgra, 4, 1, f);
    }
    fclose(f);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    {  // A blocked reporter must not drain counters belonging to the next window.
        std::promise<void> entered, resume;
        auto release = resume.get_future();
        std::vector<std::vector<ThreadLoad>> delivered;
        layer::ReportQueue<CpuThreadWindow, 2> queue([&](CpuThreadWindow window) {
            if (delivered.empty()) {
                entered.set_value();
                release.wait();
            }
            delivered.push_back(cpu_load_threads(window, 1));
        });
        CpuThreadWindow counters{{{1, 100}, {2, 20}}, 2};
        const bool started = queue.submit(counters.take());
        check(started, "reports: accept first CPU snapshot");
        if (started) {
            entered.get_future().wait();
            check(counters.sums.empty() && !counters.samples, "reports: capture resets the CPU counters immediately");
            counters.sums[2] += 30;
            ++counters.samples;
            check(queue.submit(counters.take()), "reports: queue independent second CPU sample");
            counters.sums[1] += 90;
            ++counters.samples;
        }
        resume.set_value();
        queue.stop();
        check(delivered.size() == 2 && delivered[0].size() == 1 && delivered[1].size() == 1 &&
                  delivered[0][0].id == 1 && delivered[0][0].percent == 50 && delivered[1][0].id == 2 &&
                  delivered[1][0].percent == 30 && counters.samples == 1 && counters.sums.at(1) == 90,
              "reports: two CPU windows keep their own totals and denominator despite delayed processing");
    }
    {  // Hold the consumer while the queue fills. Nothing relies on the machine's speed.
        std::promise<void> entered, resume;
        auto release = resume.get_future();
        std::vector<int> delivered;
        layer::ReportQueue<std::unique_ptr<int>, 2> queue([&](std::unique_ptr<int> report) {
            if (*report == 1) {
                entered.set_value();
                release.wait();
            }
            delivered.push_back(*report);
        });
        const bool started = queue.submit(std::make_unique<int>(1));
        check(started, "reports: first window accepted");
        if (started) {
            entered.get_future().wait();
            check(queue.submit(std::make_unique<int>(2)) && queue.submit(std::make_unique<int>(3)),
                  "reports: preserve both windows behind a delayed consumer");
            auto overflow = std::make_unique<int>(4);
            check(!queue.submit(std::move(overflow)) && overflow && *overflow == 4,
                  "reports: a full queue refuses the newest snapshot without overwriting a window");
        }
        queue.close();  // with both pending windows still in the queue
        resume.set_value();
        queue.stop();
        check(delivered == std::vector<int>{1, 2, 3}, "reports: stop drains accepted windows once and in order");
        queue.stop();
        check(!queue.submit(std::make_unique<int>(5)), "reports: no work accepted after teardown");
    }
    {
        const OsdSummary s = osd_summary(steady(11.111, 5, 7));
        check(close_to(s.fps, 90, 0.1) && close_to(s.budgetMs, 11.111, 0.05) && s.missedPercent == 0 && close_to(s.jitterMs, 0, 0.05),
              "a steady 90 Hz frame: 90 fps, on budget, smooth");
        check(close_to(s.cpuHeadroom, 55, 0.1) && close_to(s.gpuHeadroom, 37, 0.1) && s.bound == OsdBound::None,
              "headroom is the budget left; neither processor limits");
    }
    {
        const OsdSummary s = osd_summary(steady(11.111, 4, 10.5));
        check(s.bound == OsdBound::Gpu, "GPU time near the budget with the CPU well under: GPU bound");
    }
    {
        const OsdSummary s = osd_summary(steady(13, 10.5, 11));
        check(s.bound == OsdBound::Cpu, "GPU time close to the CPU time (it waited for ACE): CPU bound");
        check(s.cpuHeadroom > 0 && s.cpuHeadroom < 10, "CPU headroom is small");
    }
    {
        OsdInput in = steady(11.111, 4, 10.5);
        in.gpuBusyPercent = 60;
        check(osd_summary(in).bound == OsdBound::None, "the GPU's busy share, when known, overrules the timestamps");
    }
    {
        OsdInput in = steady(22.222, 6, 15);
        in.fg = OsdFg::On;
        in.fgMultiplier = 2;
        const OsdSummary s = osd_summary(in);
        check(close_to(s.budgetMs, 22.222, 0.05) && s.missedPercent == 0 && s.bound == OsdBound::None,
              "frame generation 2x: ACE's budget is two refresh periods");
    }
    {
        OsdInput in = steady(11.111, 5, 7);
        for (int i = 0; i < 5; ++i)
            in.frames[i * 9].intervalMs = 22.222;
        const OsdSummary s = osd_summary(in);
        const std::vector<OsdRow> rows = osd_rows(in, s);
        const OsdRow* pacing = row(rows, L"Pacing");
        check(close_to(s.missedPercent, 100.0 * 5 / 45, 0.1) && pacing && pacing->tone == OsdTone::Bad &&
                  pacing->value.find(L"missed") != std::wstring::npos,
              "skipped frames show as missed in the pacing row");
    }
    {
        // A locked 90 as the CPU sees it: xrEndFrame's interval swings 1 ms either side of the period (a long one
        // followed by a short one); the runtime showed every frame on its refresh. All green, smooth.
        OsdInput in = steady(11.111, 5, 7);
        for (size_t i = 0; i < in.frames.size(); ++i) {
            in.frames[i].intervalMs = i % 2 ? 10.1 : 12.1;
            in.frames[i].refreshes = 1;
        }
        const OsdSummary s = osd_summary(in);
        const std::vector<OsdRow> rows = osd_rows(in, s);
        const OsdRow* pacing = row(rows, L"Pacing");
        const OsdRow* p90 = row(rows, L"Frame p90 / 1% low");
        check(s.missedPercent == 0 && pacing && pacing->tone == OsdTone::Good && pacing->value.find(L"Smooth") == 0 &&
                  p90 && p90->tone == OsdTone::Good,
              "a locked 90 with the CPU's interval 9% over every other frame: smooth, p90 green");
        // Without the display times the interval in whole budgets says the same.
        for (OsdFrame& f : in.frames)
            f.refreshes = 0;
        check(osd_summary(in).missedPercent == 0, "and without display times: 12.1 ms is still one refresh");
    }
    {
        // The display times say what the interval cannot: a frame handed in on time for a refresh the runtime had
        // already passed (a 2-period step) is missed, whatever its interval.
        OsdInput in = steady(11.111, 5, 7);
        for (OsdFrame& f : in.frames)
            f.refreshes = 1;
        in.frames[10].refreshes = 2;
        in.frames[20].refreshes = 3;
        const OsdSummary s = osd_summary(in);
        const OsdRow* pacing = row(osd_rows(in, s), L"Pacing");
        check(close_to(s.missedPercent, 100.0 * 2 / 45, 0.1) && pacing && pacing->tone == OsdTone::Warn,
              "two of 45 frames missed a refresh (by the display times): inconsistent, yellow");
    }
    {
        const int64_t period = 11'111'111, t = 1'000'000'000'000;
        check(osd_refreshes_between(t, t + period, period) == 1 && osd_refreshes_between(t, t + 2 * period, period) == 2 &&
                  osd_refreshes_between(t, t + 3 * period + 300'000, period) == 3 &&
                  osd_refreshes_between(t, t + period - 200'000, period) == 1,
              "display-time steps in whole periods, a prediction's drift aside");
        check(osd_refreshes_between(0, t, period) == 0 && osd_refreshes_between(t, t, period) == 0 &&
                  osd_refreshes_between(t, t + period, 0) == 0,
              "no previous frame, the same display time again, or no period: unknown");
        check(osd_refreshes(OsdFrame{12.1}, 11.111) == 1 && osd_refreshes(OsdFrame{22.4}, 11.111) == 2 &&
                  osd_refreshes(OsdFrame{30, -1, -1, -1, 1}, 11.111) == 1,
              "a frame's refreshes: its interval in whole budgets, the display times first when known");
    }
    {
        const OsdSummary s = osd_summary(steady(14, 3, 6));
        check(s.bound == OsdBound::Cpu, "frames over budget with an idle GPU: limited by the CPU");
    }
    {
        const OsdSummary s = osd_summary(steady(11.111, -1, -1));
        check(s.cpuMs < 0 && s.bound == OsdBound::Unknown, "no CPU or GPU time: the bound is unknown");
    }
    {
        OsdInput in = steady(11.111, 5, 7);
        in.vramUsed = 11ull << 30;
        in.vramBudget = 12ull << 30;
        in.gaze = OsdGaze::Tracking;
        in.fg = OsdFg::Starting;
        in.fgState = L"Waiting for guides";
        in.composeMs = 0.4;
        const std::vector<OsdRow> rows = osd_rows(in, osd_summary(in));
        const OsdRow* vram = row(rows, L"VRAM");
        const OsdRow* fg = row(rows, L"Frame generation");
        const OsdRow* gaze = row(rows, L"Eye tracking");
        const OsdRow* gpuParts = row(rows, L"GPU ms: game/FG/layer/rest");
        check(rows.size() == 9 && row(rows, L"Busiest game thread") && row(rows, L"Render thread") &&
                  row(rows, L"Frame p90 / 1% low"),
              "nine cells: three rows of three");
        const std::vector<OsdTile> tiles = osd_tiles(in, osd_summary(in));
        check(tiles.size() == 4 && tiles[0].value == L"90" && tiles[0].unit == L"fps" && tiles[0].detail == L"of 90 Hz" &&
                  tiles[1].value == L"11.1" && tiles[1].tone == OsdTone::Good && tiles[2].label == L"CPU" &&
                  tiles[2].detail == L"55% headroom" && tiles[3].value == L"7.0" && tiles[3].detail == L"37% headroom",
              "four tiles: frame rate, frame time, CPU and GPU with their headroom");
        check(vram && vram->value == L"11.0 / 12.0 GB" && vram->tone == OsdTone::Warn && close_to(vram->meter, 11.0 / 12, 0.05),
              "VRAM: used of the budget, with a meter, amber above 85%");
        check(fg && fg->pill && fg->value == L"Waiting for guides" && fg->tone == OsdTone::Warn,
              "frame generation not yet generating shows Cheeky's state");
        check(gaze && gaze->pill && gaze->value == L"Tracking" && gaze->tone == OsdTone::Good, "eye tracking badge");
        // Every eye tracking state: its badge text and colour. Runtime / RuntimeStill: the runtime composes the quad
        // views and its own foveated rendering moves the focus views (it tracks, not off), or has held them still.
        struct GazeBadge {
            OsdGaze gaze;
            const wchar_t* value;
            OsdTone tone;
        };
        const GazeBadge badges[] = {{OsdGaze::Off, L"Off", OsdTone::Neutral},
                                    {OsdGaze::Unavailable, L"Not available", OsdTone::Bad},
                                    {OsdGaze::Tracking, L"Tracking", OsdTone::Good},
                                    {OsdGaze::Partial, L"Partial", OsdTone::Warn},
                                    {OsdGaze::Lost, L"Lost", OsdTone::Bad},
                                    {OsdGaze::Runtime, L"Tracking | runtime", OsdTone::Good},
                                    {OsdGaze::RuntimeStill, L"Runtime | still", OsdTone::Warn}};
        bool badgesRight = true;
        for (const GazeBadge& b : badges) {
            OsdInput state = in;
            state.gaze = b.gaze;
            const std::vector<OsdRow> stateRows = osd_rows(state, osd_summary(state));
            const OsdRow* r = row(stateRows, L"Eye tracking");
            const bool right = r && r->pill && r->value == b.value && r->tone == b.tone;
            if (!right)
                std::printf("     eye tracking state %d: \"%ls\", tone %d\n", static_cast<int>(b.gaze), r ? r->value.c_str() : L"(no row)",
                            r ? static_cast<int>(r->tone) : -1);
            badgesRight &= right;
        }
        check(badgesRight, "each eye tracking state's badge, the runtime's tracking (quad views it composes) included");
        check(gpuParts && gpuParts->value == L"7.0 / — / 0.4 / —", "without the whole GPU's load: ACE's queue and the layer");
        in.fg = OsdFg::On;
        in.fgMultiplier = 2;
        in.fgOutputFps = 180;
        const std::vector<OsdTile> fgTiles = osd_tiles(in, osd_summary(in));
        check(fgTiles[0].value == L"180" && fgTiles[0].detail.find(L"game 90") == 0,
              "with frame generation the frame rate tile shows what the headset shows, and ACE's own");
    }
    {
        // Sim-QVFR's own frame generation: the game at 36 of 72 Hz on purpose, the slots between filled. Two refreshes
        // its budget (on pace, not "Pacing"), the frame rate tile the total and the real frames.
        OsdInput in = steady(27.778, 6, 15);
        in.periodMs = 13.889;
        in.refreshMs = 13.889;
        in.fg = OsdFg::On;
        in.fgOwn = true;
        in.fgMultiplier = 2;
        in.fgOutputFps = 71.6;
        in.fgRealFps = 36;
        const OsdSummary s = osd_summary(in);
        const std::vector<OsdTile> tiles = osd_tiles(in, s);
        check(close_to(s.budgetMs, 27.778, 0.05) && s.missedPercent == 0 && s.bound == OsdBound::None,
              "Sim-QVFR's frame generation: the game's half rate is on pace (two refreshes)");
        OsdInput shown = in;  // each game frame shown two refreshes after the last (display times): on time at 2x
        for (OsdFrame& f : shown.frames)
            f.refreshes = 2;
        shown.frames[3].refreshes = 4;  // one game frame a slot pair late
        const OsdSummary ss = osd_summary(shown);
        check(osd_refreshes(shown.frames[0], ss.budgetMs, ss.multiplier) == 1 &&
                  osd_refreshes(shown.frames[3], ss.budgetMs, ss.multiplier) == 2 &&
                  close_to(ss.missedPercent, 100.0 / static_cast<double>(shown.frames.size()), 0.01),
              "at 2x a game frame two refreshes on is on time (green), four late (yellow, missed)");
        check(tiles[0].value == L"72" && tiles[0].unit == L"total fps" && tiles[0].detail.find(L"36 real fps") == 0,
              "its frame rate tile: the total (measured) and the real frames");
    }
    // The whole GPU and ACE's threads (the layer's samplers): 2x frame generation at 90 Hz (a 22.2 ms budget).
    const auto measured = [](double intervalMs, double busyMs, double workMs, double waitMs, double gpuBusy,
                             double busiest) {
        OsdInput in;
        in.periodMs = 11.111;
        in.fg = OsdFg::On;
        in.fgMultiplier = 2;
        in.fgMs = 1.1;
        in.gpuMs = 19;
        in.composeMs = 0.4;
        in.gpuBusyPercent = gpuBusy;
        in.cpuBusiestPercent = busiest;
        for (int i = 0; i < 100; ++i)
            in.frames.push_back({intervalMs, busyMs, workMs, waitMs});
        return in;
    };
    {
        const OsdInput in = measured(22.222, 9, 12.5, 9.7, 98, 60);
        const OsdSummary s = osd_summary(in);
        check(s.gpuWhole && close_to(s.gpuMs, 0.98 * 22.222, 0.01) && close_to(s.gpuRestMs, 0.98 * 22.222 - 19 - 1.1 - 0.4, 0.01) &&
                  close_to(s.gpuFgMs, 1.1, 0.05) && s.bound == OsdBound::Gpu && s.gpuHeadroom < 3,
              "the whole GPU 98% busy: its time per frame, the rest beyond ACE, FG and the layer; GPU bound, ~2% left");
        const std::vector<OsdRow> rows = osd_rows(in, s);
        check(row(rows, L"GPU ms: game/FG/layer/rest")->value == L"19.0 / 1.1 / 0.4 / 1.3" &&
                  row(rows, L"Limited by")->value == L"GPU" && osd_tiles(in, s)[3].label == L"GPU (all work)",
              "the GPU row shows its parts; the tile says it is all the GPU's work");
        check(close_to(s.cpuMs, 12.5, 0.05) && close_to(s.cpuBusyMs, 9, 0.05) && close_to(s.cpuBlockedMs, 3.5, 0.05) &&
                  close_to(s.cpuThreadMs, 0.6 * 22.222, 0.01) && close_to(s.waitMs, 9.7, 0.05) &&
                  row(rows, L"Render thread")->value == L"9.0 busy | 3.5 blocked",
              "the render thread: 12.5 ms of work, 9 running and 3.5 blocked; the busiest thread 60% of the frame");
        check(s.cpuThreadOnPath && close_to(s.cpuFrameMs, 0.6 * 22.222, 0.01) &&
                  close_to(s.cpuHeadroom, (22.222 - 0.6 * 22.222) / 22.222 * 100, 0.1),
              "the thread's 13.3 ms and the 9.7 ms hold fit in the frame: on its path, the headroom from the busier");
    }
    {
        // Not held in xrWaitFrame (the frame waits on ACE's own threads): the busiest thread counts when longer.
        const OsdSummary s = osd_summary(measured(22.222, 9, 12.5, 0.2, 70, 80));
        check(s.cpuThreadOnPath && close_to(s.cpuFrameMs, 0.8 * 22.222, 0.01) &&
                  close_to(s.cpuHeadroom, (22.222 - 0.8 * 22.222) / 22.222 * 100, 0.1),
              "not held: CPU headroom from the busier of the render thread's work and the busiest thread");
        // 2x frame generation: a thread on the path at 95% of a 22.2 ms frame leaves a 1.1 ms hold, still CPU bound.
        const OsdSummary fg = osd_summary(measured(22.222, 4, 5, 1.2, 70, 95));
        check(fg.cpuThreadOnPath && fg.bound == OsdBound::Cpu && close_to(fg.cpuFrameMs, 0.95 * 22.222, 0.01),
              "frame generation: a thread at 95% with a 1.2 ms hold is on the path, CPU bound");
        // 90 Hz: a thread on the path at 85% (9.4 ms) leaves a 1.7 ms hold; its time sets the headroom, its row yellow.
        OsdInput at90 = measured(11.111, 4, 5, 1.7, 60, 85);
        at90.fg = OsdFg::Off;
        at90.fgMultiplier = 1;
        const OsdSummary s90 = osd_summary(at90);
        check(s90.cpuThreadOnPath && close_to(s90.cpuFrameMs, 0.85 * 11.111, 0.01) &&
                  row(osd_rows(at90, s90), L"Busiest game thread")->tone == OsdTone::Warn,
              "90 Hz: a thread at 85% with a 1.7 ms hold is on the path, 15% headroom, its row yellow");
        OsdInput unknown = measured(22.222, 9, 12.5, -1, 70, 80);
        check(osd_summary(unknown).cpuThreadOnPath && close_to(osd_summary(unknown).cpuFrameMs, 0.8 * 22.222, 0.01),
              "xrWaitFrame's hold unknown: the busiest thread counts, as before");
        OsdInput render = measured(22.222, 9, 12.5, 9.7, 70, 80);
        render.cpuBusiestIsRender = true;
        check(osd_summary(render).cpuThreadOnPath, "the render thread as the busiest is always on the frame's path");
    }
    {
        // A D3D11 game (LMU): no queue timestamps, so the game's part is its process's share of the GPU, the layer's
        // composition (timed by queries, and inside that share) taken out of it.
        OsdInput in = measured(22.222, 9, 12.5, 9.7, 90, 60);
        in.gpuMs = -1;
        in.gpuGamePercent = 80;
        const OsdSummary s = osd_summary(in);
        const double frame = 22.222;
        check(s.gpuWhole && close_to(s.gpuGameMs, 0.8 * frame - 0.4, 0.01) && close_to(s.gpuLayerMs, 0.4, 0.05) &&
                  close_to(s.gpuRestMs, 0.9 * frame - (0.8 * frame - 0.4) - 1.1 - 0.4, 0.01),
              "D3D11: game = its GPU share less the layer's composition; rest = whole less game, FG and layer");
        const std::wstring parts = row(osd_rows(in, s), L"GPU ms: game/FG/layer/rest")->value;
        check(parts.find(L"—") == std::wstring::npos, "D3D11: every GPU part filled in");
        in.composeMs = -1;
        in.fg = OsdFg::Off;
        const OsdSummary bare = osd_summary(in);
        check(close_to(bare.gpuGameMs, 0.8 * frame, 0.01) && close_to(bare.gpuRestMs, 0.1 * frame, 0.01),
              "D3D11 without the layer's time: the game's whole share, the rest the remainder");
        in.gpuGamePercent = 95;  // the share sampled a little above the busiest engine's total: capped at it
        check(close_to(osd_summary(in).gpuGameMs, 0.9 * frame, 0.01) && osd_summary(in).gpuRestMs >= 0,
              "D3D11: the game's share never exceeds the whole GPU");
    }
    check(osd_clock(0, 5) == L"12:05 AM" && osd_clock(9, 41) == L"9:41 AM" && osd_clock(12, 0) == L"12:00 PM" &&
              osd_clock(23, 59) == L"11:59 PM" && osd_clock(13, 7) == L"1:07 PM",
          "the clock: 12-hour, minutes padded, midnight and noon as 12");
    check(osd_clock(0, 5, true) == L"00:05" && osd_clock(9, 41, true) == L"09:41" && osd_clock(12, 0, true) == L"12:00" &&
              osd_clock(23, 59, true) == L"23:59" && osd_clock(13, 7, true) == L"13:07" && osd_clock(24, 60, true) == L"00:00",
          "the clock: 24-hour, hours and minutes padded, wrapped");
    {
        // Cheeky's layer gives ACE the doubled period (22.2 ms): with the headset's refresh known, the budget is
        // that refresh times the multiplier, not doubled again (the 44.4 ms that showed false headroom).
        OsdInput doubled = measured(22.4, 9, 12.6, 9.7, 71, 60);
        doubled.periodMs = 22.222;
        doubled.refreshMs = 11.111;
        const OsdSummary d = osd_summary(doubled);
        check(close_to(d.budgetMs, 22.222, 0.05) && close_to(d.refreshHz, 90, 0.01) &&
                  close_to(d.gpuHeadroom, (22.222 - 0.71 * 22.4) / 22.222 * 100, 0.1),
              "frame generation through Cheeky's layer: the budget is 22.2 ms (not 44.4), the refresh 90 Hz");
        OsdInput plain = doubled;
        plain.periodMs = 11.111;  // a runtime that gives ACE the refresh period itself
        check(close_to(osd_summary(plain).budgetMs, 22.222, 0.05), "the refresh period given as it is: multiplied once");
        // ACE held in xrWaitFrame yet 3% past its slot (43 fps of 45), neither processor full: pacing.
        OsdInput slip = doubled;
        for (OsdFrame& f : slip.frames)
            f.intervalMs = 22.9;
        check(osd_summary(slip).bound == OsdBound::Pacing, "held and 3% past the budget: pacing (under the 5% late mark)");
    }
    {
        check(osd_summary(measured(26, 9, 25.5, 0.3, 80, 60)).bound == OsdBound::Cpu,
              "over budget, barely held in xrWaitFrame, the GPU not full: CPU bound");
        check(osd_summary(measured(22.222, 9, 12, 0.3, 70, 97)).bound == OsdBound::Cpu,
              "a thread at a full core with the render thread not held: CPU bound, whatever the render thread shows");
        // The online report (2026-11): one thread at 96% of a core, frames on time, ~10 ms per frame in xrWaitFrame.
        // A spinner: not CPU bound, and the CPU tile the render thread's work, not 96% of the frame.
        const OsdInput spinner = measured(22.222, 4, 5, 10, 70, 96);
        const OsdSummary sp = osd_summary(spinner);
        check(sp.bound == OsdBound::None && !sp.cpuThreadOnPath && close_to(sp.cpuFrameMs, 5, 0.05) &&
                  osd_tiles(spinner, sp)[2].value == L"5.0" && row(osd_rows(spinner, sp), L"Busiest game thread")->tone ==
                                                                   OsdTone::Neutral,
              "a spinner at 96% while the display paces the frame: neither, CPU 5.0 ms, its row grey");
        bool bad = false;
        check(osd_menu_line(sp, bad).find(L"CPU 5.0 ms") != std::wstring::npos, "the menu line's CPU skips the spinner too");
        // Half rate (Varjo, SteamVR's motion smoothing) at 90 Hz: a game thread needs 12.2 ms a frame, more than the
        // 11.1 ms budget, so the runtime runs the game every other refresh (22.2 ms) and holds it 9 ms in xrWaitFrame.
        // The thread is at 55% of a core, far from full, yet it is what makes the frames late: CPU bound.
        OsdInput half = measured(22.222, 8, 9, 9, 50, 55);
        half.fg = OsdFg::Off;
        half.fgMultiplier = 1;
        const OsdSummary hs = osd_summary(half);
        check(close_to(hs.budgetMs, 11.111, 0.01) && hs.cpuThreadOnPath && hs.bound == OsdBound::Cpu &&
                  close_to(hs.cpuFrameMs, 0.55 * 22.222, 0.01) && hs.cpuHeadroom < 0,
              "half rate with a thread needing more than a budget per frame: CPU bound, its time counted, over");
        // The same half rate with the GPU at 90% (20 ms a frame, past the thread's 12.2): the GPU makes the frames
        // late, not the thread; under gpuFull's 95%, so pacing, never CPU.
        OsdInput halfGpu = half;
        halfGpu.gpuBusyPercent = 90;
        const OsdSummary hg = osd_summary(halfGpu);
        check(hg.cpuThreadOnPath && hg.bound != OsdBound::Cpu && hg.bound == OsdBound::Pacing,
              "half rate with the GPU slower than the thread (90% busy, thread 55%): not CPU bound");
        // The same half rate with every thread well within a budget: the runtime's own half rate, pacing.
        OsdInput halfPaced = half;
        halfPaced.cpuBusiestPercent = 30;
        for (OsdFrame& f : halfPaced.frames)
            f.waitMs = 14;
        check(osd_summary(halfPaced).bound == OsdBound::Pacing, "half rate with no thread over a budget: pacing");
        // A spinner while frames run late for another reason (half rate, the GPU at 88%): it doesn't fit beside the
        // hold, so it is off the path and the verdict is pacing, not CPU.
        OsdInput halfSpinner = half;
        halfSpinner.gpuBusyPercent = 88;
        halfSpinner.cpuBusiestPercent = 96;
        for (OsdFrame& f : halfSpinner.frames)
            f.waitMs = 10;
        const OsdSummary hsp = osd_summary(halfSpinner);
        check(!hsp.cpuThreadOnPath && hsp.bound == OsdBound::Pacing && close_to(hsp.cpuFrameMs, 9, 0.05),
              "a spinner during half rate: off the path, pacing, the CPU the render thread's work");
        const OsdInput paced = measured(26, 9, 12, 13, 80, 60);
        check(osd_summary(paced).bound == OsdBound::Pacing && osd_rows(paced, osd_summary(paced))[1].value == L"Pacing",
              "over budget, held in xrWaitFrame, neither processor full: pacing");
        check(osd_summary(measured(22.222, 9, 12, 10, 70, 60)).bound == OsdBound::None, "on budget with both to spare: neither");
    }
    {  // Late and not held in xrWaitFrame: a GPU-limited game isn't held either, and its engine counter reads under 95%
        const auto at90 = [&](double intervalMs, double busyMs, double workMs, double waitMs, double gpuBusy,
                              double busiest) {
            OsdInput in = measured(intervalMs, busyMs, workMs, waitMs, gpuBusy, busiest);
            in.fg = OsdFg::Off;
            in.fgMultiplier = 1;
            return in;
        };
        // A Quest 3 over Virtual Desktop at 90 Hz: 17.6 ms frames, 0.0 ms in xrWaitFrame, the GPU 90% busy (15.8 ms),
        // the render thread's work 7.7 ms.
        const OsdInput user = at90(17.6, 7, 7.7, 0.0, 90, 40);
        const OsdSummary us = osd_summary(user);
        const std::string reason = osd_bound_reason(us);
        check(close_to(us.budgetMs, 11.111, 0.01) && us.bound == OsdBound::Gpu && us.rule == OsdRule::GpuLate &&
                  reason.find("GPU 15.8 ms over the 11.1 ms budget, CPU 7.7 ms") != std::string::npos &&
                  row(osd_rows(user, us), L"Limited by")->value == L"GPU",
              "late, not held, the GPU's 15.8 ms past the budget and the CPU's 7.7: limited by the GPU");
        std::printf("osd gate gpu-late: bound=%d rule=%d reason=\"%s\" -> %s\n", static_cast<int>(us.bound),
                    static_cast<int>(us.rule), reason.c_str(),
                    us.bound == OsdBound::Gpu && us.rule == OsdRule::GpuLate ? "PASS" : "CHECK (not GPU late)");
        const OsdSummary fgLate = osd_summary(measured(30, 9, 12, 0.3, 90, 40));
        check(fgLate.bound == OsdBound::Gpu && fgLate.rule == OsdRule::GpuLate,
              "frame generation on: 27 ms of GPU against the 22.2 ms budget, late and not held: GPU");
        // The GPU past the budget too, but the CPU's work the longer: still the CPU.
        const OsdSummary cpuLonger = osd_summary(at90(20, 7, 18.5, 0.2, 70, 40));
        check(cpuLonger.bound == OsdBound::Cpu && cpuLonger.rule == OsdRule::CpuLate,
              "the GPU's 14 ms past the budget, the CPU's 18.5 the longer: CPU, rule CpuLate");
        std::printf("osd gate gpu-late control: bound=%d rule=%d (CPU the longer) -> %s\n",
                    static_cast<int>(cpuLonger.bound), static_cast<int>(cpuLonger.rule),
                    cpuLonger.bound == OsdBound::Gpu ? "CHECK (read GPU)" : "FAIL as it must");
        const OsdSummary full = osd_summary(measured(22.222, 9, 12.5, 9.7, 98, 60));
        check(full.bound == OsdBound::Gpu && full.rule == OsdRule::GpuFull && !osd_bound_reason(full).empty(),
              "98% busy: GPU, rule GpuFull");
        const OsdSummary held = osd_summary(measured(26, 9, 12, 13, 80, 60));
        check(held.bound == OsdBound::Pacing && held.rule == OsdRule::PacingHeld &&
                  osd_bound_reason(held).find("held 13.0 ms in xrWaitFrame") == 0,
              "held in xrWaitFrame and past the budget: pacing, rule PacingHeld");
        const OsdSummary neither = osd_summary(measured(22.222, 9, 12, 10, 70, 60));
        check(neither.bound == OsdBound::None && neither.rule == OsdRule::None && osd_bound_reason(neither).empty(),
              "neither: no rule, no reason");
        const OsdSummary cpuLate = osd_summary(measured(26, 9, 25.5, 0.3, 80, 60));
        check(cpuLate.rule == OsdRule::CpuLate, "the CPU-late case keeps its rule");
        // What the GPU must do inside one budget: the game's own per frame plus the rest's per refresh (gpu_need.h).
        check(close_to(gpu_need_ms(90, 84, 17.6, 11.111), 15.45, 0.01) &&
                  close_to(gpu_need_ms(90, -1, 17.6, 11.111), 0.9 * 17.6, 1e-9) &&
                  gpu_need_ms(-1, 84, 17.6, 11.111) == -1 && gpu_need_ms(90, 84, 0, 11.111) == -1 &&
                  close_to(gpu_need_ms(50, 80, 20, 10), gpu_need_ms(50, 50, 20, 10), 1e-9) &&
                  close_to(gpu_need_ms(60, 40, 11.111, 11.111), 0.6 * 11.111, 1e-9),
              "gpu need: the game's share per frame, the rest's per budget; unknown share the whole time; capped");
        // The user's case with the game's own share known (84% of the 90%): still the GPU, its two parts named.
        OsdInput userShare = user;
        userShare.gpuGamePercent = 84;
        const OsdSummary uss = osd_summary(userShare);
        check(uss.bound == OsdBound::Gpu && uss.rule == OsdRule::GpuLate &&
                  osd_bound_reason(uss).find("GPU 15.5 ms over the 11.1 ms budget (the game's 14.8 ms a frame + the "
                                             "rest's 0.7 ms a budget), CPU 7.7 ms") != std::string::npos,
              "the user's case with the game's share: GPU late, the game's and the rest's parts in the reason");
        // A CPU-limited game at two refreshes a frame: the whole GPU's 12.1 ms a frame counts the compositor twice; the
        // GPU's need inside one budget is 9.1 ms, under it: the CPU.
        OsdInput twoRefreshes = at90(22.222, 8, 10, 0.3, 54.5, 45);
        twoRefreshes.gpuGamePercent = 27.3;
        const OsdSummary tr = osd_summary(twoRefreshes);
        check(close_to(tr.gpuMs, 0.545 * 22.222, 0.01) && close_to(tr.gpuNeedMs, 9.09, 0.01) &&
                  tr.bound == OsdBound::Cpu && tr.rule == OsdRule::CpuLate,
              "a late CPU-limited frame: the compositor counted once a budget, the GPU's need under it: CPU");
        OsdInput twoNoShare = twoRefreshes;
        twoNoShare.gpuGamePercent = -1;
        const OsdSummary tn = osd_summary(twoNoShare);
        check(tn.bound == OsdBound::Gpu && tn.rule == OsdRule::GpuLate,
              "control: the game's share not known, the whole GPU's 12.1 ms a frame is used: GPU");
        std::printf("osd gate gpu-need control: bound=%d (the game's share not known) -> %s\n",
                    static_cast<int>(tn.bound), tn.bound == OsdBound::Gpu ? "FAIL as it must" : "CHECK (read not GPU)");
        // No CPU time at all (no render thread work, no busiest thread): never GPU late, the CPU as before.
        const OsdSummary noCpu = osd_summary(at90(17.6, -1, -1, 0.0, 90, -1));
        check(noCpu.cpuFrameMs < 0 && noCpu.rule != OsdRule::GpuLate && noCpu.bound == OsdBound::Cpu,
              "no CPU measure: no GPU-late verdict");
    }
    {
        OsdInput in = measured(22.222, 9, 12, 10, 70, 60);
        for (int i = 0; i < 10; ++i)
            in.frames[i * 10].intervalMs = 23.5;  // 6% over
        in.frames[50].intervalMs = 40;
        const OsdSummary s = osd_summary(in);
        check(close_to(s.missedPercent, 1, 0.05) && close_to(s.frameP90Ms, 23.5, 0.05) && close_to(s.low1Fps, 1000 / 40.0, 0.01),
              "frames 6% over still make their refresh, the 40 ms one missed one; p90 23.5 ms; the 1% low from the slowest");
    }
    {
        const std::wstring ini = (std::filesystem::temp_directory_path() / L"simqvfr_osd_test.ini").wstring();
        DeleteFileW(ini.c_str());
        check(read_osd_placement(ini.c_str()) == OsdPlacement{} && OsdPlacement{}.pitch == -25 && OsdPlacement{}.width == 19,
              "no [osd]: off, 25 degrees below the centre, 19 degrees");
        const OsdPlacement p{true, -20, -8, 22};
        check(write_osd_placement(ini.c_str(), p) && read_osd_placement(ini.c_str()) == p,
              "[osd] round trip, negative degrees included");
        WritePrivateProfileStringW(L"osd", L"width", L"99", ini.c_str());
        check(read_osd_placement(ini.c_str()).width == kOsdWidthMax, "the width is clamped");
        WritePrivateProfileStringW(L"osd", L"yaw", L"-90", ini.c_str());
        check(read_osd_placement(ini.c_str()).yaw == -kOsdYawMax, "and so is the yaw");
        // The clock: its own section, off by default, low on the right.
        check(read_clock_placement(ini.c_str()) == ClockPlacement{} && !ClockPlacement{}.enabled && ClockPlacement{}.yaw > 0 &&
                  !ClockPlacement{}.hour24,
              "no [clock]: off, low on the right, 12-hour");
        const ClockPlacement c{true, -30, 12, 10, true};
        check(write_clock_placement(ini.c_str(), c) && read_clock_placement(ini.c_str()) == c &&
                  read_osd_placement(ini.c_str()).yaw == -kOsdYawMax,
              "[clock] round trip (24-hour too), [osd] untouched");
        WritePrivateProfileStringW(L"clock", L"width", L"1", ini.c_str());
        WritePrivateProfileStringW(L"clock", L"pitch", L"80", ini.c_str());
        const ClockPlacement clamped = read_clock_placement(ini.c_str());
        check(clamped.width == kClockWidthMin && clamped.pitch == kClockPitchMax, "the clock's width and pitch are clamped");
        DeleteFileW(ini.c_str());
    }
    {
        // The clock's card: the time in white on the translucent card, its corners clear.
        const std::vector<uint32_t> pixels = draw_clock_panel(osd_clock(21, 47));
        bool white = false;
        for (uint32_t p : pixels)
            white |= (p & 0xff) > 0xe0 && ((p >> 8) & 0xff) > 0xe0 && ((p >> 16) & 0xff) > 0xe0;
        const auto alpha = [&](int x, int y) { return pixels[static_cast<size_t>(y) * kClockWidth + x] >> 24; };
        bool clearIsBlack = true;  // premultiplied: no colour where nothing shows (the corners)
        for (uint32_t p : pixels)
            clearIsBlack &= (p >> 24) != 0 || (p & 0xffffff) == 0;
        const int w = kClockWidth - 1, h = kClockHeight - 1;
        check(pixels.size() == static_cast<size_t>(kClockWidth) * kClockHeight && white && alpha(0, 0) == 0 &&
                  alpha(w, 0) == 0 && alpha(0, h) == 0 && alpha(w, h) == 0 && clearIsBlack &&
                  alpha(kClockWidth / 2, kClockHeight / 2) > 0xc0 && (kClockWidth * 4) % 256 == 0,
              "the clock's card: white text, all four corners clear and black, opaque middle; its rows fit the D3D12 "
              "copy's pitch");
        check(panel_rgba(0xffffff, 0xff) == 0xffffffff && panel_rgba(0x1c1c1e, 0) == 0 &&
                  (panel_rgba(0xffffff, 0x80) & 0xff) > 0x80 && (panel_rgba(0xffffff, 0x80) >> 24) == 0x80,
              "panel_rgba: opaque kept, clear is black, half alpha premultiplied in linear light (brighter than half in sRGB)");
    }
    // SIMQVFR_OSD_SAVE=<file.bmp>: the card with every cell filled, as a bitmap to look at.
    if (wchar_t path[MAX_PATH] = {}; GetEnvironmentVariableW(L"SIMQVFR_OSD_SAVE", path, MAX_PATH)) {
        const OsdInput in = measured(24.6, 9.1, 12.5, 10.9, 97, 64);
        OsdInput full = in;
        full.vramUsed = 13ull << 30;
        full.vramBudget = 15ull << 30;
        full.gaze = OsdGaze::Tracking;
        full.fgOutputFps = 81;
        full.cpuBusiestName = L"GameThread";
        full.multiView = OsdMultiView::Smvr;
        full.gaze = OsdGaze::Runtime;  // the rows whose separators the card shows: gaze, frame generation
        full.fg = OsdFg::On;
        full.fgAuto = true;
        full.fgMultiplier = 2;
        const OsdSummary s = osd_summary(full);
        std::vector<OsdFrame> history(150, OsdFrame{24.6});
        const std::vector<uint32_t> pixels =
            draw_osd_panel(s, history, osd_tiles(full, s), osd_rows(full, s), osd_badge(full), osd_clock(21, 47));
        save_card(path, pixels);
    }
    {
        OsdInput in = steady(11.111, 5, 7);
        const OsdSummary s = osd_summary(in);
        std::vector<OsdFrame> history(120, OsdFrame{11.1});
        history[60].intervalMs = 30;
        const std::vector<uint32_t> pixels = draw_osd_panel(s, history, osd_tiles(in, s), osd_rows(in, s));
        const auto alpha = [&](int x, int y) { return pixels[static_cast<size_t>(y) * kOsdWidth + x] >> 24; };
        bool text = false;
        for (int y = 30; y < 100 && !text; ++y)
            for (int x = 36; x < 200; ++x)
                text |= (pixels[static_cast<size_t>(y) * kOsdWidth + x] & 0xff) > 0xc0;  // the white frame rate
        check(pixels.size() == static_cast<size_t>(kOsdWidth) * kOsdHeight && alpha(0, 0) == 0 &&
                  alpha(kOsdWidth - 1, kOsdHeight - 1) == 0 && alpha(kOsdWidth / 2, kOsdHeight / 2) > 0xc0 && text,
              "the card: rounded transparent corners, translucent body, the frame rate drawn");
    }
    {
        // The multi-view badge: its words and colours, and drawn in the CPU tile's label row only (the rest of the card
        // the same as without it: clear of the labels and numbers, the GPU tile's long label among them).
        OsdInput in = measured(24.6, 9.1, 12.5, 10.9, 97, 64);
        const auto badge = [&](OsdMultiView v) {
            in.multiView = v;
            return osd_badge(in);
        };
        const OsdRow none = badge(OsdMultiView::None), mvr = badge(OsdMultiView::Mvr), smvr = badge(OsdMultiView::Smvr),
                     fallback = badge(OsdMultiView::Fallback);
        check(none.value.empty() && mvr.value == L"MVR" && mvr.tone == OsdTone::Good && mvr.pill &&
                  smvr.value == L"SMVR" && smvr.tone == OsdTone::Good && fallback.value == L"Fallback" &&
                  fallback.tone == OsdTone::Warn,
              "the multi-view badge: none without a multi-view path, MVR and SMVR green, Fallback yellow");
        const OsdRow eyesOnly = badge(OsdMultiView::EyesOnly);
        check(eyesOnly.value == L"Eyes only" && eyesOnly.tone == OsdTone::Warn && eyesOnly.pill,
              "the multi-view badge: Eyes only, yellow, while no focus views are being made");
        in.dlss = true;
        const OsdRow withDlss = badge(OsdMultiView::Mvr), noneWithDlss = badge(OsdMultiView::None);
        in.dlss = false;
        check(withDlss.value == L"MVR + DLSS" && withDlss.tone == OsdTone::Good && noneWithDlss.value.empty(),
              "the multi-view badge says DLSS while it evaluates views (MVR + DLSS), nothing without a multi-view path");
        in.dlss = true;
        in.upscaler = L"FSR4";
        const OsdRow withFsr = badge(OsdMultiView::Smvr);
        in.upscaler = L"FSR3.1";
        const OsdRow withFsr3 = badge(OsdMultiView::Mvr);
        in.dlss = false;
        in.upscaler = L"DLSS";
        check(withFsr.value == L"SMVR + FSR4" && withFsr3.value == L"MVR + FSR3.1",
              "the multi-view badge names AMD FSR's version where it runs instead (SMVR + FSR4, MVR + FSR3.1)");
        const OsdSummary s = osd_summary(in);
        const std::vector<OsdFrame> history(120, OsdFrame{11.1});
        const std::vector<uint32_t> plain = draw_osd_panel(s, history, osd_tiles(in, s), osd_rows(in, s), none);
        const std::vector<uint32_t> with = draw_osd_panel(s, history, osd_tiles(in, s), osd_rows(in, s), fallback);
        int inside = 0, outside = 0;
        for (int y = 0; y < kOsdHeight; ++y)
            for (int x = 0; x < kOsdWidth; ++x) {
                const size_t i = static_cast<size_t>(y) * kOsdWidth + x;
                const bool corner = x >= 590 && x < 750 && y < 60;  // the CPU tile's label row, right of "CPU"
                if (plain[i] != with[i])
                    ++(corner ? inside : outside);
            }
        char what[160];
        std::snprintf(what, sizeof(what), "the badge drawn in the CPU tile's label row (%d pixels), nothing else changed (%d)",
                      inside, outside);
        check(inside > 300 && outside == 0, what);
        // The clock: only the graph row changes (the clock at its right end, the graph shorter), nothing above or below.
        const std::vector<uint32_t> clocked =
            draw_osd_panel(s, history, osd_tiles(in, s), osd_rows(in, s), none, osd_clock(21, 47));
        int clockText = 0, elsewhere = 0;
        for (int y = 0; y < kOsdHeight; ++y)
            for (int x = 0; x < kOsdWidth; ++x) {
                const size_t i = static_cast<size_t>(y) * kOsdWidth + x;
                if (plain[i] == clocked[i])
                    continue;
                if (y >= 166 && y < 226)  // the graph's row
                    clockText += x >= kOsdWidth - 36 - 110;
                else
                    ++elsewhere;
            }
        std::snprintf(what, sizeof(what), "the clock drawn at the graph's right end (%d pixels), nothing outside its row (%d)",
                      clockText, elsewhere);
        check(clockText > 200 && elsewhere == 0, what);
    }
    {
        const std::vector<uint32_t> pixels =
            draw_notice_panel(L"Sim-QVFR is off", {L"This Assetto Corsa EVO build isn’t one Sim-QVFR supports, so the "
                                                       L"game runs as normal, without foveated rendering.",
                                                       L"Look for an Sim-QVFR release for the new build."});
        bool yellow = false, white = false;
        for (int y = 40; y < 104; ++y)  // the title: yellow (red and green high, blue low)
            for (int x = 64; x < 400; ++x) {
                const uint32_t p = pixels[static_cast<size_t>(y) * kOsdWidth + x];
                yellow |= (p & 0xff) > 0xc0 && ((p >> 8) & 0xff) > 0xb0 && ((p >> 16) & 0xff) < 0x60;
            }
        for (int y = 132; y < 220; ++y)  // the first paragraph: white
            for (int x = 64; x < 600; ++x)
                white |= (pixels[static_cast<size_t>(y) * kOsdWidth + x] & 0xffffff) ==
                         (panel_rgba(0xf5f5f7, 0xd9) & 0xffffff);  // kPrimary on the card, premultiplied
        check(pixels.size() == static_cast<size_t>(kOsdWidth) * kOsdHeight && (pixels[0] >> 24) == 0 && yellow && white,
              "the notice card: a yellow title, the first paragraph in white, rounded corners");
        if (wchar_t path[MAX_PATH] = {}; GetEnvironmentVariableW(L"SIMQVFR_NOTICE_SAVE", path, MAX_PATH))
            save_card(path, pixels);
    }
    {  // The headset menu's frame line: GPU, CPU, what is left of the budget, the missed share
        OsdSummary s;
        s.fps = 90;
        s.budgetMs = 11.1;
        s.gpuMs = 9.8;
        s.cpuMs = s.cpuFrameMs = 7.1;
        bool bad = true;
        check(osd_menu_line(s, bad) == L"GPU 9.8 ms · CPU 7.1 ms · 1.3 ms left · 0% missed" && !bad,
              "menu line: the times and the headroom");
        s.gpuMs = 11.9;
        s.missedPercent = 4;
        check(osd_menu_line(s, bad) == L"GPU 11.9 ms · CPU 7.1 ms · 0.8 ms over · 4% missed" && bad,
              "menu line: over the budget, in red");
        s.fps = 0;
        check(osd_menu_line(s, bad).empty(), "menu line: nothing before the overlay has frames");
    }
    {  // Only a measured views4 submission can exclude a window. Other reporting paths keep their stints.
        SceneWindow window;
        SessionStint st;
        const std::vector<float> fast(900, 10), slow(900, 30);
        int published = 0;
        const auto report = [&](const std::vector<float>& frames, bool menuOpen = false) {
            const uint64_t skipped = window.take();
            const bool exclude = scene_window_excluded(menuOpen, skipped);
            st.add(0, exclude, StintWindow{&frames, 10});
            if (!exclude && st.known())
                ++published;
            return skipped;
        };
        check(report(fast) == 0 && st.known(), "scene: an unsupported submission path retains baseline reporting");
        window.submit(true, SceneEvidence::Present);
        check(report(slow, true) == 0 && published == 1 && st.numbers().seconds == 9,
              "scene: the headset menu alone preserves the last record even with valid projections");
        for (int i = 0; i < 900; ++i)
            window.submit(true, SceneEvidence::Absent);
        check(report(slow) == 900 && st.numbers().seconds == 9, "scene: loading is left out of the stint");
        for (int i = 0; i < 899; ++i)
            window.submit(true, SceneEvidence::Present);
        window.submit(true, scene_record(true, true));
        check(report(slow) == 1 && st.numbers().seconds == 9, "scene: one eyes-only transition drops the window");
        window.submit(false, SceneEvidence::Absent);
        window.submit(true, scene_record(false, false));
        window.submit(true, scene_record(true, false));
        check(report(fast) == 0 && st.numbers().seconds == 18, "scene: a clean window recovers after the transition");
        const float atlas[4][4] = {{0, 0, .5f, .5f}, {.5f, 0, .5f, .5f},
                                    {0, .5f, .5f, .5f}, {.5f, .5f, .5f, .5f}};
        const float menu[4][4] = {{0, 0, .5f, 1}, {.5f, 0, .5f, 1},
                                   {.1f, .2f, .3f, .6f}, {.6f, .2f, .3f, .6f}};
        const float unknown[4][4] = {};
        check(scene_atlas(atlas) == SceneEvidence::Present && scene_atlas(menu) == SceneEvidence::Absent &&
                  scene_atlas(unknown) == SceneEvidence::Unknown,
              "scene: separate focus cells vs menu crops of the eyes, keeping unknown layouts eligible");
        SceneFrame fallback;
        fallback.observe(SceneEvidence::Absent);
        check(fallback.evidence == SceneEvidence::Absent, "scene: fixed-output eyes or a repeated image alone");
        fallback.observe(SceneEvidence::Unknown);
        window.submit(true, fallback.evidence);
        check(report(fast) == 0 && published == 3 && st.numbers().seconds == 27,
              "scene: an unfamiliar stereo layout keeps the window eligible");
        fallback.observe(scene_record(true, false));
        fallback.observe(SceneEvidence::Absent);
        check(fallback.evidence == SceneEvidence::Present,
              "scene: a valid stereo fallback counts even beside other projections");
    }
    {  // The session record's stint: whole stints, the menu's windows left out, a settings change a new one
        SessionStint st;
        const std::vector<float> fast(900, 11.111f), slow(900, 22.222f);
        const auto window = [](const std::vector<float>& v, double gpu) {
            return StintWindow{&v, 11.111, 0, 6.0, gpu, 80, 2};
        };
        st.add(0, false, window(fast, 9));
        st.add(0, true, window(slow, 20));  // the menu was open: not the drive's
        st.add(0, false, window(fast, 10));
        StintNumbers n = st.numbers();
        check(st.known() && n.index == 1 && std::fabs(n.fps - 90) < 0.1 && std::fabs(n.seconds - 20) < 0.1 &&
                  n.latePercent == 0 && std::fabs(n.gpuMs - 9.5) < 1e-6,
              "stint: two windows' frames, the menu's window left out, the GPU time frame-weighted");
        st.add(1, false, window(slow, 20));  // a settings change: this window straddles it, dropped
        check(!st.known() && st.numbers().index == 2, "stint: a change starts the next stint, its first window dropped");
        st.add(1, false, window(slow, 20));
        n = st.numbers();
        check(n.index == 2 && std::fabs(n.fps - 45) < 0.1 && n.latePercent == 100 && std::fabs(n.frameP90 - 22.222) < 1e-3,
              "stint: the new stint's own numbers");
        st.add(2, true, window(fast, 9));
        st.add(3, false, window(fast, 9));  // a stint with no windows of its own doesn't count
        check(st.numbers().index == 3, "stint: an empty stint keeps its number for the next");
        // A long stint: past the sample's size the frames are thinned evenly, the numbers stay the stint's.
        SessionStint longer;
        std::vector<float> mixed(900, 11.111f);
        for (size_t i = 0; i < mixed.size(); i += 5)
            mixed[i] = 22.222f;  // one frame in five slow
        for (int i = 0; i < 40; ++i)  // 36000 frames, past kMaxFrames
            longer.add(0, false, window(mixed, 9));
        n = longer.numbers();
        check(std::fabs(n.seconds - 36000 * (0.8 * 11.111 + 0.2 * 22.222) / 1000) < 0.5 &&
                  std::fabs(n.latePercent - 20) < 0.01 && std::fabs(n.frameP90 - 22.222) < 1e-3 &&
                  std::fabs(n.frameP50 - 11.111) < 1e-3,
              "stint: a long stint, its percentiles from an even sample");
        check(std::fabs(n.budgetMs - 11.111) < 1e-6 && n.threadMs == -1,
              "stint: without frame generation the budget is the display period; no thread time given, none");
    }
    {  // The session's verdict (session_limit): late frames whose GPU time passes the budget and the CPU's read GPU
        StintNumbers u;
        u.periodMs = u.budgetMs = 11.111;
        u.latePercent = 45.3;
        u.halfRatePercent = 0;
        u.cpuMs = 7.57;
        u.threadMs = 7.0;
        u.gpuMs = 14.44;
        u.gpuBusy = 88;
        const SessionLimit ul = session_limit(u);
        const std::string reason = session_limit_reason(u, ul);
        check(ul == SessionLimit::GpuLate && std::wstring(session_limit_text(ul)) == L"GPU" &&
                  reason.find("14.44") != std::string::npos && reason.find("11.11") != std::string::npos &&
                  reason.find("7.57") != std::string::npos,
              "session: 45% late, the GPU's 14.44 ms past the 11.11 ms budget and the CPU's 7.57: GPU");
        std::printf("session gate gpu-late: limit=%d text=%ls reason=\"%s\" -> %s\n", static_cast<int>(ul),
                    session_limit_text(ul), reason.c_str(),
                    ul == SessionLimit::GpuLate ? "PASS" : "CHECK (not GPU late)");
        const auto with = [&](auto change) {
            StintNumbers s = u;
            change(s);
            return session_limit(s);
        };
        check(with([](StintNumbers& s) { s.gpuBusy = 96; }) == SessionLimit::Gpu, "session: 96% busy: GPU");
        check(with([](StintNumbers& s) { s.cpuMs = 10.5; }) == SessionLimit::Cpu,
              "session: the render thread 10.5 ms of 11.1: CPU");
        check(with([](StintNumbers& s) { s.halfRatePercent = 8; }) == SessionLimit::HalfRate,
              "session: half rate 8% with the GPU over the budget: half rate first");
        const SessionLimit threadLonger = with([](StintNumbers& s) { s.threadMs = 16; });
        check(threadLonger == SessionLimit::Pacing,
              "session: the busiest thread's 16 ms past the GPU's: pacing, not GPU");
        std::printf("session gate gpu-late control: limit=%d (thread the longer) -> %s\n",
                    static_cast<int>(threadLonger),
                    threadLonger == SessionLimit::GpuLate ? "CHECK (read GPU)" : "FAIL as it must");
        check(with([](StintNumbers& s) {
                  s.gpuMs = 10.5;
                  s.latePercent = 20;
              }) == SessionLimit::Pacing,
              "session: the GPU within the budget, 20% late: pacing");
        check(with([](StintNumbers& s) { s.latePercent = 2; }) == SessionLimit::None, "session: 2% late: neither");
        check(with([](StintNumbers& s) { s.budgetMs = 0; }) == SessionLimit::GpuLate &&
                  with([](StintNumbers& s) { s.budgetMs = 22.222; }) == SessionLimit::Pacing,
              "session: no budget falls back to the period; a 22.2 ms budget the GPU's 14.4 ms fits");
        check(
            std::wstring(session_limit_text(SessionLimit::Cpu)) == L"CPU (render thread)" &&
                std::wstring(session_limit_text(SessionLimit::HalfRate)) ==
                    L"Pacing (the runtime ran the game at half rate)" &&
                std::wstring(session_limit_text(SessionLimit::Pacing)) == L"Pacing (frames late, neither saturated)" &&
                std::wstring(session_limit_text(SessionLimit::None)) == L"Neither (headroom)" &&
                std::wstring(session_limit_text(SessionLimit::Gpu)) == L"GPU",
            "session: the verdict's words unchanged (the launcher compares them)");
        // The GPU's need inside one budget (gpu_need.h) in place of its whole time per frame, when known.
        StintNumbers twoRefreshes = u;
        twoRefreshes.latePercent = 100;
        twoRefreshes.cpuMs = 8;
        twoRefreshes.threadMs = 10;
        twoRefreshes.gpuMs = 12.1;
        twoRefreshes.gpuNeedMs = 9.09;
        twoRefreshes.gpuBusy = 54.5;
        StintNumbers noNeed = twoRefreshes;
        noNeed.gpuNeedMs = -1;
        StintNumbers noCpu = u;
        noCpu.cpuMs = noCpu.threadMs = -1;
        noCpu.gpuNeedMs = 14;
        StintNumbers userNeed = u;
        userNeed.gpuNeedMs = 13.9;
        const std::string needReason = session_limit_reason(userNeed, session_limit(userNeed));
        check(session_limit(twoRefreshes) == SessionLimit::Pacing && session_limit(noNeed) == SessionLimit::GpuLate &&
                  session_limit(noCpu) == SessionLimit::Pacing && session_limit(userNeed) == SessionLimit::GpuLate &&
                  needReason.find("GPU 13.90 ms over the 11.11 ms budget (all its work 14.44 ms a frame)") !=
                      std::string::npos,
              "session: the need under the budget is not GPU (the whole time without it is); no CPU measure never "
              "GPU; the need and the whole time in the reason");
        std::printf("session gate gpu-need control: limit=%d (no need known) -> %s\n",
                    static_cast<int>(session_limit(noNeed)),
                    session_limit(noNeed) == SessionLimit::GpuLate ? "FAIL as it must" : "CHECK (not GPU late)");
    }
    {  // Frame generation in the stint: one generated frame per game frame, the game's frames two periods on time
        check(stint_frames_shown(450, 900) == 2 && stint_frames_shown(449, 900) == 1 &&
                  stint_frames_shown(0, 900) == 1 && stint_frames_shown(0, 0) == 1,
              "stint: frames shown 2 once half the window's frames or more are generated ones");
        const std::vector<float> twice(900, 22.222f), thrice(900, 33.333f);
        SessionStint fg2;
        fg2.add(0, false, StintWindow{&twice, 11.111, 0, 12, 18, 80, 2, 10, 900});
        StintNumbers n = fg2.numbers();
        check(n.latePercent == 0 && std::fabs(n.budgetMs - 22.222) < 1e-6 && n.threadMs == 10 &&
                  session_limit(n) == SessionLimit::None,
              "stint at 2x: 22.2 ms frames on time, the budget 22.2 ms, GPU 18 and CPU 12: neither");
        SessionStint fg3;
        fg3.add(0, false, StintWindow{&thrice, 11.111, 0, 12, 28, 80, 2, 10, 900});
        n = fg3.numbers();
        check(n.latePercent == 100 && session_limit(n) == SessionLimit::GpuLate,
              "stint at 2x: 33.3 ms frames late, the GPU's 28 ms past the 22.2 ms budget: GPU");
        SessionStint plain;
        plain.add(0, false, StintWindow{&twice, 11.111, 0, 12, 18, 80, 2, 10, 0});
        check(plain.numbers().latePercent == 100 && std::fabs(plain.numbers().budgetMs - 11.111) < 1e-6,
              "stint without generated frames: 22.2 ms frames late as before");
        const std::vector<float> mixed{10, 10, 20, 20, 20, 30};
        SessionStint transitioning;
        transitioning.add(0, false, StintWindow{&mixed, 10, 0, 6, 10, 70, 2, 6, 2});
        n = transitioning.numbers();
        check(std::fabs(n.latePercent - 100.0 / 3) < 1e-6 && std::fabs(n.budgetMs - 40.0 / 3) < 1e-6,
              "stint: two generated slots cover only two of three double intervals and never the triple interval");
        SessionStint dropped;
        dropped.add(0, false, StintWindow{&twice, 11.111, 0, 7, 15, 80, 2, 7, 899});
        check(std::fabs(dropped.numbers().latePercent - 100.0 / 900) < 1e-6,
              "stint: a missing generated frame still counts as a missed refresh in a 2x window");
        OsdInput optimizer = steady(22.222, 7, 15);
        optimizer.gpuBusyPercent = 80;
        for (auto& frame : optimizer.frames)
            frame.waitMs = 0;
        optimizer_cadence(optimizer, stint_generated(0, 45, 90), 90);
        const OsdSummary paced = osd_summary(optimizer);
        check(std::fabs(paced.budgetMs - 2000.0 / 90) < 1e-6 && paced.bound == OsdBound::None,
              "optimizer: paced 2x fits its two-refresh budget under 95 percent busy");
        optimizer_cadence(optimizer, 0, 90);
        check(osd_summary(optimizer).rule == OsdRule::GpuLate,
              "optimizer: back at 1x the same work exceeds the budget");
        optimizer_cadence(optimizer, 45, 0);
        check(std::fabs(osd_summary(optimizer).budgetMs - 22.222) < 1e-6,
              "optimizer: core 2x doubles the period when the display rate is unavailable");
        // The stint's GPU need: per window from its busy shares, mean interval and budget.
        const std::vector<float> late(900, 17.6f);
        SessionStint withShare, withoutShare, need2x;
        withShare.add(0, false, StintWindow{&late, 11.111, 0, 7.6, 15.8, 90, 2, 7, 0, 84});
        withoutShare.add(0, false, StintWindow{&late, 11.111, 0, 7.6, 15.8, 90, 2, 7, 0, -1});
        need2x.add(0, false, StintWindow{&twice, 11.111, 0, 12, 17.8, 80, 2, 10, 900, 70});
        check(std::fabs(withShare.numbers().gpuNeedMs - 15.45) < 0.01 &&
                  std::fabs(withoutShare.numbers().gpuNeedMs - 0.9 * 17.6) < 0.01 &&
                  std::fabs(need2x.numbers().gpuNeedMs - (0.7 * 22.222 + 0.1 * 22.222)) < 0.01,
              "stint: the GPU need from the game's share (15.45), the whole time without it (15.84), the 2x budget");
        check(stint_generated(450, 0, 0) == 450 && stint_generated(0, 900, 1800) == 900 &&
                  stint_generated(0, 900, 850) == 0 && stint_generated(10, 900, 905) == 15,
              "stint: generated frames from the engines' window counts, the paced engine's never below 0");
    }
    {  // The compact card ([osd] style=compact): frame rate, GPU, CPU from the full card's tiles, toned by the budget
        const OsdInput in = steady(11.111, 5, 7);
        const OsdSummary s = osd_summary(in);
        const std::vector<OsdTile> full = osd_tiles(in, s), compact = osd_compact_tiles(full);
        check(compact.size() == 3 && compact[0].value == full[0].value && compact[0].unit == full[0].unit &&
                  compact[1].label == full[3].label && compact[1].value == full[3].value &&
                  compact[2].label == full[2].label && compact[2].value == full[2].value,
              "compact: frame rate, GPU, CPU, their values and units the full card's");
        check(compact[0].tone == OsdTone::Good && compact[1].tone == OsdTone::Good && compact[2].tone == OsdTone::Good,
              "compact: on budget, all three green");
        const OsdInput late = steady(22.222, 20, 21);
        const std::vector<OsdTile> slow = osd_compact_tiles(osd_tiles(late, osd_summary(late)));
        check(slow.size() == 3 && slow[0].tone == OsdTone::Bad && slow[1].tone == OsdTone::Bad && slow[2].tone == OsdTone::Bad,
              "compact: half rate, every number red (the frame rate takes the frame time's tone)");
        // Frame generation's words come from the full card's tile: whatever it says ("total fps" on the framegen branch).
        std::vector<OsdTile> fg = full;
        fg[0].unit = L"total fps";
        fg[0].value = L"72";
        const std::vector<OsdTile> fgCompact = osd_compact_tiles(fg);
        check(fgCompact[0].value == L"72" && fgCompact[0].unit == L"total fps", "compact: the frame rate tile's text as given");
        check(osd_compact_tiles({}).empty() && osd_compact_tiles({full[0]}).size() == 1, "compact: fewer tiles, no crash");
        const std::vector<uint32_t> px = draw_osd_compact_panel(compact, L"9:47 PM");
        check(px.size() == static_cast<size_t>(kOsdCompactWidth) * kOsdCompactHeight && (px[0] >> 24) == 0 &&
                  (px[kOsdCompactWidth / 2 + kOsdCompactWidth * (kOsdCompactHeight / 2)] >> 24) > 0,
              "compact: its own size, rounded see-through corners, an opaque middle");
        check((kOsdCompactWidth * 4) % 256 == 0, "compact: its width fits the D3D12 upload's row pitch");
    }
    {  // [osd] style and look to show, [clock] look to show: round trips; defaults are today's cards
        const std::wstring ini = (std::filesystem::temp_directory_path() / L"simqvfr-osd-look.ini").wstring();
        DeleteFileW(ini.c_str());
        const OsdPlacement d = read_osd_placement(ini.c_str());
        const ClockPlacement dc = read_clock_placement(ini.c_str());
        check(!d.compact && !d.lookToShow && d.lookDim == 0 && !dc.lookToShow && dc.lookDim == 0,
              "style: defaults full, look to show off on both cards, hidden at 0%");
        OsdPlacement p;
        p.enabled = true;
        p.compact = true;
        p.lookToShow = true;
        p.lookDim = 0;
        ClockPlacement c;
        c.enabled = true;
        c.lookToShow = true;
        c.lookDim = 20;
        check(write_osd_placement(ini.c_str(), p) && read_osd_placement(ini.c_str()) == p &&
                  write_clock_placement(ini.c_str(), c) && read_clock_placement(ini.c_str()) == c,
              "style: both cards' settings written and read back, each its own");
        wchar_t style[16] = {};
        GetPrivateProfileStringW(L"osd", L"style", L"", style, 16, ini.c_str());
        check(std::wstring(style) == L"compact" && GetPrivateProfileIntW(L"osd", L"look_to_show", -1, ini.c_str()) == 1 &&
                  GetPrivateProfileIntW(L"osd", L"look_to_show_dim", -1, ini.c_str()) == 0 &&
                  GetPrivateProfileIntW(L"clock", L"look_to_show", -1, ini.c_str()) == 1 &&
                  GetPrivateProfileIntW(L"clock", L"look_to_show_dim", -1, ini.c_str()) == 20 &&
                  GetPrivateProfileIntW(L"overlay", L"look_to_show", -1, ini.c_str()) == -1,
              "style: the keys as documented ([osd] and [clock] look_to_show, look_to_show_dim; no [overlay])");
        WritePrivateProfileStringW(L"osd", L"look_to_show_dim", L"95", ini.c_str());
        WritePrivateProfileStringW(L"osd", L"style", L"Compact", ini.c_str());
        const OsdPlacement q = read_osd_placement(ini.c_str());
        check(q.lookDim == 60 && q.compact, "style: the dim clamped to 60%, the style's case ignored");
        DeleteFileW(ini.c_str());
        // The first test build's shared [overlay] keys: both cards start from them, their own keys win once written.
        WritePrivateProfileStringW(L"overlay", L"look_to_show", L"1", ini.c_str());
        WritePrivateProfileStringW(L"overlay", L"look_to_show_dim", L"30", ini.c_str());
        const OsdPlacement mo = read_osd_placement(ini.c_str());
        const ClockPlacement mc = read_clock_placement(ini.c_str());
        check(mo.lookToShow && mo.lookDim == 30 && mc.lookToShow && mc.lookDim == 30,
              "migration: [overlay] look_to_show and its dim carried to both cards");
        WritePrivateProfileStringW(L"clock", L"look_to_show", L"0", ini.c_str());
        check(!read_clock_placement(ini.c_str()).lookToShow && read_osd_placement(ini.c_str()).lookToShow,
              "migration: a card's own key wins over [overlay]");
        DeleteFileW(ini.c_str());
    }
    {  // The regulator's gauges: their own card beside the full one ([osd] regulator_gauges, on by default)
        const std::wstring ini = (std::filesystem::temp_directory_path() / L"simqvfr-osd-gauges.ini").wstring();
        DeleteFileW(ini.c_str());
        OsdPlacement p = read_osd_placement(ini.c_str());
        check(p.regulatorGauges, "regulator gauges: on by default");
        p.enabled = true;
        p.regulatorGauges = false;
        check(write_osd_placement(ini.c_str(), p) && read_osd_placement(ini.c_str()) == p &&
                  GetPrivateProfileIntW(L"osd", L"regulator_gauges", -1, ini.c_str()) == 0,
              "regulator gauges: off written to [osd] regulator_gauges and read back");
        DeleteFileW(ini.c_str());

        // Focus density 110% of a set 120% (cut 10), periphery 34% of 40% (cut 6); GPU 23.9 ms over its 22.0 ms limit.
        OsdInput in;
        in.regulatorOn = in.regulatorFocus = in.regulatorPeriphery = true;
        in.regulatorDensityPercent = 110;
        in.regulatorCutDensity = 10;
        in.regulatorPeripheryPercent = 34;
        in.regulatorCutPeriphery = 6;
        in.regulatorGpuMs = 23.9;
        in.regulatorLowerAboveMs = 22.0;
        in.regulatorRaiseBelowMs = 19.0;
        const OsdRegulatorCard lowering = osd_regulator_card(in);
        check(lowering.focus.regulated && lowering.focus.current == 110 && lowering.focus.target == 120 &&
                  lowering.focus.floor == 50 && lowering.periphery.target == 40 && lowering.periphery.floor == 20 &&
                  lowering.line == L"▼ lowering: GPU 23.9 > 22.0 ms" && lowering.lineTone == OsdTone::Warn,
              "regulator card: each gauge's value, target (now plus the cut) and floor; lowering over the limit");
        in.regulatorGpuMs = 15;
        const OsdRegulatorCard raising = osd_regulator_card(in);
        check(raising.line == L"▲ raising: GPU 15.0 < 19.0 ms" && raising.lineTone == OsdTone::Good,
              "regulator card: raising under the lower limit while a cut is left to win back");
        in.regulatorGpuMs = 20.5;
        check(osd_regulator_card(in).line == L"holding: GPU 20.5 ms" &&
                  osd_regulator_card(in).lineTone == OsdTone::Neutral,
              "regulator card: holding between the limits");
        OsdInput atTarget = in;
        atTarget.regulatorDensityPercent = 120;
        atTarget.regulatorPeripheryPercent = 40;
        atTarget.regulatorCutDensity = atTarget.regulatorCutPeriphery = 0;
        atTarget.regulatorGpuMs = 15;
        const OsdRegulatorCard full = osd_regulator_card(atTarget);
        check(full.focus.current == full.focus.target && full.line == L"holding: GPU 15.0 ms",
              "regulator card: at the set values under the lower limit it holds (nothing to win back)");
        in.regulatorGpuMs = -1;
        in.regulatorFocus = false;
        const OsdRegulatorCard older = osd_regulator_card(in);
        check(older.line.empty() && !older.focus.regulated && older.periphery.regulated,
              "regulator card: no line when the mod doesn't report its GPU time; an axis left alone not regulated");

        // Drawn: the focus gauge's fill (its centre, low in the gauge) yellow while below its target, green at it.
        const std::vector<uint32_t> low = draw_regulator_panel(lowering), top = draw_regulator_panel(full);
        const auto at = [](const std::vector<uint32_t>& px, int x, int y) {
            return px[static_cast<size_t>(y) * kRegulatorCardWidth + x];
        };
        const auto channel = [](uint32_t p, int shift) { return (p >> shift) & 0xff; };
        const uint32_t lowFill = at(low, kRegulatorCardWidth * 3 / 10, 350),
                       topFill = at(top, kRegulatorCardWidth * 3 / 10, 350);
        check(low.size() == static_cast<size_t>(kRegulatorCardWidth) * kOsdHeight && (low[0] >> 24) == 0 &&
                  channel(lowFill, 0) > 0x90 && channel(lowFill, 8) > 0x90 && channel(lowFill, 16) < 0x40 &&
                  channel(topFill, 8) > 0x90 && channel(topFill, 0) < 0x60,
              "regulator card: rounded clear corners; the focus gauge yellow below its target, green at it");
        // One image with the full card: the card at the left, a clear gap, the gauges at the right.
        const OsdInput cardIn = measured(24.6, 9.1, 12.5, 10.9, 97, 64);
        const OsdSummary cs = osd_summary(cardIn);
        const std::vector<uint32_t> cardPx =
            draw_osd_panel(cs, std::vector<OsdFrame>(150, OsdFrame{24.6}), osd_tiles(cardIn, cs), osd_rows(cardIn, cs));
        const std::vector<uint32_t> both = osd_image(cardPx, low), alone = osd_image(cardPx);
        const auto img = [](const std::vector<uint32_t>& px, int x, int y) {
            return px[static_cast<size_t>(y) * kOsdImageWidth + x] >> 24;
        };
        const int gaugeMid = kOsdWidth + kRegulatorCardGap + kRegulatorCardWidth / 2;
        check(both.size() == static_cast<size_t>(kOsdImageWidth) * kOsdHeight &&
                  img(both, kOsdWidth / 2, kOsdHeight / 2) > 0xc0 &&
                  img(both, kOsdWidth + kRegulatorCardGap / 2, kOsdHeight / 2) == 0 &&
                  img(both, gaugeMid, kOsdHeight / 2) > 0xc0 && img(alone, gaugeMid, kOsdHeight / 2) == 0 &&
                  osd_image(std::vector<uint32_t>(10)).empty() && (kOsdImageWidth * 4) % 256 == 0,
              "the image: card, clear gap, gauges (none without them); its rows fit the D3D12 upload's pitch");
        const std::vector<OsdRow> cardRows = osd_rows(cardIn, cs);
        check(std::none_of(cardRows.begin(), cardRows.end(),
                           [](const OsdRow& r) { return r.label.find(L"Regulator") != std::wstring::npos; }),
              "the regulator has no row in the card's grid any more (its gauges instead)");
        // SIMQVFR_OSD_GAUGES_SAVE=<prefix>: the card with the gauges, lowering and at the target, as bitmaps.
        if (wchar_t prefix[MAX_PATH] = {}; GetEnvironmentVariableW(L"SIMQVFR_OSD_GAUGES_SAVE", prefix, MAX_PATH)) {
            OsdInput look = measured(24.6, 9.1, 12.5, 10.9, 97, 64);
            look.vramUsed = 13ull << 30;
            look.vramBudget = 15ull << 30;
            look.gaze = OsdGaze::Runtime;
            look.fg = OsdFg::On;
            look.fgAuto = true;
            look.fgMultiplier = 2;
            look.fgOutputFps = 81;
            look.cpuBusiestName = L"GameThread";
            look.multiView = OsdMultiView::Smvr;
            const OsdSummary ls = osd_summary(look);
            const std::vector<uint32_t> card =
                draw_osd_panel(ls, std::vector<OsdFrame>(150, OsdFrame{24.6}), osd_tiles(look, ls), osd_rows(look, ls),
                               osd_badge(look), osd_clock(21, 47));
            save_card((std::wstring(prefix) + L"_lowering.bmp").c_str(), osd_image(card, low), kOsdImageWidth);
            save_card((std::wstring(prefix) + L"_target.bmp").c_str(), osd_image(card, top), kOsdImageWidth);
        }
    }
    {  // The overlay hotkey (Ctrl+Alt+P): off, compact, full, off; its place and look to show kept
        OsdPlacement p;
        p.yaw = 5;
        p.lookToShow = true;
        const OsdPlacement a = osd_hotkey_step(p), b = osd_hotkey_step(a), c = osd_hotkey_step(b);
        check(a.enabled && a.compact, "hotkey: off -> compact");
        check(b.enabled && !b.compact, "hotkey: compact -> full");
        check(!c.enabled && !c.compact, "hotkey: full -> off");
        check(osd_hotkey_step(c) == a && c.yaw == 5 && c.lookToShow, "hotkey: and round again, the rest kept");
        OsdPlacement full;
        full.enabled = true;
        check(!osd_hotkey_step(full).enabled, "hotkey: a full card on (as before this) goes off first");
    }
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
