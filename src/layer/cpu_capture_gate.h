// Only hotkey captures wait for the menu to close. Scheduled captures must start on their requested frame.
#pragma once

#include <cstdint>

namespace simqvfr::layer {

enum class CpuCaptureAction { Idle, Notify, Start, Busy };

class CpuCaptureGate {
  public:
    CpuCaptureAction poll(uint64_t frame, uint64_t target, bool pressed, bool running, bool views4, bool visible) {
        const bool scheduled = target != 0 && frame == target;
        if (running) return pressed || scheduled ? CpuCaptureAction::Busy : CpuCaptureAction::Idle;
        if (scheduled || (armed && (!views4 || !visible))) {
            armed = false;
            return CpuCaptureAction::Start;
        }
        if (!pressed) return CpuCaptureAction::Idle;
        if (armed) return CpuCaptureAction::Busy;
        if (!views4) return CpuCaptureAction::Start;
        armed = true;
        return CpuCaptureAction::Notify;
    }

    bool cancel() {
        const bool pending = armed;
        armed = false;
        return pending;
    }

  private:
    bool armed = false;
};

}  // namespace simqvfr::layer
