// Frame generation's settings read from the ini and changed live (layer/layer.h framegen_live_*): each logs what
// it changed and holds the keys the sweep sets while it runs.
#include "layer/framegen/state.h"

#include <string>

#include "log.h"

namespace simqvfr::layer {

// The entry points (layer/layer.h) were outside the single file's anonymous namespace and used its parts as before.
using namespace framegen_impl;

void framegen_live_on(bool on) {
    if (!experiment.framegen)
        return;  // off at launch: nothing to turn on live (the next launch)
    if (menuOff.exchange(!on) != !on)
        logf("live: frame generation %s ([experiment] framegen=%d re-read)%s", on ? "on again" : "off", on ? 1 : 0,
             on ? ": armed at the game's next xrWaitFrame" : ": disarmed at the game's next xrWaitFrame, nothing generated "
                                                             "(FramegenBlock::MenuOff); the next launch starts with it off");
}

void framegen_live_automatic(bool automatic, int belowPercent, int headroomPercent) {
    std::lock_guard guard(fg.mutex);
    Framegen::Sweep& sw = fg.sweep;
    const bool edited = sw.iniAutomatic != automatic || sw.iniAutoBelow != belowPercent || sw.iniAutoHeadroom != headroomPercent;
    sw.iniAutomatic = automatic, sw.iniAutoBelow = belowPercent, sw.iniAutoHeadroom = headroomPercent;
    if (sw.on && sw.kind == kWarpSweepAutomatic && sw.step >= 1 && sw.step <= sw.steps) {  // the sweep sets them itself
        if (edited && !sw.iniLogged) {
            sw.iniLogged = true;
            logf("framegen sweep: the ini's framegen_automatic %d / framegen_auto_below_percent %d / "
                 "framegen_auto_headroom_percent %d left while the sweep runs (it sets them itself; they apply when it's "
                 "done; logged once)",
                 automatic ? 1 : 0, belowPercent, headroomPercent);
        }
        return;
    }
    if (warpSettings.automatic == automatic && warpSettings.autoBelowPercent == belowPercent &&
        warpSettings.autoHeadroomPercent == headroomPercent)
        return;
    set_automatic(automatic, belowPercent, headroomPercent);
    logf("live: frame generation %s%s", automatic ? "Automatic" : "Fixed 2x",
         automatic ? (", " + auto_thresholds_text(static_cast<double>(fg.runtimePeriodNs) / 1e6) +
                      " (the backoff starts over)").c_str()
                   : "");
}

float framegen_reactive_threshold_ini(const wchar_t* ini) {
    wchar_t text[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_reactive_threshold", L"", text, 32, ini);
    return warp_reactive_threshold_of(text);
}

int framegen_reactive_bits_ini(const wchar_t* ini) {
    wchar_t text[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_reactive_bits", L"", text, 32, ini);
    return warp_reactive_bits_of(text);
}

bool framegen_debug_reactive_ini(const wchar_t* ini) {
    return GetPrivateProfileIntW(L"experiment", L"framegen_debug_reactive", 0, ini) != 0;
}

// framegen_debug_reactive's legend, once a session when it's first on.
void reactive_legend_log() {
    static bool logged = false;
    if (logged || !warpSettings.debugReactive)
        return;
    logged = true;
    std::string legend;
    for (int b = 0; b < 8; ++b)
        legend += (b ? ", bit " : "bit ") + std::to_string(b) + " (0x" + "0123456789abcdef"[(1 << b) >> 4] +
                  "0123456789abcdef"[(1 << b) & 15] + ") " + kWarpReactiveBitNames[b];
    logf("framegen: debug reactive: the generated frames tinted by the reactive mask's flags at each pixel, half over the "
         "image, whatever framegen_reactive_bits holds: %s; several bits: their colours' mean", legend.c_str());
}

const char* soft_blend_text(bool on) {
    return on ? "frame N's own pixel blended in where the gather is unsettled or surfaces come apart"
              : "no blend there: the warped pixel alone (the colour check, UI, reactive flags and glass still hold)";
}

bool framegen_soft_blend_ini(const wchar_t* ini) {
    return GetPrivateProfileIntW(L"experiment", L"framegen_warp_soft_blend", 1, ini) != 0;
}

bool framegen_disocclusion_bg_ini(const wchar_t* ini) {
    return GetPrivateProfileIntW(L"experiment", L"framegen_disocclusion_bg", 1, ini) != 0;
}

void framegen_live_soft_blend(bool on) {
    std::lock_guard guard(fg.mutex);
    if (sweep_holds_ini(fg.sweep.iniHeadRemoval, on, fg.sweep.iniGlassMode))
        return;
    if (warpSettings.softBlend != on) {
        logf("live: framegen_warp_soft_blend %d (was %d): %s", on ? 1 : 0, warpSettings.softBlend ? 1 : 0,
             soft_blend_text(on));
        warpSettings.softBlend = on;
    }
}

void framegen_live_disocclusion_bg(bool on) {
    std::lock_guard guard(fg.mutex);
    if (warpSettings.disocclusionBg != on) {
        logf("live: framegen_disocclusion_bg %d (was %d): %s", on ? 1 : 0, warpSettings.disocclusionBg ? 1 : 0,
             on ? "disoccluded pixels keep background read(p)" : "disoccluded pixels blend to read(q)");
        warpSettings.disocclusionBg = on;
    }
}

int framegen_mode_ini(const wchar_t* ini) {
    wchar_t modeText[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_mode", L"extrapolate", modeText, 32, ini);
    return static_cast<int>(warp_mode_of(modeText));
}

void framegen_live_mode(int mode) {
    const FramegenMode nextMode =
        mode == static_cast<int>(FramegenMode::Copy)          ? FramegenMode::Copy
        : mode == static_cast<int>(FramegenMode::Interpolate) ? FramegenMode::Interpolate
                                                              : FramegenMode::Extrapolate;
    std::lock_guard guard(fg.mutex);
    if (warpSettings.mode == nextMode)
        return;
    const FramegenMode was = warpSettings.mode;
    warpSettings.mode = nextMode;
    fg.pacer.cover = warpSettings.cover && warpSettings.mode != FramegenMode::Copy;
    fg.candidate.interpHeld = false;
    fg.kept.interpHeld = false;
    if (framegen_d3d12_native_active())
        framegen_d3d12_native_interp_reset();
    else
        d3d11_interp_reset();
    logf("live: framegen_mode %s (was %s)", warp_mode_name(nextMode), warp_mode_name(was));
}

bool framegen_supports_interpolate() {
    return framegen_d3d12_native_active() || (!framegen_d3d12_active() && session_device() != nullptr);
}

void framegen_note_ini_applied() { iniAppliedNs.store(fg_qpc_ns(), std::memory_order_relaxed); }

int framegen_head_removal_ini(const wchar_t* ini) {
    wchar_t text[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_head_removal", L"", text, 32, ini);
    return warp_head_removal_of(text);
}

void framegen_live_head_removal(int mode) {
    std::lock_guard guard(fg.mutex);
    if (sweep_holds_ini(mode, fg.sweep.iniSoftBlend, fg.sweep.iniGlassMode))
        return;
    if (warpSettings.headRemoval != mode) {
        logf("live: frame generation's head removal: framegen_head_removal %d (was %d): %s", mode,
             warpSettings.headRemoval, kWarpHeadRemovalNames[mode]);
        warpSettings.headRemoval = mode;
    }
}

int framegen_glass_mode_ini(const wchar_t* ini) {
    wchar_t text[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_glass_mode", L"", text, 32, ini);
    return warp_glass_mode_of(text);
}

float framegen_glass_threshold_ini(const wchar_t* ini) {
    wchar_t text[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_glass_threshold", L"", text, 32, ini);
    return warp_glass_threshold_of(text);
}

void framegen_live_glass(int mode, float threshold) {
    std::lock_guard guard(fg.mutex);
    if (!sweep_holds_ini(fg.sweep.iniHeadRemoval, fg.sweep.iniSoftBlend, mode) && warpSettings.glassMode != mode) {
        logf("live: frame generation's glass mask: framegen_glass_mode %d (was %d): %s", mode, warpSettings.glassMode,
             glass_mode_text(mode));
        warpSettings.glassMode = mode;
    }
    if (warpSettings.glassThreshold != threshold) {
        logf("live: frame generation's glass threshold %.2f (was %.2f)", threshold, warpSettings.glassThreshold);
        warpSettings.glassThreshold = threshold;
    }
}

void framegen_live_reactive(float threshold, int bits, bool debugReactive) {
    std::lock_guard guard(fg.mutex);
    if (warpSettings.reactiveThreshold != threshold) {
        logf("live: frame generation's reactive threshold %.2f (was %.2f)%s", threshold, warpSettings.reactiveThreshold,
             reactive_bits() == kWarpReactiveThresholdMode ? ": frame N's own pixel kept where the game's reactive "
                                                             "mask is over it"
                                                           : " (not used: framegen_reactive_bits isn't threshold)");
        warpSettings.reactiveThreshold = threshold;
    }
    if (warpSettings.reactiveBits != bits) {
        warpSettings.reactiveBits = bits;
        logf("live: frame generation's reactive mask: frame N's own pixel %s", reactive_mode_text().c_str());
    }
    if (warpSettings.debugReactive != debugReactive) {
        warpSettings.debugReactive = debugReactive;
        logf("live: frame generation's debug reactive tint %s", debugReactive ? "on" : "off");
        reactive_legend_log();
    }
}

}  // namespace simqvfr::layer
