// Assetto Corsa's mod, stage W4's pure parts (src/games/ac/mod_w4_logic.h): the shaders' names and the role table
// (ac_w4_shaders), the chain's rule, the probe's affine maps, the replay check's rule, the split and the verdict.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "games/ac/mod_w4_logic.h"
#include "mod_api/mod_multi_view.hpp"
#include "test_util.h"

using namespace acmod;

int SIM_QVFR_TEST_MAIN() {
    // The service's name of a shader and back (sqvfr::multi_view_shader_name's text).
    uint64_t h = 0;
    check(w4_hash_of("3f4044ecdbbfb7c2", h), "a 16-digit name parses");
    char name[17];
    sqvfr::multi_view_shader_name(h, name);
    check(std::string(name) == "3f4044ecdbbfb7c2" && w4_name_of(h) == "3f4044ecdbbfb7c2",
          "the name round-trips through the service's own naming");
    check(!w4_hash_of("3f4044ecdbbfb7c", h) && !w4_hash_of("3f4044ecdbbfb7cz", h), "a wrong name is refused");

    // The game's table: five roles, each by its capture's hash.
    std::vector<W4Shader> t = w4_default_shaders();
    check(t.size() == 5, "the game's five passes");
    uint64_t tone = 0, resolve = 0;
    w4_hash_of("3f4044ecdbbfb7c2", tone);
    w4_hash_of("2852c53ef0bde843", resolve);
    check(w4_role_of(t, tone) == static_cast<int>(W4Role::Tone) && w4_role_of(t, resolve) == static_cast<int>(W4Role::Resolve) &&
              w4_role_of(t, 12345) == -1,
          "the roles by hash");
    // ac_w4_shaders: a role named replaces the game's for it (variants allowed); a bad entry leaves the table.
    std::string why;
    check(w4_parse_shaders("tone=0123456789abcdef, tone=fedcba9876543210", t, &why) && t.size() == 6 &&
              w4_role_of(t, tone) == -1 && w4_role_of(t, resolve) == static_cast<int>(W4Role::Resolve),
          "ac_w4_shaders: two tone variants replace the game's tone");
    const size_t before = t.size();
    check(!w4_parse_shaders("tone=xyz", t, &why) && t.size() == before && why.find("tone=xyz") != std::string::npos,
          "ac_w4_shaders: a bad entry refused, the table kept");
    check(!w4_parse_shaders("glare=0123456789abcdef", t, &why), "an unknown role refused");
    check(w4_parse_shaders("", t, &why) && t.size() == before, "empty: nothing changes");

    // The chain: required roles, order, links.
    W4ChainSeen c;
    for (int r = 0; r < kW4Roles; ++r) {
        c.seen[r] = c.linked[r] = true;
        c.order[r] = r * 10;
    }
    check(w4_chain_ok(c, W4Role::Final, &why), "the whole chain");
    W4ChainSeen d = c;
    d.seen[static_cast<int>(W4Role::Brightness)] = false;
    check(w4_chain_ok(d, W4Role::Final, &why), "the brightness pass is optional (a Custom Shaders Patch setting)");
    d = c;
    d.seen[static_cast<int>(W4Role::Resolve)] = false;
    check(!w4_chain_ok(d, W4Role::Tone, &why) && why == "no resolve pass seen", "no resolve: said");
    d = c;
    d.linked[static_cast<int>(W4Role::Input)] = false;
    check(!w4_chain_ok(d, W4Role::Tone, &why) && why.find("input pass doesn't read the output") != std::string::npos,
          "a broken link: said");
    d = c;
    d.order[static_cast<int>(W4Role::Tone)] = 5;
    check(!w4_chain_ok(d, W4Role::Tone, &why) && why.find("came before") != std::string::npos, "out of order: said");
    d = c;
    d.seen[static_cast<int>(W4Role::Final)] = false;
    check(w4_chain_ok(d, W4Role::Tone, &why) && !w4_chain_ok(d, W4Role::Final, &why), "the final only needed for the final");

    // The probe: an interpolant affine in the eye UV comes back exactly from its three texels.
    const auto f = [](float u, float v, float (&o)[2]) {
        o[0] = 0.3f + 2.0f * u - 0.5f * v;
        o[1] = -1.0f + 0.25f * u + 3.0f * v;
    };
    float p00[2], p10[2], p01[2], at[2], want[2];
    f(0.25f, 0.25f, p00);
    f(0.75f, 0.25f, p10);
    f(0.25f, 0.75f, p01);
    w4_probe_at(p00, p10, p01, 0.6f, 0.1f, at);
    f(0.6f, 0.1f, want);
    check(close_to(at[0], want[0], 1e-5) && close_to(at[1], want[1], 1e-5), "the probe's map reproduces the interpolant");
    w4_probe_at(p00, p10, p01, 2.0f, -1.0f, at);
    f(2.0f, -1.0f, want);
    check(close_to(at[0], want[0], 1e-4) && close_to(at[1], want[1], 1e-4), "... beyond the eye too (the big triangle)");

    // The replay check's rule.
    W3Measure m;
    m.cells = 500;
    m.mean = 0.1;
    m.p95 = 1.0;
    m.seamMeasured = true;
    m.rimDiff = 0.3;
    check(w4_check_pass(m, &why), "a replay within rounding PASSES");
    m.mean = 0.8;
    check(!w4_check_pass(m, &why) && why.find("mean") != std::string::npos, "a replay 0.8 steps off FAILS");
    m.mean = 0.1;
    m.seamMeasured = false;
    check(w4_check_pass(m, &why) && !w4_check_pass(m, &why, true) && why.find("rim not measured") != std::string::npos,
          "a chain with extra passes: the rim must be measured too");

    // The split names the largest part.
    W4Split s;
    s.judge = s.check = s.scene = true;
    s.judgeM.mean = 2.0;
    s.checkM.mean = 0.05;
    s.sceneM.mean = 1.5;
    check(w4_split_text(s).find("the largest part: the scene's density") != std::string::npos, "the split's reading");

    // The verdict.
    W4Tally v;
    v.views = 1200;
    v.replayed = 1199;
    v.check.pass = 4;
    v.judge.pass = 8;
    v.chain = "resolve a -> tone b";
    bool pass = false;
    std::string line = w4_verdict(v, pass);
    check(pass && line.find("-> PASS") != std::string::npos, "the verdict PASS");
    v.replayed = 1000;
    line = w4_verdict(v, pass);
    check(!pass && line.find("by W3's transfer (over 1%)") != std::string::npos, "too many fall-backs: CHECK");
    v.replayed = 1199;
    v.judge.fail = 1;
    line = w4_verdict(v, pass);
    check(!pass && line.find("W3 focus compares failed: 1") != std::string::npos, "a failed judge: CHECK");
    // 0.9.13: the run's refused chain (session-20261216-154009, frame 3508): resolve -> a new pass (6ef264be) -> CSP's
    // brightness (f89c0f83, not a known one) -> YEBIS's input copy (6835a665, known) -> the tone pass. W4 labels them
    // resolve, brightness, input (by structure), extra (the known input copy, its role taken), tone. Labelled from the
    // chain's end instead (the input the pass the tone pass reads), the first pass after the resolve is still the
    // brightness pass and the others replay alike: an input pass by structure in a chain with extra passes takes its own
    // layout as an extra pass does (mod_w4.cpp, w4_replay), and an extra pass's facts and the input role's give the same
    // vertex shader output (every TEXCOORD the focus picture's UV: no probe for either). The labels don't change what is
    // replayed, so they can't explain the refusal (W4's check under the upscaler, 0.9.13, does).
    {
        uint64_t yebisInput = 0;
        w4_hash_of("6835a665526c1107", yebisInput);
        const std::vector<W4Shader> table = w4_default_shaders();
        W4ChainSeen ch;
        int latest = -1;
        const auto run = [&](uint64_t hash, bool known, bool msRead, W4Target target, uint32_t facts) {
            W4DrawFacts d;
            d.psKnown = known;
            d.psHash = hash;
            d.facts = facts;
            d.targetEyeSize = d.targetSingle = d.fullScreen = true;
            d.target = target;
            d.sceneMsSlot = msRead ? 0 : -1;
            d.chainSlot = msRead ? -1 : 0;
            d.chainNode =
                latest == static_cast<int>(W4Role::Input) || latest == kW4Extra ? (ch.extras ? ch.extras - 1 : -1) : -1;
            const W4Match m = w4_match(ch, latest, d, table, true);
            if (m.role == kW4Extra) {
                ch.extraParent[ch.extras] = m.from;
                ch.extraHash[ch.extras] = hash;
                ch.extraLayout[ch.extras] = w4_extra_layout(facts);
                ch.extraOrder[ch.extras] = 10 + ch.extras;
                ch.extraLinked[ch.extras] = true;
                ++ch.extras;
                latest = kW4Extra;
            } else if (m.role >= 0) {
                ch.seen[m.role] = ch.linked[m.role] = true;
                ch.by[m.role] = m.by;
                ch.hash[m.role] = hash;
                latest = m.role;
            }
            return m.role;
        };
        const uint32_t ld = kW4FactExamined | kW4FactLoadMs | kW4FactPosition, sampled = kW4FactExamined;
        const int r0 = run(0x50accc1ad54af238ull, true, true, W4Target::Float, ld);
        const int r1 = run(0x6ef264be2c4ccf68ull, true, false, W4Target::Float, sampled);
        const int r2 = run(0xf89c0f839ed15d93ull, true, false, W4Target::Float, sampled);
        const int r3 = run(yebisInput, true, false, W4Target::Float, sampled);
        const int r4 = run(0xe7c964610466cf15ull, true, false, W4Target::Unorm8, sampled);
        check(r0 == static_cast<int>(W4Role::Resolve) && r1 == static_cast<int>(W4Role::Brightness) &&
                  r2 == static_cast<int>(W4Role::Input) && r3 == kW4Extra && r4 == static_cast<int>(W4Role::Tone),
              "the run's chain: resolve, brightness (the new pass), input (CSP's brightness by structure), extra "
              "(YEBIS's "
              "input copy, known, its role taken), tone");
        const W4RoleFacts asExtra = w4_extra_facts(w4_extra_layout(sampled)), asInput = w4_role_facts(W4Role::Input);
        check(asExtra.layout == asInput.layout && asExtra.texcoords == asInput.texcoords && !asExtra.probe &&
                  !asInput.probe,
              "YEBIS's input copy replayed as an extra pass or as the input pass: the same layout and TEXCOORDs (the "
              "labels from the chain's end change nothing replayed)");
    }
    W4Settings w = w4_settings(-1);
    check(w.on && !w4_settings(0).on && w4_settings(1, "x").shaders == "x", "ac_w4 on by default (0.9.0), 0 turns it off");

    // 0.9.14: a chain by structure isn't refused by one failed replay check (recon: ac/pure-exposure: the Pure HDR pass
    // appeared at frame 3697, its first check failed, W3's transfer the whole session after).
    {
        char what[256];
        W4Proof p;
        const uint64_t sig = 0x6ef264be12345678ull;
        check(p.wants(sig, 15) && p.state(sig) == W4ProofState::Unchecked, "a chain never checked: checked");
        W4ProofVerdict pv = p.add(sig, false, 3705);
        check(pv.kind == W4ProofVerdict::Failed && pv.failures == 1 && pv.next == 3705 + kW4RecheckFrames &&
                  p.state(sig) == W4ProofState::Failing,
              "its first check FAILS: failing (1 of 5), checked again 300 frames later");
        check(p.add(sig, false, 3705).kind == W4ProofVerdict::None && p.find(sig)->failures == 1,
              "the other eye's FAIL of the same frame: not another failure");
        check(!p.wants(sig, 3735) && !p.wants(sig, 4004) && p.wants(sig, 4005),
              "no check wanted during the wait, wanted from frame 4005");
        check(p.add(sig, false, 3855).kind == W4ProofVerdict::None &&
                  p.add(sig, true, 3855).kind == W4ProofVerdict::None && p.find(sig)->failures == 1 && p.rechecks == 0,
              "a check during the wait (a compare frame): not counted, either way");
        pv = p.add(sig, true, 4005);
        std::snprintf(what, sizeof(what), "its re-check PASSES: proven on re-check %u (re-checks %u), not wanted again",
                      pv.recheck, p.rechecks);
        check(pv.kind == W4ProofVerdict::Proven && pv.recheck == 1 && p.rechecks == 1 &&
                  p.state(sig) == W4ProofState::Proven && !p.wants(sig, 9000) &&
                  p.add(sig, false, 9000).kind == W4ProofVerdict::None,
              what);
        // Five failures: refused for the session.
        W4Proof q;
        uint64_t frameAt = 45;
        W4ProofVerdict last;
        for (uint32_t i = 0; i < kW4CheckTries; ++i, frameAt += kW4RecheckFrames) {
            check(q.wants(sig, frameAt), "a failing chain wanted once its wait is over");
            last = q.add(sig, false, frameAt);
        }
        std::snprintf(what, sizeof(what), "ac_w4 gate recheck: failures=%u rechecks=%u state=%s wanted_after=%s",
                      last.failures, q.rechecks, q.state(sig) == W4ProofState::Refused ? "refused" : "NOT refused",
                      q.wants(sig, frameAt + 10000) ? "yes" : "no");
        check(last.kind == W4ProofVerdict::Refused && last.failures == kW4CheckTries &&
                  q.rechecks == kW4CheckTries - 1 && q.state(sig) == W4ProofState::Refused &&
                  !q.wants(sig, frameAt + 10000) && q.count(W4ProofState::Refused) == 1,
              what);
        // The control: four failures are not five (the gate above can tell).
        W4Proof r;
        for (uint64_t k = 0; k + 1 < kW4CheckTries; ++k) r.add(sig, false, 45 + k * kW4RecheckFrames);
        check(r.state(sig) == W4ProofState::Failing && r.wants(sig, 45 + 4 * kW4RecheckFrames),
              "ac_w4 gate recheck control: after 4 failures state=failing, not refused -> FAIL as it must");
        // Both eyes on one frame: a FAIL and a PASS of the same check frame: proven by the first check.
        W4Proof both;
        both.add(sig, false, 75);
        pv = both.add(sig, true, 75);
        check(pv.kind == W4ProofVerdict::Proven && pv.recheck == 0 && both.rechecks == 0,
              "one eye FAILS and the other PASSES on the same frame: proven by its first check");
        // The tally says it.
        W4Tally tally;
        tally.views = 1200;
        tally.replayed = 1199;
        tally.check.pass = 4;
        tally.judge.pass = 8;
        tally.proven = 1;
        tally.failing = 1;
        tally.rechecks = 3;
        bool tallyPass = false;
        const std::string tallyLine = w4_verdict(tally, tallyPass);
        check(tallyLine.find("chains by structure proven 1, refused 0, failed and checked again 1, re-checks 3") !=
                  std::string::npos,
              ("the verdict counts the re-checks: " + tallyLine).c_str());
    }
    // 0.9.14: the layout by the game's vertex shader (recon: ac/pure-exposure). The Pure chain: every Custom Shaders
    // Patch and Pure pass drawn with vertex shader 07c29287 (SV_POSITION at o0, TEXCOORD0 at o1); CSP's brightness pass
    // f89c0f83, taken as the input pass with YEBIS's input copy as an extra, has no SV_Position fact.
    {
        char what[256];
        const uint64_t cspVs = 0x07c2928700000001ull, yebisVs = 0x1234567800000002ull;
        const uint32_t noPosition = kW4FactExamined;  // (examined, doesn't read SV_Position)
        bool byVs = false;
        const W4Layout input = w4_pass_layout(noPosition, cspVs, cspVs, cspVs, &byVs);
        bool extraByVs = true;
        const W4Layout extra = w4_pass_layout(noPosition, yebisVs, cspVs, cspVs, &extraByVs);
        std::snprintf(what, sizeof(what), "ac_w4 gate layout: input=%s (by its vertex shader %s) extra=%s (by %s)",
                      w4_layout_name(input), byVs ? "yes" : "no", w4_layout_name(extra),
                      extraByVs ? "its vertex shader" : "its pixel shader's facts");
        check(input == W4Layout::PosUv && byVs && extra == W4Layout::Tex && !extraByVs &&
                  w4_input_layout(W4By::Structure, 1, input) == W4Layout::PosUv,
              what);
        // The control: without the vertex shader (as 0.9.13) CSP's brightness pass took YEBIS's layout.
        const W4Layout old = w4_pass_layout(noPosition, 0, 0, 0, &byVs);
        std::snprintf(what, sizeof(what),
                      "ac_w4 gate layout control: no vertex shader known: input=%s -> FAIL as it must",
                      w4_layout_name(old));
        check(old == W4Layout::Tex && !byVs && w4_extra_layout(noPosition) == W4Layout::Tex, what);
        // A pass reading SV_Position keeps its facts' layout; the resolve's vertex shader alone is enough; a chain
        // without extra passes and an input by hash keep the role's layout (no change for the chains proven today).
        check(w4_pass_layout(kW4FactExamined | kW4FactPosition, yebisVs, cspVs, 0) == W4Layout::PosUv &&
                  w4_pass_layout(noPosition, cspVs, cspVs, 0) == W4Layout::PosUv &&
                  w4_pass_layout(noPosition, cspVs, 0, 0) == W4Layout::Tex &&
                  w4_input_layout(W4By::Structure, 0, W4Layout::PosUv) == W4Layout::Tex &&
                  w4_input_layout(W4By::Hash, 2, W4Layout::PosUv) == W4Layout::Tex,
              "the layout's other cases: facts, the resolve's vertex shader, no extras, a known input");
    }
    return test_result();
}
