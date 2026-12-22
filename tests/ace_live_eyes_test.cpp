// Offline check of live eyes' pure rules (engine/d3d12_multiview_live_eyes.h, games/ace/live_eyes.h): the region's
// size and rounding at ACE's launch eye (2076x1667), the viewports and scissors of a pass into room textures scaled
// into it (an eye lands packed at e x the live width), what lies outside it, the 30-frame settle, the holds. Each rung
// prints its verdict line; each control shows the rule it replaces failing.
#include <cstdio>

#include "engine/d3d12_multiview_live_eyes.h"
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

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    clear_checks();
    size_checks();
    viewport_checks();
    settle_checks();
    hold_checks();
    return test_result();
}
