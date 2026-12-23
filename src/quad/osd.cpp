#include "osd.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <iterator>

#include <windows.h>

#include "../ini.h"
#include "../lang.h"
#include "gpu_need.h"
#include "gpu_regulator.h"
#include "look_to_show.h"

namespace simqvfr {

namespace {

// Look to show before each card had its own ([overlay] look_to_show, look_to_show_dim, one test build): the default for
// both cards' keys, never written again.
int look_to_show_before(const wchar_t* ini, bool dim) {
    return ini_signed(ini, L"overlay", dim ? L"look_to_show_dim" : L"look_to_show", 0);
}

}  // namespace

OsdPlacement read_osd_placement(const wchar_t* ini) {
    const auto read = [ini](const wchar_t* key, int fallback) { return ini_signed(ini, L"osd", key, fallback); };
    OsdPlacement p;
    p.enabled = read(L"enabled", 0) != 0;
    p.yaw = std::clamp(read(L"yaw", p.yaw), -kOsdYawMax, kOsdYawMax);
    p.pitch = std::clamp(read(L"pitch", p.pitch), -kOsdPitchMax, kOsdPitchMax);
    p.width = std::clamp(read(L"width", p.width), kOsdWidthMin, kOsdWidthMax);
    p.abTable = read(L"ab_table", 0) != 0;
    wchar_t style[16] = {};
    GetPrivateProfileStringW(L"osd", L"style", L"full", style, static_cast<DWORD>(std::size(style)), ini);
    p.compact = _wcsicmp(style, L"compact") == 0;
    p.lookToShow = read(L"look_to_show", look_to_show_before(ini, false)) != 0;
    p.lookDim = std::clamp(read(L"look_to_show_dim", look_to_show_before(ini, true)), 0, kLookDimMax);
    p.regulatorGauges = read(L"regulator_gauges", 1) != 0;
    return p;
}

bool write_osd_placement(const wchar_t* ini, const OsdPlacement& p) {
    const auto put = [ini](const wchar_t* key, int value) {
        return ini_put(ini, L"osd", key, value);
    };
    return put(L"enabled", p.enabled ? 1 : 0) && put(L"yaw", p.yaw) && put(L"pitch", p.pitch) && put(L"width", p.width) &&
           put(L"ab_table", p.abTable ? 1 : 0) && ini_put(ini, L"osd", L"style", p.compact ? L"compact" : L"full") &&
           put(L"look_to_show", p.lookToShow ? 1 : 0) &&
           put(L"look_to_show_dim", std::clamp(p.lookDim, 0, kLookDimMax)) &&
           put(L"regulator_gauges", p.regulatorGauges ? 1 : 0);
}

ClockPlacement read_clock_placement(const wchar_t* ini) {
    const auto read = [ini](const wchar_t* key, int fallback) { return ini_signed(ini, L"clock", key, fallback); };
    ClockPlacement p;
    p.enabled = read(L"enabled", 0) != 0;
    p.yaw = std::clamp(read(L"yaw", p.yaw), -kClockYawMax, kClockYawMax);
    p.pitch = std::clamp(read(L"pitch", p.pitch), -kClockPitchMax, kClockPitchMax);
    p.width = std::clamp(read(L"width", p.width), kClockWidthMin, kClockWidthMax);
    p.hour24 = read(L"hour24", 0) != 0;
    p.lookToShow = read(L"look_to_show", look_to_show_before(ini, false)) != 0;
    p.lookDim = std::clamp(read(L"look_to_show_dim", look_to_show_before(ini, true)), 0, kLookDimMax);
    return p;
}

bool write_clock_placement(const wchar_t* ini, const ClockPlacement& p) {
    const auto put = [ini](const wchar_t* key, int value) { return ini_put(ini, L"clock", key, value); };
    return put(L"enabled", p.enabled ? 1 : 0) && put(L"yaw", p.yaw) && put(L"pitch", p.pitch) && put(L"width", p.width) &&
           put(L"hour24", p.hour24 ? 1 : 0) && put(L"look_to_show", p.lookToShow ? 1 : 0) &&
           put(L"look_to_show_dim", std::clamp(p.lookDim, 0, kLookDimMax));
}

namespace {

double headroom(double ms, double budget) { return budget > 0 && ms >= 0 ? (budget - ms) / budget * 100 : 0; }

// Per frame in xrWaitFrame, on average: the runtime held ACE (the display paced the frame, not ACE's own work).
constexpr double kHeldMs = 1.0;
// The busiest thread's time plus xrWaitFrame's hold, against the frame: more than this and the thread ran beside it.
constexpr double kOnPathSlack = 1.1;

OsdTone headroom_tone(double percent) {
    return percent >= 15 ? OsdTone::Good : percent >= 0 ? OsdTone::Warn : OsdTone::Bad;
}

std::wstring format(const wchar_t* pattern, double a, double b = 0) {
    wchar_t s[96];
    swprintf_s(s, pattern, a, b);
    return s;
}

}  // namespace

int osd_refreshes_between(int64_t previousNs, int64_t displayNs, int64_t periodNs) {
    if (previousNs <= 0 || periodNs <= 0 || displayNs <= previousNs)
        return 0;
    return static_cast<int>(std::max<long long>(1, std::llround(static_cast<double>(displayNs - previousNs) / periodNs)));
}

int osd_refreshes(const OsdFrame& f, double budgetMs, int multiplier) {
    if (f.refreshes > 0)
        return std::max(1, (f.refreshes + std::max(1, multiplier) - 1) / std::max(1, multiplier));
    return budgetMs > 0 ? static_cast<int>(std::max<long>(1, std::lround(f.intervalMs / budgetMs))) : 1;
}

OsdSummary osd_summary(const OsdInput& in) {
    OsdSummary s;
    double total = 0, cpuTotal = 0, workTotal = 0, busyTotal = 0, waitTotal = 0;
    size_t cpuFrames = 0, workFrames = 0, waitFrames = 0;
    for (const OsdFrame& f : in.frames) {
        total += f.intervalMs;
        if (f.cpuMs >= 0) {
            cpuTotal += f.cpuMs;
            ++cpuFrames;
        }
        if (f.workMs >= 0 && f.cpuMs >= 0) {
            workTotal += f.workMs;
            busyTotal += f.cpuMs;
            ++workFrames;
        }
        if (f.waitMs >= 0) {
            waitTotal += f.waitMs;
            ++waitFrames;
        }
    }
    const size_t n = in.frames.size();
    if (n && total > 0) {
        s.frameMs = total / static_cast<double>(n);
        s.fps = 1000.0 / s.frameMs;
        double squares = 0;
        for (const OsdFrame& f : in.frames)
            squares += (f.intervalMs - s.frameMs) * (f.intervalMs - s.frameMs);
        s.jitterMs = std::sqrt(squares / static_cast<double>(n));
        std::vector<double> sorted;
        for (const OsdFrame& f : in.frames)
            sorted.push_back(f.intervalMs);
        std::sort(sorted.begin(), sorted.end());
        const auto at = [&](double p) { return sorted[std::min(n - 1, static_cast<size_t>(p * static_cast<double>(n)))]; };
        s.frameP90Ms = at(0.9);
        s.low1Fps = at(0.99) > 0 ? 1000.0 / at(0.99) : 0;
    }
    // With frame generation running, ACE only has to deliver every multiplier-th displayed frame.
    // The budget: the headset's refresh period times the frame generation multiplier. A frame generator's layer
    // below may give ACE the multiplied period already, so with the refresh known the period is not multiplied again;
    // without it, the period is taken as the refresh's.
    const int multiplier = in.fg == OsdFg::On ? std::max(1, in.fgMultiplier) : 1;
    s.multiplier = multiplier;
    const double refreshMs = in.refreshMs > 0 ? in.refreshMs : in.periodMs;
    s.budgetMs = in.refreshMs > 0 ? std::max(in.periodMs, in.refreshMs * multiplier)
                 : in.periodMs > 0 ? in.periodMs * multiplier
                                   : 0;
    // Missed: the headset showed a frame again before this one (from the display times; the interval alone when they
    // are unknown). Not the interval past the budget: a frame handed in a little late still made its refresh.
    if (s.budgetMs > 0 && n) {
        size_t missed = 0;
        for (const OsdFrame& f : in.frames)
            missed += osd_refreshes(f, s.budgetMs, multiplier) >= 2;
        s.missedPercent = 100.0 * static_cast<double>(missed) / static_cast<double>(n);
    }
    s.refreshHz = refreshMs > 0 ? 1000.0 / refreshMs : 0;
    s.shownFps = in.fg == OsdFg::On && in.fgOutputFps > 0 ? in.fgOutputFps : s.fps;
    // CPU: the render thread's work per frame when known (else its CPU time), and the busiest thread's.
    if (workFrames) {
        s.cpuMs = workTotal / static_cast<double>(workFrames);
        s.cpuBusyMs = busyTotal / static_cast<double>(workFrames);
        s.cpuBlockedMs = std::max(0.0, s.cpuMs - s.cpuBusyMs);
    } else {
        s.cpuMs = cpuFrames ? cpuTotal / static_cast<double>(cpuFrames) : -1;
    }
    s.waitMs = waitFrames ? waitTotal / static_cast<double>(waitFrames) : -1;
    s.cpuThreadMs = in.cpuBusiestPercent >= 0 && s.frameMs > 0 ? in.cpuBusiestPercent / 100 * s.frameMs : -1;
    // A thread on the frame's path makes the render thread wait for it outside xrWaitFrame, so its time and
    // xrWaitFrame's hold fit in the frame together: what is left of a thread at 95% of a 22.2 ms budget is a 1.1 ms
    // hold. A thread whose time and the hold add up to more than the frame ran beside it, spinning: 96% of a core
    // read as 13.3 ms of 13.89 online (2026-11) with ~10 ms per frame in xrWaitFrame and every frame on time. The
    // same holds at half rate (the runtime holds a late game a whole refresh) and with frames over budget for other
    // reasons. kOnPathSlack covers the two windows' mismatch (the frames' half second, the thread's samples).
    s.cpuThreadOnPath = in.cpuBusiestIsRender || s.waitMs < 0 || s.cpuThreadMs < 0 ||
                        s.cpuThreadMs + s.waitMs <= kOnPathSlack * s.frameMs;
    s.cpuFrameMs = s.cpuThreadOnPath ? std::max(s.cpuMs, s.cpuThreadMs) : s.cpuMs;
    s.cpuHeadroom = headroom(s.cpuFrameMs, s.budgetMs);
    // GPU: the whole GPU's time per frame when its busy share is known; ACE's queue time otherwise.
    s.gpuGameMs = in.gpuMs;
    s.gpuLayerMs = in.composeMs;
    s.gpuFgMs = in.fg == OsdFg::On && in.fgMs >= 0 ? in.fgMs * std::max(0, in.fgMultiplier - 1) : -1;
    if (in.gpuBusyPercent >= 0 && s.frameMs > 0) {
        s.gpuWhole = true;
        s.gpuMs = in.gpuBusyPercent / 100 * s.frameMs;
        // No queue timestamps (a D3D11 game): the game's part from its process's share of the GPU, which also holds
        // the layer's composition (it runs in the game's process), taken out when timed.
        if (s.gpuGameMs < 0 && in.gpuGamePercent >= 0)
            s.gpuGameMs = std::max(0.0, std::min(in.gpuGamePercent, in.gpuBusyPercent) / 100 * s.frameMs -
                                            std::max(0.0, s.gpuLayerMs));
        s.gpuRestMs = std::max(0.0, s.gpuMs - std::max(0.0, s.gpuGameMs) - std::max(0.0, s.gpuFgMs) -
                                        std::max(0.0, s.gpuLayerMs));
    } else {
        s.gpuMs = in.gpuMs;
    }
    s.gpuHeadroom = headroom(s.gpuMs, s.budgetMs);
    if (s.budgetMs <= 0 || (s.cpuMs < 0 && s.gpuMs < 0 && in.gpuBusyPercent < 0))
        return s;
    // Direct signals, when the layer measures them: the whole GPU busy (95% or more: nothing left), the busiest
    // thread at a full core on the frame's path, or frames over budget with ACE barely held in xrWaitFrame (it was
    // late itself), or over budget with that thread needing more than a budget per frame (at half rate the runtime
    // holds the late game a whole refresh, so the thread is far from a full core). Over budget with neither: the
    // runtime or frame generation paces ACE.
    // Late and not held is not the CPU's alone: a GPU-limited game is not held in xrWaitFrame either, and Windows'
    // engine counter can read a saturated GPU under 95%. So such a frame is the GPU's when the work it must do inside
    // one budget (the game's own per frame plus the rest's per refresh: gpu_need.h) is past the budget and longer than
    // the CPU's time, and the CPU's otherwise (an unknown CPU time too).
    const bool over = s.frameMs > 1.05 * s.budgetMs;
    if (in.gpuBusyPercent >= 0 && (s.waitMs >= 0 || in.cpuBusiestPercent >= 0)) {
        const bool gpuFull = in.gpuBusyPercent >= 95;
        // At half rate the late frame is the thread's only when the GPU is not the slower of the two: the GPU's time
        // per frame (its busy share of the frame) also past a budget, and longer than the thread's, makes the GPU
        // the one the runtime waits for, even below gpuFull's 95% (a half-rate frame leaves the GPU idle part of it).
        const double gpuFrameMs = in.gpuBusyPercent / 100 * s.frameMs;
        const bool threadFull = in.cpuBusiestPercent >= 95 && s.cpuThreadOnPath;
        const bool threadOver = over && s.cpuThreadOnPath && s.cpuThreadMs > s.budgetMs && s.cpuThreadMs > gpuFrameMs;
        const bool lateItself = over && s.waitMs >= 0 && s.waitMs < kHeldMs && !gpuFull;  // not held: its own frame
        s.gpuNeedMs = gpu_need_ms(in.gpuBusyPercent, in.gpuGamePercent, s.frameMs, s.budgetMs);
        s.gpuNeedGameMs = gpu_need_game_ms(in.gpuBusyPercent, in.gpuGamePercent, s.frameMs);
        // ...and the GPU's need inside one budget past it and longer than the CPU's time.
        const bool gpuLate = lateItself && s.cpuFrameMs >= 0 && s.gpuNeedMs > s.budgetMs && s.gpuNeedMs > s.cpuFrameMs;
        const bool cpuFull = threadFull || threadOver || (lateItself && !gpuLate);
        // Held in xrWaitFrame and still past the budget, even by a little: something below ACE (the runtime,
        // frame generation) sets its pace, not its own work.
        const bool held = s.waitMs >= kHeldMs && s.frameMs > 1.01 * s.budgetMs;
        s.bound = gpuFull        ? OsdBound::Gpu
                  : cpuFull      ? OsdBound::Cpu
                  : gpuLate      ? OsdBound::Gpu
                  : over || held ? OsdBound::Pacing
                                 : OsdBound::None;
        s.rule = gpuFull      ? OsdRule::GpuFull
                 : threadFull ? OsdRule::CpuThreadFull
                 : threadOver ? OsdRule::CpuThreadOver
                 : cpuFull    ? OsdRule::CpuLate
                 : gpuLate    ? OsdRule::GpuLate
                 : held       ? OsdRule::PacingHeld
                 : over       ? OsdRule::PacingOver
                              : OsdRule::None;
        return s;
    }
    // The GPU time is an upper bound: it also counts the GPU waiting for ACE to submit (gpu_frame_timer.h).
    // So a GPU time close to the CPU time means the CPU held the GPU up. The GPU's busy share, when
    // known, says it directly.
    const double limit = 0.85 * s.budgetMs;
    const bool cpuHeld = s.cpuMs >= 0 && s.gpuMs >= 0 && s.cpuMs >= 0.9 * s.gpuMs;
    const bool gpu = in.gpuBusyPercent >= 0 ? in.gpuBusyPercent >= 90 : s.gpuMs >= limit && !cpuHeld;
    // A missed budget the GPU does not explain: ACE's CPU side (perhaps a thread other than the
    // render thread, whose time the CPU row shows).
    const bool missed = s.frameMs > 1.05 * s.budgetMs && s.gpuMs >= 0 && in.gpuBusyPercent < 90;
    const bool cpu = s.cpuMs >= limit || (s.gpuMs >= limit && cpuHeld) || missed;
    s.bound = gpu ? OsdBound::Gpu : cpu ? OsdBound::Cpu : OsdBound::None;
    s.rule = gpu ? OsdRule::GpuTime : cpu ? OsdRule::CpuTime : OsdRule::None;
    return s;
}

std::string osd_bound_reason(const OsdSummary& s) {
    char text[256] = {};
    switch (s.rule) {
    case OsdRule::None:
        return {};
    case OsdRule::GpuFull:
        snprintf(text, sizeof(text), "the whole GPU 95%% busy or more: %.1f ms of the %.1f ms frame", s.gpuMs,
                 s.frameMs);
        break;
    case OsdRule::CpuThreadFull:
        snprintf(text, sizeof(text), "a game thread at a full core on the frame's path: %.1f ms of the %.1f ms frame",
                 s.cpuThreadMs, s.frameMs);
        break;
    case OsdRule::CpuThreadOver:
        snprintf(text, sizeof(text),
                 "frames late: a game thread needs %.1f ms a frame, over the %.1f ms budget and the GPU's %.1f ms",
                 s.cpuThreadMs, s.budgetMs, s.gpuMs);
        break;
    case OsdRule::CpuLate:
        snprintf(text, sizeof(text), "frames late, not held in xrWaitFrame: CPU %.1f ms, GPU %.1f ms, budget %.1f ms",
                 s.cpuFrameMs, s.gpuNeedMs >= 0 ? s.gpuNeedMs : s.gpuMs, s.budgetMs);
        break;
    case OsdRule::GpuLate: {
        char parts[96] = {};  // the need's two parts, when the game's share is known
        if (s.gpuNeedGameMs >= 0)
            snprintf(parts, sizeof(parts), " (the game's %.1f ms a frame + the rest's %.1f ms a budget)",
                     s.gpuNeedGameMs, std::max(0.0, s.gpuNeedMs - s.gpuNeedGameMs));
        snprintf(text, sizeof(text),
                 "frames late, not held in xrWaitFrame: GPU %.1f ms over the %.1f ms budget%s, CPU %.1f ms",
                 s.gpuNeedMs, s.budgetMs, parts, s.cpuFrameMs);
        break;
    }
    case OsdRule::PacingOver:
        snprintf(text, sizeof(text),
                 "frames over the %.1f ms budget (%.1f ms) with neither the CPU (%.1f ms) nor the GPU (%.1f ms) "
                 "explaining it",
                 s.budgetMs, s.frameMs, s.cpuFrameMs, s.gpuMs);
        break;
    case OsdRule::PacingHeld:
        snprintf(text, sizeof(text), "held %.1f ms in xrWaitFrame and still past the %.1f ms budget (%.1f ms)",
                 s.waitMs, s.budgetMs, s.frameMs);
        break;
    case OsdRule::GpuTime:
        snprintf(text, sizeof(text), "the GPU's time near the budget: GPU %.1f ms, CPU %.1f ms, budget %.1f ms",
                 s.gpuMs, s.cpuMs, s.budgetMs);
        break;
    case OsdRule::CpuTime:
        snprintf(text, sizeof(text), "the CPU's time near the budget: CPU %.1f ms, GPU %.1f ms, budget %.1f ms",
                 s.cpuMs, s.gpuMs, s.budgetMs);
        break;
    }
    return text;
}

// The card's words in the player's language (lang.h): every text the card and the menu's frame line show (none of it
// is logged). Units, numbers, CPU / GPU / VRAM and product names stay as they are.
std::vector<OsdTile> osd_tiles(const OsdInput& in, const OsdSummary& s) {
    std::vector<OsdTile> tiles;
    {
        const bool own = in.fg == OsdFg::On && in.fgOwn;
        OsdTile t{lang::tr(L"Frame rate"), s.shownFps > 0 ? format(L"%.0f", s.shownFps) : L"—",
                  own ? lang::tr(L"total fps") : L"fps"};
        if (own && s.fps > 0)  // Sim-QVFR's frame generation: the frames shown, and how many of them are the game's
            t.detail = lang::trf(L"{fps} real fps | {hz} Hz",
                                 {{L"fps", format(L"%.0f", in.fgRealFps > 0 ? in.fgRealFps : s.fps)},
                                  {L"hz", format(L"%.0f", s.refreshHz)}});
        else if (in.fg == OsdFg::On && s.fps > 0)
            t.detail = lang::trf(L"game {fps} | {hz} Hz",
                                 {{L"fps", format(L"%.0f", s.fps)}, {L"hz", format(L"%.0f", s.refreshHz)}});
        else if (s.refreshHz > 0)
            t.detail = lang::trf(L"of {hz} Hz", {{L"hz", format(L"%.0f", s.refreshHz)}});
        tiles.push_back(t);
    }
    {
        OsdTile t{lang::tr(L"Frame time"), s.frameMs > 0 ? format(L"%.1f", s.frameMs) : L"—", L"ms"};
        if (s.frameMs > 0 && s.budgetMs > 0) {
            t.detail = lang::trf(L"target {ms} ms", {{L"ms", format(L"%.1f", s.budgetMs)}});
            t.tone = s.frameMs <= 1.05 * s.budgetMs ? OsdTone::Good : s.frameMs <= 1.25 * s.budgetMs ? OsdTone::Warn : OsdTone::Bad;
        }
        tiles.push_back(t);
    }
    const auto processor = [&](const wchar_t* label, double ms, double headroomPercent) {
        OsdTile t{label, ms >= 0 ? format(L"%.1f", ms) : L"—", ms >= 0 ? L"ms" : L""};
        if (ms >= 0 && s.budgetMs > 0) {
            t.detail = headroomPercent >= 0
                           ? lang::trf(L"{percent}% headroom", {{L"percent", format(L"%.0f", headroomPercent)}})
                           : lang::trf(L"{percent}% over", {{L"percent", format(L"%.0f", -headroomPercent)}});
            t.tone = headroom_tone(headroomPercent);
        }
        return t;
    };
    // The CPU's time per frame: the render thread's work or the busiest thread's, whichever is longer, the busiest
    // only when it can be on the frame's path (cpuFrameMs: the headroom's measure; the cells below show both).
    tiles.push_back(processor(L"CPU", s.cpuFrameMs, s.cpuHeadroom));
    OsdTile gpu = processor(s.gpuWhole ? lang::tr(L"GPU (all work)") : L"GPU", s.gpuMs, s.gpuHeadroom);
    if (s.gpuMs < 0 && in.gpuBusyPercent >= 0)  // no timestamps (not QVFR): the GPU's busy share
        gpu.detail = lang::trf(L"{percent}% busy", {{L"percent", format(L"%.0f", in.gpuBusyPercent)}});
    tiles.push_back(gpu);
    return tiles;
}

std::vector<OsdTile> osd_compact_tiles(const std::vector<OsdTile>& tiles) {
    // osd_tiles' order: frame rate, frame time, CPU, GPU.
    std::vector<OsdTile> compact;
    if (!tiles.empty()) {
        OsdTile fps = tiles[0];
        if (fps.tone == OsdTone::Neutral && tiles.size() > 1)  // the frame rate against its budget: the frame time's tone
            fps.tone = tiles[1].tone;
        compact.push_back(fps);
    }
    if (tiles.size() > 3)
        compact.push_back(tiles[3]);
    if (tiles.size() > 2)
        compact.push_back(tiles[2]);
    return compact;
}

std::vector<OsdRow> osd_rows(const OsdInput& in, const OsdSummary& s) {
    std::vector<OsdRow> rows;
    {
        OsdRow r{lang::tr(L"Pacing")};
        if (s.frameMs <= 0 || s.budgetMs <= 0) {
            r.value = L"—";
        } else {
            // Green smooth (under 1% of frames missed a refresh), yellow inconsistent (under 5%), red poor.
            const std::wstring missed = format(L"%.0f", s.missedPercent);
            r.value = (s.missedPercent < 1 ? std::wstring(lang::tr(L"Smooth"))
                                           : lang::trf(L"{percent}% missed", {{L"percent", missed}})) +
                      format(L"  ±%.1f ms", s.jitterMs);
            r.tone = s.missedPercent < 1 ? OsdTone::Good : s.missedPercent < 5 ? OsdTone::Warn : OsdTone::Bad;
        }
        rows.push_back(r);
    }
    {
        OsdRow r{lang::tr(L"Limited by")};
        r.pill = true;
        switch (s.bound) {
        case OsdBound::Gpu: r.value = L"GPU"; r.tone = OsdTone::Warn; break;
        case OsdBound::Cpu: r.value = L"CPU"; r.tone = OsdTone::Warn; break;
        case OsdBound::Pacing: r.value = lang::tr(L"Pacing"); r.tone = OsdTone::Warn; break;
        case OsdBound::None: r.value = lang::tr(L"Neither"); r.tone = OsdTone::Good; break;
        case OsdBound::Unknown: r.value = L"—"; r.pill = false; break;
        }
        rows.push_back(r);
    }
    {
        OsdRow r{lang::tr(L"Frame p90 / 1% low")};
        r.value = s.frameP90Ms > 0 ? format(L"%.1f ms | %.0f fps", s.frameP90Ms, s.low1Fps) : L"—";
        // Coloured as a bar: within one refresh green, two yellow, more red (a p90 a little over the budget is the
        // CPU's jitter, which the runtime absorbs).
        if (s.frameP90Ms > 0 && s.budgetMs > 0) {
            const int refreshes = osd_refreshes(OsdFrame{s.frameP90Ms}, s.budgetMs);
            r.tone = refreshes <= 1 ? OsdTone::Good : refreshes == 2 ? OsdTone::Warn : OsdTone::Bad;
        }
        rows.push_back(r);
    }
    {
        // The GPU's time per ACE frame, by who used it (ms): ACE's queue, frame generation, the layer, the rest.
        const auto part = [](double ms) { return ms >= 0 ? format(L"%.1f", ms) : std::wstring(L"—"); };
        OsdRow r{lang::tr(L"GPU ms: game/FG/layer/rest")};
        r.value = s.gpuWhole ? part(s.gpuGameMs) + L" / " + part(s.gpuFgMs) + L" / " + part(s.gpuLayerMs) + L" / " +
                                   part(s.gpuRestMs)
                  : s.gpuGameMs >= 0 ? part(s.gpuGameMs) + L" / " + part(s.gpuFgMs) + L" / " + part(s.gpuLayerMs) + L" / —"
                                    : L"—";
        rows.push_back(r);
    }
    {
        OsdRow r{lang::tr(L"Busiest game thread")};
        if (in.cpuBusiestPercent < 0) {
            r.value = L"—";
        } else {
            // The thread's own name (the game's) as it is; the render thread's in the player's language.
            std::wstring who =
                in.cpuBusiestIsRender ? std::wstring(lang::tr(L"render")) : in.cpuBusiestName.substr(0, 12);
            r.value = format(L"%.0f%%", in.cpuBusiestPercent) + (who.empty() ? L"" : L" | " + who);
            // Off the frame's path (the display paced the frame): grey, it holds nothing up however busy.
            r.tone = !s.cpuThreadOnPath           ? OsdTone::Neutral
                     : in.cpuBusiestPercent >= 95 ? OsdTone::Bad
                     : in.cpuBusiestPercent >= 85 ? OsdTone::Warn
                                                  : OsdTone::Good;
        }
        rows.push_back(r);
    }
    {
        OsdRow r{lang::tr(L"Render thread")};
        r.value = s.cpuBusyMs >= 0 ? lang::trf(L"{busy} busy | {blocked} blocked",
                                               {{L"busy", format(L"%.1f", s.cpuBusyMs)},
                                                {L"blocked", format(L"%.1f", s.cpuBlockedMs)}})
                                   : L"—";
        rows.push_back(r);
    }
    {
        OsdRow r{L"VRAM"};
        if (in.vramBudget == 0) {
            r.value = L"—";
        } else {
            constexpr double kGb = 1024.0 * 1024 * 1024;
            const double used = static_cast<double>(in.vramUsed) / static_cast<double>(in.vramBudget);
            r.value = format(L"%.1f / %.1f GB", static_cast<double>(in.vramUsed) / kGb, static_cast<double>(in.vramBudget) / kGb);
            r.meter = std::clamp(used, 0.0, 1.0);
            r.tone = used < 0.85 ? OsdTone::Good : used < 0.95 ? OsdTone::Warn : OsdTone::Bad;
        }
        rows.push_back(r);
    }
    if (in.fg == OsdFg::Off && !in.fgAutoFull && in.carLightGpuMs >= 0 && in.carLightCpuMs >= 0) {
        // Game Lighting Enhancement's cost in frame generation's cell (a game with it has none: LMU).
        OsdRow r{lang::tr(L"Game lighting GPU / CPU")};
        r.value = format(L"%.2f | %.2f ms", in.carLightGpuMs, in.carLightCpuMs);
        rows.push_back(r);
    } else {
        OsdRow r{lang::tr(L"Frame generation")};
        r.pill = true;
        if (in.fgAutoFull) {  // Automatic, the game holding the refresh
            r.value = std::wstring(lang::tr(L"Auto")) + L" | " + lang::tr(L"full rate");
            if (in.fgAutoBelowFps > 0)  // when it would go to 2x
                r.value += format(L" | 2x < %.0f", in.fgAutoBelowFps);
            r.tone = OsdTone::Good;
        } else if (in.fg == OsdFg::On) {
            r.value = (in.fgAuto ? lang::tr(L"Auto") : lang::tr(L"On")) +
                      format(L" | %.0fx", static_cast<double>(std::max(1, in.fgMultiplier)));
            if (in.fgOutputFps > 0)
                r.value += format(L" | %.0f fps", in.fgOutputFps);
            r.tone = OsdTone::Good;
        } else if (in.fg == OsdFg::Starting) {
            r.value = in.fgState.empty() ? std::wstring(lang::tr(L"Starting")) : in.fgState;  // the frame generator's own words
            r.tone = OsdTone::Warn;
        } else {
            r.value = lang::tr(L"Off");
        }
        rows.push_back(r);
    }
    {
        OsdRow r{lang::tr(L"Eye tracking")};
        r.pill = true;
        switch (in.gaze) {
        case OsdGaze::Off: r.value = lang::tr(L"Off"); break;
        case OsdGaze::Unavailable: r.value = lang::tr(L"Not available"); r.tone = OsdTone::Bad; break;
        case OsdGaze::Tracking: r.value = lang::tr(L"Tracking"); r.tone = OsdTone::Good; break;
        case OsdGaze::Partial: r.value = lang::tr(L"Partial"); r.tone = OsdTone::Warn; break;
        case OsdGaze::Lost: r.value = lang::tr(L"Lost"); r.tone = OsdTone::Bad; break;
        case OsdGaze::Runtime: r.value = lang::tr(L"Tracking | runtime"); r.tone = OsdTone::Good; break;
        case OsdGaze::RuntimeStill: r.value = lang::tr(L"Runtime | still"); r.tone = OsdTone::Warn; break;
        }
        rows.push_back(r);
    }
    return rows;
}

OsdRegulatorCard osd_regulator_card(const OsdInput& in) {
    OsdRegulatorCard c;
    // Each axis: its value now, its set value (now plus the cut: the gauge full) and the regulator's floor.
    const auto gauge = [](bool regulated, double now, int cut, int floor) {
        OsdGauge g;
        g.regulated = regulated;
        g.current = now;
        g.target = now + std::max(0, cut);
        g.floor = std::min<double>(floor, g.target);
        return g;
    };
    c.focus = gauge(in.regulatorFocus, in.regulatorDensityPercent, in.regulatorCutDensity, kRegulatorDensityFloor);
    c.periphery = gauge(in.regulatorPeriphery, in.regulatorPeripheryPercent, in.regulatorCutPeriphery,
                        kRegulatorPeripheryFloor);
    if (in.regulatorGpuMs < 0)  // an older mod: the time it is fed isn't known
        return c;
    const std::wstring ms = format(L"%.1f", in.regulatorGpuMs);
    const bool cut = (in.regulatorFocus && in.regulatorCutDensity > 0) ||
                     (in.regulatorPeriphery && in.regulatorCutPeriphery > 0);
    if (in.regulatorGpuMs > in.regulatorLowerAboveMs) {
        c.line = lang::trf(L"▼ lowering: GPU {ms} > {limit} ms",
                           {{L"ms", ms}, {L"limit", format(L"%.1f", in.regulatorLowerAboveMs)}});
        c.lineTone = OsdTone::Warn;
    } else if (in.regulatorGpuMs < in.regulatorRaiseBelowMs && cut) {  // raising only with a cut to win back
        c.line = lang::trf(L"▲ raising: GPU {ms} < {limit} ms",
                           {{L"ms", ms}, {L"limit", format(L"%.1f", in.regulatorRaiseBelowMs)}});
        c.lineTone = OsdTone::Good;
    } else {
        c.line = lang::trf(L"holding: GPU {ms} ms", {{L"ms", ms}});
    }
    return c;
}

std::wstring osd_menu_line(const OsdSummary& s, bool& bad) {
    bad = false;
    if (s.fps <= 0)
        return L"";
    const double cpu = s.cpuFrameMs;
    std::wstring line;
    const auto ms = [](double v) {
        wchar_t text[32];
        swprintf_s(text, L"%.1f ms", v);
        return std::wstring(text);
    };
    if (s.gpuMs >= 0)
        line += L"GPU " + ms(s.gpuMs);
    if (cpu >= 0)
        line += (line.empty() ? L"CPU " : L" · CPU ") + ms(cpu);
    const double used = std::max(s.gpuMs, cpu);
    if (s.budgetMs > 0 && used >= 0) {
        const double left = s.budgetMs - used;
        line += (line.empty() ? L"" : L" · ") + (left >= 0 ? lang::trf(L"{ms} left", {{L"ms", ms(left)}})
                                                              : lang::trf(L"{ms} over", {{L"ms", ms(-left)}}));
        bad = left < 0;
    }
    wchar_t missed[32];
    swprintf_s(missed, L"%.0f", s.missedPercent);
    line += (line.empty() ? L"" : L" · ") + lang::trf(L"{percent}% missed", {{L"percent", missed}});
    bad = bad || s.missedPercent >= 1;
    return line;
}

std::wstring osd_clock(int hour, int minute, bool hour24) {
    hour = ((hour % 24) + 24) % 24;
    minute = ((minute % 60) + 60) % 60;
    wchar_t s[16];
    if (hour24) {
        swprintf_s(s, L"%02d:%02d", hour, minute);
        return s;
    }
    const int twelve = hour % 12 == 0 ? 12 : hour % 12;
    swprintf_s(s, L"%d:%02d %s", twelve, minute, hour < 12 ? L"AM" : L"PM");
    return s;
}

OsdRow osd_badge(const OsdInput& in) {
    OsdRow r{lang::tr(L"Multi-view")};
    r.pill = true;
    switch (in.multiView) {  // MVR and SMVR are names: English in every language
    case OsdMultiView::None: break;
    case OsdMultiView::Mvr: r.value = L"MVR"; r.tone = OsdTone::Good; break;
    case OsdMultiView::Smvr: r.value = L"SMVR"; r.tone = OsdTone::Good; break;
    case OsdMultiView::Fallback: r.value = lang::tr(L"Fallback"); r.tone = OsdTone::Warn; break;
    case OsdMultiView::EyesOnly: r.value = lang::tr(L"Eyes only"); r.tone = OsdTone::Warn; break;
    case OsdMultiView::Stock: r.value = lang::tr(L"Stock"); break;  // the showcase's (showcase.h): grey, a choice, not a fault
    }
    if (in.dlss && !r.value.empty())  // only while it runs: a pass the tracker lost has no DLSS either
        r.value += L" + " + (in.upscaler.empty() ? std::wstring(L"DLSS") : in.upscaler);
    return r;
}

}  // namespace simqvfr
