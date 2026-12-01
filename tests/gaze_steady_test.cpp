// Offline check of the noise-adaptive gaze dead-zone (src/quad/gaze_steady.h): a clean tracker keeps the 1.5 deg zone,
// a scattering one (+-4 deg round a still target, as looking down-left on the Pimax) doesn't move the box and centres it
// on the scatter's middle, and a saccade is followed within a sample or two either way.
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "quad/gaze_steady.h"
#include "test_util.h"

namespace {

using simqvfr::SteadyGaze;

XrVector3f dir(double yawDeg, double pitchDeg) {
    const double y = yawDeg / 57.29577951308232, p = pitchDeg / 57.29577951308232;
    return {static_cast<float>(std::sin(y) * std::cos(p)), static_cast<float>(std::sin(p)),
            static_cast<float>(-std::cos(y) * std::cos(p))};
}

XrQuaternionf yaw_q(double degrees) {
    const double h = degrees / 57.29577951308232 / 2;
    return {0, static_cast<float>(std::sin(h)), 0, static_cast<float>(std::cos(h))};
}

// A fixed pseudo-random scatter in [-1, 1].
struct Lcg {
    std::uint32_t s = 12345;
    double next() {
        s = s * 1664525u + 1013904223u;
        return (s >> 8) / double(1 << 24) * 2 - 1;
    }
};

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    constexpr double kBase = 1.5, kMax = 5;

    {  // A clean tracker: the zone stays at the base, the box still.
        SteadyGaze g;
        int moves = 0;
        double maxZone = 0;
        for (int i = 0; i < 300; ++i) {
            const SteadyGaze::Result r = g.update(dir(10 + 0.05 * (i % 3), 5 + 0.04 * (i % 2)), kBase, kMax);
            moves += i > 0 && r.moved;
            if (i > 10)
                maxZone = std::fmax(maxZone, r.zoneDeg);
        }
        std::printf("     clean: zone at most %.2f deg, %d moves\n", maxZone, moves);
        check(maxZone <= kBase + 1e-6 && moves == 0, "clean samples (0.05 deg noise): the 1.5 deg zone, the box still");
    }
    {  // A scattering tracker round a still target: the box stays, on the scatter's middle.
        SteadyGaze g;
        Lcg r;
        int moves = 0;
        double zoneSum = 0;
        XrVector3f held{};
        for (int i = 0; i < 300; ++i) {
            const SteadyGaze::Result res = g.update(dir(-25 + 4 * r.next(), -22 + 4 * r.next()), kBase, kMax);
            if (i >= 20) {
                moves += res.moved;
                zoneSum += res.zoneDeg;
            }
            held = res.direction;
        }
        const double off = SteadyGaze::degrees(held, dir(-25, -22));
        std::printf("     +-4 deg scatter: %d moves in 280 frames, zone avg %.2f deg, box %.2f deg off the target\n", moves,
                    zoneSum / 280, off);
        check(moves <= 6, "+-4 deg scatter round a still target: the box hardly moves (was every frame with 1.5 deg)");
        check(off < 2.0, "and sits near the scatter's middle (the median), not its edge");
    }
    {  // Saccades: followed within two samples, from a clean fixation and from a scattering one.
        SteadyGaze g;
        for (int i = 0; i < 30; ++i)
            g.update(dir(0 + 0.05 * (i % 3), 0), kBase, kMax);
        int after = -1;
        for (int i = 0; i < 5 && after < 0; ++i) {
            const SteadyGaze::Result res = g.update(dir(20 + 0.05 * (i % 3), 0), kBase, kMax);
            if (SteadyGaze::degrees(res.direction, dir(20, 0)) < 1)
                after = i + 1;
        }
        std::printf("     clean 20 deg saccade: followed on sample %d\n", after);
        check(after >= 1 && after <= 2, "a 20 deg saccade from a clean fixation: followed within 2 samples");

        SteadyGaze n;
        Lcg r;
        for (int i = 0; i < 60; ++i)
            n.update(dir(-20 + 4 * r.next(), -20 + 4 * r.next()), kBase, kMax);
        after = -1;
        for (int i = 0; i < 5 && after < 0; ++i) {
            const SteadyGaze::Result res = n.update(dir(0 + 4 * r.next(), -20 + 4 * r.next()), kBase, kMax);
            if (SteadyGaze::degrees(res.direction, dir(0, -20)) < 6)
                after = i + 1;
        }
        std::printf("     noisy 20 deg saccade: followed on sample %d\n", after);
        check(after >= 1 && after <= 2, "a 20 deg saccade from a scattering fixation: followed within 2 samples");
    }
    {  // A held spot in the cockpit while the head turns (the eyes on it, or a frozen gaze held): the box stays on it.
        SteadyGaze g;
        Lcg r;
        XrVector3f held{};
        for (int i = 0; i < 90; ++i)
            held = g.update(dir(-25 + 0.05 * r.next(), 10), kBase, kMax).direction;
        check(SteadyGaze::degrees(held, dir(-25, 10)) < 0.2, "a still spot in the game's space: held there");
    }
    {  // A head turn with the eyes still in the head is no scatter: the zone stays at the base.
        SteadyGaze g;
        double maxZone = 0;
        for (int i = 0; i < 90; ++i) {
            const XrQuaternionf head = yaw_q(0.3 * i);  // 27 deg over a second
            const XrVector3f world = simqvfr::rotate_by(head, dir(5, 3));
            const SteadyGaze::Result res = g.update(world, kBase, kMax);
            if (i > 10)
                maxZone = std::fmax(maxZone, res.zoneDeg);
        }
        check(maxZone <= kBase + 1e-6, "a head turn with the eyes still in the head: no widening");
    }
    {  // gaze_deadzone_max_deg at or under gaze_deadzone: the fixed zone, as before.
        SteadyGaze g;
        Lcg r;
        double maxZone = 0;
        for (int i = 0; i < 60; ++i)
            maxZone = std::fmax(maxZone, g.update(dir(4 * r.next(), 4 * r.next()), kBase, kBase).zoneDeg);
        check(maxZone <= kBase + 1e-6, "the cap at the base: a fixed 1.5 deg zone");
    }
    return test_result();
}
