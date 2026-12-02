// The gaze dead-zone, noise-adaptive ([quad] gaze_deadzone, gaze_deadzone_max_deg): the focus box holds still while the
// gaze stays within the zone of where it aims, so tracker noise doesn't move it every frame. The zone widens with the
// tracker's own scatter (the gazefix1/3 runs, LMU, Pimax Dream Air: looking down-left or down-right the gaze jumped 2-7
// deg between samples with the eye still, the box hopping 14-19 times a second): k x the median of each sample's
// distance from the middle of its neighbours (a smooth movement, the eyes' or the head's, is no scatter), from the base
// zone up to the cap. Held, the box moves to the window's median (the scatter's middle, not its edge); a step beyond the
// zone that holds two frames (together within the base zone), or beyond twice the zone, moves it at once (a saccade
// stays fast). All in the game's space: a spot in the cockpit stays put while the head turns. Pure, for
// tests/gaze_steady_test.cpp.
#pragma once

#include <algorithm>
#include <cmath>

#include "focus_converge.h"

namespace simqvfr {

class SteadyGaze {
public:
    static constexpr int kWindow = 11;  // frames: ~120 ms at 90 Hz
    static constexpr double kSpreadFactor = 2.0;

    struct Result {
        XrVector3f direction{0, 0, -1};  // the held gaze, game space
        bool moved = false;
        double zoneDeg = 0;
    };

    // `world` the gaze (unit) in the game's space. `baseDeg` the zone with a clean tracker, `maxDeg` its cap (<= baseDeg:
    // a fixed zone, as before).
    Result update(const XrVector3f& world, double baseDeg, double maxDeg) {
        Result r;
        const XrVector3f prev = count_ ? at(count_ - 1) : world;
        ring_[next_] = world;
        next_ = (next_ + 1) % kWindow;
        count_ = std::min(count_ + 1, kWindow);
        if (!have_) {
            have_ = true;
            held_ = world;
            zone_ = baseDeg;
            r.direction = held_;
            r.moved = true;
            r.zoneDeg = zone_;
            return r;
        }
        if (count_ >= 3) {
            // The scatter: each sample off the middle of its neighbours (a smooth movement, the eyes' or the head's, is
            // none), the median of those.
            double d[kWindow];
            int n = 0;
            for (int k = 1; k + 1 < count_; ++k) {
                const XrVector3f a = at(k - 1), b = at(k + 1);
                d[n++] = degrees(at(k), unit({a.x + b.x, a.y + b.y, a.z + b.z}));
            }
            std::sort(d, d + n);
            const double spread = d[n / 2];
            zone_ = maxDeg > baseDeg ? std::clamp(kSpreadFactor * spread, baseDeg, maxDeg) : baseDeg;
        } else if (!(maxDeg > baseDeg)) {
            zone_ = baseDeg;
        }  // else: just after a jump, the zone the scatter had
        const double fromHeld = degrees(world, held_);
        // Two frames in a row beyond the zone and together (within the base zone: scatter seldom lands twice in one place).
        const bool consistent = fromHeld > zone_ && degrees(prev, held_) > zone_ && degrees(world, prev) <= baseDeg;
        const XrVector3f m = median();
        if (fromHeld > 2 * zone_ || consistent) {  // a saccade (or the head carrying the eyes): there at once
            held_ = world;
            ring_[0] = world;
            next_ = 1;
            count_ = 1;
            r.moved = true;
        } else if (degrees(m, held_) > zone_) {  // the scatter's middle left the zone: the box to it
            held_ = m;
            r.moved = true;
        }
        r.direction = held_;
        r.zoneDeg = zone_;
        return r;
    }

    void reset() { *this = SteadyGaze{}; }

    static double degrees(const XrVector3f& a, const XrVector3f& b) {
        const double c = a.x * b.x + a.y * b.y + a.z * b.z;
        return std::acos(c > 1 ? 1 : c < -1 ? -1 : c) * 57.29577951308232;
    }

private:
    // The window's k-th sample, oldest first.
    XrVector3f at(int k) const { return ring_[(next_ - count_ + k + 2 * kWindow) % kWindow]; }
    static XrVector3f unit(const XrVector3f& v) {
        const float n = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        return n > 1e-6f ? XrVector3f{v.x / n, v.y / n, v.z / n} : XrVector3f{0, 0, -1};
    }
    // The window's median direction: each component's median, made unit.
    XrVector3f median() const {
        float v[3][kWindow];
        for (int i = 0; i < count_; ++i) {
            v[0][i] = ring_[i].x;
            v[1][i] = ring_[i].y;
            v[2][i] = ring_[i].z;
        }
        float out[3];
        for (int c = 0; c < 3; ++c) {
            std::sort(v[c], v[c] + count_);
            out[c] = count_ % 2 ? v[c][count_ / 2] : 0.5f * (v[c][count_ / 2 - 1] + v[c][count_ / 2]);
        }
        const float n = std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
        return n > 1e-6f ? XrVector3f{out[0] / n, out[1] / n, out[2] / n} : XrVector3f{0, 0, -1};
    }

    XrVector3f ring_[kWindow] = {};
    int next_ = 0, count_ = 0;
    bool have_ = false;
    XrVector3f held_{0, 0, -1};
    double zone_ = 0;
};

}  // namespace simqvfr
