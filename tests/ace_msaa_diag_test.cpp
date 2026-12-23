// Offline check of the four views' MSAA diagnostics and trial switches (engine/d3d12_multiview_msaa_diag.h,
// games/ace/live_msaa_trial.h): a resolve's kinds at ACE's launch eye, the bounded table of distinct resolves, slice-1
// mode's view of multisampled rooms with the trial off and on, the mod's holds with ace_live_msaa_trial off and on.
// Each rung prints its verdict line; each control shows the rule it replaces failing.
#include <cstdio>
#include <cstdint>

#include "engine/d3d12_multiview_live_eyes.h"
#include "engine/d3d12_multiview_msaa_diag.h"
#include "games/ace/live_eyes.h"
#include "games/ace/live_msaa_trial.h"
#include "test_util.h"

namespace {

namespace mv = simqvfr::mv12;

void kind_checks() {
    constexpr uint32_t w = 2076, h = 1667;
    const bool room = mv::resolve_kind(true, 4152, h, w, h) == mv::ResolveKind::kRoom &&
                      mv::resolve_kind(true, 64, 64, w, h) == mv::ResolveKind::kRoom;
    const bool eye = mv::resolve_kind(false, w, h, w, h) == mv::ResolveKind::kEyeSize;
    const bool atlas = mv::resolve_kind(false, 2 * w, h, w, h) == mv::ResolveKind::kAtlasSize;
    const bool other = mv::resolve_kind(false, 1024, 1024, w, h) == mv::ResolveKind::kOther &&
                       mv::resolve_kind(false, 2 * w, h + 1, w, h) == mv::ResolveKind::kOther &&
                       mv::resolve_kind(false, w, h, 0, 0) == mv::ResolveKind::kOther;
    const bool ok = room && eye && atlas && other;
    std::printf("ace msaa gate resolve kinds: room=%d eye=%d atlas=%d other=%d (no eye size: other) -> %s\n",
                room ? 1 : 0, eye ? 1 : 0, atlas ? 1 : 0, other ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "resolve census: a resolve's textures classed by room, eye size, atlas size, other");
    // Control: by width alone a 4152-wide texture of another height would be taken for the atlas.
    const bool widthOnly = 2ull * w == 4152;
    std::printf("ace msaa gate resolve kinds control: width alone calls 4152x1024 the atlas=%d -> %s\n",
                widthOnly ? 1 : 0, widthOnly ? "FAIL as it must" : "CHECK");
}

void table_checks() {
    mv::ResolveTable<3> t;
    mv::ResolveKey a{mv::ResolveKind::kRoom, mv::ResolveKind::kAtlasSize, 4152, 1667, 4, 10, false};
    mv::ResolveKey b = a;
    b.region = true;  // (the same resolve as a region: another kind of the table)
    mv::ResolveKey c = a;
    c.samples = 2;
    mv::ResolveKey d = a;
    d.dst = mv::ResolveKind::kRoom;
    mv::ResolveKey e = d;
    e.format = 2;
    const bool firsts = t.add(a) == mv::ResolveSeen::kNew && t.add(a) == mv::ResolveSeen::kSeen &&
                        t.add(b) == mv::ResolveSeen::kNew && t.add(c) == mv::ResolveSeen::kNew;
    const bool full = t.add(d) == mv::ResolveSeen::kFullFirst && t.add(e) == mv::ResolveSeen::kFull &&
                      t.add(d) == mv::ResolveSeen::kFull && t.n == 3;
    const bool kept = t.add(b) == mv::ResolveSeen::kSeen && t.add(c) == mv::ResolveSeen::kSeen;
    const bool ok = firsts && full && kept;
    std::printf("ace msaa gate resolve table: firsts=%d full said once=%d kept=%d size=%zu of 3 -> %s\n",
                firsts ? 1 : 0, full ? 1 : 0, kept ? 1 : 0, t.n, ok ? "PASS" : "CHECK");
    check(ok, "resolve census: each distinct resolve new once, the table bounded, 'table full' once");
    std::printf("ace msaa gate resolve table control: a fourth kind past 3 slots is not kept=%d -> %s\n",
                t.n == 3 ? 1 : 0, t.n == 3 ? "FAIL as it must" : "CHECK");
}

void slice1_checks() {
    // The slice-1 refusal with every other condition met: off, multisampled rooms refuse; on, nothing refuses.
    const char* off = mv::live_slice1_refused(true, true, true, mv::live_slice1_msaa_counts(true, false), false);
    const char* on = mv::live_slice1_refused(true, true, true, mv::live_slice1_msaa_counts(true, true), false);
    const char* single = mv::live_slice1_refused(true, true, true, mv::live_slice1_msaa_counts(false, false), false);
    // The trial lifts only the MSAA refusal: a doubled one-call route, the key off and a one-call draw still refuse.
    const char* doubled = mv::live_slice1_refused(true, true, false, mv::live_slice1_msaa_counts(true, true), false);
    const char* keyOff = mv::live_slice1_refused(false, true, true, mv::live_slice1_msaa_counts(true, true), false);
    const char* oneCall = mv::live_slice1_refused(true, true, true, mv::live_slice1_msaa_counts(true, true), true);
    const bool offOk = off && std::string(off) == "multisampled rooms" && !single;
    const bool onOk = !on && doubled && keyOff && oneCall;
    const bool ok = offOk && onOk;
    std::printf(
        "ace msaa gate slice1 trial: trial 0 refuses MSAA rooms=%d (single-sample refused=%d), trial 1 refuses=%d; "
        "trial 1 still refuses doubled=%d key off=%d one call=%d -> %s\n",
        off ? 1 : 0, single ? 1 : 0, on ? 1 : 0, doubled ? 1 : 0, keyOff ? 1 : 0, oneCall ? 1 : 0,
        ok ? "PASS" : "CHECK");
    check(ok, "slice-1 trial: off as before (MSAA rooms refuse), on only that refusal lifted");
    std::printf("ace msaa gate slice1 trial control: trial 0 with MSAA rooms lets slice 1 serve=%d -> %s\n",
                off ? 0 : 1, off ? "FAIL as it must" : "CHECK");
}

bool same(const ace::LiveEyesInputs& a, const ace::LiveEyesInputs& b) {
    return a.passesResized == b.passesResized && a.regionKnown == b.regionKnown && a.msaa == b.msaa && a.fsr == b.fsr &&
           a.dlssBelow == b.dlssBelow && a.dlssSeen == b.dlssSeen && a.mvUnknown == b.mvUnknown &&
           a.framegen == b.framegen;
}

void mod_trial_checks() {
    // Trial 0: every one of the 256 input combinations left as it is (the holds byte-for-byte as before).
    int changed = 0;
    for (uint32_t m = 0; m < 256; ++m) {
        ace::LiveEyesInputs in;
        in.passesResized = m & 1, in.regionKnown = m & 2, in.msaa = m & 4, in.fsr = m & 8, in.dlssBelow = m & 16,
        in.dlssSeen = m & 32, in.mvUnknown = m & 64, in.framegen = m & 128;
        const ace::LiveEyesInputs out = ace::live_msaa_trial(in, false);
        changed += same(in, out) && ace::live_eyes_hold(in) == ace::live_eyes_hold(out) ? 0 : 1;
    }
    // Trial 1, ACE's MSAA running, no DLSS seen (MSAA's own case): no hold; MSAA not running: as before.
    ace::LiveEyesInputs ms;
    ms.msaa = true, ms.dlssSeen = false;
    const char* before = ace::live_eyes_hold(ms);
    const char* trial = ace::live_eyes_hold(ace::live_msaa_trial(ms, true));
    ace::LiveEyesInputs noDlss;
    noDlss.dlssSeen = false;
    const bool untouched = same(ace::live_msaa_trial(noDlss, true), noDlss);  // (no MSAA: "no DLSS seen" still holds)
    ace::LiveEyesInputs msFg = ms;
    msFg.framegen = true;  // (the other holds still apply)
    const int fgCode = ace::live_eyes_hold_code(ace::live_msaa_trial(msFg, true));
    const bool ok = changed == 0 && before && !trial && untouched && fgCode == 4;
    std::printf(
        "ace msaa gate mod trial: trial 0 changed %d of 256 inputs; MSAA + no DLSS: held=%d, trial 1 held=%d; no MSAA "
        "untouched=%d; MSAA + frame generation under the trial: code %d -> %s\n",
        changed, before ? 1 : 0, trial ? 1 : 0, untouched ? 1 : 0, fgCode, ok ? "PASS" : "CHECK");
    check(ok, "mod trial: off leaves every input as it is; on lifts only the MSAA and no-DLSS-seen holds under MSAA");
    std::printf("ace msaa gate mod trial control: trial 0 under MSAA holds=%d -> %s\n", before ? 1 : 0,
                before ? "FAIL as it must" : "CHECK");
}

// The holds under ACE's MSAA as live_inputs_now decides them (aa_newest, live_msaa, live_fsr_of over game_aa_of): the
// mod's off switch keeps today's MSAA hold; on, MSAA's own holds are lifted; frame generation still holds; DLSS back is
// DLSS's own rules; an FSR DLL loaded never holds an MSAA session; a switch from MSAA to DLSS below DLAA within MSAA's
// 2 s window holds as DLSS below DLAA at once (the newer reading stands).
void mod_hold_table_checks() {
    ace::LiveEyesInputs ms;  // (ACE's MSAA running, no DLSS of its own, the core's FSR DLL loaded by its focus AA)
    ms.msaa = true, ms.dlssSeen = false;
    const int32_t msAa = ace::game_aa_of(ms.msaa, ms.dlssSeen, ace::NoDlss::kHeld, false);
    ms.fsr = ace::live_fsr_of(msAa, true);
    const int on = ace::live_eyes_hold_code(ace::live_msaa(ms, true));
    const int offSwitch = ace::live_eyes_hold_code(ace::live_msaa(ms, false));
    ace::LiveEyesInputs fg = ms;
    fg.framegen = true;
    const int framegen = ace::live_eyes_hold_code(ace::live_msaa(fg, true));
    ace::LiveEyesInputs dlss;  // (ACE back on DLSS at DLAA: MSAA's resolves no longer counted)
    dlss.dlssSeen = true;
    dlss.fsr = ace::live_fsr_of(ace::game_aa_of(false, true, ace::NoDlss::kDlss, false), true);
    const int dlssBack = ace::live_eyes_hold_code(ace::live_msaa(dlss, true));
    ace::LiveEyesInputs fsr;  // (no MSAA, no DLSS, the FSR DLL loaded: the FSR hold as before)
    fsr.dlssSeen = false;
    fsr.fsr = ace::live_fsr_of(ace::game_aa_of(false, false, ace::NoDlss::kHeld, false), true);
    const int fsrCode = ace::live_eyes_hold_code(ace::live_msaa(fsr, true));
    // The overlap: MSAA's last resolve at 1000 ms, DLSS (below DLAA) evaluating from 1500 ms, both in their windows.
    auto overlap = [](uint64_t msaaAt, uint64_t dlssAt, bool newest) {
        ace::LiveEyesInputs in;
        in.msaa = true, in.dlssSeen = true;
        if (newest) ace::aa_newest(in.msaa, msaaAt, in.dlssSeen, dlssAt);
        in.dlssBelow = in.dlssSeen;  // (its feature below its output)
        return in;
    };
    const ace::LiveEyesInputs toDlss = overlap(1000, 1500, true), toMsaa = overlap(1500, 1000, true);
    const int toDlssCode = ace::live_eyes_hold_code(ace::live_msaa(toDlss, true));
    const int toMsaaCode = ace::live_eyes_hold_code(ace::live_msaa(toMsaa, true));
    const bool said =
        ace::live_msaa_kept(ms, false) && !ace::live_msaa_kept(ms, true) && ace::live_msaa_kept(dlss, true);
    const bool ok = msAa == SQVFR_GAME_AA_MSAA && !ms.fsr && on == 0 && offSwitch == 2 && framegen == 4 &&
                    dlssBack == 0 && fsrCode == 3 && !toDlss.msaa && toDlssCode == 5 && !toMsaa.dlssSeen &&
                    toMsaaCode == 0 && said;
    std::printf(
        "ace msaa gate mod holds: MSAA session fsr=%d; on code %d, off switch %d, frame generation %d; DLSS back %d; "
        "FSR "
        "without MSAA %d; MSAA -> DLSS below DLAA inside the window %d, DLSS -> MSAA %d; reasons said=%d -> %s\n",
        ms.fsr ? 1 : 0, on, offSwitch, framegen, dlssBack, fsrCode, toDlssCode, toMsaaCode, said ? 1 : 0,
        ok ? "PASS" : "CHECK");
    check(ok, "mod holds under MSAA: the off switch keeps them, on lifts only MSAA's; a switch read at once");
    // Control: the rule before (both readings kept for their 2 s, the lift clearing DLSS-below and FSR too): the switch
    // to DLSS below DLAA inside MSAA's window holds nothing.
    ace::LiveEyesInputs before = overlap(1000, 1500, false);
    before.msaa = false, before.dlssSeen = true, before.dlssBelow = false, before.fsr = false;
    const int oldCode = ace::live_eyes_hold_code(before);
    std::printf(
        "ace msaa gate mod holds control: the rule before, MSAA -> DLSS below DLAA inside the window: code %d -> %s\n",
        oldCode, oldCode != 5 ? "FAIL as it must" : "CHECK");
    check(oldCode != 5, "mod holds control: the rule before misses the DLSS-below hold in the window");
}
}  // namespace

int SIM_QVFR_TEST_MAIN() {
    kind_checks();
    table_checks();
    slice1_checks();
    mod_trial_checks();
    mod_hold_table_checks();
    return test_result();
}
