// Offline check of ACE's focus quality (games/ace/focus_quality.h): the focus views' DLSS mode changed live in four
// views. The player goes DLAA 100 -> 50 -> 67 -> 100, then moves the slider quickly through 50/58/67 and rests on 58.
// The share the frames carry follows only once it rests (kFocusModeSettleMs), the core draws at it (focus_drawn_size),
// and a stub upscaler, called each frame per eye with the drawn and the output size, makes a feature only when
// feature_sized says so: one per eye per settled change, none while the slider moves. Control: the old width/height
// test misses a mode change whose drawn size equals the old output size.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "engine/d3d12_multiview_logic.h"
#include "games/ace/focus_quality.h"
#include "probe/ngx_budget.h"
#include "test_util.h"

namespace {

struct Made {
    int eye;
    unsigned w, h, ow, oh;
};

// The frames from 0 to `endMs` every 10 ms: the asks at their times, the upscaler per eye each frame.
struct Run {
    std::vector<Made> made;
    std::vector<float> sentAt;  // the shares the frames carried, as they changed
};
Run run(const std::vector<std::pair<uint64_t, double>>& asks, uint64_t endMs, unsigned outW, unsigned outH,
        bool oldTest) {
    Run r;
    ace::FocusModeDebounce d;
    ace::FeatureSize have[2];
    size_t next = 0;
    r.sentAt.push_back(d.sent);
    for (uint64_t t = 0; t <= endMs; t += 10) {
        while (next < asks.size() && asks[next].first <= t) ace::focus_mode_ask(d, asks[next++].second, t);
        if (ace::focus_mode_step(d, t)) r.sentAt.push_back(d.sent);
        uint32_t w = 0, h = 0;
        simqvfr::mv12::focus_drawn_size(outW, outH, d.sent, w, h);
        for (int e = 0; e < 2; ++e) {
            const bool sized =
                oldTest ? have[e].w == w && have[e].h == h : ace::feature_sized(have[e], w, h, outW, outH);
            if (sized) continue;
            have[e] = {w, h, outW, outH};
            r.made.push_back({e, w, h, outW, outH});
        }
    }
    return r;
}

std::string sizes(const Run& r) {
    std::string t;
    for (const Made& m : r.made)
        if (m.eye == 0)
            t += (t.empty() ? "" : ", ") + std::to_string(m.w) + "x" + std::to_string(m.h) + "->" +
                 std::to_string(m.ow) + "x" + std::to_string(m.oh);
    return t;
}

void live_modes() {
    // 100 at 0, 50 at 1 s, 67 at 3 s, 100 at 5 s; then 50, 67, 58, 67, 50, 58 50 ms apart from 7 s (rests on 58).
    const std::vector<std::pair<uint64_t, double>> asks = {{0, 1.0},    {1000, 0.5},  {3000, 0.67}, {5000, 1.0},
                                                           {7000, 0.5}, {7050, 0.67}, {7100, 0.58}, {7150, 0.67},
                                                           {7200, 0.5}, {7250, 0.58}};
    const Run r = run(asks, 9000, 3282, 2634, false);
    const std::vector<Made> want = {{0, 3282, 2634, 3282, 2634}, {1, 3282, 2634, 3282, 2634},
                                    {0, 1640, 1316, 3282, 2634}, {1, 1640, 1316, 3282, 2634},
                                    {0, 2198, 1764, 3282, 2634}, {1, 2198, 1764, 3282, 2634},
                                    {0, 3282, 2634, 3282, 2634}, {1, 3282, 2634, 3282, 2634},
                                    {0, 1904, 1528, 3282, 2634}, {1, 1904, 1528, 3282, 2634}};
    bool same = r.made.size() == want.size();
    for (size_t i = 0; same && i < want.size(); ++i)
        same = r.made[i].eye == want[i].eye && r.made[i].w == want[i].w && r.made[i].h == want[i].h &&
               r.made[i].ow == want[i].ow && r.made[i].oh == want[i].oh;
    const std::vector<float> wantSent = {1.0f, 0.5f, 0.67f, 1.0f, 0.58f};
    const bool sentOk = r.sentAt == wantSent;
    std::printf(
        "ace gate focus-quality live modes: features made %zu (want 10: one per eye per settled change), eye 0's: %s; "
        "shares sent %zu (100 50 67 100 58: none of the slider's passing ones) -> %s\n",
        r.made.size(), sizes(r).c_str(), r.sentAt.size(), same && sentOk ? "PASS" : "CHECK (see the sizes)");
    check(same && sentOk,
          "focus quality: the mode sent once it rests; a feature per eye per settled change, its render and output "
          "sizes the core's; none while the slider moves");

    // Control: a focus size change with the mode (DLAA at a 1640 output, then 50% of 3282: drawn 1640 again). The
    // render size alone keeps the DLAA feature (its output 1640) for an output of 3282.
    ace::FeatureSize dlaa{1640, 1316, 1640, 1316};
    const bool newOk = !ace::feature_sized(dlaa, 1640, 1316, 3282, 2634);
    const bool oldKeeps = dlaa.w == 1640 && dlaa.h == 1316;
    std::printf("ace gate focus-quality live modes: DLAA 1640 then 50%% of 3282: made again=%d -> %s\n", newOk ? 1 : 0,
                newOk ? "PASS" : "CHECK");
    std::printf("ace gate focus-quality live modes control: the old width/height test, made again=%d -> %s\n",
                oldKeeps ? 0 : 1, oldKeeps ? "FAIL as it must" : "CHECK (the old test made it)");
    check(newOk && oldKeeps, "focus quality: the output size is part of the feature's test (the old test misses it)");
}

void debounce_rules() {
    ace::FocusModeDebounce d;
    ace::focus_mode_ask(d, 0, 0);  // (0: unchanged)
    const bool zero = d.pending == 1.0f;
    ace::focus_mode_ask(d, 0.3, 100);  // (clamped to 0.5)
    const bool early = !ace::focus_mode_step(d, 599), rested = ace::focus_mode_step(d, 600);
    const bool clamped = d.sent == 0.5f;
    ace::focus_mode_ask(d, 0.5, 700);  // (the same: nothing)
    const bool same = !ace::focus_mode_step(d, 2000);
    const bool pass = zero && early && rested && clamped && same;
    std::printf("ace gate focus-quality debounce: zero=%d early=%d rested=%d clamped=%d same=%d -> %s\n", zero, early,
                rested, clamped, same, pass ? "PASS" : "CHECK");
    check(pass, "focus quality debounce: 0 unchanged, held 500 ms, clamped 0.5..1, a repeat nothing");
}

// The core's gate drops the focus views to DLAA and back (focus AA lost a while) every 3 s for a minute: the upscaler
// is asked DLAA 3282 then 50% of it in turn. Replaced features on the shelf are taken again: 2 creations per eye in
// all. Control: no shelf (the feature released 64 evaluations on, as before): a creation per eye per change.
void shelf_reuse() {
    struct Feature {
        bool alive = true;
    };
    const auto run = [](bool shelfOn, uint64_t& made, uint64_t& reused, uint64_t& released) {
        std::vector<std::unique_ptr<Feature>> all;
        ace::FeatureShelf<Feature*> shelf;
        Feature* live[2] = {};
        ace::FeatureKey sizes[2];
        made = reused = released = 0;
        const auto alive = [](Feature* f) { return f && f->alive; };
        uint64_t evals = 0;
        for (uint64_t ms = 0; ms < 60000; ms += 11) {  // (90 Hz, two of ACE's evaluations a frame)
            evals += 2;
            const bool below = (ms / 3000) % 2 == 1;
            uint32_t w = 0, h = 0;
            simqvfr::mv12::focus_drawn_size(3282, 2634, below ? 0.5f : 1.0f, w, h);
            const ace::FeatureKey want{w, h, 3282, 2634};
            for (int e = 0; e < 2; ++e) {
                if (sizes[e] == want) continue;
                uint64_t readyAt = 0;
                Feature* kept = shelfOn ? shelf.take(want, alive, readyAt) : nullptr;
                if (shelfOn)
                    shelf.retire(live[e], e, sizes[e], evals);
                else if (live[e])  // (as before: released 64 evaluations on, never taken again)
                    live[e]->alive = false, ++released;
                if (kept) {
                    live[e] = kept, ++reused;
                } else {
                    all.push_back(std::make_unique<Feature>());
                    live[e] = all.back().get(), ++made;
                }
                sizes[e] = want;
            }
            released += shelf.release_due(evals, alive, [](Feature* f) { f->alive = false; });
        }
    };
    uint64_t made = 0, reused = 0, released = 0, madeCtl = 0, reusedCtl = 0, releasedCtl = 0;
    run(true, made, reused, released);
    run(false, madeCtl, reusedCtl, releasedCtl);
    const bool ok = made == 4 && reused == 2 * 18;
    std::printf(
        "ace gate focus-quality shelf: DLAA <-> 50%% every 3 s for a minute (19 changes): %llu features made, %llu "
        "taken again, %llu released -> %s\n",
        static_cast<unsigned long long>(made), static_cast<unsigned long long>(reused),
        static_cast<unsigned long long>(released), ok ? "PASS" : "CHECK");
    std::printf("ace gate focus-quality shelf control: no shelf: %llu features made -> %s\n",
                static_cast<unsigned long long>(madeCtl), madeCtl > 4 ? "FAIL as it must" : "CHECK");
    check(ok && madeCtl > 4, "focus quality: a mode that drops to DLAA and comes back takes its feature again");
}

// A feature NGX refused marks the mode refused only when its size is the mode sent now: a feature for an earlier mode
// (its set still in use while the new one settles) marks nothing. Control: the old rule (the mode sent, whatever size).
void refused_share_rule() {
    const float now50 = ace::refused_share(1640, 1316, 3282, 2634, 0.5f);
    const float stale = ace::refused_share(1640, 1316, 3282, 2634, 0.67f);  // (50%'s size, 67% sent since)
    const float dlaa = ace::refused_share(3282, 2634, 3282, 2634, 1.0f);
    const bool ok = now50 == 0.5f && stale == 0.0f && dlaa == 0.0f;
    const float oldRule = 0.67f;  // (the old rule: mv.mode.sent stored)
    std::printf(
        "ace gate focus-quality refused share: 50%%'s feature refused, 50%% sent: %.2f; 67%% sent since: %.2f; DLAA: "
        "%.2f -> %s\n",
        now50, stale, dlaa, ok ? "PASS" : "CHECK");
    std::printf("ace gate focus-quality refused share control: the old rule marks %.2f for 50%%'s feature -> %s\n",
                oldRule, oldRule != stale ? "FAIL as it must" : "CHECK");
    check(ok, "focus quality: a refused feature marks only the mode whose size it was");
}

// The player steps through DLAA, 67% and 58% every 0.6 s for a minute (each rests and is sent): the upscaler asks each
// eye's key every frame. One spare per mode and eye: 6 features made, every other change taken off the shelf. Control:
// one spare per eye (the shelf before): about 2 creations a change, ~200 a minute.
struct Feature {
    bool alive = true;
};
struct ModeRun {
    uint64_t made = 0, reused = 0, released = 0, maxMinute = 0, declined = 0, waits = 0;
    float lastSent = 1.0f;
};
// Frames every 11 ms to `endMs`: the shares asked at their times; spares an eye (the shelf's), the budget on or off; a
// new output size every `sizeEveryMs` (0: never).
ModeRun mode_run(const std::vector<std::pair<uint64_t, float>>& asks, uint64_t endMs, size_t sparesPerEye,
                 bool budgetOn, uint64_t sizeEveryMs = 0) {
    ModeRun r;
    std::vector<std::unique_ptr<Feature>> all;
    ace::FeatureShelf<Feature*> shelf;
    simqvfr::focus_ngx::CreationBudget budget;
    const simqvfr::focus_ngx::BudgetRules rules;
    ace::FocusModeDebounce d;
    Feature* live[2] = {};
    ace::FeatureKey keys[2];
    const auto alive = [](Feature* f) { return f && f->alive; };
    std::vector<uint64_t> madeAt;
    uint64_t evals = 0;
    size_t next = 0;
    for (uint64_t ms = 0; ms <= endMs; ms += 11) {
        evals += 2;
        while (next < asks.size() && asks[next].first <= ms) ace::focus_mode_ask(d, asks[next++].second, ms);
        const unsigned out = 3282 - (sizeEveryMs ? static_cast<unsigned>(ms / sizeEveryMs) * 8 : 0);
        // (the mod's step: the mode sent once it rests and its features fit the budget)
        if (d.pending != d.sent && ms >= d.since + ace::kFocusModeSettleMs) {
            const ace::FeatureKey have[2] = {keys[0], keys[1]};
            ace::FeatureKey want[2];
            const unsigned need =
                ace::mode_cost(d.pending, have, [&](const ace::FeatureKey& k) { return shelf.count(k, alive); }, want);
            if (!need || !budgetOn || budget.room(need, ms, rules) == simqvfr::focus_ngx::BudgetWait::kNone)
                ace::focus_mode_step(d, ms);
            else
                ++r.waits;
        }
        uint32_t w = 0, h = 0;
        simqvfr::mv12::focus_drawn_size(out, out, d.sent, w, h);
        const ace::FeatureKey want{w, h, out, out};
        for (int e = 0; e < 2; ++e) {
            if (keys[e] == want && alive(live[e])) continue;
            uint64_t readyAt = 0;
            Feature* kept = shelf.take(want, alive, readyAt);
            if (!kept && budgetOn && budget.room(1, ms, rules) != simqvfr::focus_ngx::BudgetWait::kNone) {
                ++r.declined;  // (the eye declines, the image held a few lists: the core's)
                continue;
            }
            shelf.retire(live[e], e, keys[e], evals);
            shelf.trim(e, evals, sparesPerEye);
            if (kept) {
                live[e] = kept, ++r.reused;
            } else {
                all.push_back(std::make_unique<Feature>());
                live[e] = all.back().get(), ++r.made;
                if (budgetOn) budget.charge(1, ms);
                madeAt.push_back(ms);
            }
            keys[e] = want;
        }
        r.released += shelf.release_due(evals, alive, [](Feature* f) { f->alive = false; });
    }
    for (size_t i = 0; i < madeAt.size(); ++i) {
        uint64_t n = 0;
        for (size_t j = i; j < madeAt.size() && madeAt[j] < madeAt[i] + 60000; ++j) ++n;
        r.maxMinute = std::max(r.maxMinute, n);
    }
    r.lastSent = d.sent;
    return r;
}

void modes_stepped() {
    std::vector<std::pair<uint64_t, float>> asks;
    const float cycle[3] = {1.0f, 0.67f, 0.58f};
    for (int i = 0; i < 100; ++i) asks.push_back({static_cast<uint64_t>(i) * 600, cycle[i % 3]});
    const ModeRun r = mode_run(asks, 61000, ace::kSparesPerEye, true);
    const ModeRun c = mode_run(asks, 61000, 1, false);
    const bool ok = r.made == 6 && r.waits == 0 && r.declined == 0 && r.lastSent == cycle[99 % 3];
    std::printf(
        "ace gate focus-quality modes stepped: DLAA/67/58 every 0.6 s for a minute (100 changes): %llu features made, "
        "%llu taken again, %llu released, waits %llu, the last mode sent=%d -> %s\n",
        static_cast<unsigned long long>(r.made), static_cast<unsigned long long>(r.reused),
        static_cast<unsigned long long>(r.released), static_cast<unsigned long long>(r.waits),
        r.lastSent == cycle[99 % 3] ? 1 : 0, ok ? "PASS" : "CHECK");
    std::printf(
        "ace gate focus-quality modes stepped control: one spare per eye, no budget: %llu features made (%llu "
        "released) -> %s\n",
        static_cast<unsigned long long>(c.made), static_cast<unsigned long long>(c.released),
        c.made > 100 ? "FAIL as it must" : "CHECK");
    check(ok && c.made > 100, "focus quality: a mode the player goes back to takes its features again");
}

// The one budget: the player stepping 50%/67% while the focus size changes every 2 s (each a new key) for 3 minutes,
// then resting on 67%: never more than 8 creations a minute or 64 a session; a mode over it waits (the one before
// drawn), the last one asked is sent. Control: no budget: past 8 a minute.
void budget_holds() {
    std::vector<std::pair<uint64_t, float>> asks;
    for (int i = 0; i < 300; ++i) asks.push_back({static_cast<uint64_t>(i) * 600, i % 2 ? 0.67f : 0.5f});
    asks.push_back({181000, 0.67f});
    const ModeRun r = mode_run(asks, 260000, ace::kSparesPerEye, true, 2000);
    const ModeRun c = mode_run(asks, 260000, ace::kSparesPerEye, false, 2000);
    const simqvfr::focus_ngx::BudgetRules rules;
    const bool ok = r.maxMinute <= rules.perMinute && r.made <= rules.perSession && r.waits > 0 &&
                    std::fabs(r.lastSent - 0.67f) < 1e-6f;
    std::printf(
        "ace gate focus-quality budget: modes and focus sizes changing 3 min: %llu made (most in a minute %llu, cap "
        "%u; session cap %u), %llu frame(s) a mode waited, %llu eye call(s) declined, the last mode sent=%.2f -> %s\n",
        static_cast<unsigned long long>(r.made), static_cast<unsigned long long>(r.maxMinute), rules.perMinute,
        rules.perSession, static_cast<unsigned long long>(r.waits), static_cast<unsigned long long>(r.declined),
        r.lastSent, ok ? "PASS" : "CHECK");
    std::printf("ace gate focus-quality budget control: no budget: %llu made, most in a minute %llu -> %s\n",
                static_cast<unsigned long long>(c.made), static_cast<unsigned long long>(c.maxMinute),
                c.maxMinute > rules.perMinute ? "FAIL as it must" : "CHECK");
    // The rules alone: 8 in 10 s -> the minute waits, free at 60 s on; 64 -> the session waits for good.
    simqvfr::focus_ngx::CreationBudget b;
    for (int i = 0; i < 8; ++i) b.charge(1, 1000 + i * 1000);
    uint64_t freeAt = 0;
    const bool minute = b.room(1, 20000, rules, &freeAt) == simqvfr::focus_ngx::BudgetWait::kMinute &&
                        freeAt == 61000 && b.room(1, 61000, rules) == simqvfr::focus_ngx::BudgetWait::kNone;
    for (uint64_t t = 70000; b.made < 64; t += 60000)
        for (int i = 0; i < 8 && b.made < 64; ++i) b.charge(1, t);
    const bool session = b.room(1, 10000000, rules) == simqvfr::focus_ngx::BudgetWait::kSession;
    std::printf(
        "ace gate focus-quality budget rules: minute wait then free at 61 s=%d, the session's 64 then waits=%d "
        "-> %s\n",
        minute ? 1 : 0, session ? 1 : 0, minute && session ? "PASS" : "CHECK");
    check(ok && c.maxMinute > rules.perMinute && minute && session,
          "the one NGX budget: 8 a minute, 64 a session, a change waits past it and is sent later");
}

// A pending feature retired keeps the fence value its creation completes at; taken again, it waits for it. Control:
// retired without it (the shelf before): taken as ready at once.
void shelf_ready() {
    Feature f;
    ace::FeatureShelf<Feature*> shelf;
    const auto alive = [](Feature* x) { return x && x->alive; };
    const ace::FeatureKey k{1640, 1316, 3282, 2634};
    shelf.retire(&f, 0, k, 100, 7);
    uint64_t readyAt = 0;
    Feature* got = shelf.take(k, alive, readyAt);
    const bool completedAt5 = 5 >= readyAt, completedAt7 = 7 >= readyAt;
    ace::FeatureShelf<Feature*> old;
    old.retire(&f, 0, k, 100);  // (the shelf before: no fence value kept)
    uint64_t oldReady = 0;
    (void)old.take(k, alive, oldReady);
    const bool ok = got == &f && readyAt == 7 && !completedAt5 && completedAt7;
    std::printf(
        "ace gate focus-quality shelf ready: a pending feature retired at fence 7, taken: readyAt=%llu, used at 5=%d, "
        "at 7=%d -> %s\n",
        static_cast<unsigned long long>(readyAt), completedAt5 ? 1 : 0, completedAt7 ? 1 : 0, ok ? "PASS" : "CHECK");
    std::printf("ace gate focus-quality shelf ready control: retired without it, readyAt=%llu (used at once) -> %s\n",
                static_cast<unsigned long long>(oldReady), oldReady == 0 ? "FAIL as it must" : "CHECK");
    check(ok && oldReady == 0, "focus quality: a feature taken again waits for its own creation list");
}

// The focus preset changed live (0 -> 3 -> 7 -> 11, 100 ms apart, then rests): the key asked changes once, 500 ms after
// the last step, so each eye's feature is made again once; ACE's create flags the same. Control: sizes alone (the old
// test): no feature made again for a preset change.
void preset_key() {
    ace::BakeDebounce d;
    const ace::FeatureKey have{1640, 1316, 3282, 2634, 0, 0x1b, 5};
    ace::FeatureKey last = have;
    int changes = 0;
    const int steps[4] = {0, 3, 7, 11};
    for (uint64_t t = 0; t <= 2000; t += 10) {
        const int p = steps[std::min<uint64_t>(t / 100, 3)];
        const bool settling = ace::bake_step(d, p, 0x1b, p ? 0 : 5, t);
        const ace::FeatureKey want = ace::wanted_key(1640, 1316, 3282, 2634, d, settling, last);
        if (!(want == last)) ++changes, last = want;
    }
    // ACE remade its own feature with other flags: one change too.
    const bool flagsSettling = ace::bake_step(d, 11, 0x3b, 0, 3000);
    const ace::FeatureKey early = ace::wanted_key(1640, 1316, 3282, 2634, d, flagsSettling, last);
    const bool rested = !ace::bake_step(d, 11, 0x3b, 0, 3500);
    const ace::FeatureKey late = ace::wanted_key(1640, 1316, 3282, 2634, d, false, last);
    const bool ok = changes == 1 && last.preset == 11 && early == last && rested && late.flags == 0x3b;
    const bool oldRemakes = !ace::feature_sized({have.w, have.h, have.ow, have.oh}, 1640, 1316, 3282, 2634);
    std::printf(
        "ace gate focus-quality preset key: preset 0->3->7->11 100 ms apart: key changes %d (to preset %d); ACE's "
        "flags 0x1b->0x3b: kept while settling=%d, then 0x%x -> %s\n",
        changes, last.preset, early == last ? 1 : 0, static_cast<unsigned>(late.flags), ok ? "PASS" : "CHECK");
    std::printf("ace gate focus-quality preset key control: sizes alone, made again for the preset=%d -> %s\n",
                oldRemakes ? 1 : 0, !oldRemakes ? "FAIL as it must" : "CHECK");
    check(ok && !oldRemakes,
          "focus quality: the preset and ACE's flags are part of the key, a change made once rested");
}

// The session's 64 spent: a lower mode waits, DLAA never does (only the minute's limit holds it); memory short sheds
// the other spares before DLAA's. A live focus size that changes the output waits on the same budget, one that keeps
// it (a box change over the same focus pixels) doesn't. Control: DLAA under the session's limit like the rest.
void dlaa_reachable() {
    simqvfr::focus_ngx::CreationBudget b;
    const simqvfr::focus_ngx::BudgetRules rules;
    for (uint64_t t = 0; b.made < 64; t += 60000)
        for (int i = 0; i < 8 && b.made < 64; ++i) b.charge(1, t);
    const uint64_t later = 10000000;
    const bool lowerWaits = b.room(2, later, rules) == simqvfr::focus_ngx::BudgetWait::kSession;
    const bool dlaaGoes = b.room(2, later, rules, nullptr, true) == simqvfr::focus_ngx::BudgetWait::kNone;
    b.charge(8, later);
    const bool dlaaMinute = b.room(2, later + 1000, rules, nullptr, true) == simqvfr::focus_ngx::BudgetWait::kMinute;
    Feature f[3];
    ace::FeatureShelf<Feature*> shelf;
    shelf.retire(&f[0], 0, {3282, 2634, 3282, 2634}, 10);  // (DLAA's, the oldest)
    shelf.retire(&f[1], 0, {1640, 1316, 3282, 2634}, 20);
    shelf.retire(&f[2], 0, {2198, 1764, 3282, 2634}, 30);
    shelf.shed_one(40), shelf.shed_one(40);
    const auto alive = [](Feature* x) { return x && x->alive; };
    const bool dlaaKept = shelf.spares() == 1 && shelf.count({3282, 2634, 3282, 2634}, alive) == 1;
    ace::LiveFocusSize sent, boxOnly, bigger;
    ace::live_focus_start(sent, 0.3, 0, 1.2, 0);
    boxOnly = sent;
    ace::live_focus_set_box(boxOnly, 0.4, 0);  // (a box change keeps the output share k: no new features)
    bigger = sent;
    ace::live_focus_set_size(bigger, 0.45, 0);
    ace::LiveFocusSize sameK = sent;
    ace::live_focus_set_size(sameK, 0.36, 0);  // (k unchanged: the output the same)
    const bool sizeRule = ace::size_moves_output(sent, bigger) && !ace::size_moves_output(sent, sameK) &&
                          !ace::size_moves_output(sent, boxOnly);
    const bool ok = lowerWaits && dlaaGoes && dlaaMinute && dlaaKept && sizeRule;
    std::printf(
        "ace gate focus-quality dlaa reachable: session spent: a lower mode waits=%d, DLAA goes=%d, DLAA under the "
        "minute's limit waits=%d; memory short sheds DLAA's spare last=%d; a focus size moving the output waits on "
        "the budget=%d -> %s\n",
        lowerWaits, dlaaGoes, dlaaMinute, dlaaKept, sizeRule, ok ? "PASS" : "CHECK");
    const bool ctlDlaa = b.room(2, later + 1000, rules) == simqvfr::focus_ngx::BudgetWait::kNone;
    std::printf("ace gate focus-quality dlaa reachable control: DLAA under the session's limit, goes=%d -> %s\n",
                ctlDlaa ? 1 : 0, !ctlDlaa ? "FAIL as it must" : "CHECK");
    check(ok && !ctlDlaa, "the one NGX budget: DLAA always reachable, a focus size waits on it like a mode");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    live_modes();
    debounce_rules();
    shelf_reuse();
    refused_share_rule();
    modes_stepped();
    budget_holds();
    shelf_ready();
    preset_key();
    dlaa_reachable();
    {   // A mode sent whose features the session's budget can't make: the frames carry DLAA, not the mode (whose eyes
        // would loop through a hold, plain views and the gate's backoff). Control: the rule before (only NGX's refusal).
        const float held = ace::frames_share(0.5f, 0.0f, 0.5f), other = ace::frames_share(0.67f, 0.0f, 0.5f),
                    none = ace::frames_share(0.5f, 0.0f, 0.0f), refused = ace::frames_share(0.5f, 0.5f, 0.0f);
        const float ctl = ace::frames_share(0.5f, 0.0f, 0.0f);  // (the session's hold not looked at)
        const bool ok = held == 1.0f && other == 0.67f && none == 0.5f && refused == 1.0f;
        std::printf(
            "focus quality gate session hold: 50%% held -> %.2f, 67%% sent (50%% held) -> %.2f, none -> %.2f, "
            "NGX refused -> %.2f -> %s\n",
            held, other, none, refused, ok ? "PASS" : "CHECK");
        std::printf("focus quality gate session hold control: the rule before, 50%% held -> %.2f -> %s\n", ctl,
                    ctl != 1.0f ? "FAIL as it must" : "CHECK");
        check(ok && ctl != 1.0f, "focus quality: a mode the session's budget can't make drawn at DLAA");
    }
    {  // The eyes' own DLAA preset feature charged as DLAA: past the session's limit it is still made. Control: charged
        // as below DLAA (the rule before), held for the session.
        namespace fn = simqvfr::focus_ngx;
        fn::CreationBudget b;
        for (int i = 0; i < 64; ++i)
            b.charge(1, static_cast<uint64_t>(i) * 61000);  // (the session's 64, a minute apart)
        const uint64_t now = 64ull * 61000 + 61000;
        const bool dlaa = fn::feature_is_dlaa(2076, 1667, 2076, 1667),
                   below = fn::feature_is_dlaa(1384, 1111, 2076, 1667);
        const fn::BudgetWait w = b.room(1, now, {}, nullptr, dlaa), ctl = b.room(1, now, {}, nullptr, false);
        const bool ok = dlaa && !below && w == fn::BudgetWait::kNone;
        std::printf(
            "focus quality gate eye preset dlaa: 2076x1667 -> 2076x1667 dlaa=%d, 1384x1111 dlaa=%d, past the "
            "session's 64: wait=%d -> %s\n",
            dlaa ? 1 : 0, below ? 1 : 0, static_cast<int>(w), ok ? "PASS" : "CHECK");
        std::printf("focus quality gate eye preset dlaa control: charged as below DLAA, wait=%d -> %s\n",
                    static_cast<int>(ctl), ctl == fn::BudgetWait::kSession ? "FAIL as it must" : "CHECK");
        check(ok && ctl == fn::BudgetWait::kSession, "focus quality: the eyes' DLAA preset feature charged as DLAA");
    }
    return test_result();
}
