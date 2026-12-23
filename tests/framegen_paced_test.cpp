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
#include "log.h"
#include "test_util.h"

using namespace simqvfr::layer::framegen_paced;

namespace {

void check(bool ok, const std::string& what) {
    check(ok, what.c_str());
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

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    conditions();
    the_switch();
    pacing();
    automatic();
    return test_result();
}
