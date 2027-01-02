// Fast, deterministic checks of the same pace, Automatic and refresh decisions as the paced presenter.
// The real-time presenter still checks thread scheduling, graphics work and runtime calls.
#include <cstdint>
#include <cstdio>

#include "layer/framegen_paced/automatic.h"
#include "layer/framegen_paced/refresh_watch.h"
#include "test_util.h"

namespace {
using namespace simqvfr::layer::framegen_paced;
using Mode = Automatic::Mode;
constexpr int64_t ms = 1'000'000;

void gate(const char* name, bool ok, bool rejected) {
    std::printf("verification clock gate %s: virtual frames -> %s\n", name, ok ? "PASS" : "CHECK");
    std::printf("verification clock gate %s control: planted fault -> %s\n", name,
                rejected ? "FAIL as it must" : "CHECK");
    check(ok && rejected, name);
}

// A wrong prediction doubles the next wait, up to a minute. Each burst begins after a *short* full-rate
// stretch. One more complete cycle checks that the ceiling held. All transitions are checked to the frame.
bool backoff(bool forget) {
    Automatic a;
    constexpr int64_t p = 10 * ms;
    int64_t now = 10'000 * ms;
    a.frame(now, p, 2 * p, ms, ms);
    for (int seconds : {5, 10, 20, 40, 60, 60}) {
        const int frames = 50 * seconds;
        for (int i = 1; i <= frames; ++i) {
            now += 2 * p;
            const auto s = a.frame(now, p, 2 * p, ms, ms);
            if (s.happened != (i == frames) || a.now() != (i == frames ? Mode::Full : Mode::TwoX)) return false;
        }
        for (int i = 1; i <= 10; ++i) {
            now += 2 * p;
            const auto s = a.frame(now, p, 2 * p, ms, ms);
            if (s.happened != (i == 10) || a.now() != (i == 10 ? Mode::TwoX : Mode::Full)) return false;
        }
        if (forget) a.settings_changed();
    }
    const auto totals = a.take_time();
    return totals.switches == 12 && close_to(totals.twoXSeconds, 195, 1e-6) &&
           close_to(totals.fullSeconds, 1.2, 1e-6) && a.take_time().switches == 0;
}

// Overlapping CPU/GPU work. Each stage separately fits, but their sum does not. Conversely, a heavy
// stage alone must veto a return. A gap while recovering restarts the hold even with a full sample window.
bool split(bool sum) {
    constexpr int64_t p = 10 * ms;
    for (bool cpuHeavy : {false, true}) {
        Automatic a;
        int64_t now = 10'000 * ms;
        for (int i = 0; i < 700; ++i) {
            now += 2 * p;
            if (i == 500) now += Automatic::kGapNs;
            const int64_t heavy = i < 450 ? 14 * ms : 6 * ms;
            const int64_t cpu = cpuHeavy ? heavy : 6 * ms, gpu = cpuHeavy ? 6 * ms : heavy;
            if (a.frame(now, p, 2 * p, sum ? cpu + gpu : cpu, gpu).happened) return false;
        }
        for (int i = 700; i <= 750; ++i) {
            now += 2 * p;
            const auto s = a.frame(now, p, 2 * p, sum ? 12 * ms : 6 * ms, 6 * ms);
            if (s.happened != (i == 750)) return false;
        }
        if (a.now() != Mode::Full) return false;
    }
    return true;
}

enum class Fault { None, IgnoreRate, KeepSlots, KeepHistory };

// A runtime reports a doubled period, misses a refresh and initially contradicts the change. At the next
// confirmation two frames are in flight. Track both across a restart, then require full-rate recovery.
bool transition(Fault fault, bool picturePerfect) {
    constexpr int64_t old = 10 * ms, fresh = 2 * old;
    int64_t now = 10'000 * ms;
    Pace pace;
    Automatic a;
    RefreshWatch watch;
    for (int i = 0; i < 600; ++i) {
        now += old;
        pace.tick(now, old);
        a.frame(now, old, old, ms, ms);
    }
    if (a.now() != Mode::Full) return false;
    int64_t to = 0;
    watch.refresh(old, old, old, to);
    for (int i = 1; i <= 201; ++i) {
        const int64_t step = i == 80 ? 2 * fresh : fresh;
        now += step;
        pace.tick(now, fresh);
        const bool sustained = watch.refresh(fresh, step, pace.period(), to);
        if (sustained != (i == 101 || i == 201)) return false;
        if (!sustained) continue;
        const double rate = i == 101 && fault != Fault::IgnoreRate ? 100.0 : 50.0;
        if ((judge_refresh(to, pace.period(), rate) == RefreshChange::Restart) != (i == 201)) return false;
    }
    auto first = pace.start(2, picturePerfect);
    now += fresh;
    pace.tick(now, fresh);
    auto second = pace.start(2, picturePerfect);
    const int64_t spread = second.due - first.due;
    const int64_t delta = restart_pace(pace, now, to, second.due, 2);
    if (fault != Fault::KeepSlots) {
        shift_frame(first, delta);
        shift_frame(second, delta);
    }
    if (first.due >= second.due || second.before != first.due || second.due - first.due != spread || pace.ready(2))
        return false;
    if (fault != Fault::KeepHistory) a = Automatic{};
    for (int i = 1; i <= 400; ++i) {
        now += fresh;
        if (pace.tick(now, fresh).spanned != 1) return false;
        if (i == 1 && pace.ready(2)) return false;
        if (i == 2 && (!pace.ready(2) || pace.start(2, picturePerfect).due <= second.due)) return false;
        if (i % 2 == 0) {
            a.frame(now, fresh, 2 * fresh, 12 * ms, 12 * ms);
            if (a.now() != (i < 252 ? Mode::TwoX : Mode::Full)) return false;
            if (a.now() == Mode::Full) break;
        }
    }
    if (a.now() != Mode::Full) return false;
    for (int i = 0; i < 120; ++i) {
        now += fresh;
        if (a.frame(now, fresh, fresh, 12 * ms, 12 * ms).happened) return false;
    }
    return true;
}
}  // namespace

int SIM_QVFR_TEST_MAIN() {
    gate("backoff", backoff(false), !backoff(true));
    gate("split", split(false), !split(true));
    for (bool pp : {false, true})
        gate(pp ? "refresh_picture_perfect" : "refresh", transition(Fault::None, pp),
             !transition(Fault::IgnoreRate, pp) && !transition(Fault::KeepSlots, pp) &&
                 !transition(Fault::KeepHistory, pp));
    return test_result();
}
