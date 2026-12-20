// The scripted size sweep (quad/size_sweep.h; [experiment] size_sweep): its table (distinct steps inside the headset
// menu's ranges, its smallest and largest box, its least density and 400%, the launch's values last) and its stepping by
// a fake clock (each step held, the end said once, nothing at all when off).
#include <string>

#include "quad/size_sweep.h"
#include "test_util.h"

using namespace simqvfr;

namespace {

void table() {
    const SizeSweepStep launch{35, 35, 100};
    const std::vector<SizeSweepStep> t = size_sweep_table(launch);
    bool distinct = true, inside = true, hasMin = false, hasMax = false, has400 = false, hasLeast = false;
    for (size_t i = 0; i < t.size(); ++i) {
        for (size_t j = i + 1; j < t.size(); ++j)
            distinct = distinct && !(t[i] == t[j]);
        inside = inside && t[i].focusPercent >= kFocusPercent.min && t[i].focusPercent <= kFocusPercent.max &&
                 t[i].focusHeightPercent >= kFocusHeightPercent.min && t[i].focusHeightPercent <= kFocusHeightPercent.max &&
                 t[i].densityPercent >= kFocusDensity.min && t[i].densityPercent <= kFocusDensity.max;
        hasMin = hasMin || (t[i].focusPercent == kFocusPercent.min && t[i].focusHeightPercent == kFocusHeightPercent.min);
        hasMax = hasMax || (t[i].focusPercent == kFocusPercent.max && t[i].focusHeightPercent == kFocusHeightPercent.max);
        has400 = has400 || t[i].densityPercent == 400;
        hasLeast = hasLeast || t[i].densityPercent == kFocusDensity.min;
    }
    check(t.size() >= 8 && distinct && inside && hasMin && hasMax && has400 && hasLeast && t.back() == launch,
          "size sweep: at least 8 distinct steps inside the menu's ranges, its smallest and largest box, density 400% and "
          "its least, the launch's last");
    // A launch equal to a fixed step: that step only once (last); a launch outside the ranges clamped.
    const std::vector<SizeSweepStep> u = size_sweep_table({25, 25, 100});
    int count = 0;
    for (const SizeSweepStep& s : u)
        count += s == SizeSweepStep{25, 25, 100} ? 1 : 0;
    const std::vector<SizeSweepStep> w = size_sweep_table({5, 500, 900});
    check(count == 1 && u.back() == SizeSweepStep{25, 25, 100} &&
              w.back() == SizeSweepStep{kFocusPercent.min, kFocusHeightPercent.max, kFocusDensity.max},
          "size sweep: the launch's step once, last; a launch outside the ranges clamped into them");
}

// A frame every `frameMs` from `from` to `to` (composed or not): the steps applied, with the composed time each came at.
struct Clock {
    uint64_t composedMs = 0, last = 0;
    std::vector<std::pair<int, uint64_t>> applied;
    int ends = 0;
    void run(SizeSweep& s, uint64_t from, uint64_t to, uint64_t frameMs, bool composed) {
        for (uint64_t t = from; t < to; t += frameMs) {
            if (composed && last)
                composedMs += std::min<uint64_t>(t - last, kSizeSweepFrameMs);
            last = composed ? t : 0;
            const int step = s.tick(t, composed);
            if (step >= 0)
                applied.emplace_back(step, composedMs);
            ends += s.finished() ? 1 : 0;
        }
    }
};

void stepping() {
    SizeSweep off;
    off.configure(0, size_sweep_table({35, 35, 100}));
    bool none = true;
    for (uint64_t t = 0; t < 100000; t += 500)
        none = none && off.tick(t, true) < 0 && !off.finished();
    check(!off.on() && none && off.reapply() < 0 && !off.session_end(), "size sweep: off (0 s): no step, no end, nothing");

    const std::vector<SizeSweepStep> table = size_sweep_table({35, 35, 100});
    SizeSweep s;
    s.configure(5, table);
    Clock c;
    c.run(s, 1000, 1000 + 4000, 14, false);  // a loading screen: nothing composed, nothing applied
    const bool waited = c.applied.empty();
    c.run(s, 5000, 5000 + 5500 * (table.size() + 2), 14, true);  // composed at 72 Hz
    bool order = c.applied.size() == table.size();
    for (size_t i = 1; order && i < c.applied.size(); ++i)
        order = c.applied[i].first == static_cast<int>(i) && c.applied[i].second - c.applied[i - 1].second >= 5000;
    check(waited && order && c.applied[0].first == 0 && c.ends == 1 && s.done(),
          "size sweep: the clock starts at the first composed frame; each step held 5 s of composed frames; the end once");

    // A gap of a minute (several steps' worth) after step 2: no steps back to back when frames come again.
    SizeSweep g;
    g.configure(5, table);
    Clock k;
    k.run(g, 0, 11000, 14, true);              // steps 0, 1, 2
    k.run(g, 11000, 71000, 14, false);         // the gap: nothing composed
    k.run(g, 71000, 71000 + 12000, 14, true);  // composed again
    bool spaced = k.applied.size() >= 3;
    for (size_t i = 1; spaced && i < k.applied.size(); ++i)
        spaced = k.applied[i].second - k.applied[i - 1].second >= 5000;
    check(spaced && k.applied.size() == 5, "size sweep: a gap longer than several steps fires none back to back");

    // A settings change re-applies the step in effect; a session's end mid-sweep asks to restore; a new session again.
    check(g.reapply() == 4 && g.running(), "size sweep: a settings change during the sweep: the current step again");
    check(g.session_end() && g.done() && g.reapply() < 0 && !g.session_end(),
          "size sweep: the session ends mid-sweep: restore once, the sweep over for the session");
    g.reset();
    check(g.tick(500000, true) == 0, "size sweep: a new session starts it again from the first step");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    table();
    stepping();
    return test_result();
}
