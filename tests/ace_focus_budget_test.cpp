// Offline check of ACE's focus mode budget in four views (probe/ngx_budget.h, games/ace/focus_quality.h): the headset
// run of 2026-12-22 replayed (focus sizes 45 -> 50 -> 25 %, density 110 -> 100 %, then Performance), a mode and a size
// decided in one frame, the caps under constant changes, spares under short memory, the old size's features let go
// before the new one's at the peak, and a focus that fits the eye below DLAA. Each gate has a control that fails as
// it must. The core is modelled from its pure parts (FocusTexturesPlan, focus_drawn_size): the frame code that glues
// them is not run here.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "engine/d3d12_multiview_logic.h"
#include "engine/focus_home_logic.h"
#include "engine/focus_hold_logic.h"
#include "games/ace/focus_quality.h"
#include "probe/ngx_budget.h"
#include "quad/focus_images.h"
#include "test_util.h"

namespace {

namespace fn = simqvfr::focus_ngx;
namespace mv = simqvfr::mv12;

constexpr uint32_t kEyeW = 2595, kEyeH = 2084;  // the run's eye (Varjo, periphery 50 %)
constexpr uint64_t kFrameMs = 40;
constexpr uint64_t kGrave =
    16;  // (the core's kGraveFrames, barriers_debug.h: not a pure header)               // the run's ~25 fps

uint32_t even(double v) {
    return static_cast<uint32_t>(v) & ~1u;
}

// The run, in ms after 09:03:00. Live applies as the log has them ("live: focus box ..." and the mode's ask).
struct Apply {
    uint64_t at;
    double k;     // box x density (0: unchanged)
    float share;  // the mode asked (0: unchanged)
};
const std::vector<Apply> kRun = {
    {55597, 1.10, 0.0f},  // box 45 -> 50 at density 110 (doesn't fit slice 1: focus textures)
    {71892, 0.55, 0.0f},  // box 25 (fits again)
    {93326, 0.50, 0.0f},  // density 100
    {99934, 0.0, 0.5f},   // Performance, picked in the menu at 99299 (the menu writes it 500 ms later)
};
constexpr uint64_t kPicked = 99299;

struct Result {
    uint64_t runningAt = 0;  // both eyes' features of the mode made and drawn (0: never)
    uint32_t made = 0, wasted = 0;
    std::string log;
};

// rulesNew: size rest, key rest, reservations and the mode's room; false: the rules of the run (looked at only).
Result replay(bool rulesNew, uint64_t endMs) {
    Result r;
    fn::CreationBudget budget;
    const fn::BudgetRules rules;
    budget.charge(2, 1638);  // (the start's pair, 09:03:01.6)
    ace::FocusModeDebounce mode;
    ace::SizeRest sizeRest;
    double askedK = 0.99, sentK = 0.99;
    mv::FocusTexturesPlan plan;
    struct Set {
        bool on = false;
        uint32_t w = 0, h = 0, ow = 0, oh = 0;
    } set;
    ace::FeatureKey have[2];
    ace::KeyRest rest[2];
    for (auto& h : have) h = {2568, 2062, 2568, 2062};  // (0.99 of the eye, made at the start)
    std::vector<ace::FeatureKey> made;
    uint64_t madeAt[2] = {};  // (each eye's last creation: one replaced within a second was thrown away)
    size_t next = 0;
    for (uint64_t t = 55000; t <= endMs; t += kFrameMs) {
        while (next < kRun.size() && kRun[next].at <= t) {
            if (kRun[next].k > 0) askedK = kRun[next].k;
            if (kRun[next].share > 0) ace::focus_mode_ask(mode, kRun[next].share, t);
            ++next;
        }
        budget.expire(t, rules);
        // The mod's frame_end: the size, then the mode.
        if (askedK != sentK) {
            ace::LiveFocusSize a;
            a.box = 0.25, a.scale = askedK / 0.25;
            const bool rested = !rulesNew || ace::size_rested(sizeRest, a, t);
            const bool room = rulesNew ? budget.reserve(fn::BudgetUse::kSize, ace::kSizeCost, t, rules, nullptr,
                                                        mode.sent >= 1.0f) == fn::BudgetWait::kNone
                                       : budget.room(ace::kSizeCost, t, rules) == fn::BudgetWait::kNone;
            if (rested && room) sentK = askedK;
        }
        if (mode.pending != mode.sent && t >= mode.since + ace::kFocusModeSettleMs) {
            ace::FeatureKey want[2];
            const unsigned need =
                ace::mode_cost(mode.pending, have, [](const ace::FeatureKey&) { return size_t{0}; }, want);
            const bool room = rulesNew ? budget.reserve(fn::BudgetUse::kMode, need, t, rules) == fn::BudgetWait::kNone
                                       : !need || budget.room(need, t, rules) == fn::BudgetWait::kNone;
            if (room) ace::focus_mode_step(mode, t);
        }
        // The core: the size asked, focus textures when it doesn't fit slice 1 or below DLAA (their plan settles).
        const uint32_t aW = even(kEyeW * sentK), aH = even(kEyeH * sentK);
        const bool need = mv::focus_textures_needed(kEyeW, kEyeH, aW, aH) || mode.sent < 1.0f;
        uint32_t dw = aW, dh = aH;
        if (need) mv::focus_drawn_size(aW, aH, mode.sent, dw, dh);
        const mv::TexAction act = plan.step(need, dw, dh, t, t / kFrameMs, false);
        if (act == mv::TexAction::kMake) plan.made(dw, dh), set = {true, dw, dh, aW, aH};
        if (act == mv::TexAction::kDrop) plan.dropped(), set = {};
        ace::FeatureKey drawn;
        if (set.on) {
            drawn = {set.w, set.h, set.ow, set.oh};
        } else {  // (slice 1: as asked, or capped to fit it, at DLAA)
            const double f = std::min({1.0, double(kEyeW) / aW, double(kEyeH) / aH});
            const uint32_t w = even(aW * f), h = even(aH * f);
            drawn = {w, h, w, h};
        }
        // The mod's upscaler, per eye.
        for (int e = 0; e < 2; ++e) {
            if (have[e] == drawn) continue;
            if (rulesNew && !ace::key_rested(rest[e], drawn, have[e], t)) continue;
            const bool dlaa = drawn.w == drawn.ow;
            bool ok = false;
            if (rulesNew && budget.held()) {
                ok = budget.use_hold(t);  // (a decision's creation: counted by use_hold)
            } else {
                ok = (rulesNew ? budget.room_for(1, t, fn::BudgetUse::kOther, rules, nullptr, dlaa)
                               : budget.room(1, t, rules, nullptr, dlaa)) == fn::BudgetWait::kNone;
                if (ok) budget.charge(1, t);
            }
            if (!ok) continue;
            made.push_back(drawn);
            if (madeAt[e] && t < madeAt[e] + 1000) ++r.wasted;
            madeAt[e] = t;
            have[e] = drawn;
            r.log += std::to_string(t) + " eye" + std::to_string(e) + " " + std::to_string(drawn.w) + "x" +
                     std::to_string(drawn.h) + "->" + std::to_string(drawn.ow) + "x" + std::to_string(drawn.oh) + "; ";
        }
        if (!r.runningAt && mode.sent < 1.0f && have[0].w < have[0].ow && have[1].w < have[1].ow && set.on &&
            have[0] == drawn && have[1] == drawn)
            r.runningAt = t;
    }
    r.made = static_cast<uint32_t>(made.size());
    return r;
}

void run_replayed() {
    const Result n = replay(true, 125000), o = replay(false, 125000);
    const double after = n.runningAt ? (n.runningAt - kPicked) / 1000.0 : -1.0,
                 afterOld = o.runningAt ? (o.runningAt - kPicked) / 1000.0 : -1.0;
    const bool ok = n.runningAt && n.runningAt <= kPicked + 2000 && n.wasted == 0;
    std::printf(
        "ace gate focus-budget run replay: 45->50->25 %% focus, density 110->100, then Performance: %u features made "
        "(%u replaced within a second), the mode running %.2f s after it was picked -> %s\n",
        n.made, n.wasted, after, ok ? "PASS" : "CHECK (see the numbers)");
    std::printf("     made: %s\n", n.log.c_str());
    std::printf(
        "ace gate focus-budget run replay control: the run's rules: %u made (%u replaced within a second), the mode "
        "running %.2f s after it was picked -> %s\n",
        o.made, o.wasted, afterOld, !o.runningAt || o.runningAt > kPicked + 2000 ? "FAIL as it must" : "CHECK");
    std::printf("     made: %s\n", o.log.c_str());
    check(ok && o.wasted > 0 && (!o.runningAt || o.runningAt > kPicked + 2000),
          "focus budget: the run's sequence runs Performance within 2 s; the run's rules didn't");
}

// A mode and a size decided in one frame with 6 made this minute: reserved, the mode passes (its room) and the size
// waits, and every creation decided is made. Control: looked at only (the run's rules): both pass, two can't be made.
void same_frame() {
    const fn::BudgetRules rules;
    fn::CreationBudget b;
    b.charge(6, 1000);
    const bool sizeOk = b.reserve(fn::BudgetUse::kSize, 2, 2000, rules) == fn::BudgetWait::kNone;
    const bool modeOk = b.reserve(fn::BudgetUse::kMode, 2, 2000, rules) == fn::BudgetWait::kNone;
    unsigned madeNew = 0;
    for (int i = 0; i < 2; ++i) madeNew += b.use_hold(2100) ? 1 : 0;
    const bool more = b.room_for(1, 2100, fn::BudgetUse::kOther, rules) == fn::BudgetWait::kNone;
    const bool ok = !sizeOk && modeOk && madeNew == 2 && !more && b.this_minute(2100) == 8;
    fn::CreationBudget c;
    c.charge(6, 1000);
    const bool cSize = c.room(2, 2000, rules) == fn::BudgetWait::kNone,
               cMode = c.room(2, 2000, rules) == fn::BudgetWait::kNone;
    unsigned cMade = 0;
    for (int i = 0; i < 4; ++i)
        if (c.room(1, 2100, rules) == fn::BudgetWait::kNone) c.charge(1, 2100), ++cMade;
    std::printf(
        "ace gate focus-budget same frame: 6 made this minute, a size and a mode decided together: size kept=%d, mode "
        "kept=%d, mode's creations made %u of 2, room after=%d, this minute %u -> %s\n",
        sizeOk, modeOk, madeNew, more, b.this_minute(2100), ok ? "PASS" : "CHECK");
    std::printf(
        "ace gate focus-budget same frame control: looked at only: size passed=%d, mode passed=%d, %u of 4 creations "
        "made -> %s\n",
        cSize, cMode, cMade, cSize && cMode && cMade < 4 ? "FAIL as it must" : "CHECK");
    check(ok && cSize && cMode && cMade < 4, "focus budget: decisions reserve, two in one frame never overspend");
}

// Sizes and modes decided every 700 ms for 5 minutes, half the creations made at once, a quarter never (a shelf take):
// never more than 8 made in a minute, 64 below DLAA in the session, and a reservation never outlives holdMs. Control:
// no minute cap: past 8.
void caps_hold() {
    auto drive = [](fn::BudgetRules rules, uint32_t& maxMinute, uint32_t& session, uint32_t& expired) {
        fn::CreationBudget b;
        std::vector<uint64_t> at;
        maxMinute = session = expired = 0;
        for (uint64_t t = 0, i = 0; t < 300000; t += 100) {
            expired += b.expire(t, rules);
            if (t % 700 == 0) {
                const fn::BudgetUse use = (i++ % 3) ? fn::BudgetUse::kSize : fn::BudgetUse::kMode;
                (void)b.reserve(use, 2, t, rules);
            }
            if (t % 300 == 0 && (t / 300) % 4 != 3 && b.use_hold(t)) at.push_back(t);
            if (t % 900 == 0 && b.room_for(1, t, fn::BudgetUse::kOther, rules) == fn::BudgetWait::kNone)
                b.charge(1, t), at.push_back(t);  // (the eyes' preset, the live periphery)
        }
        for (size_t i = 0; i < at.size(); ++i) {
            uint32_t n = 0;
            for (size_t j = i; j < at.size() && at[j] < at[i] + 60000; ++j) ++n;
            maxMinute = std::max(maxMinute, n);
        }
        session = b.made;
    };
    uint32_t m = 0, s = 0, x = 0, cm = 0, cs = 0, cx = 0;
    const fn::BudgetRules rules;
    drive(rules, m, s, x);
    fn::BudgetRules off = rules;
    off.perMinute = 0;
    drive(off, cm, cs, cx);
    fn::CreationBudget e;  // (a reservation not used: given back at holdMs, not before)
    (void)e.reserve(fn::BudgetUse::kSize, 2, 1000, rules);
    const uint32_t before = e.expire(1000 + rules.holdMs - 1, rules), at = e.expire(1000 + rules.holdMs, rules);
    x = before == 0 && at == 2 && e.held() == 0 ? 2 : 0;
    const bool ok = m <= rules.perMinute && s <= rules.perSession && x == 2;
    std::printf(
        "ace gate focus-budget caps: decisions every 0.7 s for 5 min: most made in a minute %u (cap %u), the session "
        "%u (cap %u); a kept pair not used given back at %llu ms: %u -> %s\n",
        m, rules.perMinute, s, rules.perSession, static_cast<unsigned long long>(rules.holdMs), x,
        ok ? "PASS" : "CHECK");
    std::printf("ace gate focus-budget caps control: no minute cap: most in a minute %u -> %s\n", cm,
                cm > rules.perMinute ? "FAIL as it must" : "CHECK");
    check(ok && cm > rules.perMinute, "focus budget: 8 a minute and 64 a session hold under constant changes");
}

struct Feature {
    bool alive = true;
};

// Memory short (over 90 % of the budget): a replaced feature isn't kept as a spare and is released after its lists'
// window, not before. Control: kept as before.
void spares_short() {
    const auto alive = [](Feature* f) { return f && f->alive; };
    Feature a, b;
    ace::FeatureShelf<Feature*> shelf, ctl;
    const ace::FeatureKey k{1296, 1042, 1296, 1042};
    const bool fits = ace::spare_fits(12750ull << 20, 12408ull << 20),
               room = ace::spare_fits(9000ull << 20, 12408ull << 20);
    shelf.retire(&a, 0, k, 100, 0, fits);
    const size_t early = shelf.release_due(100 + ace::kFeatureRetire - 1, alive, [](Feature* f) { f->alive = false; });
    const size_t late = shelf.release_due(100 + ace::kFeatureRetire, alive, [](Feature* f) { f->alive = false; });
    ctl.retire(&b, 0, k, 100);
    const bool ok = !fits && room && early == 0 && late == 1 && !a.alive && shelf.spares() == 0;
    std::printf(
        "ace gate focus-budget spares: 12750 of 12408 MB: kept=%d (9000 MB: %d); released after %llu evaluations: "
        "before %zu, at %zu -> %s\n",
        fits, room, static_cast<unsigned long long>(ace::kFeatureRetire), early, late, ok ? "PASS" : "CHECK");
    std::printf("ace gate focus-budget spares control: kept as before: %zu spare(s) -> %s\n", ctl.spares(),
                ctl.spares() == 1 ? "FAIL as it must" : "CHECK");
    check(ok && ctl.spares() == 1, "focus budget: no spare kept while video memory is short, released safely");
}

// A size change at DLAA with memory short: the old features released first, the new made after, so at most one feature
// an eye alive (2 x 240 MB at the run's peak); the frames between declined (the last image held). Control: memory with
// room (the smooth order): old and new alive together.
void peak_order() {
    auto drive = [](bool memoryShort, size_t& peak, uint64_t& gapFrames) {
        std::vector<std::unique_ptr<Feature>> all;
        const auto alive = [](Feature* f) { return f && f->alive; };
        ace::FeatureShelf<Feature*> shelf;
        Feature* live[2] = {};
        ace::FeatureKey keys[2];
        for (int e = 0; e < 2; ++e)
            all.push_back(std::make_unique<Feature>()), live[e] = all.back().get(), keys[e] = {2594, 2082, 2594, 2082};
        peak = 0, gapFrames = 0;
        uint64_t evals = 0;
        const ace::FeatureKey want{2854, 2292, 2854, 2292};
        for (int frame = 0; frame < 200; ++frame) {
            evals += 2;
            shelf.release_due(evals, alive, [](Feature* f) { f->alive = false; });
            for (int e = 0; e < 2; ++e) {
                if (keys[e] == want) continue;
                if (memoryShort && live[e]) shelf.retire(live[e], e, keys[e], evals, 0, false), live[e] = nullptr;
                if (ace::make_waits_for_release(memoryShort, shelf.retiring(alive))) {
                    ++gapFrames;
                    continue;
                }
                shelf.retire(live[e], e, keys[e], evals, 0, !memoryShort);
                all.push_back(std::make_unique<Feature>());
                live[e] = all.back().get(), keys[e] = want;
            }
            size_t n = 0;
            for (const auto& f : all) n += f->alive ? 1 : 0;
            peak = std::max(peak, n);
        }
    };
    size_t peak = 0, peakCtl = 0;
    uint64_t gap = 0, gapCtl = 0;
    drive(true, peak, gap);
    drive(false, peakCtl, gapCtl);
    const bool ok = peak == 2 && gap > 0;
    std::printf(
        "ace gate focus-budget peak: a size change with memory short: at most %zu features alive (2 eyes), %llu eye "
        "call(s) declined while the old ones were released -> %s\n",
        peak, static_cast<unsigned long long>(gap), ok ? "PASS" : "CHECK");
    std::printf("ace gate focus-budget peak control: memory with room (made at once): %zu alive at most -> %s\n",
                peakCtl, peakCtl > 2 ? "FAIL as it must" : "CHECK");
    check(ok && peakCtl > 2, "focus budget: with memory short the old size's features go before the new ones");
}

// The run's last focus, 1296x1042 in a 2595x2084 eye (it fits slice 1), at every mode: focus textures needed, a share
// no mode refuses, the set made 500 ms after the mode, drawn at the mode's size. Control: the need without the share
// (slice 1 alone): never made, the mode never drawn.
void fits_every_mode() {
    const float modes[4] = {0.77f, 0.67f, 0.58f, 0.5f};
    int good = 0, ctlMade = 0;
    std::string seen;
    for (float s : modes) {
        const uint32_t ow = 1296, oh = 1042;
        const bool need = mv::focus_textures_needed(kEyeW, kEyeH, ow, oh) || s < 1.0f;
        uint32_t w = 0, h = 0;
        mv::focus_drawn_size(ow, oh, s, w, h);
        const char* notMode = mv::focus_share_too_small(ow, oh, s);
        mv::FocusTexturesPlan p, c;
        uint64_t madeAt = 0, ctlAt = 0;
        for (uint64_t t = 0; t <= 2000; t += kFrameMs) {
            if (!madeAt && p.step(need, w, h, t, t / kFrameMs, false) == mv::TexAction::kMake) p.made(w, h), madeAt = t;
            if (!ctlAt && c.step(mv::focus_textures_needed(kEyeW, kEyeH, ow, oh), w, h, t, t / kFrameMs, false) ==
                              mv::TexAction::kMake)
                ctlAt = t;
        }
        const bool ok = need && !notMode && madeAt >= 500 && madeAt <= 600 && w < ow && h < oh;
        good += ok ? 1 : 0;
        ctlMade += ctlAt ? 1 : 0;
        seen += std::to_string(int(s * 100 + 0.5f)) + "%: " + std::to_string(w) + "x" + std::to_string(h) + " at " +
                std::to_string(madeAt) + " ms" + (notMode ? std::string(" (") + notMode + ")" : "") + "; ";
    }
    std::printf("ace gate focus-budget fits every mode: %s%d of 4 made and drawn -> %s\n", seen.c_str(), good,
                good == 4 ? "PASS" : "CHECK");
    std::printf("ace gate focus-budget fits every mode control: slice 1's need alone: %d of 4 made -> %s\n", ctlMade,
                ctlMade == 0 ? "FAIL as it must" : "CHECK");
    check(good == 4 && ctlMade == 0, "focus budget: a focus that fits the eye gets its focus textures at every mode");
}

// The memory of a size change with the run's sizes (2568x2062 in slice 1 -> 2854x2292 in focus textures -> 1426x1146
// in slice 1 again) with a set to set change between (2854x2292 -> 3114x2500), modelled frame by frame at 25 fps: our focus
// textures (465 MB at 2854x2292, by area) and DLSS features (241 MB each there, by area), released as the code
// releases them (a dropped set after its lists, 2 frames here, and kGraveFrames; a retired feature after 64 of ACE's
// evaluations, 2 a frame). New rules: the old set let go first and the features' memory-short order; old: as the run.
struct PeakRun {
    double peakMb = 0;
    uint64_t doneMs[3] = {};  // each change: from the core's new size to the new size running (set and features)
    uint64_t heldFrames = 0, heldMs = 0;  // the longest drop-first hold
    bool dropFirstSeen = false;
    int refused = 0, handed = 0;  // sets the hand-back rule refused, sets handed back
    uint64_t allowedMs = 0;       // the longest time allowed for the mod's waits
};
PeakRun peak_run(bool rulesNew, bool memoryShort, uint64_t frameMs = 40, bool reportWaits = true) {
    constexpr double kSetBpp = 465.0 * 1048576 / (2854.0 * 2292), kFeatBpp = 241.0 * 1048576 / (2854.0 * 2292);
    const uint64_t base = 12000ull << 20, budget = (memoryShort ? 12400ull : 30000ull) << 20;
    struct Freed {
        uint64_t bytes, atFrame;
    };
    std::vector<Freed> pending, feats;  // released sets and features, still alive until atFrame
    uint64_t setBytes = 0;
    uint32_t setW = 0, setH = 0;
    bool setOn = false;
    uint64_t featBytes[2] = {};
    ace::FeatureKey key[2];
    ace::KeyRest rest[2];
    mv::FocusTexturesPlan plan;
    mv::DropFirst drop;
    uint64_t dropHeldUntil = 0;  // (the old set's lists done: frame)
    PeakRun r;
    struct Step {
        uint64_t at;
        uint32_t w, h;
    };
    const Step steps[3] = {{1000, 2854, 2292}, {8000, 3114, 2500}, {15000, 1426, 1146}};
    uint32_t aW = 2568, aH = 2062;
    for (int e = 0; e < 2; ++e) key[e] = {aW, aH, aW, aH}, featBytes[e] = uint64_t(kFeatBpp * aW * aH);
    int stepAt = -1;
    uint64_t stepMs = 0;
    mv::HandWait hand;
    bool handedSet = false;
    uint64_t listFreeAt = 0;  // our creation list's next free time
    for (uint64_t t = 0, frame = 0; t <= 22000; t += frameMs, ++frame) {
        for (int i = 0; i < 3; ++i)
            if (t >= steps[i].at && stepAt < i) aW = steps[i].w, aH = steps[i].h, stepAt = i, stepMs = t;
        uint64_t alive = setBytes + featBytes[0] + featBytes[1];
        for (auto* list : {&pending, &feats})
            for (auto it = list->begin(); it != list->end();)
                if (frame >= it->atFrame)
                    it = list->erase(it);
                else
                    alive += it->bytes, ++it;
        r.peakMb = std::max(r.peakMb, alive / 1048576.0);
        const uint64_t usage = base + alive;
        const bool shortNow = rulesNew && mv::drop_first_needed(usage, budget, 0);
        // The core.
        const bool need = mv::focus_textures_needed(kEyeW, kEyeH, aW, aH);
        mv::TexAction a = plan.step(need, aW, aH, t, frame, false, false, rulesNew && setOn && !need && shortNow);
        bool dropMade = false;
        if (drop.on) {
            const mv::DropStep st = drop.step(frame < dropHeldUntil, frame, t, kGrave);
            if (st == mv::DropStep::kWait)
                a = mv::TexAction::kKeep;
            else
                a = mv::TexAction::kMake, dropMade = true;
        }
        if (a == mv::TexAction::kMake && !dropMade && setOn && (setW != aW || setH != aH) && rulesNew &&
            mv::drop_first_needed(usage, budget, mv::set_bytes_at(setBytes, setW, setH, aW, aH))) {
            drop.start(setW, setH, aW, aH, setBytes, usage, budget, frame, t);
            r.dropFirstSeen = true;
            pending.push_back({setBytes, frame + 2 + kGrave});
            dropHeldUntil = frame + 2;
            setBytes = 0, setOn = false, plan.dropped();
            a = mv::TexAction::kKeep;
        }
        if (a == mv::TexAction::kDrop) {
            pending.push_back({setBytes, frame + 2 + kGrave});
            setBytes = 0, setOn = false, plan.dropped();
        } else if (a == mv::TexAction::kMake) {
            if (setOn) pending.push_back({setBytes, frame + 2 + kGrave});
            setBytes = uint64_t(kSetBpp * aW * aH), setW = aW, setH = aH, setOn = true, plan.made(aW, aH);
            hand = {}, handedSet = false;
            if (dropMade) {
                r.heldFrames = std::max(r.heldFrames, frame - drop.startFrame);
                r.heldMs = std::max(r.heldMs, t - drop.startMs);
                drop.on = false;
            }
        }
        // What the frame draws: the set's size, slice 1's capped size while none (DLAA).
        ace::FeatureKey drawn;
        if (setOn) {
            drawn = {setW, setH, setW, setH};
        } else {
            const double f = std::min({1.0, double(kEyeW) / aW, double(kEyeH) / aH});
            const uint32_t w = even(aW * f), h = even(aH * f);
            drawn = {w, h, w, h};
        }
        // The mod's features (no budget wait here: the budget gates are above).
        int waits = 0;  // (what the mod reports this frame: SQVFR_FOCUS_WAIT_*)
        for (int e = 0; e < 2; ++e) {
            if (key[e] == drawn) continue;
            if (rulesNew && shortNow && featBytes[e]) {  // (retired at once: released after 64 evaluations)
                feats.push_back({featBytes[e], frame + 32});
                featBytes[e] = 0;
            }
            if (rulesNew && !ace::key_rested(rest[e], drawn, key[e], t)) {
                waits = 1;
                continue;
            }
            if (rulesNew && ace::make_waits_for_release(shortNow, feats.size())) {
                waits = 2;
                continue;
            }
            // (one creation list at a time: the run's eye 1 came 0.7 s after eye 0, 09:03:56.277 -> 56.969)
            if (t < listFreeAt) {
                waits = 4;
                continue;
            }
            listFreeAt = t + 700;
            // (the run's order: a spare kept, let go at the next memory look, 250 ms, then its 64 evaluations)
            if (featBytes[e]) feats.push_back({featBytes[e], frame + 32 + 250 / frameMs});
            featBytes[e] = uint64_t(kFeatBpp * drawn.w * drawn.h);
            key[e] = drawn;
        }
        // The core's hand-back rule for the set in use (handed: both eyes' features drawn this frame).
        if (setOn && !handedSet) {
            if (key[0] == drawn && key[1] == drawn) {
                handedSet = true, ++r.handed;
            } else {
                const mv::HandVerdict v = hand.step(true, reportWaits ? waits : 0, frame, t, 1000);
                r.allowedMs = std::max(r.allowedMs, hand.allowedMs);
                if (v != mv::HandVerdict::kKeep) ++r.refused, handedSet = true;  // (refused: slice 1 from here)
            }
        }
        if (stepAt >= 0 && !r.doneMs[stepAt] && key[0] == drawn && key[1] == drawn &&
            (drawn.w == aW || !mv::focus_textures_needed(kEyeW, kEyeH, aW, aH)) && !drop.on && t > stepMs)
            r.doneMs[stepAt] = t - stepMs;
    }
    return r;
}

void peak_sizes() {
    const PeakRun n = peak_run(true, true), o = peak_run(false, true), room = peak_run(true, false),
                  roomOld = peak_run(false, false);
    const bool ok = n.peakMb < o.peakMb && n.dropFirstSeen && n.doneMs[0] && n.doneMs[1] && n.doneMs[2];
    std::printf(
        "ace gate focus-budget memory peak: 2568x2062 -> 2854x2292 -> 3114x2500 -> 1426x1146, memory short: ours at "
        "most %.0f MB; each change running after %llu / %llu / %llu ms; the drop-first hold %llu frames, %llu ms -> "
        "%s\n",
        n.peakMb, static_cast<unsigned long long>(n.doneMs[0]), static_cast<unsigned long long>(n.doneMs[1]),
        static_cast<unsigned long long>(n.doneMs[2]), static_cast<unsigned long long>(n.heldFrames),
        static_cast<unsigned long long>(n.heldMs), ok ? "PASS" : "CHECK (see the numbers)");
    std::printf(
        "ace gate focus-budget memory peak control: the run's order: at most %.0f MB; running after %llu / %llu / %llu "
        "ms -> %s\n",
        o.peakMb, static_cast<unsigned long long>(o.doneMs[0]), static_cast<unsigned long long>(o.doneMs[1]),
        static_cast<unsigned long long>(o.doneMs[2]), o.peakMb > n.peakMb ? "FAIL as it must" : "CHECK");
    const bool roomOk = !room.dropFirstSeen;
    std::printf(
        "ace gate focus-budget memory room: the same with room: drop first used=%d, ours at most %.0f MB (the run's "
        "order %.0f MB) -> %s\n",
        room.dropFirstSeen, room.peakMb, roomOld.peakMb, roomOk ? "PASS" : "CHECK");
    std::printf("ace gate focus-budget memory room control: memory short: drop first used=%d -> %s\n", n.dropFirstSeen,
                n.dropFirstSeen ? "FAIL as it must" : "CHECK");
    check(ok && o.peakMb > n.peakMb && roomOk && n.dropFirstSeen,
          "focus budget: with memory short the old set and features go before the new ones; with room as before");
}

// The drop-first hold is bounded: an old set never freed ends the wait at 2000 ms or 60 frames, whichever first (at
// 25 fps the time; at 90 fps the frames). Control: no bound: still waiting after 10 s.
void hold_bound() {
    auto wait = [](uint64_t frameMs, uint64_t maxFrames, uint64_t maxMs, uint64_t& frames, uint64_t& ms) {
        mv::DropFirst d;
        d.start(2854, 2292, 3114, 2500, 1, 1, 1, 0, 0);
        for (uint64_t f = 0; f < 1000; ++f)
            if (d.step(true, f, f * frameMs, kGrave, maxFrames, maxMs) != mv::DropStep::kWait)
                return frames = f, ms = f * frameMs, true;
        return frames = ms = 0, false;
    };
    uint64_t f25 = 0, m25 = 0, f90 = 0, m90 = 0, fc = 0, mc = 0;
    const bool a = wait(40, mv::kDropFirstMaxFrames, mv::kDropFirstMaxMs, f25, m25),
               b = wait(11, mv::kDropFirstMaxFrames, mv::kDropFirstMaxMs, f90, m90),
               c = wait(40, UINT64_MAX, UINT64_MAX, fc, mc);
    // (freed after 3 frames: made kGraveFrames + 1 later)
    mv::DropFirst d;
    d.start(2854, 2292, 3114, 2500, 1, 1, 1, 0, 0);
    uint64_t madeAt = 0;
    for (uint64_t f = 0; f < 100 && !madeAt; ++f)
        if (d.step(f < 3, f, f * 40, kGrave) == mv::DropStep::kMake) madeAt = f;
    const bool ok = a && m25 == 2000 && f25 == 50 && b && f90 == 60 && madeAt == 3 + kGrave + 1;
    std::printf(
        "ace gate focus-budget hold bound: never freed: ends at %llu frames / %llu ms (25 fps), %llu frames / %llu "
        "ms (90 fps); freed after 3 frames: made at frame %llu -> %s\n",
        static_cast<unsigned long long>(f25), static_cast<unsigned long long>(m25),
        static_cast<unsigned long long>(f90), static_cast<unsigned long long>(m90),
        static_cast<unsigned long long>(madeAt), ok ? "PASS" : "CHECK");
    std::printf("ace gate focus-budget hold bound control: no bound: ended=%d in 1000 frames (40 s) -> %s\n", c,
                !c ? "FAIL as it must" : "CHECK");
    check(ok && !c, "focus budget: the drop-first hold is bounded (60 frames or 2 s)");
}

// The hand-back rule with the mod's waits: the run's changes at 15, 25 and 72 fps, memory short (two focus-texture
// sets: 2854x2292 and 3114x2500), our creation list taking 0.7 s an eye as in the run: no set on its way refused.
// Control: the waits not reported (the 30 frames and 1 s rule as it was): refused at 15 fps. A set never handed back, the
// mod saying it waits all along: refused at the bound (10 s). Control: no bound: never refused.
void hand_back_waits() {
    std::string seen;
    bool ok = true;
    int ctlRefused = 0;
    for (const uint64_t fps : {15, 25, 72}) {
        const PeakRun n = peak_run(true, true, 1000 / fps), c = peak_run(true, true, 1000 / fps, false);
        ok = ok && n.refused == 0 && n.handed == 2;
        ctlRefused += fps == 15 ? c.refused : 0;
        seen += std::to_string(fps) + " fps: " + std::to_string(n.handed) + " handed back, " +
                std::to_string(n.refused) + " refused, up to " + std::to_string(n.allowedMs) +
                " ms allowed for the waits (without them: " + std::to_string(c.refused) + " refused); ";
    }
    auto never = [](uint64_t allowMs, uint64_t& at) {
        mv::HandWait h;
        for (uint64_t f = 0; f < 2000; ++f)
            if (h.step(true, 3, f, f * 40, 1000, allowMs) != mv::HandVerdict::kKeep) return at = f * 40, true;
        return at = 0, false;
    };
    uint64_t at = 0, atCtl = 0;
    const bool bounded = never(mv::kHandAllowMs, at), ctl = never(UINT64_MAX, atCtl);
    std::printf("ace gate focus-budget hand-back waits: %s-> %s\n", seen.c_str(), ok ? "PASS" : "CHECK");
    std::printf("ace gate focus-budget hand-back waits control: the waits not reported: %d refused at 15 fps -> %s\n",
                ctlRefused, ctlRefused > 0 ? "FAIL as it must" : "CHECK");
    std::printf(
        "ace gate focus-budget hand-back bound: never handed back, the mod waiting all along: refused at %llu ms "
        "-> %s\n",
        static_cast<unsigned long long>(at), bounded && at == mv::kHandAllowMs ? "PASS" : "CHECK");
    std::printf("ace gate focus-budget hand-back bound control: no bound: refused=%d in 80 s -> %s\n", ctl,
                !ctl ? "FAIL as it must" : "CHECK");
    check(ok && ctlRefused > 0 && bounded && at == mv::kHandAllowMs && !ctl,
          "focus budget: a set on its way is never refused for the mod's own waits; one never handed back still is");
}

// The run of 12:44 (session-20261222-124128), ms after 12:44:00: four mode pairs made 12:44:11-12:44:35, DLAA asked
// (rests by 39 052), the size 45 -> 25 % asked (rests by 49 680). Frames every 40 ms; a decision's pair made 600 ms
// later from what it kept. New: the double keep fixed and the two decided together, one pair for both. Old (the run's):
// the size's room kept the mode's two on top of the mode's own hold, and each decided alone.
struct JointRun {
    uint64_t sizeSent = 0, modeSent = 0;
    uint32_t pairs = 0;  // pairs made after the asks
    uint32_t maxMinute = 0;
};
fn::BudgetWait old_room(const fn::CreationBudget& b, uint32_t n, uint64_t t, fn::BudgetUse use) {  // (the run's rule)
    const fn::BudgetRules r;
    uint32_t held = 0;
    for (int u = 0; u < fn::kBudgetHolders; ++u)
        if (u != static_cast<int>(use)) held += b.holds[u].n;
    const uint32_t keep = use == fn::BudgetUse::kMode ? 0 : r.modeRoom;
    return b.this_minute(t) + held + n + keep <= r.perMinute ? fn::BudgetWait::kNone : fn::BudgetWait::kMinute;
}
JointRun joint_run(bool rulesNew, uint64_t sizeAskMs, uint64_t modeAskMs, uint64_t endMs,
                   bool modeWhileMaking = false) {
    JointRun r;
    fn::CreationBudget b;
    const fn::BudgetRules rules;
    for (const uint64_t at : {12646ull, 12677ull, 25278ull, 25327ull, 29900ull, 29950ull, 35120ull, 35166ull})
        b.charge(1, at);
    std::vector<uint64_t> made;
    struct Due {
        uint64_t at;
        uint32_t n;
    };
    std::vector<Due> due;
    bool sizeAsked = false, sizeSent = false, modeAsked = false, modeSent = false, secondMode = false;
    for (uint64_t t = 36000; t <= endMs; t += 40) {
        b.expire(t, rules);
        if (t >= sizeAskMs) sizeAsked = true;
        if (t >= modeAskMs) modeAsked = true;
        const bool sizeMoves = sizeAsked && !sizeSent, modeDiffers = modeAsked && !modeSent;
        const bool sizeRested = sizeAsked && t >= sizeAskMs + ace::kSizeRestMs,
                   modeRested = modeAsked && t >= modeAskMs + ace::kFocusModeSettleMs;
        const auto send = [&](fn::BudgetUse use, bool size, bool mode) {
            const bool ok = rulesNew ? b.reserve(use, 2, t, rules) == fn::BudgetWait::kNone
                                     : old_room(b, 2, t, use) == fn::BudgetWait::kNone &&
                                           b.reserve(use, 2, t, rules) == fn::BudgetWait::kNone;
            if (!ok) return;
            due.push_back({t + 600, 2});
            if (size) sizeSent = true, r.sizeSent = t;
            if (mode) modeSent = true, r.modeSent = t;
        };
        if (rulesNew) {
            const ace::JointDecision d = ace::joint_decision(sizeMoves, sizeRested, modeDiffers, modeRested);
            if (d == ace::JointDecision::kBoth) send(fn::BudgetUse::kMode, true, true);
            if (d == ace::JointDecision::kSize) send(fn::BudgetUse::kSize, true, false);
            if (d == ace::JointDecision::kMode) send(fn::BudgetUse::kMode, false, true);
        } else {  // (the run: the size first in the frame, then the mode, each alone)
            if (sizeMoves && sizeRested) send(fn::BudgetUse::kSize, true, false);
            if (modeDiffers && modeRested) send(fn::BudgetUse::kMode, false, true);
        }
        // A mode changed while the size's pair is being made (its features at the old mode in flight).
        if (modeWhileMaking && sizeSent && !secondMode && !due.empty() && t >= r.sizeSent + 200) {
            secondMode = true, modeAsked = true, modeSent = false, modeAskMs = t;
        }
        for (auto it = due.begin(); it != due.end();)
            if (t >= it->at) {
                for (uint32_t i = 0; i < it->n; ++i)
                    if (b.use_hold(t) || (b.room_for(1, t, fn::BudgetUse::kOther, rules) == fn::BudgetWait::kNone &&
                                          (b.charge(1, t), true)))
                        made.push_back(t);
                ++r.pairs;
                it = due.erase(it);
            } else {
                ++it;
            }
    }
    std::vector<uint64_t> all = {12646, 12677, 25278, 25327, 29900, 29950, 35120, 35166};
    all.insert(all.end(), made.begin(), made.end());
    for (size_t i = 0; i < all.size(); ++i) {
        uint32_t n = 0;
        for (size_t j = i; j < all.size() && all[j] < all[i] + 60000; ++j) ++n;
        r.maxMinute = std::max(r.maxMinute, n);
    }
    return r;
}

void joint_send() {
    // (the first moment one pair fits: the second creation of 12:44:12 leaves the minute at 72 677)
    const JointRun n = joint_run(true, 48680, 38552, 78000), o = joint_run(false, 48680, 38552, 78000);
    const bool ok = n.sizeSent && n.sizeSent == n.modeSent && n.sizeSent >= 72677 && n.sizeSent < 72677 + 80 &&
                    n.pairs == 1 && n.maxMinute <= 8;
    std::printf(
        "ace gate focus-budget joint send: the run's 12:44 timeline: size and DLAA sent at %llu and %llu ms (one "
        "pair fits at 72677), %u pair(s) made, most in a minute %u -> %s\n",
        static_cast<unsigned long long>(n.sizeSent), static_cast<unsigned long long>(n.modeSent), n.pairs, n.maxMinute,
        ok ? "PASS" : "CHECK");
    std::printf(
        "ace gate focus-budget joint send control: the run's rule: DLAA sent at %llu, the size at %llu (0: not by "
        "78000, as the run quit at 77000), %u pair(s) -> %s\n",
        static_cast<unsigned long long>(o.modeSent), static_cast<unsigned long long>(o.sizeSent), o.pairs,
        o.sizeSent == 0 || o.sizeSent > 78000 ? "FAIL as it must" : "CHECK");
    // The size changed first (asked at 40 000), the mode 300 ms after: one pair, both sent once both rested.
    const JointRun f = joint_run(true, 40000, 40300, 140000);
    const bool firstOk = f.sizeSent && f.sizeSent == f.modeSent && f.pairs == 1 && f.maxMinute <= 8;
    std::printf(
        "ace gate focus-budget joint size first: size asked 40000, mode 40300: sent at %llu / %llu, %u pair(s), most "
        "in a minute %u -> %s\n",
        static_cast<unsigned long long>(f.sizeSent), static_cast<unsigned long long>(f.modeSent), f.pairs, f.maxMinute,
        firstOk ? "PASS" : "CHECK");
    // A mode asked while the size's pair is being made: its own pair after, the caps holding, both sent.
    const JointRun m = joint_run(true, 40000, 200000, 200000, true);
    const bool makingOk = m.sizeSent && m.modeSent > m.sizeSent && m.pairs == 2 && m.maxMinute <= 8;
    std::printf(
        "ace gate focus-budget joint mode while making: size sent %llu, the mode asked meanwhile sent %llu, %u pairs, "
        "most in a minute %u -> %s\n",
        static_cast<unsigned long long>(m.sizeSent), static_cast<unsigned long long>(m.modeSent), m.pairs, m.maxMinute,
        makingOk ? "PASS" : "CHECK");
    check(ok && firstOk && makingOk && (o.sizeSent == 0 || o.sizeSent > 78000),
          "focus budget: a size and a mode that wait go out together on one pair, at the first moment it fits");
}

// The run of 20:33 (session-20261222-203019, launch 30% x 30% at density 120 / periphery 35): width stepped 30 -> 20
// over 1.2 s, height 2.2 s after the first width step, the same; 30 s on, width back to 30, height 3 s later. The box
// asked against the size drawn each frame, the crop shown while a shrink rests, a decision's pair kept at once. New:
// a change that only shrinks rests kShrinkRestMs; old (the run's): kSizeRestMs for every change.
struct ShrinkRun {
    uint32_t pairs = 0, waits = 0, cropMissing = 0, staleSent = 0;
    std::string sent;
};
ShrinkRun shrink_run(bool rulesNew, bool cancel) {
    ShrinkRun r;
    fn::CreationBudget b;
    const fn::BudgetRules rules;
    ace::LiveFocusSize sent, asked;
    sent.box = sent.boxY = asked.box = asked.boxY = 0.30;
    sent.scale = asked.scale = 1.2 / 0.35;
    ace::SizeRest rest;
    struct Step {
        uint64_t at;
        double box, boxY;
    };
    std::vector<Step> steps;
    for (int i = 0; i < 5; ++i) steps.push_back({1000 + i * 294ull, 0.28 - i * 0.02, 0.30});  // width 28..20, 1.18 s
    if (cancel) {
        steps.push_back({3000, 0.35, 0.30});  // (a grow while the shrink rests: sent at once by the 1 s rule)
    } else {
        for (int i = 0; i < 5; ++i) steps.push_back({3213 + i * 300ull, 0.20, 0.28 - i * 0.02});  // height: 1.04 s gap
        steps.push_back({34000, 0.30, 0.20});                                                     // width back
        steps.push_back({37000, 0.30, 0.30});  // height back, 3 s later
    }
    size_t next = 0;
    bool said = false;
    for (uint64_t t = 0; t <= 70000; t += 40) {
        b.expire(t, rules);
        while (next < steps.size() && steps[next].at <= t)
            asked.box = steps[next].box, asked.boxY = steps[next].boxY, ++next;
        if (!ace::size_moves_output(sent, asked)) {
            sent = asked, rest = {};
            continue;
        }
        // (while it rests or waits: the crop shows a smaller box at once)
        simqvfr::FocusImage img;
        img.box = std::min(asked.box, sent.box), img.boxY = std::min(asked.boxY, sent.boxY);
        img.drawnBox = sent.box, img.drawnBoxY = sent.boxY;
        simqvfr::FocusCrop cut;
        if ((asked.box < sent.box || asked.boxY < sent.boxY) && !simqvfr::focus_crop(img, cut)) ++r.cropMissing;
        const uint64_t restMs = rulesNew ? ace::size_rest_ms(sent, asked) : ace::kSizeRestMs;
        if (!ace::size_rested(rest, asked, t, restMs)) continue;
        if (b.reserve(fn::BudgetUse::kSize, 2, t, rules) != fn::BudgetWait::kNone) {
            if (!said) said = true, ++r.waits;
            continue;
        }
        said = false;
        b.use_hold(t), b.use_hold(t);
        ++r.pairs;
        char text[64];
        std::snprintf(text, sizeof(text), "%.0fx%.0f at %.1f s; ", asked.box * 100, asked.boxY * 100, t / 1000.0);
        r.sent += text;
        if (cancel && asked.box < 0.30) ++r.staleSent;
        sent = asked, rest = {};
    }
    return r;
}

void shrink_rests() {
    const ShrinkRun n = shrink_run(true, false), o = shrink_run(false, false), c = shrink_run(true, true);
    const bool ok = n.pairs == 3 && n.waits == 0 && n.cropMissing == 0;
    std::printf(
        "ace gate focus-budget shrink rests: width 30->20, height 2.2 s later, both back 30 s on (3 s apart): %u "
        "pairs, "
        "%u wait(s), crop missing in %u frame(s); sent: %s-> %s\n",
        n.pairs, n.waits, n.cropMissing, n.sent.c_str(), ok ? "PASS" : "CHECK");
    std::printf(
        "ace gate focus-budget shrink rests control: the run's 1 s for every change: %u pairs, %u wait(s); "
        "sent: %s-> %s\n",
        o.pairs, o.waits, o.sent.c_str(), o.pairs == 4 && o.waits > 0 ? "FAIL as it must" : "CHECK");
    const bool cancelOk = c.pairs == 1 && c.staleSent == 0 && c.cropMissing == 0;
    std::printf(
        "ace gate focus-budget shrink cancel: width 30->20 resting, then 35 asked at 3.0 s: %u pair(s), a stale shrink "
        "sent %u time(s); sent: %s-> %s\n",
        c.pairs, c.staleSent, c.sent.c_str(), cancelOk ? "PASS" : "CHECK");
    check(ok && o.pairs == 4 && o.waits > 0 && cancelOk,
          "focus budget: a shrink shown by the crop rests until both rows are set (one pair); a grow cancels it");
}

// A launch focus that doesn't fit slice 1 at DLAA: the core draws the capped size while its focus textures settle
// (500 ms), then the size asked. The first features rest too: one pair, for the size asked. Control: the rule before
// (no rest at the start): a pair for the capped size first.
void launch_rests() {
    auto run = [](bool oldRule) {
        ace::KeyRest rest[2];
        ace::FeatureKey have[2];
        uint32_t made = 0;
        for (uint64_t t = 0; t <= 3000; t += 40) {
            const ace::FeatureKey want =
                t < 520 ? ace::FeatureKey{1816, 1458, 1816, 1458} : ace::FeatureKey{1866, 1500, 1866, 1500};
            for (int e = 0; e < 2; ++e) {
                if (have[e] == want) continue;
                const bool rested = ace::key_rested(rest[e], want, have[e], t) || (oldRule && !have[e].ow);
                if (!rested) continue;
                have[e] = want, ++made;
            }
        }
        return made;
    };
    const uint32_t n = run(false), o = run(true);
    std::printf(
        "ace gate focus-budget launch rests: a launch at 30%% x 30%% (capped 500 ms first): %u creation(s) -> %s\n", n,
        n == 2 ? "PASS" : "CHECK");
    std::printf("ace gate focus-budget launch rests control: no rest at the start: %u creation(s) -> %s\n", o,
                o == 4 ? "FAIL as it must" : "CHECK");
    check(n == 2 && o == 4, "focus budget: the launch's features made once, for the size asked");
}

}  // namespace

// A density step at DLAA (recon ace/four-views-focus-switch-gap): eye 1444x1160, box 30%, density 200 -> 360%:
// 866x696 a view in slice 1, then 1558x1252 that needs focus textures (their plan settles 500 ms). Each frame, per eye:
// a feature for the size drawn (made 60 ms after it is asked), with the mod's own decision (ace::premake_step on the
// core's answer, ace::key_rested). Counted over the step: frames composed without either upscaler (a slice-1 size
// without its feature: drawn raw), frames without a new focus image (focus textures without their feature: no
// hand-back), features made. New: the mod reads the size to come (its key on), so the core keeps the size drawn before
// through the settle and the mod makes the size to come ahead. The control: an older mod (no reading: the capped size
// drawn meanwhile, each feature made at its first call after its rest).
struct StepCount {
    int raw = 0, noImage = 0, made = 0, ahead = 0;
};
struct StepCase {
    bool reads = true;         // the mod's premake key on: it reads focus_size_next (and the core's hold is in force)
    bool memoryShort = false;  // video memory short: the core answers 2 (nothing ahead), the mod's own flag too
    bool mode = false;         // a mode with the density: Quality's 2/3 drawn below the output
    uint64_t backAtMs = 0;     // the slider back to 200% before the settle (0: not)
};
StepCount density_step(const StepCase& k) {
    constexpr uint32_t eyeW = 1444, eyeH = 1160;
    constexpr uint64_t frameMs = 16, makeMs = 60;
    const ace::FeatureKey oldKey{866, 696, 866, 696};
    const uint32_t outW = 1558, outH = 1252;  // (asked: needs focus textures)
    const uint32_t aW = k.mode ? even(outW * 2 / 3) : outW, aH = k.mode ? even(outH * 2 / 3) : outH;
    mv::FocusTexturesPlan plan;
    plan.settleMs = 500;
    mv::FocusDrawn last{true, 866, 696, eyeW, eyeH, 0.3, 0.3};
    bool setOn = false;
    const bool asked = k.reads;  // (the mod read the size to come at its calls before the step: the hold in force)
    const ace::BakeDebounce bake;
    struct Eye {
        ace::FeatureKey have, making, premade;
        uint64_t readyAt = 0;
        ace::KeyRest rest;
        ace::FeatureKey shelfKey;
        uint64_t shelfAt = 0;
    } eyes[2];
    for (Eye& e : eyes) e.have = oldKey;
    StepCount c;
    for (uint64_t t = 0; t <= 3000; t += frameMs) {
        const bool back = k.backAtMs && t >= k.backAtMs;
        const bool on = k.reads;
        const bool need = !back;  // (from t = 0 the asked size is the new one; back: slice 1's again)
        const mv::TexAction act = plan.step(need, aW, aH, t, t / frameMs, false);
        if (act == mv::TexAction::kMake) plan.made(aW, aH), setOn = true;
        if (act == mv::TexAction::kDrop) setOn = false;
        ace::FeatureKey drawn;
        if (setOn) {
            drawn = {aW, aH, outW, outH};
        } else if (!need) {
            drawn = oldKey;
        } else {
            const double f = std::min({1.0, double(eyeW) / outW, double(eyeH) / outH});
            mv::FocusHoldFacts hf;
            hf.key = asked, hf.need = true, hf.keep = true, hf.capped = f < 1.0, hf.eyeW = eyeW, hf.eyeH = eyeH;
            hf.box = hf.boxY = 0.3;
            drawn = mv::focus_hold_old(hf, last) ? ace::FeatureKey{last.w, last.h, last.w, last.h}
                                                 : ace::FeatureKey{even(outW * f), even(outH * f), 0, 0};
            drawn.ow = drawn.w, drawn.oh = drawn.h;
        }
        if (!setOn) last = {true, drawn.w, drawn.h, eyeW, eyeH, 0.3, 0.3};
        // (the core's answer: the textures' size still to come; memory short: held, nothing ahead)
        const bool pending = need && !setOn;
        const int answer = !on ? -1 : !pending ? 0 : k.memoryShort ? 2 : 1;
        uint32_t next[4] = {};
        if (answer == 1) next[0] = aW, next[1] = aH, next[2] = outW, next[3] = outH;
        for (Eye& e : eyes) {
            if (e.making.w && t >= e.readyAt) e.have = e.making, e.making = {};
            const ace::PremakeStep step = ace::premake_step(on, answer, next, bake, false, e.have, e.premade,
                                                            e.have == drawn, e.have.w != 0, k.memoryShort);
            if (step.ahead && !(e.shelfKey == step.key))
                e.premade = step.key, e.shelfKey = step.key, e.shelfAt = t + makeMs, ++c.made, ++c.ahead;
            if (!(e.have == drawn) && !(e.making == drawn)) {
                if (e.shelfKey == drawn && t >= e.shelfAt) {
                    e.have = drawn, e.shelfKey = {};
                } else if (e.shelfKey == drawn) {
                    // (still being made: used once its creation completes)
                } else if (step.noRest || ace::key_rested(e.rest, drawn, e.have, t)) {
                    e.making = drawn, e.readyAt = t + makeMs, ++c.made;
                }
            }
            const bool featured = e.have == drawn;
            if (!featured && !setOn) ++c.raw;
            if (!featured && setOn) ++c.noImage;
        }
    }
    return c;
}
void density_step_gate() {
    const StepCount fixed = density_step({}), before = density_step({false});
    const bool ok = fixed.raw == 0 && fixed.noImage == 0;
    std::printf(
        "ace focus budget gate density step: 200 -> 360%% at DLAA, frames composed without either upscaler=%d, frames "
        "without a new focus image=%d (eye frames), features made=%d (ahead %d) -> %s\n",
        fixed.raw, fixed.noImage, fixed.made, fixed.ahead, ok ? "PASS" : "CHECK");
    check(ok, "density step: the size to come made ahead, the old size drawn through the settle: no frame lost");
    const bool lost = before.raw > 0 && before.noImage > 0;
    std::printf(
        "ace focus budget gate density step control: an older mod (no reading), without either upscaler=%d, without "
        "a new image=%d, made=%d -> %s\n",
        before.raw, before.noImage, before.made, lost ? "FAIL as it must" : "CHECK");
    check(lost, "density step: the control: the capped size drawn raw, then frames without a new image");
    // Video memory short: nothing made ahead (no feature beside both sizes'), made once its size is drawn, none raw.
    StepCase shortCase;
    shortCase.memoryShort = true;
    const StepCount sh = density_step(shortCase);
    const bool shOk = sh.ahead == 0 && sh.raw == 0 && sh.made == 2;
    std::printf(
        "ace focus budget gate density step memory short: made ahead=%d, made=%d, raw=%d, without a new image=%d (made "
        "once drawn, settled) -> %s\n",
        sh.ahead, sh.made, sh.raw, sh.noImage, shOk ? "PASS" : "CHECK");
    check(shOk, "density step: memory short: nothing made ahead, one feature an eye once its size is drawn");
    // A mode with the density (Quality below the output): its key made ahead, no frame lost.
    StepCase modeCase;
    modeCase.mode = true;
    const StepCount md = density_step(modeCase);
    const bool mdOk = md.raw == 0 && md.noImage == 0 && md.ahead == 2 && md.made == 2;
    std::printf(
        "ace focus budget gate density step mode + density: raw=%d, without a new image=%d, made=%d (ahead %d) -> %s\n",
        md.raw, md.noImage, md.made, md.ahead, mdOk ? "PASS" : "CHECK");
    check(mdOk, "density step: a mode with the density: made ahead, no frame lost");
    // The slider back before the settle: the size before drawn with its own feature throughout (the one made ahead
    // left as a spare), nothing raw.
    StepCase backCase;
    backCase.backAtMs = 240;
    const StepCount bk = density_step(backCase);
    const bool bkOk = bk.raw == 0 && bk.noImage == 0 && bk.made <= 2;
    std::printf(
        "ace focus budget gate density step back before the settle: raw=%d, without a new image=%d, made=%d (ahead "
        "%d) -> %s\n",
        bk.raw, bk.noImage, bk.made, bk.ahead, bkOk ? "PASS" : "CHECK");
    check(bkOk, "density step: the slider back before the settle: nothing raw, at most one feature an eye");
}

int SIM_QVFR_TEST_MAIN() {
    density_step_gate();
    run_replayed();
    same_frame();
    caps_hold();
    spares_short();
    peak_order();
    fits_every_mode();
    peak_sizes();
    hold_bound();
    hand_back_waits();
    joint_send();
    shrink_rests();
    launch_rests();
    return test_result();
}
