// Offline check of when the layer syncs for the gaze (src/quad/gaze_sync.h): a made-up player, eye tracker and runtime
// on a clock of their own.
//
// The player's eyes hold a point for 0.25 to 0.8 s and jump to the next one; the head turns now and then, and the eyes
// then turn against it to stay on their point. The tracker samples that at its own rate, with scatter. The runtime gives
// the newest sample at every lookup (fresh), or the one of the last sync, kept relative to the head or in the room. The
// two lookups around a sync are as far apart as the calls take, so new samples land between them as they do for real,
// and the lookups' own clock is a little uneven, so it never locks to the tracker's.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>

#include "quad/gaze_sync.h"
#include "test_util.h"

namespace {

using simqvfr::GazeLook;
using simqvfr::GazeSync;
using Mode = GazeSync::Mode;
using Change = GazeSync::Change;

constexpr double kDegrees = 57.29577951308232;

GazeLook toward(double degrees) {
    GazeLook look;
    look.ok = true;
    look.dir[0] = std::sin(degrees / kDegrees);
    look.dir[1] = 0;
    look.dir[2] = -std::cos(degrees / kDegrees);
    return look;
}

enum class Runtime { Fresh, LatchedToHead, LatchedInRoom };

// Time only goes forward: advance() before reading.
struct Player {
    std::mt19937 random;
    bool still = false;
    double now = 0, head = 0, headSpeed = 0, headUntil = 0;         // degrees, ms
    double from = 0, to = 0, jumpAt = 0, jumpMs = 1, nextAt = 500;  // the point looked at, in the room

    explicit Player(unsigned seed) : random(seed) {}
    double range(double a, double b) { return std::uniform_real_distribution<double>(a, b)(random); }
    double point() const { return from + (to - from) * std::min((now - jumpAt) / jumpMs, 1.0); }
    double eye() const { return point() - head; }
    void advance(double t) {
        constexpr double kStepMs = 0.5;
        while (now < t) {
            const double step = std::min(kStepMs, t - now);
            now += step;
            if (still) continue;
            if (now >= headUntil) {
                headSpeed = range(0, 1) < 0.3 ? range(-0.12, 0.12) : 0;
                headUntil = now + range(300, 900);
            }
            head += headSpeed * step;
            if (now >= nextAt) {
                from = point();
                to = head + range(-20, 20);
                jumpAt = now;
                jumpMs = 20 + 2 * std::fabs(to - from);  // a saccade's length grows with its way
                nextAt = now + range(250, 800);
            }
        }
    }
};

struct Setup {
    Runtime runtime = Runtime::Fresh;
    double periodMs = 4.5;  // the gaze thread's (250 Hz asked for, about 220 reached), or a frame's
    double trackerHz = 120;
    double scatterDeg = 0.1;
    double callsMs = 0.3;  // from the first lookup to the second, the sync between them
};

// The player, the tracker and the runtime together, as the layer's calls see them.
struct World {
    Setup setup;
    Player player;
    double nextSample = 0, sample = 0, sampleInRoom = 0;  // the tracker's newest, eye-in-head and in the room
    double latched = 0, latchedInRoom = 0;                // the runtime's, of the last sync
    double now = 0;

    World(const Setup& s, unsigned seed) : setup(s), player(seed) {}
    void advance(double t) {
        while (nextSample <= t) {
            player.advance(nextSample);
            sample = player.eye() + std::normal_distribution<double>(0, setup.scatterDeg)(player.random);
            sampleInRoom = sample + player.head;
            nextSample += 1000 / setup.trackerHz;
        }
        player.advance(t);
    }
    void sync() {
        latched = sample;
        latchedInRoom = sampleInRoom;
    }
    GazeLook look() const {
        return toward(setup.runtime == Runtime::Fresh           ? sample
                      : setup.runtime == Runtime::LatchedToHead ? latched
                                                                : latchedInRoom - player.head);
    }
};

struct Result {
    int lookups = 0, syncs = 0, compared = 0;
    double longestGapMs = 0;  // between two syncs
    double changedAt = -1;    // the last change's time, from the start of this play
    Change change = Change::None;
};

// `seconds` of lookups. `menuEveryMs` > 0: somebody needs the actions that often as well.
Result play(GazeSync& gaze, World& world, double seconds, double menuEveryMs = 0) {
    Result result;
    const double start = world.now;
    double synced = start;
    for (; world.now < start + seconds * 1000; world.now += world.setup.periodMs + world.player.range(-0.4, 0.4)) {
        const double now = world.now;
        ++result.lookups;
        world.advance(now);
        if (!gaze.due(now) && !(menuEveryMs > 0 && now - synced >= menuEveryMs)) {
            gaze.looked_up(true);
            continue;
        }
        const bool compares = gaze.compares(now);
        result.compared += compares;
        const GazeLook before = world.look();
        world.advance(now + world.setup.callsMs);
        world.sync();
        ++result.syncs;
        result.longestGapMs = std::max(result.longestGapMs, now - synced);
        synced = now;
        const Change change = gaze.synced(now, compares ? &before : nullptr, world.look());
        if (change != Change::None) {
            result.change = change;
            result.changedAt = now - start;
        }
    }
    return result;
}

constexpr unsigned kSeeds = 40;

void fresh_runtime(const char* what, Setup setup, double decidedWithinS) {
    setup.runtime = Runtime::Fresh;
    int fresh = 0, back = 0;
    double slowest = 0, sum = 0;
    for (unsigned seed = 1; seed <= kSeeds; ++seed) {
        GazeSync gaze;
        World world(setup, seed);
        const Result r = play(gaze, world, decidedWithinS);
        if (r.change != Change::Fresh) continue;
        ++fresh;
        sum += r.changedAt;
        slowest = std::max(slowest, r.changedAt);
        back += play(gaze, world, 120).change != Change::None;
    }
    std::printf(
        "     fresh, %s: found in %d of %u runs, after %.1f s avg, %.1f s at most; %d fell back in the next 2 min\n",
        what, fresh, kSeeds, fresh ? sum / fresh / 1000 : 0.0, slowest / 1000, back);
    check(fresh == static_cast<int>(kSeeds) && back == 0, "a fresh gaze is found, and stays with a sync a second");
}

void latched_runtime(const char* what, Setup setup) {
    int wrong = 0, everyLookup = 0;
    for (unsigned seed = 1; seed <= kSeeds; ++seed) {
        GazeSync gaze;
        World world(setup, seed);
        const Result r = play(gaze, world, 90);
        wrong += r.change == Change::Fresh || r.change == Change::Back || gaze.mode() == Mode::OnDemand;
        everyLookup += r.syncs == r.lookups;
    }
    std::printf("     latched %s, %s: taken for a fresh one in %d of %u runs\n",
                setup.runtime == Runtime::LatchedToHead ? "to the head" : "in the room", what, wrong, kSeeds);
    check(wrong == 0 && everyLookup == static_cast<int>(kSeeds), "a latched gaze keeps a sync before every lookup");
}

void verdicts() {
    const struct {
        const char* what;
        Setup setup;
    } cases[] = {
        {"the gaze thread", {}},
        {"the gaze thread, a tracker of 60 Hz", {.trackerHz = 60}},
        {"the gaze thread, a tracker of 200 Hz", {.trackerHz = 200}},
        {"the gaze thread, a scattering tracker", {.scatterDeg = 0.6}},
        {"the gaze thread, slower calls", {.callsMs = 0.8}},
        {"gaze_poll_hz=40", {.periodMs = 25}},
        {"a lookup a frame at 120 Hz", {.periodMs = 8.3}},
        {"a lookup a frame at 72 Hz", {.periodMs = 13.9}},
    };
    for (const auto& c : cases) {
        fresh_runtime(c.what, c.setup, 60);
        for (const Runtime runtime : {Runtime::LatchedToHead, Runtime::LatchedInRoom}) {
            Setup setup = c.setup;
            setup.runtime = runtime;
            latched_runtime(c.what, setup);
        }
    }
}

// Calls so slow that most of a movement's samples land between the two lookups: no fresh verdict, never a wrong one.
void slow_calls() {
    GazeSync gaze;
    World world({.callsMs = 4}, 3);
    const Result r = play(gaze, world, 300);
    check(gaze.mode() != Mode::OnDemand && r.syncs == r.lookups, "very slow calls: a sync before every lookup stays");
}

void a_sync_a_second() {
    GazeSync gaze;
    World world({}, 7);
    play(gaze, world, 60);
    const Result calm = play(gaze, world, 600);
    std::printf("     fresh: %d syncs in 600 s, %.0f ms apart at most\n", calm.syncs, calm.longestGapMs);
    check(calm.syncs >= 550 && calm.syncs <= 660 && calm.longestGapMs < 1010, "a fresh gaze: about a sync a second");
    constexpr double kMenuS = 1200;
    const Result menu = play(gaze, world, kMenuS, 20);
    std::printf(
        "     fresh, the menu reading a controller: %d syncs a second, %.0f ms apart at most, %.1f compared a second\n",
        static_cast<int>(menu.syncs / kMenuS), menu.longestGapMs, menu.compared / kMenuS);
    check(menu.change == Change::None && menu.longestGapMs < 25 && menu.compared < 2.5 * kMenuS,
          "20 minutes of syncs 20 ms apart: compared at most twice a second, never taken back");
}

// The runtime found fresh, latched from then on.
void falls_back() {
    for (const Runtime runtime : {Runtime::LatchedToHead, Runtime::LatchedInRoom}) {
        int back = 0;
        double slowest = 0;
        for (unsigned seed = 1; seed <= kSeeds; ++seed) {
            GazeSync gaze;
            World world({}, seed);
            play(gaze, world, 60);
            world.setup.runtime = runtime;
            const Result r = play(gaze, world, 60);
            back += r.change == Change::Back && gaze.mode() == Mode::EveryLookup;
            slowest = std::max(slowest, r.changedAt);
        }
        std::printf("     latched after a fresh verdict: noticed in %d of %u runs, after %.1f s at most\n", back,
                    kSeeds, slowest / 1000);
        check(back == static_cast<int>(kSeeds) && slowest < 10'000,
              "a gaze that needs the sync after all brings the syncs before every lookup back within seconds");
    }
}

void eyes_that_never_move() {
    GazeSync gaze;
    World world({}, 5);
    world.player.still = true;
    const Result r = play(gaze, world, 300);
    check(r.change == Change::Unclear && r.syncs == r.lookups && !gaze.compares(world.now),
          "eyes that never move: unclear, a sync before every lookup and no more comparisons");
}

void when_due() {
    GazeSync gaze;
    World world({}, 7);
    play(gaze, world, 60);
    double now = world.now;
    check(gaze.mode() == Mode::OnDemand, "on demand (the precondition of the next checks)");
    gaze.synced(now, nullptr, toward(0));
    check(!gaze.due(now + 990) && gaze.due(now + 1000), "on demand: due after a second");
    gaze.looked_up(false);
    check(!gaze.due(now + 90) && gaze.due(now + 100), "... after 100 ms while the gaze is not tracked");
    gaze.looked_up(true);
    gaze.changed();
    check(gaze.due(now + 1) && !gaze.compares(now + 1), "... at once after a change of state or sets, not compared");
    gaze.synced_elsewhere(now + 1);
    check(!gaze.due(now + 500) && !gaze.compares(now + 1001),
          "... which any sync settles; one without lookups isn't compared to");

    // An action the runtime lets go inactive until the next sync.
    now += 2000;
    gaze.synced(now, nullptr, toward(0));
    const GazeLook untracked;
    Change change = Change::None;
    int jumps = 0;
    for (; jumps < 5 && change == Change::None; ++jumps) {
        now += 1000;
        change = gaze.synced(now, gaze.compares(now) ? &untracked : nullptr, toward(10.0 * (jumps + 1)));
    }
    check(change == Change::Back && jumps == 3,
          "a gaze gone before each sync and back after it: three times is enough");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    verdicts();
    slow_calls();
    a_sync_a_second();
    falls_back();
    eyes_that_never_move();
    when_due();
    return test_result();
}
