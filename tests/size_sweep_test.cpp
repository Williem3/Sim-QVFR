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

void stepping() {
    SizeSweep off;
    off.configure(0, size_sweep_table({35, 35, 100}));
    bool none = true;
    for (uint64_t t = 0; t < 100000; t += 500)
        none = none && off.tick(t) < 0 && !off.finished(t);
    check(!off.on() && none, "size sweep: off (0 s): no step, no end, nothing applied");

    SizeSweep s;
    const std::vector<SizeSweepStep> table = size_sweep_table({35, 35, 100});
    s.configure(5, table);
    std::vector<std::pair<int, uint64_t>> applied;
    int ends = 0;
    uint64_t endAt = 0;
    for (uint64_t t = 1000; t < 1000 + 5000 * (table.size() + 3); t += 250) {  // a frame every 250 ms
        const int step = s.tick(t);
        if (step >= 0)
            applied.emplace_back(step, t);
        if (s.finished(t)) {
            ++ends;
            endAt = t;
        }
    }
    bool order = applied.size() == table.size();
    for (size_t i = 0; order && i < applied.size(); ++i)
        order = applied[i].first == static_cast<int>(i) && applied[i].second == 1000 + 5000 * i;
    check(order && ends == 1 && endAt == 1000 + 5000 * table.size() && s.done(),
          "size sweep: each step applied once at its time (5 s held), the end said once after the last's hold");
    s.reset();
    check(s.tick(90000) == 0, "size sweep: a new session starts it again from the first step");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    table();
    stepping();
    return test_result();
}
