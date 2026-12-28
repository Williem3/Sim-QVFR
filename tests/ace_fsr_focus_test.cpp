// Offline check of ACE's own FSR handed to the core's focus AA ([experiment] ace_focus_fsr): the game-agnostic rules
// (probe/game_fsr_focus.h: a context's eye from its textures' names, the jitter and vector scale made the core's, below
// Native AA), ACE's (games/ace/fsr_focus.h: the hand decision, the upscaler change, the NGX budget skipped, the menu's
// state, the notice) and the core's (the gate below Native AA fed by the handed dispatches; the restart of the "no FSR
// once the mod's upscaler worked" rule; an FSR context's bytes for the memory guard). Real FSR can't run on WARP: these
// are the decisions around it. Each rung prints its verdict line, and its control (the rule before, or the wrong
// input) fails as it must.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "engine/d3d12_multiview_logic.h"
#include "engine/fsr_upscale.h"
#include "games/ace/dlaa_notice.h"
#include "games/ace/fsr_focus.h"
#include "games/ace/game_aa.h"
#include "probe/game_fsr_focus.h"
#include "test_util.h"

namespace {

namespace gf = simqvfr::game_fsr;
namespace mv = simqvfr::mv12;

bool close_to(float a, float b) {
    return std::fabs(a - b) < 1e-5f;
}

// ---- which eye a context serves ----
// The rule before (the first claimant of an eye keeps it, a later one refused; its refusal cached for good): what
// creation order decides. Each call: the eye the context gets, given the claims seen so far in order.
struct FirstClaimant {
    struct E {
        const void* c;
        int claim, eye;
    } e[8];
    int n = 0;
    int decide(const void* c, int claim) {
        for (int i = 0; i < n; ++i)
            if (e[i].c == c) return e[i].eye;  // (cached: never decided again)
        int eye = claim;
        for (int i = 0; i < n; ++i)
            if (e[i].eye == claim) eye = -1;
        e[n++] = {c, claim, eye};
        return eye;
    }
    void forget(const void* c) {
        for (int i = 0; i < n; ++i)
            if (e[i].c == c) e[i] = e[--n];
    }
};
void eye_checks() {
    // ACE 0.10's per-view textures (the names its DLSS inputs carry, as the focus dlss lines log them).
    const std::string left[4] = {"dlss_color_view0", "dlss_depth_view0", "dlss_velocity_view0", "dlss_output_view0"};
    const std::string right[4] = {"dlss_color_view1", "dlss_depth_view1", "", "dlss_output_view1"};
    const std::string mixed[4] = {"dlss_color_view0", "dlss_depth_view1", "", ""};
    const std::string none[4] = {"scene_color", "", "velocity", "upscaled"};
    const gf::EyeEvidence l = gf::eye_from_names(left), r = gf::eye_from_names(right), m = gf::eye_from_names(mixed),
                          n = gf::eye_from_names(none);
    const bool names = l.eye == 0 && r.eye == 1 && m.eye < 0 && n.eye < 0 && gf::eye_of_name("a_view0_view1") < 0;
    gf::EyeBook book;
    int reads = 0;
    const std::string* namesOf = left;
    const auto nameOf = [&](int i) { return ++reads, namesOf[i]; };
    const auto ctx = [](int i) { return reinterpret_cast<const void*>(static_cast<uintptr_t>(i)); };
    const void* const texL[4] = {&left[0], &left[1], &left[2], &left[3]};
    const void* const texL2[4] = {&left[1], &left[0], &left[2], &left[3]};  // (other textures of the left eye)
    const void* const texR[4] = {&right[0], &right[1], nullptr, &right[3]};
    const void* const texR2[4] = {&right[1], &right[0], nullptr, &right[3]};  // (other textures of the right eye)
    bool fresh = false;
    const auto eyeOf = [&](int c, const void* const(&t)[4], const std::string* nm) {
        namesOf = nm;
        return book.decide(ctx(c), t, nameOf, fresh)->eye;
    };
    const auto served = [&](int c) { return book.find(ctx(c)) ? book.find(ctx(c))->eye : -9; };
    // 1 left, 2 right; 1 again: no name read.
    const int a = eyeOf(1, texL, left), b = eyeOf(2, texR, right);
    const int readsTwo = reads;
    const int again = eyeOf(1, texL, left);
    const bool cached = !fresh && reads == readsTwo;
    // 3 claims the left eye while 1 serves it: BOTH refused, one line naming the other.
    const int third = eyeOf(3, texL2, left);
    const bool clashBoth = third < 0 && served(1) < 0 && book.find(ctx(1))->clashWith == ctx(3) &&
                           book.find(ctx(3))->clashWith == ctx(1) && served(2) == 1;
    // ACE makes its new left context (3) before destroying the old one (1): once 1 is gone, 3 serves the left eye.
    book.forget(ctx(1));
    const bool createBeforeDestroy = served(3) == 0 && eyeOf(3, texL2, left) == 0;
    // Textures that alternate between two sets: each named once, then found again.
    const uint64_t namedBefore = book.nameReads;
    bool stillRight = true;
    for (int i = 0; i < 20; ++i) stillRight = eyeOf(2, i % 2 ? texR : texR2, right) == 1 && stillRight;
    const bool alternating = book.nameReads - namedBefore == 1 && book.setHits >= 19 && stillRight;
    const bool pass =
        names && a == 0 && b == 1 && again == 0 && cached && clashBoth && createBeforeDestroy && alternating;
    std::printf(
        "ace fsr-focus gate eye: names left=%d right=%d mixed=%d none=%d; book %d,%d, cached=%d; a clash refuses "
        "both=%d; "
        "made before the old one went, then served=%d; alternating sets named %llu (found again %llu) -> %s\n",
        l.eye, r.eye, m.eye, n.eye, a, b, cached ? 1 : 0, clashBoth ? 1 : 0, createBeforeDestroy ? 1 : 0,
        static_cast<unsigned long long>(book.nameReads - namedBefore), static_cast<unsigned long long>(book.setHits),
        pass ? "PASS" : "CHECK");
    check(pass, "fsr eye: from names; a clash refuses both; decided again when a context goes; sets cached");
    // Control: the rule before on the same contexts and claims: during the clash the first-made context is handed,
    // and after it goes the newer one stays refused (its refusal cached).
    FirstClaimant old;
    old.decide(ctx(1), 0), old.decide(ctx(2), 1);
    const int oldFirst = old.decide(ctx(1), 0), oldThird = old.decide(ctx(3), 0);
    old.forget(ctx(1));
    const int oldAfter = old.decide(ctx(3), 0);
    const bool orderDecides = oldFirst == 0 && oldThird < 0 && oldAfter < 0;
    std::printf(
        "ace fsr-focus gate eye control: the first-claimant rule hands the first-made context %d during the clash and "
        "keeps the newer one refused after the old one went (%d) -> %s\n",
        oldFirst, oldAfter, orderDecides ? "FAIL as it must" : "CHECK");
    check(orderDecides, "fsr eye control: the rule before let creation order decide");
}

// ---- the conversion: ACE's FSR values (the drive's log) made the core's ----
void conversion_checks() {
    // The drive under ACE's FSR: the core logged "told -0.0625,-0.2778 eye px, measured 0.0625,0.2778" with the flip
    // on, every sample the exact negation in both axes: ACE told FSR 0.1250,0.2778. As told (sign +1, x drawn half) it
    // is the measured one. Vectors in UV: scale = the render size.
    const float measured[2] = {0.0625f, 0.2778f};
    gf::CoreTold c;
    const bool ok = gf::to_core({0.125f, 0.2778f}, {1816.0f, 1458.0f}, 1.0f, 0.5f, c);
    const bool same = ok && close_to(c.jitter[0], measured[0]) && close_to(c.jitter[1], measured[1]) &&
                      c.motionScale[0] == 1816.0f && c.motionScale[1] == 1458.0f;
    gf::CoreTold bad;
    const bool refused =
        !gf::to_core({std::nanf(""), 0}, {1, 1}, 1, 0.5f, bad) && !gf::to_core({0.1f, 0.1f}, {0, 1458}, 1, 0.5f, bad);
    // A vector of 0.01 UV: the core's scale (aa_run's focus_aa_scale: the told one with the flag) x density (2 here).
    const float start[2] = {1, 1};
    float scale[2];
    mv::focus_aa_scale(true, c.motionScale, start, scale);
    const float focusPx = 0.01f * scale[0] * 2.0f;
    const bool pass = same && refused && close_to(focusPx, 36.32f);
    std::printf(
        "ace fsr-focus gate conversion: told FSR 0.1250,0.2778 -> %.4f,%.4f eye px (the core measured %.4f,%.4f); "
        "vectors x %.0f,%.0f (0.01 UV -> %.2f focus px at density 2); bad values refused=%d -> %s\n",
        c.jitter[0], c.jitter[1], measured[0], measured[1], c.motionScale[0], c.motionScale[1], focusPx,
        refused ? 1 : 0, pass ? "PASS" : "CHECK");
    check(pass, "fsr conversion: ACE's FSR jitter as told (x drawn half) equals the measured one; UV scale as told");
    // Control: the rule before (the start's scale, flag or not) ~1800x short; the flip (sign -1, the default before)
    // gives the drive's told -0.0625,-0.2778: the negation of what was measured, in both axes.
    float oldScale[2];
    mv::focus_aa_scale(false, c.motionScale, start, oldScale);
    const float before = 0.01f * oldScale[0] * 2.0f;
    gf::CoreTold flipped;
    gf::to_core({0.125f, 0.2778f}, {1816, 1458}, -1.0f, 0.5f, flipped);
    const bool wrong = std::fabs(before - focusPx) > 1.0f && close_to(flipped.jitter[0], -measured[0]) &&
                       close_to(flipped.jitter[1], -measured[1]);
    std::printf(
        "ace fsr-focus gate conversion control: the start's scale gives %.2f focus px; the flip gives %.4f,%.4f "
        "(measured %.4f,%.4f) -> %s\n",
        before, flipped.jitter[0], flipped.jitter[1], measured[0], measured[1], wrong ? "FAIL as it must" : "CHECK");
    check(wrong, "fsr conversion control: the old scale and the flipped sign both miss");
}

// ---- below Native AA, the hand decision, and the gate it feeds ----
void gate_checks() {
    const gf::Dimensions n{1816, 1458}, q{1210, 972}, none{0, 0};
    const bool nativeOk = !gf::below_native(true, n, n, n, none, n);
    const bool createBelow = gf::below_native(true, q, n, q, none, n);  // (the drive's: 1210x972 for 1816x1458)
    const bool dispatchBelow = gf::below_native(false, none, none, q, none, n);
    const bool unknownNot = !gf::below_native(false, none, none, none, none, none);
    using H = ace::FsrHand;
    const bool hands = ace::fsr_hand(false, 0, true) == H::kHanded && ace::fsr_hand(true, 0, true) == H::kBelow &&
                       ace::fsr_hand(false, -1, true) == H::kNoEye && ace::fsr_hand(false, 1, false) == H::kBadValues;
    // The gate (logic_views.h) fed by what's handed: both eyes run while native (opens after its settle), stop when
    // ACE's FSR goes below (closes within its fresh window).
    mv::UpscaleGate g;
    uint64_t ranMs[2] = {}, ranFrame[2] = {};
    const char* why = nullptr;
    bool openAt = false, closedAfter = false;
    uint64_t t = 1000, frame = 1;
    for (int i = 0; i < 300; ++i, t += 11, ++frame) {  // 3.3 s native
        for (int e = 0; e < 2; ++e)
            if (ace::fsr_hand(false, e, true) == H::kHanded) ranMs[e] = t, ranFrame[e] = frame;
        openAt = mv::upscale_gate(g, t, frame, ranMs, ranFrame, why);
    }
    for (int i = 0; i < 300; ++i, t += 11, ++frame) {  // below: nothing handed
        for (int e = 0; e < 2; ++e)
            if (ace::fsr_hand(true, e, true) == H::kHanded) ranMs[e] = t, ranFrame[e] = frame;
        closedAfter = !mv::upscale_gate(g, t, frame, ranMs, ranFrame, why);
    }
    const bool pass = nativeOk && createBelow && dispatchBelow && unknownNot && hands && openAt && closedAfter;
    std::printf(
        "ace fsr-focus gate below-native: native=%d create below=%d dispatch below=%d unknown=%d; hand decisions=%d; "
        "the gate open while native=%d, closed below=%d -> %s\n",
        nativeOk ? 0 : 1, createBelow ? 1 : 0, dispatchBelow ? 1 : 0, unknownNot ? 0 : 1, hands ? 1 : 0, openAt ? 1 : 0,
        closedAfter ? 1 : 0, pass ? "PASS" : "CHECK");
    check(pass, "fsr gate: opens with ACE's FSR at Native AA handed, closes when it goes below");
    // Control: the rule before (no handover: fsr_hand_before) on the same native dispatches never opens the gate.
    mv::UpscaleGate c;
    uint64_t cMs[2] = {}, cFrame[2] = {};
    bool cOpen = false;
    for (int i = 0; i < 300; ++i) {
        for (int e = 0; e < 2; ++e)
            if (ace::fsr_hand_before(false, false, e, true) == H::kHanded) cMs[e] = 1000 + 11 * i, cFrame[e] = 1 + i;
        cOpen = mv::upscale_gate(c, 1000 + 11 * i, 1 + i, cMs, cFrame, why) || cOpen;
    }
    std::printf(
        "ace fsr-focus gate below-native control: the rule before on the same native dispatches: gate "
        "opened=%d -> %s\n",
        cOpen ? 1 : 0, !cOpen ? "FAIL as it must" : "CHECK");
    check(!cOpen, "fsr gate control: without the handover the modes stay held");
}

// ---- DLSS -> FSR -> DLSS: the core's rule starts over at each change, never both on a view ----
struct View {
    bool ctx = false, modWorked = false, history = false;
    int fsrRuns = 0, modRuns = 0, both = 0, plain = 0, resets = 0;
};
// One frame of focus_aa's order for a view (as tests/multiview/focus_aa_logic.cpp's): the mod's upscaler asked first
// (strict), FSR where wanted. `restartRule` false: the rule before (no restart: modWorked stays).
void frame(View& v, bool modDoes, bool restartNow, bool restartRule) {
    if (restartNow && restartRule) {
        mv::FocusAaHistory h;
        h.have = v.history;
        mv::focus_aa_start_again(v.modWorked, h);
        v.history = h.have;
        ++v.resets;
    }
    const bool asked = true, upscaled = modDoes;
    if (upscaled) v.modWorked = true;
    if (mv::focus_fsr_let_go(true, upscaled, v.ctx)) v.ctx = false;
    const bool wanted = mv::focus_fsr_wanted(upscaled, asked, v.modWorked);
    if (wanted) v.ctx = true, ++v.fsrRuns;
    v.modRuns += upscaled ? 1 : 0;
    v.both += upscaled && wanted ? 1 : 0;
    v.plain += !upscaled && !wanted ? 1 : 0;
    v.history = upscaled || wanted;
}
void switch_checks() {
    // The game's upscaler each stretch, and the watch that tells the core (fsr_focus.h).
    const auto run = [](bool restartRule) {
        View v;
        ace::UpscalerWatch w;
        const ace::GameUpscaler order[] = {ace::GameUpscaler::kDlss, ace::GameUpscaler::kNone, ace::GameUpscaler::kFsr,
                                           ace::GameUpscaler::kDlss};
        for (ace::GameUpscaler u : order)
            for (int i = 0; i < 30; ++i) {
                const bool changed = ace::upscaler_changed(w, u);
                // (DLSS: our feature works from its 3rd frame; FSR: our DLSS declines, the core's FSR is wanted)
                frame(v, u == ace::GameUpscaler::kDlss && i >= 2, changed, restartRule);
            }
        return std::make_pair(v, w.changes);
    };
    const auto [now, changes] = run(true);
    const auto [old, oldChanges] = run(false);
    // DLSS 30 frames (2 by FSR while our feature is made, then 28 by the mod's), none 30 (no upscaler: plain), FSR 30
    // by FSR (the restart), DLSS 30 (the restart: 2 by FSR, then 28 by the mod's).
    const bool pass = changes == 2 && now.both == 0 && now.fsrRuns >= 30 && now.resets == 2 && now.modRuns == 56;
    std::printf(
        "ace fsr-focus gate switch: DLSS -> none -> FSR -> DLSS: changes told %llu, FSR runs %d, mod runs %d, both on "
        "a view %d, plain %d, restarts %d -> %s\n",
        static_cast<unsigned long long>(changes), now.fsrRuns, now.modRuns, now.both, now.plain, now.resets,
        pass ? "PASS" : "CHECK");
    check(pass, "fsr switch: the core told at each change between DLSS and FSR, FSR runs under FSR, never both");
    std::printf("ace fsr-focus gate switch control: the rule before (no restart): FSR runs %d, plain frames %d -> %s\n",
                old.fsrRuns, old.plain, old.fsrRuns < now.fsrRuns && old.plain >= 30 ? "FAIL as it must" : "CHECK");
    check(old.fsrRuns < now.fsrRuns && old.plain >= 30 && oldChanges == 2,
          "fsr switch control: without the restart FSR never runs after the mod's DLSS worked");
}

// ---- the NGX budget, the memory guard's bytes, the menu's state, the notice ----
void misc_checks() {
    const bool budget = ace::ngx_budget_needed(true, false) && !ace::ngx_budget_needed(true, true) &&
                        !ace::ngx_budget_needed(false, false);
    // The FSR context's bytes: AMD's answer when given; else about the measured 178 MB at 1866 x 1498.
    const uint64_t asked = mv::fsr_context_bytes(true, 150ull << 20, 1866, 1498);
    const uint64_t guess = mv::fsr_context_bytes(false, 0, 1866, 1498);
    const bool bytes = asked == (150ull << 20) && guess >= (170ull << 20) && guess <= (200ull << 20) &&
                       mv::fsr_context_bytes(true, 0, 1866, 1498) == guess;
    // The guard (vram_allows at 90%): two contexts of 181 MB at 9.3 of 12 GB fit; at 10.8 GB they don't (made past it).
    const bool fits = mv::vram_allows(9300ull << 20, 12288ull << 20, 2 * guess, 90);
    const bool past = !mv::vram_allows(10800ull << 20, 12288ull << 20, 2 * guess, 90);
    using F = ace::FsrFocus;
    using N = ace::NoDlss;
    const bool state =
        ace::fsr_focus_state(false, true, false) == F::kOff && ace::fsr_focus_state(true, false, true) == F::kOff &&
        ace::fsr_focus_state(true, true, false) == F::kNative && ace::fsr_focus_state(true, true, true) == F::kBelow;
    const bool words = ace::game_aa_of(false, false, N::kHeld, true, F::kNative) == SQVFR_GAME_AA_FSR_NATIVE &&
                       ace::game_aa_of(false, false, N::kHeld, true, F::kBelow) == SQVFR_GAME_AA_FSR_BELOW &&
                       ace::game_aa_of(false, false, N::kHeld, true) == SQVFR_GAME_AA_FSR &&
                       ace::game_aa_of(false, true, N::kDlss, true, F::kNative) == SQVFR_GAME_AA_DLSS &&
                       // (the handover's own state is evidence enough: the drive's menu said DLAA while the hold
                       // and ACE's FSR calls read waited; plain FSR still waits for the hold)
                       ace::game_aa_of(false, false, N::kWaiting, false, F::kNative) == SQVFR_GAME_AA_FSR_NATIVE &&
                       ace::game_aa_of(false, false, N::kNotDrawing, false, F::kBelow) == SQVFR_GAME_AA_FSR_BELOW &&
                       ace::game_aa_of(false, false, N::kWaiting, true, F::kOff) == SQVFR_GAME_AA_UNKNOWN &&
                       ace::game_aa_of(true, false, N::kHeld, true, F::kNative) == SQVFR_GAME_AA_MSAA;
    const std::wstring title = ace::kNoticeFsrTitle;
    const bool text = title.find(L"FSR") != std::wstring::npos && title.find(L"DLAA") == std::wstring::npos;
    // What the memory guard booked, given back once the context is really destroyed (kRetireFrames12 on).
    mv::FsrBookings books;
    const uint64_t booked = mv::fsr_booked(90, true, guess), offBooked = mv::fsr_booked(0, true, guess);
    books.add(100 + simqvfr::fsr::kRetireFrames12, booked);  // (let go at frame 100)
    const uint64_t early = books.take_due(100 + simqvfr::fsr::kRetireFrames12 - 1);
    const uint64_t onTime = books.take_due(100 + simqvfr::fsr::kRetireFrames12);
    const bool booking = booked == guess && offBooked == 0 && early == 0 && onTime == booked && books.count == 0;
    const bool pass = budget && bytes && fits && past && state && words && text && booking;
    std::printf(
        "ace fsr-focus gate misc: NGX budget skipped under FSR=%d; FSR bytes asked %llu MB, guessed %llu MB; guard "
        "fits=%d past=%d; menu state=%d words=%d; FSR words=%d; booking %llu MB (guard off %llu), given back at the "
        "destroy frame %llu MB, before it %llu -> %s\n",
        budget ? 1 : 0, static_cast<unsigned long long>(asked >> 20), static_cast<unsigned long long>(guess >> 20),
        fits ? 1 : 0, past ? 1 : 0, state ? 1 : 0, words ? 1 : 0, text ? 1 : 0,
        static_cast<unsigned long long>(booked >> 20), static_cast<unsigned long long>(offBooked),
        static_cast<unsigned long long>(onTime >> 20), static_cast<unsigned long long>(early), pass ? "PASS" : "CHECK");
    check(pass, "fsr misc: budget skipped, memory booked from AMD's answer and given back when really gone, words");
    // Control for the menu word: the rule before (the handover's state said only with ACE's FSR calls seen and the
    // no-DLSS hold met) on the drive's menu state (handover at Native AA, the hold still waiting, the calls not read):
    // not said, which the menu shows as DLAA; the rule now says FSR at Native AA.
    const auto oldWord = [](bool msaa, bool dlssSeen, N noDlss, bool calls, F fsr) {
        if (msaa) return SQVFR_GAME_AA_MSAA;
        if (dlssSeen) return SQVFR_GAME_AA_DLSS;
        if (calls && noDlss == N::kHeld)
            return fsr == F::kNative  ? SQVFR_GAME_AA_FSR_NATIVE
                   : fsr == F::kBelow ? SQVFR_GAME_AA_FSR_BELOW
                                      : SQVFR_GAME_AA_FSR;
        return SQVFR_GAME_AA_UNKNOWN;
    };
    const int oldSays = oldWord(false, false, N::kWaiting, false, F::kNative),
              nowSays = ace::game_aa_of(false, false, N::kWaiting, false, F::kNative);
    std::printf(
        "ace fsr-focus gate misc word control: the handover at Native AA, the hold waiting: the rule before says %d, "
        "the rule now %d -> %s\n",
        oldSays, nowSays,
        oldSays == SQVFR_GAME_AA_UNKNOWN && nowSays == SQVFR_GAME_AA_FSR_NATIVE ? "FAIL as it must" : "CHECK");
    check(oldSays == SQVFR_GAME_AA_UNKNOWN && nowSays == SQVFR_GAME_AA_FSR_NATIVE,
          "fsr misc word control: the rule before left the handover's word unsaid while the hold waited");
    // Control: the rules before on the same inputs: the budget reserved under FSR; the booking given back at the
    // release (8 frames before the context is gone); and the booking taken out with the guard off (never booked).
    const bool oldReserves = ace::ngx_budget_needed_before(true, true);
    // (the old aa_fsr_let_go: me.fsrBooked given back at the release frame; the old booking: set whatever the guard)
    const auto oldBooked = [](uint32_t, bool made, uint64_t b) { return made ? b : 0; };
    mv::FsrBookings oldBooks;
    oldBooks.add(100, oldBooked(90, true, guess));
    const uint64_t oldGivenAtRelease = oldBooks.take_due(100 + simqvfr::fsr::kRetireFrames12 - 1);
    const uint64_t oldTakenGuardOff = oldBooked(0, true, guess);
    const bool oldWrong = oldReserves && oldGivenAtRelease != early && oldTakenGuardOff != offBooked;
    std::printf(
        "ace fsr-focus gate misc control: the rules before: reserve under FSR=%d; given back at the release %llu MB "
        "(now %llu); taken out with the guard off %llu MB (now %llu) -> %s\n",
        oldReserves ? 1 : 0, static_cast<unsigned long long>(oldGivenAtRelease >> 20),
        static_cast<unsigned long long>(early >> 20), static_cast<unsigned long long>(oldTakenGuardOff >> 20),
        static_cast<unsigned long long>(offBooked >> 20), oldWrong ? "FAIL as it must" : "CHECK");
    check(oldWrong, "fsr misc control: the rules before reserved under FSR and booked out of step");
}

// ---- the below-Native-AA notice: a hold before it fires, cleared only by Native AA standing ----
void notice_checks() {
    // Menu-to-track cycles below Native AA: 3 s on track (below), 5 s in a menu (no dispatches), five times.
    struct Step {
        uint64_t ms;
        bool running, below;
    };
    std::vector<Step> flap;
    uint64_t t = 1000;
    for (int k = 0; k < 5; ++k) {
        for (int i = 0; i < 12; ++i, t += 250) flap.push_back({t, true, true});
        for (int i = 0; i < 20; ++i, t += 250) flap.push_back({t, false, false});
    }
    const auto run = [](const std::vector<Step>& steps, bool oldRule) {
        ace::FsrNoticeState s;
        bool oldBelow = false;
        int fires = 0, clears = 0;
        for (const Step& st : steps) {
            if (oldRule) {  // (the rule before, the DLAA notice's then: `below` from the last check alone)
                const bool below = st.running && st.below;
                fires += below && !oldBelow, clears += !below && oldBelow;
                oldBelow = below;
            } else {
                const ace::FsrNoticeEvent e = ace::fsr_notice_step(s, st.running, st.below, st.ms);
                fires += e == ace::FsrNoticeEvent::kFire, clears += e == ace::FsrNoticeEvent::kClear;
            }
        }
        return std::make_pair(fires, clears);
    };
    const auto [flapFires, flapClears] = run(flap, false);
    // Below 7 s: fires once; a menu: nothing; Native AA 1 s: not cleared; 2.5 s: cleared; below again 7 s: fires.
    std::vector<Step> steady;
    t = 1000;
    for (int i = 0; i < 28; ++i, t += 250) steady.push_back({t, true, true});
    for (int i = 0; i < 20; ++i, t += 250) steady.push_back({t, false, false});
    for (int i = 0; i < 4; ++i, t += 250) steady.push_back({t, true, false});
    for (int i = 0; i < 4; ++i, t += 250) steady.push_back({t, true, true});
    for (int i = 0; i < 12; ++i, t += 250) steady.push_back({t, true, false});
    for (int i = 0; i < 28; ++i, t += 250) steady.push_back({t, true, true});
    const auto [steadyFires, steadyClears] = run(steady, false);
    const bool pass = flapFires == 0 && flapClears == 0 && steadyFires == 2 && steadyClears == 1;
    std::printf(
        "ace fsr-focus gate notice: menu-to-track cycles (3 s below each) fire %d, clear %d; held below fires %d, "
        "Native AA standing clears %d -> %s\n",
        flapFires, flapClears, steadyFires, steadyClears, pass ? "PASS" : "CHECK");
    check(pass, "fsr notice: fires after its hold, a menu neither fires nor clears, Native AA standing clears");
    const auto [oldFires, oldClears] = run(flap, true);
    std::printf(
        "ace fsr-focus gate notice control: the rule before (the DLAA notice's then) on the same cycles: fires %d, "
        "clears %d -> %s\n",
        oldFires, oldClears, oldFires >= 5 ? "FAIL as it must" : "CHECK");
    check(oldFires >= 5, "fsr notice control: the rule before flaps with each menu-to-track cycle");
}

// ---- fsr_observe's glue: a dispatch as the core's inputs ----
void inputs_checks() {
    gf::DispatchSnap d;
    int c = 0, dp = 0, mvTex = 0, out = 0, list = 0;
    d.resources[0].pointer = &c, d.resources[1].pointer = &dp, d.resources[2].pointer = &mvTex;
    d.resources[6].pointer = &out;
    d.commandList = &list;
    d.render = {1816, 1458};
    d.frameTimeDelta = 11.1f, d.cameraNear = 0.1f, d.cameraFar = 5000, d.fov = 1.6f;
    gf::CoreTold told;
    gf::to_core({-0.25f, 0.3889f}, {1816, 1458}, 1, 0.5f, told);
    const SqvfrFocusAaInputs in = ace::fsr_focus_inputs(d, 1, told);
    const bool ok = in.size == sizeof(SqvfrFocusAaInputs) && in.list == &list && in.eye == 1 && in.colour == &c &&
                    in.depth == &dp && in.motion == &mvTex && in.gameOutput == &out &&
                    in.flags == (SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_DEPTH_INVERTED | SQVFR_FOCUS_AA_GAME_FSR) &&
                    close_to(in.jitter[0], -0.125f) && close_to(in.jitter[1], 0.3889f) && in.motionScale[0] == 1816 &&
                    in.motionScale[1] == 1458 && in.inputSize[0] == 1816 && in.inputSize[1] == 1458 &&
                    in.frameMs == 11.1f && in.fovY == 1.6f && !in.reactive && !in.exposure;
    std::printf("ace fsr-focus gate inputs: a dispatch as the core's focus_aa_after_upscaler inputs=%d -> %s\n",
                ok ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "fsr inputs: the dispatch's textures, the told values made the core's, the flag, its render size");
}

}  // namespace

// ---- frame generation on: the hand-over still runs (its eyes' inputs come with it) ----
void framegen_checks() {
    using H = ace::FsrHand;
    // Native AA, an eye told, values usable, frame generation on: handed (the core copies its eyes' inputs there).
    const bool handed = ace::fsr_hand(false, 0, true) == H::kHanded && ace::fsr_hand(false, 1, true) == H::kHanded;
    const bool belowStill = ace::fsr_hand(true, 0, true) == H::kBelow;  // (below Native AA: still nothing)
    const bool pass = handed && belowStill;
    std::printf("ace fsr-focus gate framegen-hand: framegen=1 native eye 0/1 handed=%d, below still stops=%d -> %s\n",
                handed ? 1 : 0, belowStill ? 1 : 0, pass ? "PASS" : "CHECK");
    check(pass, "fsr framegen: frame generation on doesn't stop ACE's FSR hand-over");
    // Control: the rule before (frame generation on: nothing handed) on the same dispatch refuses it.
    const bool before = ace::fsr_hand_before_framegen(false, true, 0, true) == H::kHanded;
    std::printf(
        "ace fsr-focus gate framegen-hand control: the rule before (kept as documentation), framegen=1: "
        "handed=%d -> %s\n",
        before ? 1 : 0, before ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
    check(!before, "fsr framegen control: the rule before refuses with frame generation on");
}

int SIM_QVFR_TEST_MAIN() {
    eye_checks();
    conversion_checks();
    gate_checks();
    switch_checks();
    misc_checks();
    notice_checks();
    inputs_checks();
    framegen_checks();
    return test_result();
}
