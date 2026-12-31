// Offline check of the paced frame generator's rules (layer/framegen_paced/), without a device or a runtime: the order of
// the reasons that keep it off (engine.h decide); the timing (pace.h) with a made-up game and presenter on a virtual
// clock; Automatic (automatic.h) on made-up times; the ini's switch between the engines.
//
// Automatic's scenarios are ported from Sim-QVFR (tests/framegen_test.cpp), the rest from AMS2 QVFR
// (src/proxy_smoke/framegen_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "games/ac/game.h"
#include "games/acc/game.h"
#include "games/ace/game.h"
#include "games/lmu/game.h"
#include "games/rf2/game.h"
#include "games/scssoftware/ats/game.h"
#include "games/scssoftware/ets2/game.h"
#include "games/xplane/game.h"
#include "layer/framegen_paced/automatic.h"
#include "layer/framegen_paced/engine.h"
#include "layer/framegen_paced/hooks.h"
#include "layer/framegen_paced/pace.h"
#include "layer/framegen_paced/refresh_watch.h"
#include "log.h"
#include "test_util.h"

using namespace simqvfr::layer::framegen_paced;

namespace {

void check(bool ok, const std::string& what) {
    check(ok, what.c_str());
}

void gate(const char* rung, bool ok, const std::string& values) {
    std::printf("framegen_paced gate %s: %s -> %s\n", rung, values.c_str(), ok ? "PASS" : "CHECK");
    check(ok, rung);
}
void control(const char* rung, bool failed, const std::string& values) {
    std::printf("framegen_paced gate %s control: %s -> %s\n", rung, values.c_str(),
                failed ? "FAIL as it must" : "PASSED (CHECK: the check can't fail)");
    check(failed, (std::string(rung) + " control").c_str());
}

constexpr int64_t kPeriod = 13'888'889;  // 72 Hz

// A game on the pace, in refreshes: `cpu` of its thread, then at its end the image is asked for (two per swapchain), and
// `gpu` of the graphics card, which starts with half of the CPU time done. The presenter shows a frame in every slot.
struct PaceRun {
    struct Frame {
        Pace::Frame at;
        double done = 0;
        int64_t ready = 0;
    };
    struct Seen {
        int64_t frame = 0;  // its number
        int64_t past = 0;   // slots moved on, 0: as it is
        int64_t planned = 1;
        bool fresh = false;
    };
    Pace pace;
    int every = 2;
    bool back = false;  // Picture Perfect
    std::function<double(int)> cpu, gpu;    // by the frame's number
    double now = 0, gpuFree = 0, free = 0;  // the game's thread is free at
    int64_t slot = 0, time = 100 * kPeriod;
    int number = 0, taken = -1;  // the frames started; the one shown
    bool inFrame = false;        // started, its image not there yet
    double cpuEnd = 0, start = 0;
    Frame current;
    std::deque<Frame> pending;
    std::vector<Seen> seen;

    void started() {
        Frame f;
        f.at = pace.start(every, back);
        start = now;
        cpuEnd = now + cpu(number);
        current = f;
        inFrame = true;
    }
    // The game from `now` to the next slot.
    void game(double until) {
        for (;;) {
            if (!inFrame) {
                now = std::max(now, free);
                if (now >= until || !pace.ready(every)) return;
                started();
            }
            if (cpuEnd >= until) return;
            if (number >= 2 && taken < number - 1) {  // both images in use: the thread waits for the next slot
                if (!current.ready && std::max(start + (cpuEnd - start) / 2, gpuFree) + gpu(number) <= until)
                    current.ready = slot + 1;  // done but for the hold
                cpuEnd = std::max(cpuEnd, until);
                return;
            }
            const double g0 = std::max(start + (cpuEnd - start) / 2, gpuFree);
            current.done = gpuFree = std::max(g0 + gpu(number), cpuEnd);
            pending.push_back(current);
            ++number;
            inFrame = false;
            free = now = cpuEnd;
        }
    }
    void next_slot(int64_t spanned = 1, int64_t periods = 1) {
        slot += spanned;
        time += spanned * kPeriod;
        pace.tick(time, periods * kPeriod);
        now = std::max(now, (double)slot);
        for (Frame& f : pending)
            if (!f.ready && f.done <= (double)slot && f.at.first() > slot) f.ready = slot;
        int take = -1;
        for (int i = 0; i < (int)pending.size(); ++i)
            if (pending[i].at.first() <= slot && pending[i].done <= (double)slot + 0.4) take = i;
        if (take >= 0) {
            shownFrame = pending[take];
            taken += take + 1;
            pending.erase(pending.begin(), pending.begin() + take + 1);
            pace.shown(shownFrame.at, shownFrame.ready ? shownFrame.ready : slot);
        }
        if (taken >= 0) {
            Seen s;
            s.frame = taken;
            s.past = slot - shownFrame.at.due;
            s.planned = shownFrame.at.due - shownFrame.at.before;
            s.fresh = take >= 0 || s.past <= s.planned;
            seen.push_back(s);
        }
        game((double)slot + 1);
    }
    void slots(int n) {
        for (int i = 0; i < n; ++i) next_slot();
    }
    Frame shownFrame;

    struct Sum {
        int asIs = 0, moved = 0, stale = 0, late = 0, frames = 0;
        int between = 0;  // of `moved`: a slot before its own, moved back
    };
    Sum last(int n) const {
        Sum s;
        int64_t last = -1;
        for (size_t i = seen.size() - std::min<size_t>(n, seen.size()); i < seen.size(); ++i) {
            const Seen& x = seen[i];
            ++(!x.past ? s.asIs : x.past <= x.planned ? s.moved : s.stale);
            s.between += x.past < 0;
            if (x.frame != last) ++s.frames, s.late += x.past > 0;
            last = x.frame;
        }
        return s;
    }
};

PaceRun game_of(int every, double cpu, double gpu) {
    PaceRun r;
    r.every = every;
    r.cpu = [cpu](int) { return cpu; };
    r.gpu = [gpu](int) { return gpu; };
    return r;
}

void pacing() {
    printf(" the timing on a virtual clock\n");
    struct Case {
        double cpu, gpu;
        int lead;  // at most
    };
    for (const Case c : {Case{0.3, 0.3, 1},
                         {0.6, 0.5, 2},
                         {0.7, 1.05, 2},
                         {0.6, 1.3, 2},
                         {0.7, 1.5, 2},
                         {0.8, 1.9, 3},
                         {1.6, 0.8, 3},
                         {1.8, 1.8, 3}}) {
        PaceRun r = game_of(2, c.cpu, c.gpu);
        r.slots(1200);
        const PaceRun::Sum s = r.last(400);
        char what[160];
        snprintf(what, sizeof(what),
                 "2x, %.1f refreshes of CPU and %.2f of GPU: every second refresh the game's frame, the "
                 "others moved on (%d + %d of 400, shown %d refreshes after its start)",
                 c.cpu, c.gpu, s.asIs, s.moved, r.pace.lead());
        check(s.asIs == 200 && s.moved == 200 && s.frames <= 201 && r.pace.lead() <= c.lead, what);
    }
    for (const Case c : {Case{0.3, 0.3, 1}, {0.6, 0.5, 2}, {0.7, 1.05, 2}, {0.7, 1.5, 2}, {1.8, 1.8, 3}}) {
        // Picture Perfect: the generated frame is the next frame moved back, a slot before that frame's own.
        PaceRun r = game_of(2, c.cpu, c.gpu);
        r.back = true;
        r.slots(1200);
        const PaceRun::Sum s = r.last(400);
        char what[200];
        snprintf(what, sizeof(what),
                 "picture perfect, %.1f refreshes of CPU and %.2f of GPU: every second refresh the game's frame, the "
                 "others the next one moved back (%d + %d of 400, %d moved on), finished as early as without (%d)",
                 c.cpu, c.gpu, s.asIs, s.between, s.moved - s.between, r.pace.lead());
        check(s.asIs == 200 && s.between == 200 && s.moved == 200 && s.frames <= 201 && r.pace.lead() <= c.lead, what);
    }
    {
        // The switch while it runs: no refresh without something new, no frame shown before the one before it.
        PaceRun r = game_of(2, 0.6, 0.5);
        r.slots(400);
        r.back = true;
        r.slots(400);
        r.back = false;
        r.slots(400);
        const PaceRun::Sum s = r.last(1000);
        bool ordered = true;
        for (size_t i = 1; i < r.seen.size(); ++i) ordered &= r.seen[i].frame >= r.seen[i - 1].frame;
        check(ordered && s.stale == 0 && s.between >= 195 && s.between <= 200,
              "picture perfect switched on and off live: " + std::to_string(s.between) + " frames between, " +
                  std::to_string(s.stale) + " refreshes repeated, the frames in order");
    }
    {
        // A game too slow for half the refresh: every refresh still shows something new, at the right time.
        PaceRun r = game_of(2, 0.8, 2.3);
        r.slots(1200);
        const PaceRun::Sum s = r.last(400);
        check(s.stale == 0 && s.frames >= 165 && s.frames <= 180,
              "2x, 2.3 refreshes of GPU: " + std::to_string(s.frames) + " frames of the game in 400 refreshes, " +
                  std::to_string(s.stale) + " repeated");
    }
    for (const Case c : {Case{0.4, 0.5, 1}, {0.6, 0.8, 2}, {0.9, 0.9, 2}}) {
        PaceRun r = game_of(1, c.cpu, c.gpu);
        r.slots(1200);
        const PaceRun::Sum s = r.last(400);
        char what[128];
        snprintf(what, sizeof(what),
                 "the full rate, %.1f and %.1f: a frame of the game in every refresh, %d after its start", c.cpu, c.gpu,
                 r.pace.lead());
        check(s.asIs == 400 && s.frames == 400 && r.pace.lead() <= c.lead, what);
    }
    {
        // Right at the edge of a slot, with noise: the order must not flicker between the two.
        PaceRun r = game_of(2, 0.6, 1.1);
        uint32_t seed = 7;
        r.gpu = [seed](int) mutable {
            seed = seed * 1664525 + 1013904223;
            return 1.0 + (double)(seed >> 16) / 65536 * 0.3;
        };
        r.slots(1200);
        const PaceRun::Sum s = r.last(400);
        check(s.asIs == 200 && s.moved == 200, "frames done around a slot's start: the same order all the time (" +
                                                   std::to_string(s.asIs) + " + " + std::to_string(s.moved) + ")");
    }
    {
        // A slow frame now and then: moved on to its own time, the pace kept after it.
        PaceRun r = game_of(2, 0.6, 1.0);
        r.gpu = [](int n) { return n % 50 == 49 ? 2.6 : 1.0; };
        r.slots(1200);
        const PaceRun::Sum s = r.last(400);
        check(s.stale == 0 && s.frames >= 192 && s.asIs >= 185 && r.pace.lead() == 2,
              "a slow frame every 50: covered by frames moved on, " + std::to_string(s.frames) +
                  " frames of the game in 400");
    }
    {
        PaceRun r = game_of(2, 0.3, 0.3);
        r.slots(400);
        const int light = r.pace.lead();
        r.gpu = [](int) { return 1.5; };
        r.slots(40);
        const int heavy = r.pace.lead();
        r.slots(200);
        r.gpu = [](int) { return 0.3; };
        r.slots(330);
        const int held = r.pace.lead();
        r.slots(600);
        check(light == 1 && heavy == 2 && held == 2 && r.pace.lead() == 1,
              "a game that gets heavier is given a refresh more within half a second, and loses it later the second "
              "time");
    }
    {
        PaceRun r = game_of(1, 0.3, 0.3);
        r.slots(100);
        r.every = 2;
        r.slots(100);
        const PaceRun::Sum two = r.last(60);
        r.every = 1;
        r.slots(100);
        const PaceRun::Sum one = r.last(60);
        check(two.asIs == 30 && two.moved == 30 && one.asIs == 60, "2x turned on and off: both at their pace again");
    }
    {
        Pace p;
        p.tick(100 * kPeriod, kPeriod);
        p.tick(101 * kPeriod, kPeriod);
        const int64_t at = p.now().index;
        p.tick(103 * kPeriod, 2 * kPeriod);
        check(p.now().index == at + 2 && p.now().spanned == 2 && p.period() == kPeriod,
              "a runtime that reports twice the refresh for a late frame: the refresh stays, two slots pass");
        Pace other;
        other.tick(100 * kPeriod, 11'111'111);
        other.tick(101 * kPeriod, kPeriod);
        check(other.period() == kPeriod, "... a headset set to a lower refresh: that one counts");
        const Pace::Frame a = p.start(2);
        for (int i = 0; i < 2; ++i) p.tick((104 + i) * kPeriod, kPeriod);
        const Pace::Frame b = p.start(2);
        check(a.due == a.slot + 2 && a.time == (103 + 2) * kPeriod && b.due == a.due + 2 && b.before == a.due &&
                  b.time == a.time + 2 * kPeriod,
              "a frame's display time is its slot's");
    }
    check(move_on(0, 2, kPeriod, 2 * kPeriod) == 0 && std::fabs(move_on(1, 2, kPeriod, 2 * kPeriod) - 0.5f) < 1e-3f &&
              std::fabs(move_on(1, 3, kPeriod, 3 * kPeriod) - 1 / 3.0f) < 1e-3f &&
              move_on(2, 2, kPeriod, 2 * kPeriod) == 1 && move_on(5, 2, kPeriod, 2 * kPeriod) == 1 &&
              std::fabs(move_on(1, 2, kPeriod, 0) - 0.5f) < 1e-3f &&
              std::fabs(move_on(1, 2, kPeriod, 10 * kPeriod) - 0.35f) < 1e-3f,
          "how far a frame is moved on: its share of the game's step, never past it");
}

// Automatic on made-up times at 72 Hz: at 2x the game's frames come every two refreshes, at the full rate every `full`.
struct AutoRun {
    Automatic a;
    int64_t now = 0;
    int switches = 0;
    void frame(int64_t interval, int64_t cpu, int64_t gpu, int64_t period = kPeriod) {
        now += interval;
        switches += a.frame(now, period, interval, cpu, gpu).happened;
    }
    void frames(int n, int64_t full, int64_t cpu, int64_t gpu) {
        for (int i = 0; i < n; ++i) frame(a.now() == Automatic::Mode::TwoX ? 2 * kPeriod : full, cpu, gpu);
    }
    bool is_full() const { return a.now() == Automatic::Mode::Full; }
};

void automatic() {
    constexpr int64_t kMs = 1'000'000;
    printf(" Automatic on made-up times (72 Hz)\n");
    {
        AutoRun r;
        r.frames(170, kPeriod, 6 * kMs, 7 * kMs);  // 4.7 s
        const bool held = !r.is_full();
        r.frames(72 * 30, kPeriod, 6 * kMs, 7 * kMs);
        const Automatic::Time t = r.a.take_time();
        check(held && r.is_full() && r.switches == 1,
              "a light game: the full rate after the hold, and it stays there while it holds it");
        check(t.switches == 1 && t.twoXSeconds > 4.9 && t.twoXSeconds < 5.2 &&
                  std::abs(t.twoXSeconds + t.fullSeconds - (double)r.now / 1e9) < 0.05 && r.a.take_time().switches == 0,
              "... the time in each mode adds up");
    }
    {
        AutoRun cpu, gpu;
        cpu.frames(72 * 60, kPeriod, 12 * kMs, 9 * kMs);
        gpu.frames(72 * 60, kPeriod, 6 * kMs, 12 * kMs);
        check(!cpu.is_full() && !gpu.is_full() && cpu.switches + gpu.switches == 0,
              "a heavy game, on the CPU or on the GPU: stays at 2x (it goes back under 11.7 ms of 13.9)");
    }
    {
        AutoRun r;
        r.frames(72 * 10, kPeriod, 6 * kMs, 6 * kMs);
        const bool full = r.is_full();
        r.frames(1, 2 * kPeriod, 6 * kMs, 6 * kMs);
        r.frames(20, kPeriod, 6 * kMs, 6 * kMs);
        check(full && r.is_full() && r.switches == 1, "a single missed refresh does not switch");
        r.frames(3, 2 * kPeriod, 6 * kMs, 6 * kMs);
        check(!r.is_full() && r.switches == 2, "missed refreshes in a row: 2x at once");
    }
    {
        AutoRun r;
        r.frames(72 * 120, 2 * kPeriod, 8 * kMs, 8 * kMs);
        check(r.switches >= 2 && r.switches <= 14, "a game that fits only at 2x: the tries get rarer, " +
                                                       std::to_string(r.switches) + " changes in 4 minutes");
        while (r.is_full()) r.frames(1, 2 * kPeriod, 8 * kMs, 8 * kMs);
        r.a.belowShare = 0.55;
        r.a.headroomShare = 0.10;
        r.a.settings_changed();
        const int64_t changed = r.now;
        while (!r.is_full() && r.now - changed < 30'000 * kMs) r.frames(1, kPeriod, 8 * kMs, 8 * kMs);
        check(r.is_full() && r.now - changed < 7'000 * kMs,
              "... a changed setting is tried after the hold, not the minute");
    }
    {
        AutoRun r;
        r.frames(72 * 10, kPeriod, 6 * kMs, 6 * kMs);
        const bool full = r.is_full();
        for (int i = 0; i < 200; ++i) r.frame(7 * kPeriod, 90 * kMs, 9 * kMs);
        check(full && r.is_full() && r.switches == 1, "a loading screen switches nothing");
    }
    {
        // A runtime that holds the game at half the refresh and reports twice the period.
        AutoRun r;
        r.frames(72 * 10, kPeriod, 6 * kMs, 6 * kMs);
        const bool full = r.is_full();
        for (int i = 0; i < 72 && r.is_full(); ++i) r.frame(2 * kPeriod, 15 * kMs, 15 * kMs, 2 * kPeriod);
        check(full && !r.is_full() && r.switches == 2, "half the refresh under a doubled period is not the full rate");
        for (int i = 0; i < 72 * 10; ++i) r.frame(2 * kPeriod, 15 * kMs, 15 * kMs, 2 * kPeriod);
        check(!r.is_full() && r.switches == 2, "... and 15 ms do not fit that refresh");
        AutoRun slower;  // the headset changes from 90 to 72 Hz
        slower.frame(11 * kMs, 6 * kMs, 6 * kMs, 11'111'111);
        slower.frames(72 * 10, kPeriod, 6 * kMs, 6 * kMs);
        check(slower.is_full() && slower.switches == 1, "a headset set to a lower refresh: that one counts");
    }
    {
        // Off for a while, then on again: the hold and the window start over.
        AutoRun r;
        r.frames(150, kPeriod, 6 * kMs, 6 * kMs);
        r.now += 36'000 * kMs;
        r.frames(100, kPeriod, 6 * kMs, 6 * kMs);
        check(!r.is_full(), "turned on again: the frames from before do not count");
        r.frames(72 * 5, kPeriod, 6 * kMs, 6 * kMs);
        check(r.is_full() && r.switches == 1, "... the full rate after its own hold");
    }
    {
        AutoRun r;
        r.a.belowShare = 0.83;
        r.frames(72 * 10, kPeriod, 6 * kMs, 6 * kMs);
        r.frames(3, 2 * kPeriod, 6 * kMs, 6 * kMs);
        r.frames(7, kPeriod, 6 * kMs, 6 * kMs);
        const bool through = r.is_full() && r.switches == 1;
        for (int i = 0; i < 72 && r.is_full(); ++i) r.frame(i % 4 == 0 ? 2 * kPeriod : kPeriod, 6 * kMs, 6 * kMs);
        check(through && !r.is_full() && r.switches == 2,
              "2x below 60 fps of 72: a dip rides through, a second under it does not");
    }
    {
        bool ok = true;
        for (const double below : {0.85, 0.90, 0.95})
            for (const double headroom : {0.10, 0.25, 0.50})
                for (int64_t need = 6 * kMs; need < 16 * kMs; need += kMs / 2) {
                    AutoRun r;
                    r.a.belowShare = below;
                    r.a.headroomShare = headroom;
                    r.frames(72 * 20, kPeriod, need, need / 2);
                    ok &= r.is_full() == ((double)need < (double)kPeriod / (below * (1 + headroom)));
                }
        check(ok,
              "the full rate again with the need under a refresh / (below x (1 + headroom)), whatever the settings");
    }
}

void conditions() {
    printf(" the conditions\n");
    Guards c;
    check(decide(c) == Block::Off, "off unless asked for");
    c.wanted = c.started = true;
    check(decide(c) == Block::None, "on when asked for and nothing is in the way");
    auto with = [&](bool Guards::* field, bool value) {
        Guards d = c;
        d.*field = value;
        return decide(d);
    };
    check(with(&Guards::failed, true) == Block::Failed, "off after the runtime kept a frame call");
    check(with(&Guards::sharing, false) == Block::NoSharing, "off without shared textures");
    check(with(&Guards::started, false) == Block::Starting, "waits for the session's first frame");
    check(with(&Guards::vectors, false) == Block::None && with(&Guards::broken, true) == Block::None,
          "pacing only (framegen_mode=copy): no vectors needed");
    c.warps = true;
    check(decide(c) == Block::None && with(&Guards::image, false) == Block::NoImage &&
              with(&Guards::vectors, false) == Block::NoVectors && with(&Guards::fullRate, true) == Block::FullRate &&
              with(&Guards::broken, true) == Block::Broken,
          "with generated frames: composed eyes, their vectors, a game under the refresh, no fault");
}

void the_switch() {
    printf(" [experiment] framegen_engine\n");
    const std::wstring ini = temp_path(L"framegen_paced_test.ini");
    simqvfr::log_line("framegen_engine");  // the log's own first line comes with it
    // What the launch says of it: the lines written by the last call.
    std::string said;
    auto chosen = [&](const wchar_t* value, const simqvfr::games::GameInfo* info) {
        WritePrivateProfileStringW(L"experiment", L"framegen_engine", value, ini.c_str());
        const size_t before = read_text(simqvfr::log_file()).size();
        const bool paced = selected(ini.c_str(), info);
        said = read_text(simqvfr::log_file()).substr(before);
        return paced;
    };
    const auto lines = [&] { return std::count(said.begin(), said.end(), '\n'); };
    for (const simqvfr::games::GameInfo* info : {&lmu::kGame, &ac::kGame}) {
        const std::string in = std::string(" in ") + info->id;
        check(chosen(nullptr, info) && said.find("engine paced") != std::string::npos && lines() == 1,
              "no key: paced" + in);
        check(chosen(L"paced", info) && chosen(L"Paced", info), "paced" + in);
        check(!chosen(L"core", info) && said.find("engine core") != std::string::npos && lines() == 1, "core" + in);
        check(!chosen(L"Core", info), "... in any case");
        check(chosen(L"other", info) && said.find("neither core nor paced") != std::string::npos,
              "a value it doesn't know: the default, said" + in);
    }
    simqvfr::games::GameInfo community = ac::kGame;
    community.id = "someones_mod";
    for (const simqvfr::games::GameInfo* info :
         {&acc::kGame, &ace::kGame, &rf2::kGame, &ats::kGame, &ets2::kGame, &xplane::kGame,
          static_cast<const simqvfr::games::GameInfo*>(&community),
          static_cast<const simqvfr::games::GameInfo*>(nullptr)}) {
        bool core = true, plain = true;
        for (const wchar_t* value : {static_cast<const wchar_t*>(nullptr), L"paced", L"core"}) {
            core &= !chosen(value, info);
            plain &= lines() == 1 && said.find("engine core") != std::string::npos &&
                     said.find("refused") == std::string::npos;
        }
        check(core && plain,
              std::string("core whatever the ini says, in one plain line: ") + (info ? info->id : "no game known"));
    }
    const std::wstring shipped = L"" SIM_QVFR_SHIPPED_INI;
    check(selected(shipped.c_str(), &lmu::kGame) &&
              GetPrivateProfileIntW(L"experiment", L"framegen", 0, shipped.c_str()) == 0,
          "the shipped ini: paced, frame generation itself off");
    DeleteFileW(ini.c_str());
}

// ---- a change of the headset's refresh while running (refresh_watch.h)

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
    std::printf("framegen_paced refresh_change measured: %s\n", text.c_str());
    // An observation that the fault is real (for the changes named), and only downward, the same in both rules.
    gate("refresh_change_real", anyBroken && !upwardBroken && !automaticDiffers,
         "2x broken after: " + (broken.empty() ? std::string("none") : broken) + "; upward broken " +
             std::to_string(upwardBroken) + ", Automatic unlike the pace " + std::to_string(automaticDiffers));
    const Measured fresh = measure(120, 80, true);
    control(
        "refresh_change_real", !off_by(fresh.pace, period_of(80)),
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
    Pace pace;
    RefreshWatch w;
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
                    : judge_refresh(to, w.steady() ? w.steady() : pace.period(), hz) == RefreshChange::Restart;
            if (restart) {
                ++out.restarts;
                if (out.firstRestart < 0) out.firstRestart = i;
                if (rule == Rule::Naive) {
                    pace = Pace{};
                    pace.tick(time, to);
                } else {
                    lastDue += restart_pace(pace, time, to, lastDue, 2);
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
    const double lastingRefreshes = (double)RefreshWatch::kLastingNs / (double)p80;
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
    // Even at a non-whole ratio, a successful display query outweighs the apparent frame cadence.
    const auto to80 = change(p120, p80);
    const Watched conflict = watch_run(900, to80, at120, Rule::Watch);
    const Watched agrees = watch_run(900, to80, [](int) { return 80.0; }, Rule::Watch, 600);
    const Watched retry = watch_run(1100, to80, [](int i) { return i < 550 ? 120.0 : 80.0; }, Rule::Watch, 800);
    gate("refresh_rate_conflict",
         !conflict.restarts && conflict.unconfirmed >= 2 && agrees.restarts == 1 && !off_by(agrees.period, p80) &&
             !agrees.outOfOrder && retry.unconfirmed >= 1 && retry.firstRestart >= 550 && retry.restarts == 1 &&
             !off_by(retry.period, p80) && !retry.outOfOrder && retry.lowest > 0.45 && retry.lowest < 0.55,
         "12.5 ms, display at 120 Hz: " + text(conflict) + "; at 80 Hz: " + text(agrees) +
             "; catches up: " + text(retry));
    const Watched ignore120 = watch_run(900, to80, at120, Rule::RateIgnored);
    control("refresh_rate_conflict", ignore120.restarts == 1,
            "the conflicting display rate ignored: " + text(ignore120));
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

// What must not change: steady refreshes (72, 90, 120 Hz), a runtime that shows a late game every other refresh for
// good (its period reported twice, its display stepping two refreshes, the runtime saying the full rate), and bursts
// of slow frames (a second of reported double periods, then a second at the refresh, again and again).
void refresh_unchanged() {
    const auto none = [](int) { return 0.0; };
    std::string text_;
    bool ok = true;
    for (const int hz : {72, 90, 120}) {
        const int64_t p = period_of(hz);
        const Watched w = watch_run(2000, [=](int) { return Refresh{p, 1, p}; }, none, Rule::Watch, 200);
        const Watched alone = watch_run(2000, [=](int) { return Refresh{p, 1, p}; }, none, Rule::PaceAlone, 200);
        ok &= !w.restarts && !w.unconfirmed && w.period == alone.period && w.lowest == alone.lowest &&
              w.longestHold == alone.longestHold && !w.outOfOrder;
        text_ += std::to_string(hz) + " Hz: " + text(w) + "; ";
    }
    const int64_t p90 = period_of(90);
    const auto at90 = [](int) { return 90.0; };
    const auto halfRate = [=](int i) { return i >= 200 ? Refresh{p90, 2, 2 * p90} : Refresh{p90, 1, p90}; };
    const Watched h = watch_run(2000, halfRate, at90, Rule::Watch, 100);
    const Watched hAlone = watch_run(2000, halfRate, at90, Rule::PaceAlone, 100);
    const Watched hNone = watch_run(2000, halfRate, none, Rule::Watch, 100);
    ok &= !h.restarts && !hNone.restarts && h.period == hAlone.period && h.lowest == hAlone.lowest && !h.outOfOrder;
    const auto bursts = [=](int i) {
        const int k = i % 180;  // a second (90 refreshes) of slow frames reported at twice the period, a second not
        return i >= 200 && k < 90 ? Refresh{p90, 2, 2 * p90} : Refresh{p90, 1, p90};
    };
    const Watched b = watch_run(3000, bursts, none, Rule::Watch, 100);
    const Watched bAlone = watch_run(3000, bursts, none, Rule::PaceAlone, 100);
    ok &= !b.restarts && !b.unconfirmed && b.period == bAlone.period && b.lowest == bAlone.lowest && !b.outOfOrder;
    gate("refresh_unchanged", ok,
         text_ + "90 Hz shown at half the rate for good, the runtime saying 90: " + text(h) +
             " (the pace alone: lowest second " + std::to_string(hAlone.lowest).substr(0, 4) +
             "), no word from it: " + text(hNone) + "; bursts of slow frames, 1 s on, 1 s off: " + text(b));
    const Watched bEager = watch_run(3000, bursts, none, Rule::AtOnce, 100);
    control("refresh_unchanged", bEager.restarts > 0, "any differing period at once, in the bursts: " + text(bEager));
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    conditions();
    the_switch();
    pacing();
    automatic();
    refresh_change();
    refresh_restart();
    refresh_unchanged();
    return test_result();
}
