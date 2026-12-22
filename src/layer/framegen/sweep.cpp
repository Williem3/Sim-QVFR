// Frame generation's sweep (framegen_sweep): its steps' settings applied live, its headset label, and each step's
// capture.
#include "layer/framegen/state.h"

#include <cstdio>
#include <string>

#include "log.h"

namespace simqvfr::layer {

// The entry points (layer/layer.h) were outside the single file's anonymous namespace and used its parts as before.
using namespace framegen_impl;

// framegen_sweep holds three keys while it runs (head removal, the soft blend, the glass mode): an ini edit to any is left
// (logged once); false otherwise.
bool sweep_holds_ini(int headRemoval, bool softBlend, int glassMode) {
    Framegen::Sweep& s = fg.sweep;
    const bool edited = headRemoval != s.iniHeadRemoval || softBlend != s.iniSoftBlend || glassMode != s.iniGlassMode;
    s.iniHeadRemoval = headRemoval, s.iniSoftBlend = softBlend, s.iniGlassMode = glassMode;
    if (!s.on || s.kind != kWarpSweepGlass || s.step < 1 || s.step > s.steps)
        return false;  // (the trims' A/B leaves these keys to the ini)
    if (edited && !s.iniLogged) {
        s.iniLogged = true;
        logf("framegen sweep: the ini's framegen_head_removal %d / framegen_warp_soft_blend %d / framegen_glass_mode %d "
             "left while the sweep runs (it sets them itself; logged once)",
             headRemoval, softBlend ? 1 : 0, glassMode);
    }
    return true;
}

// framegen_sweep's step k's settings applied (no ini write), its line, its headset label. Frame generation off: the
// guards' SweepOff block at the game's next xrWaitFrame (framegen_wait), the same live disarm as Automatic's full rate
// (a slot owed or an early wait pending finishes the split way first); on again: armed at the next xrWaitFrame.
void sweep_apply(int k) {
    Framegen::Sweep& s = fg.sweep;
    wchar_t title[64], line[96];
    if (s.kind == kWarpSweepAutomatic) {  // Automatic 2x's kick-in and headroom stepped, Automatic on throughout
        const double periodMs = static_cast<double>(fg.runtimePeriodNs) / 1e6;
        if (k > s.steps) {
            set_automatic(s.iniAutomatic, s.iniAutoBelow, s.iniAutoHeadroom);
            logf("framegen sweep: sweep done: the ini's Automatic settings again (framegen_automatic %d; %s)",
                 s.iniAutomatic ? 1 : 0, auto_thresholds_text(periodMs).c_str());
            std::swprintf(title, 64, L"Frame gen test done");
            std::swprintf(line, 96, L"Use 2x below %d%%, headroom %d%% (as set)", s.iniAutoBelow, s.iniAutoHeadroom);
        } else {
            const WarpSweepAuto st = warp_sweep_auto_step(k);
            set_automatic(true, st.belowPercent, st.headroomPercent);
            logf("framegen sweep: step %d of %d: Automatic, %s; now %s; the 'framegen automatic' window and switch "
                 "lines of this step are its numbers",
                 k, s.steps, auto_thresholds_text(periodMs).c_str(),
                 fg.automatic.mode() == FramegenAutomatic::Mode::Full ? "at the full rate" : "at 2x");
            std::swprintf(title, 64, L"Frame gen test step %d of %d", k, s.steps);
            std::swprintf(line, 96, L"Use 2x below %d%%, headroom %d%%", st.belowPercent, st.headroomPercent);
        }
        s.labelTitle = title;
        s.labelLine = line;
        ++s.labelSeq;
        return;
    }
    if (s.kind == kWarpSweepTrims) {  // the trims' A/B: frame generation and the trims alone stepped
        if (k > kWarpSweepSteps) {
            sweepTrimsOff.store(false);
            s.off.store(false);
            log_line("framegen sweep: sweep done: frame generation on, the trims as the ini has them");
            std::swprintf(title, 64, L"Frame gen test done");
            std::swprintf(line, 96, L"Frame gen on, trims as set");
        } else {
            const WarpSweepStep st = warp_sweep_step(k, kWarpSweepTrims);
            if (st.trims >= 0)
                sweepTrimsOff.store(st.trims == 0);
            const bool wasOff = s.off.exchange(!st.frameGen);
            logf("framegen sweep: step %d of %d: %s; trims %s (framegen_trim_counts %d, framegen_trim_flush %d, "
                 "framegen_trim_guard %d in the ini); the 'framegen cost' and 'framegen: real' lines of this step's "
                 "windows are its numbers%s",
                 k, kWarpSweepSteps, st.why, !st.frameGen ? "-" : st.trims == 0 ? "OFF" : "ON",
                 warpSettings.trimCounts ? 1 : 0, warpSettings.trimFlush ? 1 : 0, warpSettings.trimGuard ? 1 : 0,
                 st.frameGen == wasOff ? (st.frameGen ? " (frame generation armed again at the game's next xrWaitFrame)"
                                                      : " (frame generation disarmed at the game's next xrWaitFrame: "
                                                        "FramegenBlock::SweepOff)")
                                       : "");
            std::swprintf(title, 64, L"Frame gen test step %d of %d", k, kWarpSweepSteps);
            if (!st.frameGen)
                std::swprintf(line, 96, L"Frame gen OFF (real frames only)");
            else
                std::swprintf(line, 96, L"Frame gen on, trims %ls", st.trims == 0 ? L"OFF" : L"ON");
        }
        s.labelTitle = title;
        s.labelLine = line;
        ++s.labelSeq;
        return;
    }
    warpSettings.headRemoval = kWarpSweepHeadRemoval;
    warpSettings.softBlend = kWarpSweepSoftBlend;
    if (k > kWarpSweepSteps) {
        const WarpSweepStep two = warp_sweep_step(2);
        warpSettings.glassMode = two.glassMode;
        s.off.store(false);
        logf("framegen sweep: sweep done: step 2's settings again (frame generation on, framegen_glass_mode %d, "
             "head_removal %d, soft_blend %d); the ini's keys apply again from its next edit",
             two.glassMode, kWarpSweepHeadRemoval, kWarpSweepSoftBlend ? 1 : 0);
        std::swprintf(title, 64, L"Frame gen test done");
        std::swprintf(line, 96, L"Back on step 2: frame gen on, glass not held");
    } else {
        const WarpSweepStep st = warp_sweep_step(k);
        if (st.frameGen)
            warpSettings.glassMode = st.glassMode;
        const bool wasOff = s.off.exchange(!st.frameGen);
        char glass[48] = "";
        if (st.frameGen)
            std::snprintf(glass, sizeof(glass), ", framegen_glass_mode %d", st.glassMode);
        logf("framegen sweep: step %d of %d: %s; head_removal %d, soft_blend %d%s; the capture %.0f s in%s", k,
             kWarpSweepSteps, st.why, kWarpSweepHeadRemoval, kWarpSweepSoftBlend ? 1 : 0, glass,
             static_cast<double>(warp_sweep_capture_ns(s.stepNs)) / 1e9,
             st.frameGen == wasOff ? (st.frameGen ? " (frame generation armed again at the game's next xrWaitFrame)"
                                                  : " (frame generation disarmed at the game's next xrWaitFrame: "
                                                    "FramegenBlock::SweepOff)")
                                   : "");
        std::swprintf(title, 64, L"Frame gen test step %d of %d", k, kWarpSweepSteps);
        if (!st.frameGen)
            std::swprintf(line, 96, L"Frame gen OFF (real frames only)");
        else
            std::swprintf(line, 96, L"Frame gen on, glass %ls", st.glassMode ? L"held" : L"not held");
    }
    s.labelTitle = title;
    s.labelLine = line;
    ++s.labelSeq;
}

void framegen_sweep_poll() {
    if (!experiment.framegen)
        return;
    bool capture = false;
    {
        std::lock_guard guard(fg.mutex);
        Framegen::Sweep& s = fg.sweep;
        if (!s.on || !s.armed.load() || s.step > s.steps)
            return;
        const int64_t now = fg_qpc_ns();
        if (!s.startNs)
            s.startNs = now;
        const int k = warp_sweep_index(now - s.startNs, s.stepNs, s.steps);
        if (k != s.step) {
            s.step = k;
            s.stepStartNs = s.startNs + static_cast<int64_t>(k - 1) * s.stepNs;
            s.captured = false;
            sweep_apply(k);
        }
        if (s.kind == kWarpSweepTrims || s.kind == kWarpSweepAutomatic)
            s.captured = true;  // no capture (its dump stalls the game's thread inside a measured step)
        if (s.step <= s.steps && !s.captured && now - s.stepStartNs >= warp_sweep_capture_ns(s.stepNs)) {
            s.captured = true;
            capture = !s.off.load();
            if (!capture)  // nothing generated this step: the ring and its images would be the step before's
                logf("framegen sweep: step %d's capture not taken: frame generation is off this step (no slot between "
                     "made; the ring and its images would be the step before's)",
                     s.step);
        }
    }
    if (capture)
        framegen_dump(true);  // (takes the mutex itself)
}

unsigned framegen_sweep_label(std::wstring& title, std::wstring& line) {
    std::lock_guard guard(fg.mutex);
    title = fg.sweep.labelTitle;
    line = fg.sweep.labelLine;
    return fg.sweep.labelSeq;
}

}  // namespace simqvfr::layer
