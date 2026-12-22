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
#include "games/ace/focus_quality.h"
#include "probe/ngx_budget.h"
#include "test_util.h"

namespace {

namespace fn = simqvfr::focus_ngx;
namespace mv = simqvfr::mv12;

constexpr uint32_t kEyeW = 2595, kEyeH = 2084;  // the run's eye (Varjo, periphery 50 %)
constexpr uint64_t kFrameMs = 40;               // the run's ~25 fps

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

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    run_replayed();
    same_frame();
    caps_hold();
    spares_short();
    peak_order();
    fits_every_mode();
    return test_result();
}
