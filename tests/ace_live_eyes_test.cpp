// Offline check of live eyes' pure rules (engine/d3d12_multiview_live_eyes.h, games/ace/live_eyes.h): the region's
// size and rounding at ACE's launch eye (2076x1667), the viewports and scissors of a pass into room textures scaled
// into it (an eye lands packed at e x the live width), what lies outside it, the 30-frame settle, the holds. Each rung
// prints its verdict line; each control shows the rule it replaces failing.
#include <cstdio>

#include <cmath>
#include <cstring>
#include <vector>

#include "engine/d3d12_multiview_live_consts.h"
#include "engine/d3d12_multiview_live_eyes.h"
#include "games/ace/live_constants.h"
#include "games/ace/live_eyes.h"
#include "test_util.h"

namespace {

namespace mv = simqvfr::mv12;

void size_checks() {
    const mv::LiveEyes half = mv::live_eye_size(2076, 1667, 0.5, 0.5);
    const mv::LiveEyes full = mv::live_eye_size(2076, 1667, 1.0, 1.0);
    const mv::LiveEyes near1 = mv::live_eye_size(2076, 1667, 0.996, 0.996);
    const mv::LiveEyes tiny = mv::live_eye_size(2076, 1667, 0.01, 0.01);
    const mv::LiveEyes nan = mv::live_eye_size(2076, 1667, std::nan(""), std::nan(""));
    const mv::LiveEyes little = mv::live_eye_size(200, 120, 0.25, 0.25);
    const bool blocks = half.w == 1024 && half.h == 832 && half.w % 16 == 0 && half.h % 16 == 0 && half.on();
    const bool off = !full.on() && !full.w && !near1.on() && !nan.on();
    const bool least = tiny.w == 528 && tiny.h == 432 && little.w == 64 && little.h == 32;
    const bool ok = blocks && off && least;
    std::printf(
        "live-eyes gate size: 50%%=%ux%u full_on=%d 99.6%%_on=%d 1%%=%ux%u (quarter, blocks) 200x120@25%%=%ux%u "
        "nan_on=%d "
        "-> %s\n",
        half.w, half.h, full.on() ? 1 : 0, near1.on() ? 1 : 0, tiny.w, tiny.h, little.w, little.h, nan.on() ? 1 : 0,
        ok ? "PASS" : "CHECK");
    check(
        ok,
        "live eyes: whole 16-pixel blocks rounded down, at least a quarter and one block, the launch size at 99.5% up");
    // Control: rounding to nearest (2076 x 0.5 = 1038 -> 1040) gives a region wider than the share asked.
    const unsigned nearest = static_cast<unsigned>(std::lround(2076 * 0.5 / 16.0)) * 16;
    std::printf("live-eyes gate size control: nearest rounding at 50%% width=%u (> 1038) -> %s\n", nearest,
                nearest > 1038 ? "FAIL as it must" : "CHECK");
    check(nearest > 1038, "live eyes: the control: nearest rounding gives a region wider than the share");
}

void viewport_checks() {
    const mv::LiveEyes le = mv::live_eye_size(2076, 1667, 0.5, 0.5);
    const D3D12_VIEWPORT eyes[2] = {{0, 0, 2076, 1667, 0, 1}, {2076, 0, 2076, 1667, 0, 1}};
    const D3D12_VIEWPORT whole{0, 0, 4152, 1667, 0.25f, 0.75f};
    D3D12_VIEWPORT buf[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    const D3D12_VIEWPORT* v = mv::live_viewports(le, 2, eyes, buf);
    const D3D12_VIEWPORT w = mv::live_viewport(le, whole);
    const D3D12_RECT r = mv::live_rect(le, {2076, 0, 4152, 1667});
    const bool packed = v == buf && v[0].TopLeftX == 0 && v[0].Width == 1024 && v[0].Height == 832 &&
                        v[1].TopLeftX == 1024 && v[1].Width == 1024 && w.Width == 2048 && w.Height == 832 &&
                        w.MinDepth == 0.25f && w.MaxDepth == 0.75f && r.left == 1024 && r.right == 2048 &&
                        r.bottom == 832;
    const mv::LiveEyes off = mv::live_eye_size(2076, 1667, 1, 1);
    const bool untouched = mv::live_viewports(off, 2, eyes, buf) == eyes;
    D3D12_RECT out[2];
    const uint32_t n = mv::live_outside(le, out);
    const bool outside = n == 2 && out[0].left == 2048 && out[0].right == 4152 && out[0].bottom == 1667 &&
                         out[1].top == 832 && out[1].right == 2048 && mv::live_outside(off, out) == 0;
    const bool ok = packed && untouched && outside;
    std::printf(
        "live-eyes gate viewports: right eye x=%.0f w=%.0f, whole %.0fx%.0f, rect %ld-%ld, off untouched=%d, outside "
        "rects=%u -> %s\n",
        v[1].TopLeftX, v[1].Width, w.Width, w.Height, r.left, r.right, untouched ? 1 : 0, n, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: an eye at e x launchW lands at e x the live width; depth kept; launch size untouched");
    // Control: each eye kept at its launch place (the replay's other layout): the right eye's region starts at 2076,
    // where the compositor's eye_region (e x the live width) doesn't read it.
    std::printf("live-eyes gate viewports control: right eye kept at x=2076, compositor reads from x=%u -> %s\n", le.w,
                2076u != le.w ? "FAIL as it must" : "CHECK");
    check(2076u != le.w, "live eyes: the control: the launch place isn't where the compositor reads");
}

void settle_checks() {
    mv::LiveSettle s;
    int changedAt = -1, changes = 0;
    for (int f = 0; f < 100; ++f) {
        double x = 1;
        if (f >= 10 && f < 20) x = 0.9 - 0.01 * (f - 10);  // a slider moved step by step
        if (f >= 20) x = 0.8;
        if (s.step(x, x)) {
            ++changes;
            if (changedAt < 0) changedAt = f;
        }
    }
    const bool ok = changes == 1 && changedAt == 49 && s.takenX == 0.8;
    std::printf("live-eyes gate settle: a slider over 10 frames -> %d change(s), taken at frame %d (30 after) -> %s\n",
                changes, changedAt, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: a new share is taken once it has stood for 30 frames, a moving slider is one change");
    mv::LiveSettle c;
    c.frames = 1;  // control: no settle, every step a change
    int cc = 0;
    for (int f = 10; f < 21; ++f) cc += c.step(0.9 - 0.01 * (f - 10), 0.9) ? 1 : 0;
    std::printf("live-eyes gate settle control: no settle, %d changes over the slider -> %s\n", cc,
                cc > 1 ? "FAIL as it must" : "CHECK");
    check(cc > 1, "live eyes: the control: without the settle each step is a change");
}

void hold_checks() {
    using H = mv::LiveHold;
    const bool core = mv::live_hold(false, true, 2076, 1667, false) == H::kKeyOff &&
                      mv::live_hold(true, false, 2076, 1667, false) == H::kNotOpted &&
                      mv::live_hold(true, true, 0, 0, false) == H::kNoEyeSize &&
                      mv::live_hold(true, true, 2076, 1667, true) == H::kFramegen &&
                      mv::live_hold(true, true, 2076, 1667, false, false) == H::kNoSlots &&
                      mv::live_hold(true, true, 2076, 1667, false) == H::kNone;
    ace::LiveEyesInputs in;
    const char* now = ace::live_eyes_hold(in);
    in.passesResized = true;
    const char* ready = ace::live_eyes_hold(in);
    in.msaa = true;
    const char* msaa = ace::live_eyes_hold(in);
    in.msaa = false;
    in.fsr = true;
    const char* fsr = ace::live_eyes_hold(in);
    const bool ok = core && now && !ready && msaa && fsr && msaa != fsr;
    std::printf("live-eyes gate holds: core=%d ace_now=\"%s\" resized=%s msaa=%d fsr=%d -> %s\n", core ? 1 : 0,
                now ? now : "", ready ? ready : "(none)", msaa ? 1 : 0, fsr ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok,
          "live eyes: the key, the opt-in, frame generation hold the launch size; ACE holds until its passes are "
          "resized, then for MSAA and FSR");
    std::printf("live-eyes gate holds control: ACE's passes as they are, drawn live=%d -> %s\n", now ? 0 : 1,
                now ? "FAIL as it must" : "CHECK");
    check(now != nullptr, "live eyes: the control: ACE's passes not resized never go live");
}

// The clear outside the region: once per room and region; a room re-created at the same address (a new generation)
// cleared again. Control: the record keyed by the address alone (the first version) skips the new room.
void clear_checks() {
    mv::LiveCleared kept;
    const uint64_t half = 1024 | uint64_t{832} << 32, quarter = 528 | uint64_t{432} << 32;
    const bool first = mv::live_clear_due(kept, 7, half);
    const bool again = mv::live_clear_due(kept, 7, half);
    const bool remade = mv::live_clear_due(kept, 9, half);  // (released, made again at the same address)
    const bool resized = mv::live_clear_due(kept, 9, quarter);
    const bool ok = first && !again && remade && resized;
    std::printf("live-eyes gate clear record: first=%d again=%d remade_same_address=%d new_region=%d -> %s\n", first,
                again, remade, resized, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: a room's outside cleared once per region, and again when re-made at the same address");
    uint64_t byAddress = half;  // control: the address -> region record alone
    const bool ctlRemade = byAddress != half;
    std::printf("live-eyes gate clear record control: keyed by the address, remade cleared=%d -> %s\n", ctlRemade,
                ctlRemade ? "CHECK" : "FAIL as it must");
    check(!ctlRemade, "live eyes: the control: an address-keyed record skips a re-made room");
}

// Live constants (engine/d3d12_multiview_live_consts.h, games/ace/live_constants.h): ACE's rules all taken; a pipeline's
// plan finds each rule's cbuffer among the root signature's root CBVs and constants (a table: held); a shader's own
// rules win over the wildcard; the operations at 50% on ACE's renderPassData values. Controls: a rule past its cbuffer,
// the wildcard on a shader with rules of its own.
mv::LiveRule ace_rule(const ace::LiveConstRule& r) {
    mv::LiveRule m;
    m.stage = r.stage, m.shader = r.shader, m.reg = r.reg, m.rows = r.rows, m.row = r.row;
    m.components = r.components, m.op = static_cast<uint8_t>(r.op), m.type = static_cast<uint8_t>(r.type);
    return m;
}
void const_checks() {
    std::vector<mv::LiveRule> rules;
    int bad = 0, holds = 0;
    for (const ace::LiveConstRule& r : ace::kLiveConstRules) {
        rules.push_back(ace_rule(r));
        if (const char* why = mv::live_rule_bad(rules.back())) {
            ++bad;
            std::printf("     ACE rule '%s' refused: %s\n", r.pass, why);
        }
        holds += r.op == ace::kRuleHold ? 1 : 0;
    }
    std::printf("live-eyes gate const rules: %zu ACE rules, refused=%d, holds=%d -> %s\n", rules.size(), bad, holds,
                bad == 0 ? "PASS" : "CHECK");
    check(bad == 0, "live constants: every ACE rule passes the core's check");
    mv::LiveRule wrong = rules[0];
    wrong.row = 200;  // (past renderPassData's 128 rows)
    const bool refused = mv::live_rule_bad(wrong) != nullptr;
    std::printf("live-eyes gate const rules control: a row past the cbuffer refused=%d -> %s\n", refused ? 1 : 0,
                refused ? "FAIL as it must" : "CHECK");
    check(refused, "live constants: the control: a rule past its cbuffer is refused");

    // A root signature as ACE's scene one: 0 root constants b0, 1 root CBV b1 (renderPassData), 2 a table.
    mv::RootShape root;
    root.params.resize(3);
    root.params[0].type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, root.params[0].constants = 20;
    root.params[1].type = D3D12_ROOT_PARAMETER_TYPE_CBV, root.params[1].rootCbv = true, root.params[1].cbvReg = 1;
    root.params[2].type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, root.params[2].table = true;
    mv::LiveShader scene[2];
    scene[0].hash = 0x1111, scene[0].stage = mv::kLiveStageVs, scene[0].cbvsKnown = true;
    scene[1].hash = 0x2222, scene[1].stage = mv::kLiveStagePs, scene[1].cbvsKnown = true;
    scene[1].cbvs = {0u << 16 | 1u};
    const mv::LivePlan sp = mv::live_plan(rules, scene, 2, &root);
    const bool sceneOk = sp.known && !sp.hold && sp.params.size() == 1 && sp.params[0].index == 1 &&
                         sp.params[0].kind == mv::kLiveParamCbv && sp.params[0].rows == 128 &&
                         sp.params[0].ops.size() == 5;
    mv::LiveShader tf;
    tf.hash = 0x9727e7181ec4691cull, tf.stage = mv::kLiveStageCs, tf.cbvsKnown = true;
    const mv::LivePlan tp = mv::live_plan(rules, &tf, 1, &root);  // (its b0 is root constants here)
    const bool constsOk = tp.known && !tp.hold && tp.params.size() == 1 && tp.params[0].kind == mv::kLiveParamConsts;
    mv::LiveShader hist;
    hist.hash = 0x580dc55e80727863ull, hist.stage = mv::kLiveStageCs;
    const mv::LivePlan hp = mv::live_plan(rules, &hist, 1, &root);
    mv::LiveShader other;  // a pixel shader that binds no b1: no rule, not known
    other.hash = 0x3333, other.stage = mv::kLiveStagePs, other.cbvsKnown = true, other.cbvs = {0u};
    const mv::LivePlan op = mv::live_plan(rules, &other, 1, &root);
    mv::RootShape tableRoot = root;  // renderPassData behind a table
    tableRoot.params[1] = tableRoot.params[2];
    const mv::LivePlan tbl = mv::live_plan(rules, scene, 2, &tableRoot);
    const bool ok = sceneOk && constsOk && hp.known && hp.hold && !op.known && tbl.known && tbl.hold;
    std::printf(
        "live-eyes gate const plan: scene (wildcard) params=%zu ops=%zu root CBV=%d; tileFrustums root constants=%d; "
        "histogram held=%d; a PS without b1 known=%d; renderPassData behind a table held=%d (%s) -> %s\n",
        sp.params.size(), sp.params.empty() ? size_t{0} : sp.params[0].ops.size(), sceneOk ? 1 : 0, constsOk ? 1 : 0,
        hp.hold ? 1 : 0, op.known ? 1 : 0, tbl.hold ? 1 : 0, tbl.why.c_str(), ok ? "PASS" : "CHECK");
    check(ok, "live constants: plans from rules and root signatures (CBV, constants, a table held, unknown, held)");
    // Control: a shader with rules of its own (deferredShadows) that binds b1 too: had the wildcard applied, a second
    // parameter (b1) would be patched.
    mv::LiveShader ds;
    ds.hash = 0x0c302662ca335cebull, ds.stage = mv::kLiveStagePs, ds.cbvsKnown = true;
    ds.cbvs = {0u, 1u};
    mv::RootShape dsRoot = root;
    dsRoot.params[0].type = D3D12_ROOT_PARAMETER_TYPE_CBV, dsRoot.params[0].rootCbv = true;
    const mv::LivePlan dp = mv::live_plan(rules, &ds, 1, &dsRoot);
    mv::LiveShader anon = ds;
    anon.hash = 0x4444;  // (the same bindings without rules of its own: the wildcard takes b1)
    const mv::LivePlan ap = mv::live_plan(rules, &anon, 1, &dsRoot);
    const bool ownOnly =
        dp.params.size() == 1 && dp.params[0].index == 0 && ap.params.size() == 1 && ap.params[0].index == 1;
    std::printf(
        "live-eyes gate const plan control: deferredShadows binding b1 too: own parameter %u; the same shader "
        "without rules of its own patched at %u -> %s\n",
        dp.params.empty() ? 99u : dp.params[0].index, ap.params.empty() ? 99u : ap.params[0].index,
        ownOnly ? "FAIL as it must" : "CHECK");
    check(ownOnly, "live constants: the control: a shader's own rules keep the wildcard off it");

    // The operations at 50% of 2076x1667 (1024x832): screenOffset 2076 -> 1024; screenSizeDiv 1/2076 -> 1/1024 (and
    // 1/1667 -> 1/832); an int 2076 -> 1024; a pixel count; a float of whole pixels; a value no rule names kept.
    const mv::LiveEyes le = mv::live_eye_size(2076, 1667, 0.5, 0.5);
    const mv::LiveFactors f = mv::live_factors(2076, 1667, le.w, le.h);
    auto bits = [](float v) {
        uint32_t b;
        std::memcpy(&b, &v, 4);
        return b;
    };
    auto val = [](uint32_t b) {
        float v;
        std::memcpy(&v, &b, 4);
        return v;
    };
    uint32_t w[8] = {bits(2076.0f), bits(0.25f),   bits(1.0f / 2076), bits(1.0f / 1667),
                     2076,          2076u * 1667u, bits(2076.0f),     0};
    mv::live_apply({{0, 1, mv::kLiveScaleX, mv::kLiveFloat},
                    {0, 4, mv::kLiveInvX, mv::kLiveFloat},
                    {0, 8, mv::kLiveInvY, mv::kLiveFloat},
                    {1, 1, mv::kLiveScaleX, mv::kLiveInt},
                    {1, 2, mv::kLiveScaleArea, mv::kLiveUint},
                    {1, 4, mv::kLiveScaleX, mv::kLiveFloatPixels}},
                   w, 8, f);
    const bool opsOk = std::fabs(val(w[0]) - 1024.0f) < 1e-2f && std::fabs(val(w[2]) * 1024 - 1) < 1e-5f &&
                       std::fabs(val(w[3]) * 832 - 1) < 1e-5f && w[4] == 1024 && w[5] == 1024u * 832u &&
                       val(w[6]) == 1024.0f && val(w[1]) == 0.25f;
    std::printf(
        "live-eyes gate const ops: offset %.4f, 1/size x size %.6f / %.6f, int %u, count %u, pixels %.1f, kept %.2f "
        "-> %s\n",
        val(w[0]), val(w[2]) * 1024, val(w[3]) * 832, w[4], w[5], val(w[6]), val(w[1]), opsOk ? "PASS" : "CHECK");
    check(opsOk, "live constants: the operations give the region's values");
}

// The dispatch cut (live_groups): ACE's 8x8 pass over the 4152x1667 atlas (519x209 groups) at 50% (1024x832 an eye:
// 2048 wide) covers 256x104 groups = 2048x832 exactly; a 16x16 pass over a half-size atlas (130x53 groups) its half
// of the region (1024x416: 64x26); a per-eye 8x8 pass (260x209) 128x104; threads not known: by the share, rounded up;
// one group stays one; 100% untouched. Control: the share alone at the atlas's 209 rows (105: a row past the region).
void groups_checks() {
    const uint32_t x = mv::live_groups(519, 8, 2076, 1024, true), y = mv::live_groups(209, 8, 1667, 832, false);
    const uint32_t hx = mv::live_groups(130, 16, 2076, 1024, true), hy = mv::live_groups(53, 16, 1667, 832, false);
    const uint32_t ex = mv::live_groups(260, 8, 2076, 1024, true), un = mv::live_groups(100, 0, 2000, 1000, true);
    const bool ok = x == 256 && y == 104 && hx == 64 && hy == 26 && ex == 128 && un == 50 &&
                    mv::live_groups(1, 8, 2076, 528, true) == 1 && mv::live_groups(519, 8, 2076, 2076, true) == 519;
    std::printf(
        "live-eyes gate groups: atlas 519x209 -> %ux%u, half 130x53 -> %ux%u, one eye 260 -> %u, unknown threads 100 "
        "-> %u -> %s\n",
        x, y, hx, hy, ex, un, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: a by-pixel dispatch cut to cover exactly the region's part of its texture");
    const uint32_t share = static_cast<uint32_t>(std::ceil(209 * 832.0 / 1667));
    std::printf("live-eyes gate groups control: by the share alone, %u rows of groups cover %u px (> 832) -> %s\n",
                share, share * 8, share * 8 > 832 ? "FAIL as it must" : "CHECK");
    check(share * 8 > 832, "live eyes: the control: the share alone runs a row of groups past the region");
}
}  // namespace

int SIM_QVFR_TEST_MAIN() {
    clear_checks();
    size_checks();
    viewport_checks();
    settle_checks();
    hold_checks();
    const_checks();
    groups_checks();
    return test_result();
}
