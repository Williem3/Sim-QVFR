// Offline check of ACE's own FSR handed to the core's focus AA ([experiment] ace_focus_fsr): the game-agnostic rules
// (probe/game_fsr_focus.h: a context's eye from its textures' names, the jitter and vector scale made the core's, below
// Native AA), ACE's (games/ace/fsr_focus.h: the hand decision, the upscaler change, the NGX budget skipped, the menu's
// state, the notice) and the core's (the gate below Native AA fed by the handed dispatches; the restart of the "no FSR
// once the mod's upscaler worked" rule; an FSR context's bytes for the memory guard). Real FSR can't run on WARP: these
// are the decisions around it. Each rung prints its verdict line, and its control (the rule before, or the wrong
// input) fails as it must.
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

#include "engine/d3d12_multiview_logic.h"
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
void eye_checks() {
    // ACE 0.10's per-view textures (the names its DLSS inputs carry, as the focus dlss lines log them).
    const std::string left[4] = {"dlss_color_view0", "dlss_depth_view0", "dlss_velocity_view0", "dlss_output_view0"};
    const std::string right[4] = {"dlss_color_view1", "dlss_depth_view1", "", "dlss_output_view1"};
    const std::string mixed[4] = {"dlss_color_view0", "dlss_depth_view1", "", ""};
    const std::string none[4] = {"scene_color", "", "velocity", "upscaled"};
    const gf::EyeEvidence l = gf::eye_from_names(left), r = gf::eye_from_names(right), m = gf::eye_from_names(mixed),
                          n = gf::eye_from_names(none);
    const bool names = l.eye == 0 && r.eye == 1 && m.eye < 0 && n.eye < 0 && gf::eye_of_name("a_view0_view1") < 0;
    // The book: two contexts, each its eye; the same textures again: no new read; a second context claiming eye 0
    // while the first serves it: can't tell; textures changed (a resize): read again.
    gf::EyeBook book;
    int reads = 0;
    const void* const texL[4] = {&left[0], &left[1], &left[2], &left[3]};
    const void* const texR[4] = {&right[0], &right[1], nullptr, &right[3]};
    const std::string* namesOf = left;
    const auto nameOf = [&](int i) { return ++reads, namesOf[i]; };
    bool fresh = false;
    int a = 0, b = 0;
    a = book.decide(reinterpret_cast<void*>(1), texL, nameOf, fresh)->eye;
    const bool firstFresh = fresh;
    namesOf = right;
    b = book.decide(reinterpret_cast<void*>(2), texR, nameOf, fresh)->eye;
    const int readsTwo = reads;
    namesOf = left;
    const int again = book.decide(reinterpret_cast<void*>(1), texL, nameOf, fresh)->eye;
    const bool againCached = !fresh && reads == readsTwo;
    const int clash = book.decide(reinterpret_cast<void*>(3), texL, nameOf, fresh)->eye;  // (claims eye 0 too)
    book.forget(reinterpret_cast<void*>(3));
    const void* const texL2[4] = {&left[1], &left[0], &left[2], &left[3]};  // (other textures: read again)
    book.decide(reinterpret_cast<void*>(1), texL2, nameOf, fresh);
    const bool reread = fresh && book.count == 2;
    const bool pass = names && a == 0 && b == 1 && firstFresh && again == 0 && againCached && clash < 0 && reread;
    std::printf(
        "ace fsr-focus gate eye: names left=%d right=%d mixed=%d none=%d; book %d,%d, cached=%d, a second claimant "
        "of eye 0=%d, re-read on new textures=%d -> %s\n",
        l.eye, r.eye, m.eye, n.eye, a, b, againCached ? 1 : 0, clash, reread ? 1 : 0, pass ? "PASS" : "CHECK");
    check(pass, "fsr eye: told from the textures' names, kept per context, a contradiction or no name can't tell");
    // Control: creation order (the first context made is the left eye) says eye 0 for a right-eye context made first.
    const int byOrder = 0, byNames = gf::eye_from_names(right).eye;
    std::printf("ace fsr-focus gate eye control: creation order says %d for the right eye's context -> %s\n", byOrder,
                byOrder != byNames ? "FAIL as it must" : "CHECK");
    check(byOrder != byNames, "fsr eye control: creation order isn't evidence");
}

// ---- the conversion: ACE's FSR values (the drive's log) made the core's ----
void conversion_checks() {
    // ACE tells FSR -0.2500,0.3889 where it tells NGX 0.2500,-0.3889 for the same phase; the core takes NGX's x 0.5 in
    // x (its measured 0.1875,0.0556 agreed with NGX's 0.3750,0.0556 x 0.5). Vectors in UV: scale = the render size.
    gf::CoreTold c;
    const bool ok = gf::to_core({-0.25f, 0.3889f}, {1816.0f, 1458.0f}, -1.0f, 0.5f, c);
    const float ngxAsCore[2] = {0.25f * 0.5f, -0.3889f};
    const bool same = ok && close_to(c.jitter[0], ngxAsCore[0]) && close_to(c.jitter[1], ngxAsCore[1]) &&
                      c.motionScale[0] == 1816.0f && c.motionScale[1] == 1458.0f;
    gf::CoreTold bad;
    const bool refused =
        !gf::to_core({std::nanf(""), 0}, {1, 1}, -1, 0.5f, bad) && !gf::to_core({0.1f, 0.1f}, {0, 1458}, -1, 0.5f, bad);
    // A vector of 0.01 UV over 1816 px: 18.16 render px, then x density in the core (2 here): 36.32 focus px.
    const float focusPx = 0.01f * c.motionScale[0] * 2.0f;
    const bool pass = same && refused && close_to(focusPx, 36.32f);
    std::printf(
        "ace fsr-focus gate conversion: told FSR -0.2500,0.3889 -> %.4f,%.4f eye px (NGX's as the core takes it "
        "%.4f,%.4f); vectors x %.0f,%.0f (0.01 UV -> %.2f focus px at density 2); bad values refused=%d -> %s\n",
        c.jitter[0], c.jitter[1], ngxAsCore[0], ngxAsCore[1], c.motionScale[0], c.motionScale[1], focusPx,
        refused ? 1 : 0, pass ? "PASS" : "CHECK");
    check(pass, "fsr conversion: ACE's FSR jitter negated (x drawn half), its UV vector scale as told");
    // Control: the start's scale (1,1) as the core read it before: a UV vector of 0.01 is 0.02 focus px, ~1800x short.
    const float before = 0.01f * 1.0f * 2.0f;
    gf::CoreTold asTold;
    gf::to_core({-0.25f, 0.3889f}, {1816, 1458}, 1.0f, 0.5f, asTold);
    const bool wrong = std::fabs(before - focusPx) > 1.0f && !close_to(asTold.jitter[1], ngxAsCore[1]);
    std::printf(
        "ace fsr-focus gate conversion control: the start's scale gives %.2f focus px; the sign kept gives y %.4f -> "
        "%s\n",
        before, asTold.jitter[1], wrong ? "FAIL as it must" : "CHECK");
    check(wrong, "fsr conversion control: the old scale and the unflipped sign both miss");
}

// ---- below Native AA, the hand decision, and the gate it feeds ----
void gate_checks() {
    const gf::Dimensions n{1816, 1458}, q{1210, 972}, none{0, 0};
    const bool nativeOk = !gf::below_native(true, n, n, n, none, n);
    const bool createBelow = gf::below_native(true, q, n, q, none, n);  // (the drive's: 1210x972 for 1816x1458)
    const bool dispatchBelow = gf::below_native(false, none, none, q, none, n);
    const bool unknownNot = !gf::below_native(false, none, none, none, none, none);
    using H = ace::FsrHand;
    const bool hands =
        ace::fsr_hand(false, false, 0, true) == H::kHanded && ace::fsr_hand(true, false, 0, true) == H::kBelow &&
        ace::fsr_hand(false, true, 1, true) == H::kFramegen && ace::fsr_hand(false, false, -1, true) == H::kNoEye &&
        ace::fsr_hand(false, false, 1, false) == H::kBadValues;
    // The gate (logic_views.h) fed by what's handed: both eyes run while native (opens after its settle), stop when
    // ACE's FSR goes below (closes within its fresh window).
    mv::UpscaleGate g;
    uint64_t ranMs[2] = {}, ranFrame[2] = {};
    const char* why = nullptr;
    bool openAt = false, closedAfter = false;
    uint64_t t = 1000, frame = 1;
    for (int i = 0; i < 300; ++i, t += 11, ++frame) {  // 3.3 s native
        for (int e = 0; e < 2; ++e)
            if (ace::fsr_hand(false, false, e, true) == H::kHanded) ranMs[e] = t, ranFrame[e] = frame;
        openAt = mv::upscale_gate(g, t, frame, ranMs, ranFrame, why);
    }
    for (int i = 0; i < 300; ++i, t += 11, ++frame) {  // below: nothing handed
        for (int e = 0; e < 2; ++e)
            if (ace::fsr_hand(true, false, e, true) == H::kHanded) ranMs[e] = t, ranFrame[e] = frame;
        closedAfter = !mv::upscale_gate(g, t, frame, ranMs, ranFrame, why);
    }
    const bool pass = nativeOk && createBelow && dispatchBelow && unknownNot && hands && openAt && closedAfter;
    std::printf(
        "ace fsr-focus gate below-native: native=%d create below=%d dispatch below=%d unknown=%d; hand decisions=%d; "
        "the gate open while native=%d, closed below=%d -> %s\n",
        nativeOk ? 0 : 1, createBelow ? 1 : 0, dispatchBelow ? 1 : 0, unknownNot ? 0 : 1, hands ? 1 : 0, openAt ? 1 : 0,
        closedAfter ? 1 : 0, pass ? "PASS" : "CHECK");
    check(pass, "fsr gate: opens with ACE's FSR at Native AA handed, closes when it goes below");
    // Control: the module-name rule (an FSR DLL loaded: "FSR runs") with nothing handed never opens the gate.
    mv::UpscaleGate c;
    uint64_t cMs[2] = {}, cFrame[2] = {};
    bool cOpen = false;
    for (int i = 0; i < 300; ++i) cOpen = mv::upscale_gate(c, 1000 + 11 * i, 1 + i, cMs, cFrame, why) || cOpen;
    std::printf("ace fsr-focus gate below-native control: FSR loaded but nothing handed: gate opened=%d -> %s\n",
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
                       ace::game_aa_of(false, false, N::kWaiting, true, F::kNative) == SQVFR_GAME_AA_UNKNOWN;
    // The notice (dlaa_notice.h's state machine, FSR words): fires once below, repeats a minute on, clears, again.
    ace::DlaaNoticeState s;
    using E = ace::DlaaNoticeEvent;
    const E e[6] = {ace::dlaa_notice_step(s, false, 1000),  ace::dlaa_notice_step(s, true, 2000),
                    ace::dlaa_notice_step(s, true, 3000),   ace::dlaa_notice_step(s, true, 62000),
                    ace::dlaa_notice_step(s, false, 63000), ace::dlaa_notice_step(s, true, 64000)};
    const bool notice = e[0] == E::kNone && e[1] == E::kFire && e[2] == E::kNone && e[3] == E::kRepeat &&
                        e[4] == E::kClear && e[5] == E::kFire && s.fired == 2;
    const std::wstring title = ace::kNoticeFsrTitle;
    const bool text = title.find(L"FSR") != std::wstring::npos && title.find(L"DLAA") == std::wstring::npos;
    const bool pass = budget && bytes && fits && past && state && words && notice && text;
    std::printf(
        "ace fsr-focus gate misc: NGX budget skipped under FSR=%d; FSR bytes asked %llu MB, guessed %llu MB; guard "
        "fits=%d past=%d; menu state=%d words=%d; notice fire/repeat/clear/fire=%d (fired %llu), FSR words=%d -> %s\n",
        budget ? 1 : 0, static_cast<unsigned long long>(asked >> 20), static_cast<unsigned long long>(guess >> 20),
        fits ? 1 : 0, past ? 1 : 0, state ? 1 : 0, words ? 1 : 0, notice ? 1 : 0,
        static_cast<unsigned long long>(s.fired), text ? 1 : 0, pass ? "PASS" : "CHECK");
    check(pass, "fsr misc: budget skipped, memory booked from AMD's answer, menu words, the notice fires once a time");
    // Control: the rule before reserved the NGX budget for every size and mode while our DLSS was on.
    const bool oldReserves = true;  // (focus_size_now / focus_mode_now: `sd.on` alone)
    std::printf("ace fsr-focus gate misc control: the rule before reserves under FSR=%d -> %s\n", oldReserves ? 1 : 0,
                oldReserves != ace::ngx_budget_needed(true, true) ? "FAIL as it must" : "CHECK");
    check(oldReserves != ace::ngx_budget_needed(true, true), "fsr misc control: the old rule reserved under FSR");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    eye_checks();
    conversion_checks();
    gate_checks();
    switch_checks();
    misc_checks();
    return test_result();
}
