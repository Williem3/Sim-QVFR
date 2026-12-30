// Offline check of the D3D12 paced frame generator's rules (layer/framegen_paced_d3d12/), without a device or a runtime:
// which frame a refresh shows and that a refresh never goes without a picture once one was shown (rules.h pick_newest),
// how long the presenter waits for a due frame given our queue's measured lateness (QueueDelay), which stand-in the game
// may draw into (free_stand_in), the order of the reasons that keep it off (engine.h decide), and which launches run it
// (hooks.h selected: the game's mod and the ini key, default core), the own-rate reasons, which changes of the headset's
// refresh break pace.h's arithmetic and the watch that starts a fresh pace (refresh_watch.h), and the picture's
// default. Each check has a control with the rule broken.
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <string>
#include <vector>

#include "games/identity_adapter.h"
#include "layer/framegen_paced/automatic.h"
#include "layer/framegen_paced/pace.h"
#include "layer/framegen_paced_d3d12/automatic_need.h"
#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/frame_trace.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "layer/framegen_paced_d3d12/memory.h"
#include "layer/framegen_paced_d3d12/picture.h"
#include "layer/framegen_paced_d3d12/refresh_watch.h"
#include "layer/framegen_paced_d3d12/rules.h"
#include "layer/framegen_warp.h"
#include "layer/state.h"
#include "log.h"
#include "test_util.h"

namespace {

namespace fg = simqvfr::layer::framegen_paced_d3d12;

void gate(const char* rung, bool ok, const std::string& values) {
    std::printf("framegen_paced_d3d12 gate %s: %s -> %s\n", rung, values.c_str(), ok ? "PASS" : "CHECK");
    check(ok, rung);
}
void control(const char* rung, bool failed, const std::string& values) {
    std::printf("framegen_paced_d3d12 gate %s control: %s -> %s\n", rung, values.c_str(),
                failed ? "FAIL as it must" : "PASSED (CHECK: the check can't fail)");
    check(failed, (std::string(rung) + " control").c_str());
}

// A presenter over made-up slots: the game finishes its frames late for a stretch (a slow queue); what does each slot
// show? `probeRule`: the probe's rule (nothing new done: no picture) instead of the engine's.
struct Shown {
    int blank = 0, back = 0, shown = 0;
};
Shown play(bool probeRule) {
    Shown out;
    std::vector<fg::Waiting> waiting;
    std::vector<int> frameOf;  // the frame number of each waiting one
    int current = -1, next = 0;
    for (int64_t slot = 1; slot <= 200; ++slot) {
        if (slot % 2 == 1) {  // the game starts a frame every other slot, due two slots later
            waiting.push_back({false, slot + 2});
            frameOf.push_back(next++);
        }
        // Finished two slots after it started, but from slot 60 to 110 the queue is slow: nothing finishes.
        for (size_t i = 0; i < waiting.size(); ++i)
            if (waiting[i].first + 0 <= slot && (slot < 60 || slot > 110)) waiting[i].finished = true;
        bool unfinished = false;
        const int take = fg::pick_newest(waiting, slot, unfinished);
        bool fresh = false;
        if (take >= 0) {
            const int f = frameOf[take];
            out.back += current >= 0 && f < current;
            current = f;
            fresh = true;
            waiting.erase(waiting.begin(), waiting.begin() + take + 1);
            frameOf.erase(frameOf.begin(), frameOf.begin() + take + 1);
        }
        const bool picture = current >= 0 && (!probeRule || fresh);
        if (current >= 0) out.blank += !picture;
        out.shown += picture;
    }
    return out;
}

void never_blank() {
    const Shown ok = play(false), probe = play(true);
    gate("never_blank", ok.blank == 0 && ok.back == 0 && ok.shown > 150,
         "slow queue for 50 slots: blank " + std::to_string(ok.blank) + ", went back " + std::to_string(ok.back) +
             ", with a picture " + std::to_string(ok.shown) + " of 200");
    control("never_blank", probe.blank > 0,
            "the probe's rule (no new copy, no picture): blank " + std::to_string(probe.blank));
}

// The newest due one that is finished; a rule that forgets "finished" would show a frame still being drawn.
int pick_ignoring_finished(const std::vector<fg::Waiting>& w, int64_t slot) {
    int take = -1;
    for (int i = 0; i < (int)w.size(); ++i)
        if (w[i].first <= slot) take = i;
    return take;
}

void pick_rule() {
    bool unfinished = false;
    const std::vector<fg::Waiting> w = {{true, 3}, {true, 5}, {false, 6}, {true, 9}};
    const int at6 = fg::pick_newest(w, 6, unfinished);
    gate("pick", at6 == 1 && unfinished,
         "slot 6 takes " + std::to_string(at6) + ", a due one unfinished " + std::to_string(unfinished));
    const int broken = pick_ignoring_finished(w, 6);
    control("pick", broken != 1, "\"finished\" left out: slot 6 takes " + std::to_string(broken));
}

void queue_delay() {
    fg::QueueDelay d;
    constexpr int64_t kMs = 1'000'000, kPeriod = 11'111'111;
    for (int i = 0; i < 90; ++i) d.add(i * kPeriod, (i % 20 == 0 ? 9 : 2) * kMs);  // mostly 2, one in 20 at 9
    const int64_t p90 = d.p90(), limit = d.pick_limit(0, kPeriod, 0.4);
    gate("queue_delay", p90 >= 2 * kMs && p90 <= 9 * kMs && limit == (int64_t)(0.4 * kPeriod) - p90,
         "p90 " + std::to_string(p90 / 1000) + " us, the pick's wait " + std::to_string(limit / 1000) + " us of " +
             std::to_string((int64_t)(0.4 * kPeriod) / 1000));
    fg::QueueDelay late;
    for (int i = 0; i < 20; ++i) late.add(i * kPeriod, 20 * kMs);  // later than the whole budget
    control("queue_delay", late.pick_limit(0, kPeriod, 0.4) != (int64_t)(0.4 * kPeriod),
            "our queue 20 ms late: the wait " + std::to_string(late.pick_limit(0, kPeriod, 0.4) / 1000) + " us");
    fg::QueueDelay old;
    old.add(0, 30 * kMs);
    old.add(2'000'000'000, 1 * kMs);  // two seconds later: the old sample is out of the window
    check(old.p90() == 1 * kMs, "queue delay: a sample older than a second is dropped");
}

void stand_ins() {
    std::vector<fg::StandIn> s = {{true, false, 5}, {false, true, 6}, {false, false, 9}};
    gate("stand_in", fg::free_stand_in(s, 9) == 2 && fg::free_stand_in(s, 8) == -1,
         "in a frame, published, copy at 9: free with our queue at 9 -> " + std::to_string(fg::free_stand_in(s, 9)) +
             ", at 8 -> " + std::to_string(fg::free_stand_in(s, 8)));
    control("stand_in", fg::free_stand_in(s, 8, true) == 2,
            "the read check dropped: at 8 -> " + std::to_string(fg::free_stand_in(s, 8, true)));
    std::vector<fg::StandIn> one = {{false, true, 3}};
    check(fg::free_stand_in(one, 3) == 0, "stand-in: a static swapchain's one image is free once read");
}

void reasons() {
    fg::Guards g;
    check(fg::decide(g) == fg::Block::Off, "decide: not wanted: off");
    g.wanted = true;
    check(fg::decide(g) == fg::Block::Starting, "decide: no frame yet: starting");
    g.started = true;
    check(fg::decide(g) == fg::Block::None, "decide: on");
    g.memory = false;
    check(fg::decide(g) == fg::Block::NoMemory, "decide: memory short: off, the density as it is");
    g.failed = true;
    check(fg::decide(g) == fg::Block::Failed, "decide: a presenter that never came back beats the rest");

    // The D3D11 engine's own-rate reasons, with generated pictures only; copies asked for stay at 2x.
    fg::Guards p;
    p.wanted = p.started = true;
    p.image = p.vectors = false;
    p.broken = true;
    p.fullRate = true;
    const fg::Block copies = fg::decide(p);
    p.warps = true;
    const fg::Block broken = fg::decide(p);
    p.broken = false;
    const fg::Block noImage = fg::decide(p);
    p.image = true;
    const fg::Block noVectors = fg::decide(p);
    p.vectors = true;
    const fg::Block fullRate = fg::decide(p);
    p.fullRate = false;
    const fg::Block on = fg::decide(p);
    p.memory = false;
    p.broken = true;
    const fg::Block brokenShort = fg::decide(p);
    const bool ok = copies == fg::Block::None && broken == fg::Block::Broken && noImage == fg::Block::NoImage &&
                    noVectors == fg::Block::NoVectors && fullRate == fg::Block::FullRate && on == fg::Block::None &&
                    brokenShort == fg::Block::Broken;
    const auto t = [](fg::Block b) { return std::string(fg::block_text(b)); };
    gate("own_rate_reasons", ok,
         "copies, all missing: " + t(copies) + "; pictures broken: " + t(broken) + "; no eyes: " + t(noImage) +
             "; no vectors: " + t(noVectors) + "; automatic full: " + t(fullRate) + "; all there: " + t(on) +
             "; broken with memory short: " + t(brokenShort));
    // The control: the engine's rule before (off, failed, memory, starting) keeps 2x for every one of them.
    const auto before = [](const fg::Guards& c) {
        return !c.wanted    ? fg::Block::Off
               : c.failed   ? fg::Block::Failed
               : !c.memory  ? fg::Block::NoMemory
               : !c.started ? fg::Block::Starting
                            : fg::Block::None;
    };
    fg::Guards q;
    q.wanted = q.started = q.warps = true;
    q.vectors = false;
    control("own_rate_reasons", before(q) == fg::Block::None, "the rule before: no vectors -> " + t(before(q)));
}

// ---- a change of the headset's refresh while running (pace.h and automatic.h, shared: not changed)

constexpr int64_t period_of(int hz) {
    return 1'000'000'000 / hz;
}

// pace.h fed refreshes at `fromHz`, then at `toHz`: its period after the change and the slots it counts a refresh;
// Automatic's refresh after it (its return need times its shares).
struct Measured {
    int64_t pace = 0, automatic = 0;
    double slotsPerRefresh = 0;
};
Measured measure(int fromHz, int toHz, bool freshAtChange) {
    using simqvfr::layer::framegen_paced::Automatic;
    using simqvfr::layer::framegen_paced::Pace;
    Pace pace;
    Automatic automatic;
    int64_t time = 1'000'000'000, now = 0;
    for (int i = 0; i < 200; ++i) {
        time += period_of(fromHz);
        now += period_of(fromHz);
        pace.tick(time, period_of(fromHz));
        automatic.frame(now, period_of(fromHz), 2 * period_of(fromHz), 1'000'000, 1'000'000);
    }
    if (freshAtChange) {
        pace = Pace{};
        automatic = Automatic{};
    }
    const int64_t from = pace.now().index;
    for (int i = 0; i < 200; ++i) {
        time += period_of(toHz);
        now += period_of(toHz);
        pace.tick(time, period_of(toHz));
        automatic.frame(now, period_of(toHz), 2 * period_of(toHz), 1'000'000, 1'000'000);
    }
    Measured m;
    m.pace = pace.period();
    m.automatic = (int64_t)((double)automatic.return_need_ns() * automatic.belowShare * (1 + automatic.headroomShare));
    m.slotsPerRefresh = (double)(pace.now().index - from) / 200.0;
    return m;
}

bool off_by(int64_t is, int64_t should) {
    return std::llabs(is - should) > should / 50;
}

void refresh_change() {
    const int pairs[][2] = {{120, 90}, {120, 80}, {120, 72}, {120, 60}, {90, 80},  {90, 72},  {90, 60},
                            {80, 72},  {144, 90}, {144, 72}, {72, 90},  {60, 120}, {90, 120}, {80, 120}};
    std::string text, broken;
    bool upwardBroken = false, automaticDiffers = false, anyBroken = false;
    for (const auto& pr : pairs) {
        const Measured m = measure(pr[0], pr[1], false);
        const bool paceOff = off_by(m.pace, period_of(pr[1])), autoOff = off_by(m.automatic, period_of(pr[1]));
        text += std::to_string(pr[0]) + "->" + std::to_string(pr[1]) + " Hz: pace " + std::to_string(m.pace / 1000) +
                " us (" + (paceOff ? "BROKEN" : "right") + ", " + std::to_string(m.slotsPerRefresh).substr(0, 4) +
                " slots a refresh), automatic " + (autoOff ? "BROKEN" : "right") + "; ";
        if (paceOff) broken += std::to_string(pr[0]) + "->" + std::to_string(pr[1]) + " ";
        anyBroken |= paceOff;
        upwardBroken |= paceOff && pr[1] > pr[0];
        automaticDiffers |= paceOff != autoOff;
    }
    std::printf("framegen_paced_d3d12 refresh_change measured: %s\n", text.c_str());
    // An observation that the fault is real (for the changes named), and only downward, the same in both rules.
    gate("refresh_change_real", anyBroken && !upwardBroken && !automaticDiffers,
         "2x broken after: " + (broken.empty() ? std::string("none") : broken) + "; upward broken " +
             std::to_string(upwardBroken) + ", Automatic unlike the pace " + std::to_string(automaticDiffers));
    const Measured fresh = measure(120, 80, true);
    control("refresh_change_real", !off_by(fresh.pace, period_of(80)),
            "a fresh pace at the change: 120->80 Hz period " + std::to_string(fresh.pace / 1000) + " us, measures right");
}

// The presenter's watch and a fresh pace (refresh_watch.h, as presenter.cpp uses them) over made-up refreshes of ours:
// each with the display's true period, how many of its refreshes the display time steps by (2: we are shown every
// other one) and the period the runtime reports; the game starts a frame every other slot. `rateHz`: what the runtime
// says its display runs at (0: XR_FB_display_refresh_rate not there).
struct Refresh {
    int64_t period = 0;
    int steps = 1;
    int64_t reported = 0;
};
enum class Rule { PaceAlone, Watch, Naive, AtOnce, WholeRestarts, RateIgnored };
struct Watched {
    int restarts = 0, firstRestart = -1, outOfOrder = 0, unconfirmed = 0, longestHold = 0;
    int64_t period = 0;
    double lowest = 1e9;  // the game's frames a true refresh, its lowest one-second window (from `from`)
    double last = 0;      // ... the last full window
};
Watched watch_run(int refreshes, const std::function<Refresh(int)>& at, const std::function<double(int)>& rateHz,
                  Rule rule, int from = 0) {
    using simqvfr::layer::framegen_paced::Pace;
    Pace pace;
    fg::RefreshWatch w;
    Watched out;
    int64_t time = 5'000'000'000, lastTime = 0, lastDue = 0, windowFrom = time;
    int sinceStart = 0, windowFrames = 0;
    for (int i = 0; i < refreshes; ++i) {
        const Refresh r = at(i);
        time += r.period * r.steps;
        pace.tick(time, r.reported);
        int64_t to = 0;
        const int64_t step = lastTime ? time - lastTime : 0;
        lastTime = time;
        bool lasting = false;
        if (rule == Rule::AtOnce) {
            lasting = std::llabs(r.reported - pace.period()) > pace.period() / 30;
            to = r.reported;
        } else if (rule != Rule::PaceAlone) {
            lasting = w.refresh(r.reported, step, pace.period(), to);
        }
        if (lasting) {
            const double hz = rule == Rule::RateIgnored ? 0 : rateHz(i);
            const bool restart =
                rule != Rule::Watch && rule != Rule::RateIgnored
                    ? true
                    : fg::judge_refresh(to, w.steady() ? w.steady() : pace.period(), hz) == fg::RefreshChange::Restart;
            if (restart) {
                ++out.restarts;
                if (out.firstRestart < 0) out.firstRestart = i;
                if (rule == Rule::Naive) {
                    pace = Pace{};
                    pace.tick(time, to);
                } else {
                    lastDue += fg::restart_pace(pace, time, to, lastDue, 2);
                }
            } else {
                ++out.unconfirmed;
            }
        }
        ++sinceStart;
        if (pace.ready(2)) {
            const Pace::Frame f = pace.start(2);
            out.outOfOrder += f.due <= lastDue;
            lastDue = f.due;
            if (i >= from) out.longestHold = std::max(out.longestHold, sinceStart);
            sinceStart = 0;
            ++windowFrames;
        }
        if (time - windowFrom >= 1'000'000'000) {  // a second of display time: frames against its true refreshes
            const double share = (double)windowFrames * (double)r.period / (double)(time - windowFrom);
            if (i >= from) out.lowest = std::min(out.lowest, share);
            out.last = share;
            windowFrom = time;
            windowFrames = 0;
        }
    }
    out.period = pace.period();
    return out;
}

std::string text(const Watched& w) {
    return "fresh paces " + std::to_string(w.restarts) + " (first at refresh " + std::to_string(w.firstRestart) +
           "), kept for want of the runtime's word " + std::to_string(w.unconfirmed) + ", period " +
           std::to_string(w.period / 1000) + " us, the game's lowest second " + std::to_string(w.lowest).substr(0, 4) +
           " of the refresh, its last " + std::to_string(w.last).substr(0, 4) + ", out of order " +
           std::to_string(w.outOfOrder) + ", longest wait " + std::to_string(w.longestHold) + " refreshes";
}

void refresh_restart() {
    const int64_t p120 = period_of(120), p80 = period_of(80), p60 = period_of(60);
    const auto none = [](int) { return 0.0; };
    const auto change = [](int64_t a, int64_t b) {
        return [=](int i) { return i < 300 ? Refresh{a, 1, a} : Refresh{b, 1, b}; };
    };
    // 120 to 80 Hz (not a whole multiple): a fresh pace once the period lasted, without the runtime's word.
    const Watched down = watch_run(900, change(p120, p80), none, Rule::Watch, 600);
    const double lastingRefreshes = (double)fg::RefreshWatch::kLastingNs / (double)p80;
    gate("refresh_restart",
         down.restarts == 1 && !off_by(down.period, p80) && down.lowest > 0.45 && down.lowest < 0.55 &&
             !down.outOfOrder && down.longestHold <= 4 && down.firstRestart - 300 <= (int)lastingRefreshes + 3,
         "120->80 Hz: " + text(down));
    const Watched alone = watch_run(900, change(p120, p80), none, Rule::PaceAlone, 600);
    control("refresh_restart", alone.lowest > 0.9, "pace.h alone: " + text(alone));
    const Watched naive = watch_run(900, change(p120, p80), none, Rule::Naive, 600);
    control("refresh_restart", naive.outOfOrder > 0, "a fresh pace that doesn't carry the slots on: " + text(naive));
    // Not set off by one late refresh, nor a second of a reported double period; upward: pace.h's own rule.
    const auto lateOnce = [=](int i) { return Refresh{p120, i == 400 ? 2 : 1, p120}; };
    const auto doubledSecond = [=](int i) {
        return i >= 400 && i < 460 ? Refresh{p120, 2, 2 * p120} : Refresh{p120, 1, p120};
    };
    const Watched late = watch_run(900, lateOnce, none, Rule::Watch);
    const Watched second = watch_run(900, doubledSecond, none, Rule::Watch);
    const Watched up = watch_run(900, change(p80, p120), none, Rule::Watch);
    gate("refresh_restart_steady",
         !late.restarts && !second.restarts && !second.unconfirmed && !up.restarts && !late.outOfOrder &&
             !off_by(up.period, p120),
         "one late refresh: " + text(late) + "; 1 s at a reported double period: " + text(second) +
             "; 80->120 Hz: " + text(up));
    const Watched eager = watch_run(900, doubledSecond, none, Rule::AtOnce);
    control("refresh_restart_steady", eager.restarts > 0, "any differing period at once: " + text(eager));

    // Shown every other refresh for 10 s (the display time stepping two refreshes, the period reported twice): a whole
    // multiple, no word from the runtime: the pace kept, the game never under half the refresh; back after it.
    const auto halved = [=](int i) {
        return i >= 300 && i < 900 ? Refresh{p120, 2, 2 * p120} : Refresh{p120, 1, p120};
    };
    const auto at120 = [](int) { return 120.0; };
    const Watched h = watch_run(1500, halved, at120, Rule::Watch, 100);
    gate("refresh_halved",
         !h.restarts && h.unconfirmed > 0 && h.lowest >= 0.45 && h.last > 0.45 && !off_by(h.period, p120) &&
             !h.outOfOrder,
         "10 s shown every other refresh, the runtime saying 120 Hz: " + text(h));
    const Watched hw = watch_run(1500, halved, at120, Rule::WholeRestarts, 100);
    control("refresh_halved", hw.restarts > 0 && hw.lowest < 0.35,
            "a whole multiple restarts without the runtime's word: " + text(hw));
    // Late and back again, over and over (3 s every other refresh, 1 s every one).
    const auto cycles = [=](int i) {
        const int k = i % 300;  // after 300 at 120 Hz: 180 refreshes of 16.7 ms (3 s), 120 of 8.3 ms (1 s)
        return i >= 300 && k < 180 ? Refresh{p120, 2, 2 * p120} : Refresh{p120, 1, p120};
    };
    const Watched c = watch_run(1800, cycles, at120, Rule::Watch, 100);
    gate("refresh_halved_cycles", !c.restarts && c.lowest >= 0.45 && !c.outOfOrder,
         "five cycles of 3 s every other refresh, 1 s every one: " + text(c));
    const Watched cw = watch_run(1800, cycles, at120, Rule::WholeRestarts, 100);
    control("refresh_halved_cycles", cw.restarts > 1 && cw.lowest < 0.35,
            "a whole multiple restarts without the runtime's word: " + text(cw));
    // 120 to 60 Hz for real: with the runtime's word (60 Hz) a fresh pace; without it the pace kept (the game at the
    // new refresh, each frame once: the price of not guessing).
    const auto to60 = change(p120, p60);
    const auto says60 = [](int i) { return i < 300 ? 120.0 : 60.0; };
    const Watched yes = watch_run(900, to60, says60, Rule::Watch, 600);
    const Watched no = watch_run(900, to60, none, Rule::Watch, 600);
    gate("refresh_halved_confirmed",
         yes.restarts == 1 && !off_by(yes.period, p60) && yes.lowest > 0.45 && yes.lowest < 0.55 && !yes.outOfOrder &&
             !no.restarts && no.unconfirmed > 0,
         "120->60 Hz, the runtime saying 60: " + text(yes) + "; no word from it: " + text(no));
    const Watched ignored = watch_run(900, to60, says60, Rule::RateIgnored, 600);
    control("refresh_halved_confirmed", !ignored.restarts, "the runtime's word ignored: " + text(ignored));
    // Shown two refreshes of three (steps of one and two refreshes): never a lasting period, at 1.5x or 2x reported.
    const auto twoThirds = [=](int64_t reported) {
        return [=](int i) {
            return i >= 300 && i < 1200 ? Refresh{p120, i % 2 ? 2 : 1, reported} : Refresh{p120, 1, p120};
        };
    };
    const Watched t15 = watch_run(1500, twoThirds(p120 * 3 / 2), at120, Rule::Watch);
    const Watched t2 = watch_run(1500, twoThirds(2 * p120), at120, Rule::Watch);
    gate("refresh_two_thirds", !t15.restarts && !t2.restarts && !off_by(t15.period, p120) && !off_by(t2.period, p120),
         "two refreshes of three, reported 1.5x: " + text(t15) + "; reported 2x: " + text(t2));
    // (a reported 1.5x is pace.h's own period at once: integer rounding takes 12.5 ms as it is, nothing to watch)
    const Watched t2w = watch_run(1500, twoThirds(2 * p120), at120, Rule::WholeRestarts);
    control("refresh_two_thirds", t2w.restarts > 0,
            "reported 2x, a whole multiple restarts without the runtime's word: " + text(t2w));
}

// ---- the frame trace's segments (frame_trace.h): a made-up frame, each segment from its two ends

void frame_trace_segments() {
    namespace tr = fg::trace;
    constexpr int64_t ms = 1'000'000;
    tr::FrameRecord f;  // the wait returns at 100 ms; its GPU waited on (the frame before done at 118)
    f.waitReturn = 100 * ms;
    f.prevGpuEnd = 118 * ms;
    f.beginCall = 119 * ms;
    f.beginReturn = 120 * ms;
    f.firstSubmit = 121 * ms;
    f.firstDirect = 121 * ms;
    f.gpuStart = 122 * ms;
    f.lastSubmit = 126 * ms;
    f.endCall = 127 * ms;
    f.gpuEnd = 140 * ms;
    f.nextWaitCall = 128 * ms;
    f.presenterEnd = 110 * ms;
    f.presentIn = 127 * ms + ms / 2;
    f.presentOut = 128 * ms;
    f.presents = 1;
    f.syncInterval = 0;
    const tr::Segments g = tr::segments_of(f);
    tr::Summary sum;
    sum.add(f);
    tr::FrameRecord bare;  // nothing but its wait and begin known
    bare.waitReturn = 200 * ms;
    bare.beginCall = 230 * ms;
    sum.add(bare);
    const bool ok = g.waitToBegin == 19 && g.waitToSubmit == 21 && g.submitToEnd == 1 && g.endToWait == 1 &&
                    g.queueLag == 1 && g.gpuAfterEnd == 13 && g.gpu == 18 && g.prevGpuToBegin == 1 && g.inSlot == 9 &&
                    g.presentBlocked == 0.5 && sum.frames() == 2 && sum.average(0) == 24.5 && sum.average(6) == 18;
    gate("frame_trace_segments", ok,
         "wait to begin " + std::to_string(g.waitToBegin) + ", GPU " + std::to_string(g.gpu) +
             ", the frame before's GPU end to this begin " + std::to_string(g.prevGpuToBegin) +
             "; two frames, one bare: wait to begin averaged " + std::to_string(sum.average(0)) + ", the GPU " +
             std::to_string(sum.average(6)) + " (over the one that has it); " + sum.text());
    const double naive = (g.gpu + 0) / 2;  // (a frame without the GPU stamps counted as 0)
    control("frame_trace_segments", naive != 18,
            "the GPU averaged over every frame, unknown as 0: " + std::to_string(naive));
    tr::Summary unknown;  // the bare frame alone: its GPU not known, said so
    unknown.add(bare);
    gate("frame_trace_unknown", unknown.text().find("done not known") != std::string::npos && unknown.average(6) < 0,
         "a frame without its GPU stamps: " + unknown.text());
}

// ---- Automatic's CPU need by the game's threads (automatic_need.h)

void cpu_need_rule() {
    constexpr int64_t ms = 1'000'000;
    fg::FrameCalls one;  // one thread: 40 ms a frame, 15 held to the pace, 10 for a stand-in: 15 its own
    one.intervalNs = 40 * ms;
    one.heldNs = 25 * ms;
    fg::FrameCalls heavy;  // split: the rendering thread's 25 ms of work; the waiting thread held 38 ms meanwhile
    heavy.intervalNs = 40 * ms;
    heavy.split = true;
    heavy.heldNs = 38 * ms + 3 * ms;  // (summed over both threads: overlapping)
    heavy.waitCpuNs = 1 * ms;
    heavy.waitWorkNs = 2 * ms;
    heavy.waitHoldNs = 38 * ms;
    heavy.renderNs = 28 * ms;
    heavy.renderHeldNs = 3 * ms;
    // AC EVO's pattern: the waiting thread never held in xrWaitFrame, but it waits in its own code for the rendering
    // thread, which we hold 30 ms in xrBeginFrame: its wall time 38 ms, its CPU 1 ms; the rendering thread's own 2.
    fg::FrameCalls ace;
    ace.intervalNs = 40 * ms;
    ace.split = true;
    ace.heldNs = 30 * ms;
    ace.waitCpuNs = 1 * ms;
    ace.waitWorkNs = 38 * ms;
    ace.waitHoldNs = 0;
    ace.renderNs = 32 * ms;
    ace.renderHeldNs = 30 * ms;
    fg::FrameCalls busy = ace;  // ... the waiting thread really computing 25 ms
    busy.waitCpuNs = 25 * ms;
    fg::FrameCalls changed = heavy;  // the waiting thread just changed: neither its CPU nor its wall time known
    changed.waitCpuNs = changed.waitWorkNs = changed.waitHoldNs = -1;
    fg::FrameCalls none = changed;  // nothing known: the whole interval
    none.renderNs = -1;
    const int64_t a = fg::cpu_need(one), b = fg::cpu_need(heavy), c = fg::cpu_need(ace), d = fg::cpu_need(busy),
                  e = fg::cpu_need(changed), f = fg::cpu_need(none);
    gate("cpu_need_rule", a == 15 * ms && b == 25 * ms && c == 10 * ms && d == 25 * ms && e == 37 * ms && f == 40 * ms,
         "one thread " + std::to_string(a / ms) + " ms; split, render-bound " + std::to_string(b / ms) +
             "; AC EVO's pattern " + std::to_string(c / ms) +
             " (the interval less our 30 ms hold); its waiting "
             "thread computing 25 ms " +
             std::to_string(d / ms) + "; the waiting thread just changed " + std::to_string(e / ms) +
             " (the interval less the rendering thread's hold); nothing known " + std::to_string(f / ms) +
             " (the interval)");
    const int64_t summed = std::max<int64_t>(0, heavy.intervalNs - heavy.heldNs);
    const int64_t wall = std::max(ace.waitWorkNs, fg::render_own(ace));
    control("cpu_need_rule", summed < 16 * ms && wall > 25 * ms,
            "every hold off the interval, whichever thread: the render-bound game " + std::to_string(summed / ms) +
                " ms; the waiting thread's wall time as its work (ffe09a26): AC EVO's pattern " +
                std::to_string(wall / ms) + " ms, never under a refresh");
}

// ---- the reason's line: a reason that comes and goes says so at most once a second

void reason_lines() {
    const auto lines = [](size_t from) {
        const std::string log = read_text(simqvfr::log_file());
        int c = 0;
        for (size_t at = from; (at = log.find("framegen paced d3d12: ", at)) != std::string::npos; ++at)
            c += log.compare(at + 22, 7, "waiting") == 0 || log.compare(at + 22, 3, "on:") == 0;
        return c;
    };
    Sleep(1100);  // (any line before: its second over)
    size_t from = read_text(simqvfr::log_file()).size();
    for (int i = 0; i < 40; ++i) fg::reason_for_tests(i % 2 ? fg::Block::None : fg::Block::NoVectors);  // (ends on)
    const int inSecond = lines(from);
    Sleep(1100);
    fg::reason_for_tests(fg::Block::None);  // (the held line, its second over)
    const int after = lines(from);
    const std::string log = read_text(simqvfr::log_file()).substr(from);
    gate("reason_lines", inSecond == 1 && after == 2 && log.find("changes in a second") != std::string::npos,
         "40 changes in a moment: lines " + std::to_string(inSecond) + ", a second later " + std::to_string(after) +
             " (the last reason with its count)");
    // The control: every change its own line (the rule before).
    from = read_text(simqvfr::log_file()).size();
    for (int i = 0; i < 40; ++i) {
        Sleep(i ? 0 : 1100);
        simqvfr::logf("framegen paced d3d12: %s", fg::block_text(i % 2 ? fg::Block::None : fg::Block::NoVectors));
    }
    control("reason_lines", lines(from) > 2, "a line for each change: " + std::to_string(lines(from)));
    fg::reason_for_tests(fg::Block::Off);
}

// ---- framegen_paced_picture: the moved picture by default

void picture_default() {
    const std::wstring path = temp_path(L"sqvfr_paced_d3d12_picture.ini");
    DeleteFileW(path.c_str());
    WritePrivateProfileStringW(L"experiment", L"framegen", L"1", path.c_str());
    const int extrapolate = static_cast<int>(simqvfr::layer::FramegenMode::Extrapolate),
              interpolate = static_cast<int>(simqvfr::layer::FramegenMode::Interpolate),
              copyMode = static_cast<int>(simqvfr::layer::FramegenMode::Copy);
    const bool unset = fg::picture_settings_of(path.c_str(), extrapolate).warps;
    const bool pp = fg::picture_settings_of(path.c_str(), interpolate).interpolate;
    const bool modeCopy = fg::picture_settings_of(path.c_str(), copyMode).warps;
    WritePrivateProfileStringW(L"experiment", L"framegen_paced_picture", L"copy", path.c_str());
    const bool copies = fg::picture_settings_of(path.c_str(), extrapolate).warps;
    WritePrivateProfileStringW(L"experiment", L"framegen_paced_picture", L"paced", path.c_str());
    const bool paced = fg::picture_settings_of(path.c_str(), extrapolate).warps;
    gate("picture_default", unset && pp && !modeCopy && !copies && paced,
         "key unset: moved " + std::to_string(unset) + " (interpolate: picture perfect " + std::to_string(pp) +
             ", framegen_mode=copy: moved " + std::to_string(modeCopy) + "); copy: moved " + std::to_string(copies) +
             "; paced: moved " + std::to_string(paced));
    // The control: the default before (copy) moves nothing with the key unset.
    WritePrivateProfileStringW(L"experiment", L"framegen_paced_picture", nullptr, path.c_str());
    wchar_t before[16] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_paced_picture", L"copy", before, 16, path.c_str());
    const bool movedBefore = _wcsicmp(before, L"paced") == 0;
    control("picture_default", !movedBefore, "the default before: key unset, moved " + std::to_string(movedBefore));
    DeleteFileW(path.c_str());
}

class Asks final : public simqvfr::games::IdentityAdapter {
  public:
    explicit Asks(bool yes) : IdentityAdapter(nullptr), yes_(yes) {}
    bool framegen_paced_d3d12() const override { return yes_; }

  private:
    bool yes_;
};

std::wstring ini_with(const wchar_t* value) {
    const std::wstring path = temp_path((std::wstring(L"sqvfr_paced_d3d12_") + value + L".ini").c_str());
    WritePrivateProfileStringW(L"experiment", L"framegen_engine_d3d12", value, path.c_str());
    return path;
}

void selection() {
    const Asks yes(true), no(false);
    const std::wstring core = ini_with(L"core"), paced = ini_with(L"paced"), unset = ini_with(L"unset");
    WritePrivateProfileStringW(L"experiment", L"framegen_engine_d3d12", nullptr, unset.c_str());
    const bool pacedYes = fg::selected(paced.c_str(), &yes);
    const bool coreYes = fg::selected(core.c_str(), &yes);
    const bool pacedNo = fg::selected(paced.c_str(), &no);
    const bool unsetYes = fg::selected(unset.c_str(), &yes);
    const bool none = fg::selected(paced.c_str(), nullptr);
    gate("selected", pacedYes && !coreYes && !pacedNo && !unsetYes && !none,
         "paced+asks " + std::to_string(pacedYes) + ", core+asks " + std::to_string(coreYes) + ", paced+older mod " +
             std::to_string(pacedNo) + ", key unset+asks " + std::to_string(unsetYes) + ", no game " +
             std::to_string(none));
    // The control: a planted defect, a choice that ignores the key, must turn the key-at-core case on.
    fg::Faults f;
    f.selectIgnoresKey = true;
    fg::set_faults(f);
    const bool broken = fg::selected(core.c_str(), &yes);
    fg::set_faults({});
    control("selected", broken, "the key ignored: core+asks selected " + std::to_string(broken));

    // Not selected, the dispatch is left exactly as it was: every call reaches the runtime unchanged.
    simqvfr::layer::Dispatch d{};
    d.WaitFrame = reinterpret_cast<PFN_xrWaitFrame>(0x1111);
    d.EndFrame = reinterpret_cast<PFN_xrEndFrame>(0x2222);
    const simqvfr::layer::Dispatch before = d;
    simqvfr::layer::LiveSettings live;
    const bool wrappedCore = fg::wrap_if_selected(d, core.c_str(), &yes, live);
    const bool wrappedOlder = fg::wrap_if_selected(d, paced.c_str(), &no, live);
    const bool same = std::memcmp(&d, &before, sizeof(d)) == 0;
    gate("dispatch_unchanged", !wrappedCore && !wrappedOlder && same,
         "key core, and an older mod with the key at paced: wrapped " + std::to_string(wrappedCore || wrappedOlder) +
             ", the table byte for byte as before " + std::to_string(same));
    fg::set_faults(f);
    simqvfr::layer::Dispatch planted = before;
    fg::wrap_if_selected(planted, core.c_str(), &yes, live);
    fg::set_faults({});
    control(
        "dispatch_unchanged", std::memcmp(&planted, &before, sizeof(planted)) != 0,
        "the key ignored: the table changed " + std::to_string(std::memcmp(&planted, &before, sizeof(planted)) != 0));
    for (const std::wstring& file : {core, paced, unset}) DeleteFileW(file.c_str());
}

// The start's memory plan against the swapchains the layer really makes for three headsets, made here the way the layer
// makes them: the game's eye target at its own resolution setting (5% above what it was offered, which the plan can't
// know), the output through the layer's own sizing (quad/output_density.h, as quad_adopt_chain), the focus layer at the
// focus views' size, the menu and the overlay; each texture on D3D12's 64 KiB.
struct Headset {
    const char* name;
    fg::SessionShape shape;
};
uint64_t really_made(const fg::SessionShape& s, double gameScale) {
    std::vector<fg::ChainPlan> made;
    const double eyeW = s.outer * s.cropWidth + s.focus, eyeH = std::max(s.outer * s.cropHeight, s.focusHeight);
    made.push_back({"game", 2 * fg::scaled(s.nativeW, eyeW * gameScale), fg::scaled(s.nativeH, eyeH * gameScale)});
    double density = std::max({1.0, s.focus / s.focusFraction, s.focusHeight / s.focusY});
    const simqvfr::OutputChainSize o = simqvfr::output_chain_size(s.nativeW, s.nativeH, s.maxW, s.maxH,
                                                                  s.outputDensityMax, 0, density, 1, false, false);
    made.push_back({"output", 2 * o.eyeW, o.eyeH});
    if (s.focusLayer)
        made.push_back({"focus", 2 * fg::scaled(s.nativeW, s.focus), fg::scaled(s.nativeH, s.focusHeight)});
    made.push_back({"menu", s.panelW, s.panelH});
    made.push_back({"overlay", s.osdW, s.osdH});
    return fg::plan_bytes(made);
}
void memory_estimate() {
    fg::SessionShape base;
    base.panelW = 1024, base.panelH = 1072, base.osdW = 1344, base.osdH = 496;
    Headset pimax{"Pimax-like large eyes 5190x4168", base};
    pimax.shape.nativeW = 5190, pimax.shape.nativeH = 4168, pimax.shape.maxW = 16384, pimax.shape.maxH = 16384;
    pimax.shape.outer = 0.6, pimax.shape.focus = 0.35, pimax.shape.focusHeight = 0.35;
    Headset dense{"focus density 200%, 2888x2320", base};
    dense.shape.nativeW = 2888, dense.shape.nativeH = 2320, dense.shape.maxW = 16384, dense.shape.maxH = 16384;
    dense.shape.outputDensityMax = 200, dense.shape.outer = 0.5, dense.shape.focus = 0.7, dense.shape.focusHeight = 0.7;
    dense.shape.focusLayer = true;
    Headset little{"small eyes 1440x1600", base};
    little.shape.nativeW = 1440, little.shape.nativeH = 1600, little.shape.maxW = 8192, little.shape.maxH = 8192;
    little.shape.outer = 1.0, little.shape.focus = 0.35, little.shape.focusHeight = 0.35;
    bool all = true, oldOut = true;
    std::string text;
    for (const Headset& h : {pimax, dense, little}) {
        const double made = (double)really_made(h.shape, 1.05);
        const double plan = (double)fg::plan_bytes(fg::plan_session(h.shape));
        const double old = (double)fg::old_estimate(h.shape);
        const double off = plan / made - 1, oldOff = old / made - 1;
        all = all && off > -0.10 && off < 0.10;
        oldOut = oldOut && (oldOff <= -0.10 || oldOff >= 0.10);
        char line[200];
        std::snprintf(line, sizeof(line), "%s%s: made %.0f MB, planned %.0f (%+.0f%%), the old estimate %.0f (%+.0f%%)",
                      text.empty() ? "" : "; ", h.name, made / 1e6, plan / 1e6, 100 * off, old / 1e6, 100 * oldOff);
        text += line;
    }
    gate("memory_estimate", all, text);
    control("memory_estimate", oldOut, "the recommended-size estimate is off by 10% or more on every one");
}

void memory_rules() {
    check(fg::stand_ins_for(false, false) == 2, "memory: two stand-ins a swapchain");
    check(fg::stand_ins_for(true, false) == 1, "memory: one for a static image");
    check(fg::stand_ins_for(false, true) == 1, "memory: one each while memory is short");
    check(fg::texture_bytes(64, 32, 1, 4) == 65536 && fg::texture_bytes(1024, 1024, 1, 4) == 4194304,
          "memory: textures on 64 KiB");
}

// A frame far past its due slot is shown as drawn; one or two late ones still move on.
void move_limit() {
    const bool ok = fg::may_move(1) && fg::may_move(2) && fg::may_move(4) && !fg::may_move(5) && !fg::may_move(101);
    gate("move_limit", ok,
         "slots past due 1, 2, 4 moved: " + std::to_string(fg::may_move(1) && fg::may_move(2) && fg::may_move(4)) +
             "; 5 and 101 as drawn: " + std::to_string(!fg::may_move(5) && !fg::may_move(101)));
    // The control: the rule before it (any lateness moved on, capped by move_on) moves the frame 101 slots late; the
    // hook-up test's late_frame has the control through the whole engine (moveAnyLate).
    const auto before = [](int64_t past) { return past >= 0; };
    control("move_limit", before(101), "any lateness moved on: 101 slots past moved " + std::to_string(before(101)));
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    never_blank();
    pick_rule();
    queue_delay();
    stand_ins();
    reasons();
    refresh_change();
    refresh_restart();
    picture_default();
    reason_lines();
    cpu_need_rule();
    frame_trace_segments();
    selection();
    memory_estimate();
    memory_rules();
    move_limit();
    return test_result();
}
