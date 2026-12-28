// Offline check of the twin workers' priority rule (engine/twin_boost.h): the 13:56 drive's case (the game draws with
// 367 twins queued, its stereo draws waiting, the queue falling 1.4 a second at below normal), replayed frame by frame
// at 90 Hz. With the rule: below normal before the first frame, normal from the first frame a stereo draw waits until
// the queue is empty, a notice at the start, every 5 s and at the end. Control: the rule before (below normal always,
// no notice) leaves every waiting frame at below normal and says nothing.
#include <cstdio>

#include <vector>

#include "engine/twin_boost.h"
#include "test_util.h"

namespace {

namespace mv = simqvfr::mv12;

struct Replay {
    int framesWaitingBelow = 0, framesBoosted = 0, notices = 0, starts = 0, ends = 0;
    bool boostedBeforeFirstFrame = false, boostedAfterEmpty = false;
};
// `rule` false: the rule before (no step taken).
Replay replay(bool rule) {
    mv::TwinBoostState s;
    Replay r;
    size_t left = 367;
    uint64_t pending = 0, made = 23;
    bool boosted = false;
    for (int f = -90; f < 90 * 120; ++f) {  // (a second before the first frame, then two minutes)
        const bool drawn = f >= 0;
        const uint64_t nowMs = static_cast<uint64_t>(10000 + f * 11);
        if (drawn && left) pending += 40;  // (stereo draws without focus views while their twins are queued)
        // (the queue: 1.4 a second at below normal, 12 a second at normal)
        const double rate = boosted ? 12.0 : 1.4;
        if (left && f % static_cast<int>(90 / rate + 1) == 0) --left, ++made;
        if (rule) {
            switch (mv::twin_boost_step(s, drawn, left, pending, made, nowMs)) {
                case mv::TwinBoostStep::kStart:
                    boosted = true, ++r.starts, ++r.notices;
                    break;
                case mv::TwinBoostStep::kNotice:
                    ++r.notices;
                    break;
                case mv::TwinBoostStep::kEnd:
                    boosted = false, ++r.ends, ++r.notices;
                    break;
                default:
                    break;
            }
        }
        if (!drawn && boosted) r.boostedBeforeFirstFrame = true;
        if (drawn && !left && boosted) r.boostedAfterEmpty = true;
        if (drawn && left && !boosted) ++r.framesWaitingBelow;
        if (boosted) ++r.framesBoosted;
    }
    return r;
}

void boost_checks() {
    const Replay on = replay(true);
    const bool ok = on.starts == 1 && on.ends == 1 && on.framesWaitingBelow <= 1 && !on.boostedBeforeFirstFrame &&
                    !on.boostedAfterEmpty && on.notices >= 3;
    std::printf(
        "twin gate boost: from the first frame a stereo draw waits: starts=%d ends=%d, frames waiting below normal=%d, "
        "boosted before the first frame=%d, after the queue emptied=%d, notices=%d -> %s\n",
        on.starts, on.ends, on.framesWaitingBelow, on.boostedBeforeFirstFrame ? 1 : 0, on.boostedAfterEmpty ? 1 : 0,
        on.notices, ok ? "PASS" : "CHECK");
    check(ok, "twin boost: normal priority while stereo draws wait, below normal otherwise, the headset told");
    const Replay off = replay(false);
    const bool ctl = off.framesWaitingBelow > 90 * 60 && off.notices == 0;
    std::printf("twin gate boost control: the rule before, frames waiting below normal=%d, notices=%d -> %s\n",
                off.framesWaitingBelow, off.notices, ctl ? "FAIL as it must" : "CHECK");
    check(ctl, "twin boost: the control: below normal always, the focus views missing for a minute without a word");
    // No boost when nothing waits (twins queued, but no stereo draw needs one yet), nor before the first frame.
    mv::TwinBoostState s;
    const bool quiet = mv::twin_boost_step(s, true, 50, 0, 0, 1000) == mv::TwinBoostStep::kNone &&
                       mv::twin_boost_step(s, false, 50, 10, 0, 2000) == mv::TwinBoostStep::kNone;
    std::printf("twin gate boost quiet: queued with no draw waiting, and before the first frame: no boost=%d -> %s\n",
                quiet ? 1 : 0, quiet ? "PASS" : "CHECK");
    check(quiet, "twin boost: only once a stereo draw waits after the first frame");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    boost_checks();
    return test_result();
}
