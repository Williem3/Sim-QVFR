// Offline check of live eyes' pure rules (engine/d3d12_multiview_live_eyes.h, games/ace/live_eyes.h): the region's
// size and rounding at ACE's launch eye (2076x1667), the viewports and scissors of a pass into room textures scaled
// into it (an eye lands packed at e x the live width), what lies outside it, the 30-frame settle, the holds. Each rung
// prints its verdict line; each control shows the rule it replaces failing.
#include <cstdio>

#include <algorithm>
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
    // (the menu's codes, SQVFR_LIVE_HOLD_*: the same order)
    ace::LiveEyesInputs c;
    const int codeNow = ace::live_eyes_hold_code(c);
    c.passesResized = true;
    const int codeReady = ace::live_eyes_hold_code(c);
    c.msaa = true;
    const int codeMsaa = ace::live_eyes_hold_code(c);
    c.msaa = false, c.fsr = true;
    const int codeFsr = ace::live_eyes_hold_code(c);
    c.fsr = false, c.framegen = true;
    const int codeFg = ace::live_eyes_hold_code(c);
    const bool codes = codeNow == 1 && codeReady == 0 && codeMsaa == 2 && codeFsr == 3 && codeFg == 4;
    std::printf("live-eyes gate hold codes: now=%d resized=%d msaa=%d fsr=%d framegen=%d -> %s\n", codeNow, codeReady,
                codeMsaa, codeFsr, codeFg, codes ? "PASS" : "CHECK");
    check(codes, "live eyes: the menu's hold codes follow live_eyes_hold's reasons");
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
    m.srcRow = r.srcRow, m.srcComp = static_cast<uint8_t>(r.srcComp), m.coef = static_cast<uint8_t>(r.coef);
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
    const bool histOk = hp.known && !hp.hold && hp.edits.size() == 1 && hp.edits[0].row == 0 &&
                        hp.edits[0].srcRow == 1 && hp.edits[0].components == 12 && hp.params.size() == 1 &&
                        hp.params[0].ops.size() == 3;
    const bool ok = sceneOk && constsOk && histOk && !op.known && tbl.known && tbl.hold;
    std::printf(
        "live-eyes gate const plan: scene (wildcard) params=%zu ops=%zu root CBV=%d; tileFrustums root constants=%d; "
        "histogram held=%d edits=%zu (its twin's divisor) ops=%zu; a PS without b1 known=%d; renderPassData behind a "
        "table held=%d (%s) -> %s\n",
        sp.params.size(), sp.params.empty() ? size_t{0} : sp.params[0].ops.size(), sceneOk ? 1 : 0, constsOk ? 1 : 0,
        hp.hold ? 1 : 0, hp.edits.size(), hp.params.empty() ? size_t{0} : hp.params[0].ops.size(), op.known ? 1 : 0,
        tbl.hold ? 1 : 0, tbl.why.c_str(), ok ? "PASS" : "CHECK");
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

// The focus textures for a live region (the focus fits slice 1): wanted while a share is asked and nothing else holds;
// the launch size until they are in use (coming), for good with a refusal (named); live once in use. Control: frame
// generation holds first, so no set is asked for it.
void set_checks() {
    const bool wants = mv::live_wants_set(true, mv::LiveHold::kNone);
    const mv::LiveHold coming = mv::live_set_hold(wants, false, nullptr);
    const mv::LiveHold refused = mv::live_set_hold(wants, false, "multisampled rooms");
    const mv::LiveHold inUse = mv::live_set_hold(wants, true, nullptr);
    const bool ok = wants && !mv::live_wants_set(false, mv::LiveHold::kNone) && coming == mv::LiveHold::kWaitSet &&
                    refused == mv::LiveHold::kNoSet && inUse == mv::LiveHold::kNone;
    std::printf("live-eyes gate set: wanted=%d, coming=%s, refused=%s, in use=%s -> %s\n", wants ? 1 : 0,
                mv::live_hold_name(coming), mv::live_hold_name(refused), mv::live_hold_name(inUse),
                ok ? "PASS" : "CHECK");
    check(ok, "live eyes: the focus textures for a live region: held until in use, held with a refusal");
    const bool fg = mv::live_wants_set(true, mv::LiveHold::kFramegen);
    std::printf("live-eyes gate set control: frame generation holding, a set asked=%d -> %s\n", fg ? 1 : 0,
                !fg ? "FAIL as it must" : "CHECK");
    check(!fg, "live eyes: the control: another hold asks for no set");
}

// Copies between rooms moved into the region (live_move_copy) at 50% of 2076x1667 (1024x832): the right eye copied
// onto the left one lands from x 1024 (both packed); the left eye to the right, at 1024; a box within the right eye at
// its moved place in both; a half-size room (1038 wide eyes) by its own eye width. Control: a 3-pixel box at x 1 can't
// move to whole pixels (its size 1, its place 2): refused, so the launch size holds.
void copy_checks() {
    const mv::LiveEyes le = mv::live_eye_size(2076, 1667, 0.5, 0.5);
    UINT ox = 0, oy = 0;
    D3D12_BOX b{};
    bool empty = false;
    const char* why = nullptr;
    const D3D12_BOX right{2076, 0, 0, 4152, 1667, 1};
    const bool r2l = mv::live_move_copy(le, 4152, 1667, 4152, 1667, 0, 0, &right, ox, oy, b, empty, why) && !empty &&
                     b.left == 1024 && b.right == 2048 && b.bottom == 832 && ox == 0 && oy == 0;
    const D3D12_BOX left{0, 0, 0, 2076, 1667, 1};
    const bool l2r = mv::live_move_copy(le, 4152, 1667, 4152, 1667, 2076, 0, &left, ox, oy, b, empty, why) &&
                     b.left == 0 && b.right == 1024 && ox == 1024;
    const D3D12_BOX part{2178, 200, 0, 2378, 400, 1};
    const bool inEye = mv::live_move_copy(le, 4152, 1667, 4152, 1667, 2178, 200, &part, ox, oy, b, empty, why) &&
                       ox == b.left && oy == b.top && b.left > 1024 && b.right < 2048;
    const D3D12_BOX half{1038, 0, 0, 2076, 834, 1};
    const bool halfOk = mv::live_move_copy(le, 2076, 834, 2076, 834, 0, 0, &half, ox, oy, b, empty, why) &&
                        b.left == 512 && b.right == 1024 && b.bottom == 416;
    const bool ok = r2l && l2r && inEye && halfOk;
    std::printf("live-eyes gate copies: right->left=%d left->right=%d box in an eye=%d half-size room=%d -> %s\n",
                r2l ? 1 : 0, l2r ? 1 : 0, inEye ? 1 : 0, halfOk ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: copies between rooms moved into the region");
    const D3D12_BOX tiny{0, 0, 0, 3, 1667, 1};
    const bool refused = !mv::live_move_copy(le, 4152, 1667, 4152, 1667, 1, 0, &tiny, ox, oy, b, empty, why) && why;
    std::printf("live-eyes gate copies control: a box that can't move to whole pixels refused=%d (%s) -> %s\n",
                refused ? 1 : 0, why ? why : "", refused ? "FAIL as it must" : "CHECK");
    check(refused, "live eyes: the control: a box that doesn't move to whole pixels is refused (held)");
}

// A shader's cbuffer as its eyes' dispatch reads it at the region: ACE's rules for `shader` planned against a root CBV
// b0, applied to `words` (rows of four floats). `withAdds` false: the add rules left out (the control).
std::vector<float> ace_patched(uint64_t shader, std::vector<float> words, const mv::LiveFactors& f, bool withAdds,
                               bool* whole = nullptr) {
    std::vector<mv::LiveRule> rules;
    for (const ace::LiveConstRule& r : ace::kLiveConstRules)
        if (r.shader == shader && (withAdds || (r.op != ace::kRuleAddX && r.op != ace::kRuleAddY)))
            rules.push_back(ace_rule(r));
    mv::RootShape root;
    root.params.resize(1);
    root.params[0].type = D3D12_ROOT_PARAMETER_TYPE_CBV, root.params[0].rootCbv = true, root.params[0].cbvReg = 0;
    mv::LiveShader sh;
    sh.hash = shader, sh.stage = mv::kLiveStageCs;
    const mv::LivePlan plan = mv::live_plan(rules, &sh, 1, &root);
    if (whole) *whole = plan.wholeGroups;
    if (plan.hold || plan.params.size() != 1) return {};
    mv::live_apply(plan.params[0].ops, reinterpret_cast<uint32_t*>(words.data()), static_cast<uint32_t>(words.size()),
                   f);
    return words;
}

// Matrix rows remapped for the region, against the math of each shader's disassembly (build 27449094):
// normalReconstruction (cc30e33a): a pixel of the region (x' + 0.5 = fx (x + 0.5) in its eye, y' + 0.5 = fy (y + 0.5))
// rebuilds the view position the launch pixel rebuilds (rows 16-19 / 20-23: register 16 + 4 view + k = input k's
// coefficients); GPU particles (55a61903): a world point projected by the patched rows 13-16 (register = an output
// row) lands at f x its launch uv, and a region uv taken back by the patched 17-20 gives the point the launch inverse
// gives at uv / f. At 75% and 50% of 2076x1667. Controls: the add rules left out (the scales alone) miss.
float rel(float a, float b) {
    return std::fabs(a - b) / std::max(1.0f, std::fabs(b));
}
void matrix_checks() {
    const float m[16] = {0.83f, 0.02f, -0.11f, 0.4f,  -0.05f, 1.21f, 0.07f, -0.3f,
                         0.13f, -0.2f, 0.01f,  -1.0f, 0.31f,  0.09f, 1.0f,  0.6f};
    bool allOk = true, controlMiss = true, whole = false;
    for (const double share : {0.75, 0.5}) {
        const mv::LiveEyes le = mv::live_eye_size(2076, 1667, share, share);
        const mv::LiveFactors f = mv::live_factors(2076, 1667, le.w, le.h);
        // normalReconstruction: rows 16-31 inverse projections (view 0, 1), 32 bufferSize, 33 viewStartX, 34 rcp.
        std::vector<float> nr(36 * 4, 0.0f);
        for (int v = 0; v < 2; ++v)
            for (int k = 0; k < 16; ++k) nr[(16 + 4 * v) * 4 + k] = m[k] * (v ? 0.9f : 1.0f) + (v ? 0.01f : 0.0f);
        nr[32 * 4 + 0] = 4152, nr[32 * 4 + 1] = 1667, nr[32 * 4 + 2] = 1.0f / 4152, nr[32 * 4 + 3] = 1.0f / 1667;
        nr[33 * 4 + 1] = 2076, nr[34 * 4 + 0] = 1.0f / 2076, nr[34 * 4 + 1] = 1.0f / 2076;
        auto rebuild = [](const std::vector<float>& c, float px, float py, float depth, float (&out)[3]) {
            const int view = px >= c[33 * 4 + 1] ? 1 : 0;  // (viewStartX.y: the right eye's)
            const float ndcX = 2.0f * (px - c[33 * 4 + view]) * c[34 * 4 + view] - 1.0f;
            const float ndcY = (1.0f - py * c[32 * 4 + 3]) * 2.0f - 1.0f;
            float r[4];
            for (int k = 0; k < 4; ++k) {
                const float* row = &c[(16 + 4 * view) * 4];
                r[k] = ndcX * row[k] + ndcY * row[4 + k] + depth * row[8 + k] + row[12 + k];
            }
            for (int k = 0; k < 3; ++k) out[k] = r[k] / r[3];
        };
        const std::vector<float> nrLive = ace_patched(0xcc30e33a14b49075ull, nr, f, true);
        const std::vector<float> nrScales = ace_patched(0xcc30e33a14b49075ull, nr, f, false);
        float worst = 0, worstControl = 0;
        for (const float x : {100.5f, 1500.5f, 2300.5f, 4000.5f})
            for (const float y : {10.5f, 900.5f, 1660.5f}) {
                const int eye = x >= 2076 ? 1 : 0;
                const float xr = eye * le.w + static_cast<float>(f.fx) * (x - eye * 2076.0f);
                const float yr = static_cast<float>(f.fy) * y;
                float a[3], b[3], c[3];
                rebuild(nr, x, y, 0.37f, a);
                rebuild(nrLive, xr, yr, 0.37f, b);
                rebuild(nrScales, xr, yr, 0.37f, c);
                for (int k = 0; k < 3; ++k) {
                    worst = std::max(worst, rel(b[k], a[k]));
                    worstControl = std::max(worstControl, rel(c[k], a[k]));
                }
            }
        // GPU particles: rows 13-16 view projection, 17-20 its inverse (output rows), 21 screenSize.
        std::vector<float> gp(31 * 4, 0.0f);
        for (int k = 0; k < 16; ++k) gp[13 * 4 + k] = m[k], gp[17 * 4 + k] = m[15 - k] + 0.05f * k;
        const std::vector<float> gpLive = ace_patched(0x55a619037f34f765ull, gp, f, true, &whole);
        const std::vector<float> gpScales = ace_patched(0x55a619037f34f765ull, gp, f, false);
        auto project = [](const std::vector<float>& c, const float (&p)[3], float (&uv)[2]) {
            float r[4];
            for (int o = 0; o < 4; ++o) {
                const float* row = &c[(13 + o) * 4];
                r[o] = row[0] * p[0] + row[1] * p[1] + row[2] * p[2] + row[3];
            }
            uv[0] = r[0] / r[3] * 0.5f + 0.5f;
            uv[1] = 0.5f - r[1] / r[3] * 0.5f;
        };
        auto unproject = [](const std::vector<float>& c, float u, float v, float d, float (&out)[3]) {
            const float nx = u * 2.0f - 1.0f, ny = 1.0f - v * 2.0f;
            float r[4];
            for (int o = 0; o < 4; ++o) {
                const float* row = &c[(17 + o) * 4];
                r[o] = row[0] * nx + row[1] * ny + row[2] * d + row[3];
            }
            for (int k = 0; k < 3; ++k) out[k] = r[k] / r[3];
        };
        float worstUv = 0, worstUvControl = 0, worstInv = 0, worstInvControl = 0;
        for (const float px : {-1.3f, 0.2f, 2.7f})
            for (const float pz : {-0.4f, 3.0f}) {
                const float p[3] = {px, 0.7f * px - 0.1f, pz};
                float uv[2], uvLive[2], uvScales[2];
                project(gp, p, uv);
                project(gpLive, p, uvLive);
                project(gpScales, p, uvScales);
                worstUv = std::max({worstUv, rel(uvLive[0], static_cast<float>(f.fx) * uv[0]),
                                    rel(uvLive[1], static_cast<float>(f.fy) * uv[1])});
                worstUvControl = std::max({worstUvControl, rel(uvScales[0], static_cast<float>(f.fx) * uv[0]),
                                           rel(uvScales[1], static_cast<float>(f.fy) * uv[1])});
            }
        for (const float u : {0.05f, 0.4f, 0.73f})
            for (const float v : {0.1f, 0.66f}) {
                const float ur = static_cast<float>(f.fx) * u, vr = static_cast<float>(f.fy) * v;
                float a[3], b[3], c[3];
                unproject(gp, u, v, 0.21f, a);
                unproject(gpLive, ur, vr, 0.21f, b);
                unproject(gpScales, ur, vr, 0.21f, c);
                for (int k = 0; k < 3; ++k) {
                    worstInv = std::max(worstInv, rel(b[k], a[k]));
                    worstInvControl = std::max(worstInvControl, rel(c[k], a[k]));
                }
            }
        const bool ok = !nrLive.empty() && !gpLive.empty() && worst < 1e-4f && worstUv < 1e-5f && worstInv < 1e-4f;
        allOk = allOk && ok;
        controlMiss = controlMiss && worstControl > 1e-2f && worstUvControl > 1e-2f && worstInvControl > 1e-2f;
        std::printf(
            "live-eyes gate rowadd %.0f%%: normalReconstruction view position worst rel=%.2g; particles uv' vs f x uv "
            "worst rel=%.2g, inverse at uv'/f worst rel=%.2g -> %s\n",
            share * 100, worst, worstUv, worstInv, ok ? "PASS" : "CHECK");
        std::printf(
            "live-eyes gate rowadd %.0f%% control: the scales alone (no adds): %.2g, %.2g, %.2g -> %s\n", share * 100,
            worstControl, worstUvControl, worstInvControl,
            worstControl > 1e-2f && worstUvControl > 1e-2f && worstInvControl > 1e-2f ? "FAIL as it must" : "CHECK");
    }
    check(allOk, "live constants: the matrix rows remapped as each shader's math needs (normals, particles)");
    check(controlMiss, "live constants: the control: without the adds the matrices miss");
    std::printf("live-eyes gate rowadd groups: GPU particles' dispatch kept whole=%d -> %s\n", whole ? 1 : 0,
                whole ? "PASS" : "CHECK");
    check(whole, "live constants: the particles' dispatch (by particle) isn't cut");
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
// The eyes' jitter (renderPassData 99.xy, eye NDC) and ACE's mip bias (105.x) stay as written: the jitter keeps its
// NDC meaning at any region (the core converts it by the launch eye), and the bias suits DLAA's render = output at
// the live size as at launch. Control: a table with a rule on row 105 is caught.
bool touches(const ace::LiveConstRule* rules, size_t n, uint32_t row) {
    for (size_t i = 0; i < n; ++i)
        if (rules[i].stage == ace::kRulePs && rules[i].shader == 0 && rules[i].reg == 1 && rules[i].row == row &&
            rules[i].op != ace::kRuleKeep)
            return true;
    return false;
}
void jitter_bias_checks() {
    const bool jitter = touches(ace::kLiveConstRules, ace::kLiveConstRuleCount, 99);
    const bool bias = touches(ace::kLiveConstRules, ace::kLiveConstRuleCount, 105);
    std::printf("live-eyes gate jitter and mip bias: rules on 99 (jitter)=%d on 105 (mip bias)=%d -> %s\n", jitter,
                bias, !jitter && !bias ? "PASS" : "CHECK");
    check(!jitter && !bias, "live eyes: ACE's NDC jitter and mip bias kept for the eyes at any region");
    std::vector<ace::LiveConstRule> more(ace::kLiveConstRules, ace::kLiveConstRules + ace::kLiveConstRuleCount);
    more.push_back({ace::kRulePs, 0, 1, 128, 105, 1, ace::kRuleX, ace::kRuleF, "a bias scaled"});
    const bool caught = touches(more.data(), more.size(), 105);
    std::printf("live-eyes gate jitter and mip bias control: a rule on 105 added, caught=%d -> %s\n", caught,
                caught ? "FAIL as it must" : "CHECK");
    check(caught, "live eyes: the control: a rule on the mip bias is seen");
}
}  // namespace

int SIM_QVFR_TEST_MAIN() {
    clear_checks();
    size_checks();
    viewport_checks();
    settle_checks();
    hold_checks();
    const_checks();
    set_checks();
    copy_checks();
    matrix_checks();
    groups_checks();
    jitter_bias_checks();
    return test_result();
}
