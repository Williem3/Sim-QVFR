// Frame generation's shared objects and small helpers (src/layer/framegen/state.h).
#include "layer/framegen/state.h"

#include <atomic>
#include <cstdio>
#include <string>

#include "layer/framegen_paced/engine.h"
#include "log.h"

namespace simqvfr::layer {

namespace framegen_impl {

// [experiment] framegen_copy_before_release (framegen_configure): -1 unset (on for a runtime that shares released
// images), 0 / 1 forced. The decision, at xrCreateSession (framegen_copy_for_runtime).
std::atomic<int> copyBeforeReleaseIni = -1;
std::atomic<bool> copyBeforeRelease = false;

int64_t fg_qpc_ns() {
    static const double nsPerTick = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1e9 / static_cast<double>(f.QuadPart);
    }();
    return static_cast<int64_t>(static_cast<double>(qpc_now()) * nsPerTick);
}

FramegenWarpSettings warpSettings;  // framegen_configure (launch)

// framegen_sweep=1's step with every trim off (FramegenWarpSettings::trimCounts and the rest; the sweep's A/B).
std::atomic<bool> sweepTrimsOff{false};
// Turned off live: [experiment] framegen=0 re-read while a session launched with it on runs (the headset menu's Mode
// Off, the launcher's switch): FramegenBlock::MenuOff at the game's next xrWaitFrame, the same live disarm as the
// sweep's off step; on again live when it reads 1.
std::atomic<bool> menuOff{false};
// A trim in effect now: the D3D12 backend's (ACE's), its ini switch on, not the sweep's untrimmed step.
bool trim_on(bool iniSwitch) {
    return iniSwitch && framegen_d3d12_active() && !sweepTrimsOff.load(std::memory_order_relaxed);
}

CostTimer cost;

// How the reactive mask holds frame N's pixel (FramegenWarpSettings::reactiveBits), for the log.
std::string reactive_mode_text(int bits, float threshold) {
    char t[160];
    if (bits == kWarpReactiveThresholdMode)
        std::snprintf(t, sizeof(t), "by the game's mask's value over %.2f (framegen_reactive_bits=threshold: "
                      "framegen_reactive_threshold)", threshold);
    else if (bits == 0)
        std::snprintf(t, sizeof(t), "never (framegen_reactive_bits 0: the mask off, nothing held)");
    else
        std::snprintf(t, sizeof(t), "held fully where the mask's byte has one of the bits 0x%02x (framegen_reactive_bits; "
                      "the threshold not used)", bits);
    return t;
}
// The game's mod's default reactive bits (FramegenView::reactiveBits, 0 none said), as its last view handed over had it.
std::atomic<int> modReactiveBits{0};
// The reactive bits the warp runs (framegen_warp.h warp_reactive_bits_effective): the ini's, else the mod's, else off.
int reactive_bits() {
    return warp_reactive_bits_effective(warpSettings.reactiveBits, modReactiveBits.load(std::memory_order_relaxed));
}

namespace {

const char* reactive_bits_source() {
    return warpSettings.reactiveBits != kWarpReactiveBitsUnset ? "the ini's framegen_reactive_bits"
           : modReactiveBits.load(std::memory_order_relaxed) ? "the game's mod's default (framegen_reactive_bits not set)"
                                                              : "the core's default, off (framegen_reactive_bits not set, "
                                                                "the game's mod says none)";
}

}  // namespace

std::string reactive_mode_text() {
    return reactive_mode_text(reactive_bits(), warpSettings.reactiveThreshold) + "; from " + reactive_bits_source();
}

// framegen_glass_mode, for the log.
const char* glass_mode_text(int mode) {
    return mode == 0   ? "warped as everything else (the mask counted, nothing held)"
           : mode == 1 ? "held at frame N where over the threshold"
                       : "two layers asked for: NOT made yet, run as 1 (held at frame N where over the threshold)";
}

Framegen fg;

// The ini worker's last re-read applied (fg_qpc_ns; framegen_note_ini_applied), for the stall lines.
std::atomic<int64_t> iniAppliedNs{0};

}  // namespace framegen_impl

uint64_t framegen_generated_total() {
    uint64_t game = 0, shown = 0;
    framegen_paced::totals(game, shown);
    return framegen_impl::fg.osdGenerated.load(std::memory_order_relaxed) + (shown > game ? shown - game : 0);
}

}  // namespace simqvfr::layer
