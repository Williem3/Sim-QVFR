// The pure checks of DLSS per focus view, focus quality and the root signature append.
#include "multiview/dlss_root_logic.h"

namespace mv12test {

// ---- F1b stage 3 (DLSS per focus view): the pure parts ----

void dlss_logic_checks() {
    // The focus shift moves only the focus pass's clip remap, by 2 shift / size in NDC (y down in pixels, up in NDC).
    mv::Geometry g;
    g.eyeW = 2076;
    g.eyeH = 1667;
    g.box = 0.25;
    g.centre[1][0] = 0.1f;
    mv::focus_size(g, 2.75, 0);
    float a[mv::kRows * 4], b[mv::kRows * 4], e0[mv::kRows * 4], e1[mv::kRows * 4];
    mv::remap_rows(g, true, a);
    mv::Geometry s = g;
    s.shift[1][0] = 0.5f;
    s.shift[1][1] = -0.25f;
    mv::remap_rows(s, true, b);
    mv::per_eye_rows(s, 1, e1);
    mv::remap_rows(s, false, e0);
    const bool shifted = close_to(b[6] - a[6], 2 * 0.5 / g.focusW, 1e-7) &&
                         close_to(b[7] - a[7], 2 * 0.25 / g.focusH, 1e-7) && b[2] == a[2] && b[3] == a[3] &&
                         std::memcmp(a + 8, b + 8, 16 * sizeof(float)) == 0 && e1[2] == b[6] && e1[3] == b[7];
    float a0[mv::kRows * 4];
    mv::remap_rows(g, false, a0);
    check(
        shifted && std::memcmp(a0, e0, sizeof(a0)) == 0,
        "dlss: a focus shift moves the focus pass's clip remap only (its eye, its per-eye rows; pixel maps unchanged)");
    // The rects and density: focus view e at x = e x focusW; the density the remap scales jitter and vectors by.
    uint32_t rect[2][4];
    float density[2];
    mv::focus_rects(g, rect, density);
    check(rect[1][0] == g.focusW && rect[1][2] == g.focusW && rect[0][3] == g.focusH &&
              close_to(density[0], g.focusW / (2076 * 0.25), 1e-5) &&
              close_to(density[1], g.focusH / (1667 * 0.25), 1e-5),
          "dlss: the focus views' rects in slice 1 and their density");
    check(mv::copy_compatible(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT) &&
              mv::copy_compatible(DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT) &&
              !mv::copy_compatible(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT),
          "dlss: copy-compatible formats (one typeless family), others refused");
    // Our sequence: 8 phases of Halton(2, 3) within half a pixel.
    bool inHalf = true;
    for (uint64_t f = 0; f < 16; ++f) {
        float j[2];
        mv::own_jitter(f, j);
        inHalf = inHalf && j[0] >= -0.5f && j[0] < 0.5f && j[1] >= -0.5f && j[1] < 0.5f;
    }
    // ACE's jitter history: a period of 8 found and its next value predicted; a non-repeating history predicts none.
    mv::JitterHistory h, noise;
    for (int i = 0; i < 24; ++i) {
        float j[2];
        mv::own_jitter(static_cast<uint64_t>(i), j);
        h.add(j[0] * 0.9f, j[1] * 0.9f);
        noise.add(static_cast<float>(i) * 0.01f, 0);
    }
    float p[2] = {}, want[2], q[2];
    mv::own_jitter(24, want);
    const bool predicted = h.predict(p) && close_to(p[0], want[0] * 0.9f, 1e-6) &&
                           close_to(p[1], want[1] * 0.9f, 1e-6) && !noise.predict(q);
    check(inHalf && predicted, "dlss: our jitter stays within half a pixel; ACE's periodic jitter predicted");
    // What the focus pass draws and what the upscaler is told agree. The remap scales the eye's jittered geometry into
    // the focus view (same direction), so it moves by the shift plus the eye's jitter x density as drawn: drawn =
    // shift + d x 0.5 x eye = told, in mode 1 (with a prediction off by a bit) and mode 0 (no shift), with sign +1.
    const float own[2] = {0.25f, -0.125f}, pred[2] = {0.2f, -0.3f}, eye[2] = {0.23f, -0.31f}, d[2] = {2.5f, 2.2f},
                sign[2] = {1, 1}, flipped[2] = {-1, -1};
    float shift[2], shiftFlipped[2], told1[2], told0[2];
    mv::focus_shift(own, pred, 0.5f, d, sign, shift);
    mv::focus_shift(own, pred, 0.5f, d, flipped, shiftFlipped);
    mv::focus_told_jitter(1, eye, own, pred, 0.5f, d, told1);
    mv::focus_told_jitter(0, eye, own, pred, 0.5f, d, told0);
    const float drawn1[2] = {shift[0] + d[0] * 0.5f * eye[0], shift[1] + d[1] * eye[1]};
    const float drawn0[2] = {d[0] * 0.5f * eye[0], d[1] * eye[1]};
    const float drawnFlipped[2] = {shiftFlipped[0] + d[0] * 0.5f * eye[0], shiftFlipped[1] + d[1] * eye[1]};
    const bool agree = close_to(drawn1[0], told1[0], 1e-6) && close_to(drawn1[1], told1[1], 1e-6) &&
                       close_to(drawn0[0], told0[0], 1e-6) && close_to(drawn0[1], told0[1], 1e-6) &&
                       std::fabs(told1[0] - own[0]) < 0.1f;
    // Controls: the old signs (-1, -1) shift the other way, and a told jitter that ignores the density (the eye's as
    // it is): both disagree with what the focus pass drew.
    const float flippedOff = std::max(std::fabs(drawnFlipped[0] - told1[0]), std::fabs(drawnFlipped[1] - told1[1]));
    const float naive = eye[1];
    std::printf(
        "d3d12 multiview gate F1b dlss jitter: sign=%+.0f,%+.0f shift=%.4f,%.4f told1=%.4f,%.4f told0=%.4f,%.4f "
        "agree=%d -> %s\n",
        sign[0], sign[1], shift[0], shift[1], told1[0], told1[1], told0[0], told0[1], agree ? 1 : 0,
        agree ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf("d3d12 multiview gate F1b dlss jitter control: the signs flipped (-1,-1), off by %.4f px -> %s\n",
                flippedOff, flippedOff > 1e-3 ? "FAIL as it must" : "CHECK (the control passed)");
    std::printf("d3d12 multiview gate F1b dlss jitter control: the eye's jitter told unscaled, off by %.4f px -> %s\n",
                std::fabs(drawn0[1] - naive),
                std::fabs(drawn0[1] - naive) > 1e-3 ? "FAIL as it must" : "CHECK (the control passed)");
    check(flippedOff > 1e-3, "dlss: the old signs (-1, -1) would draw against the told jitter");
    check(agree, "dlss: the focus pass's drawn jitter and the told one agree in both modes");
    // Retired textures and features (a live resize): handed back only once the count passed their due.
    mv::RetireQueue<int> rq;
    rq.retire(1, 64);
    rq.retire(2, 70);
    const bool early = rq.due(63).empty();
    const std::vector<int> at64 = rq.due(64), later = rq.due(200);
    check(early && at64.size() == 1 && at64[0] == 1 && later.size() == 1 && later[0] == 2 && rq.held.empty(),
          "dlss: a replaced texture or feature is released only once its evaluations have passed");
}

// ---- the root signature append ----

std::vector<uint8_t> serialize(const D3D12_ROOT_SIGNATURE_DESC& d) {
    ComPtr<ID3DBlob> blob, errors;
    if (FAILED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))) return {};
    const auto* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
    return std::vector<uint8_t>(p, p + blob->GetBufferSize());
}

// Focus quality's pure parts in the core: the gate's hysteresis (settle, drop, backoff 1/4/16/60 s, a clean minute
// resets it, the caps), a trigger that flaps every 2 s for 2 minutes against the cap on DLSS feature creations (each
// change of the drawn size makes both eyes' features again), the per-second line's silent case, and the DLSS mode by
// both sizes (tiny ones: none). Each with its control.
struct GateRun {
    mv::UpscaleGate g;
    mv::UpscaleGateRules rules;
    uint64_t ranMs[2] = {}, ranFrame[2] = {}, frame = 0;
    uint32_t changes = 0;  // drawn size changes: on or off
    // Frames every 10 ms from `from` to `to` (inclusive), both eyes running while `running(t)`.
    template <typename Running>
    void run(uint64_t from, uint64_t to, Running running) {
        for (uint64_t t = from; t <= to; t += 10) {
            ++frame;
            if (running(t))
                for (int e = 0; e < 2; ++e) ranMs[e] = t, ranFrame[e] = frame;
            const char* why = nullptr;
            const bool was = g.on;
            mv::upscale_gate(g, t, frame, ranMs, ranFrame, why, rules);
            if (g.on != was) ++changes;
        }
    }
};
void focus_quality_logic_checks() {
    using H = mv::UpGateHold;
    {  // The hysteresis table: (time ms, expected below DLAA, expected hold) after running up to that time.
        GateRun r;
        struct Row {
            uint64_t t;
            bool on;
            H hold;
            const char* what;
        };
        // Both eyes run from 0; lost 1500-2700, 3800-5000, 70000-71200; else run. (100 ms ticks of 10 ms frames)
        const auto running = [](uint64_t t) {
            return !(t >= 1500 && t < 2700) && !(t >= 3800 && t < 5000) && !(t >= 70000 && t < 71200);
        };
        const Row rows[] = {{500, false, H::kSettling, "settling"},
                            {1010, true, H::kNone, "below 1 s after the first run (10)"},
                            {2400, true, H::kNone, "eye out 0.9 s: still below"},
                            {2600, false, H::kNoFocusAa, "out over 1 s: DLAA (drop 1 at 2500)"},
                            {3600, false, H::kSettling, "back 0.9 s: settling"},
                            {3700, true, H::kNone, "back 1 s, 1.1 s since the drop: below"},
                            {5500, false, H::kSettling, "drop 2, back: settling"},
                            {6200, false, H::kBackoff, "settled, 4 s backoff from the drop at 4800"},
                            {8780, false, H::kBackoff, "still backing off"},
                            {8800, true, H::kNone, "backoff over: below"},
                            {71100, false, H::kNoFocusAa, "a clean minute later, dropped again"},
                            {72200, true, H::kNone, "the backoff reset: 1 s again"}};
        uint64_t at = 10;  // (a run time of 0 reads as never)
        int wrong = 0;
        std::string table;
        for (const Row& row : rows) {
            r.run(at, row.t, running);
            at = row.t + 10;
            const bool ok = r.g.on == row.on && r.g.hold == row.hold;
            wrong += ok ? 0 : 1;
            table += std::string(ok ? "" : " WRONG:") + " " + std::to_string(row.t) + (r.g.on ? " below" : " DLAA");
        }
        std::printf("d3d12 multiview gate focus quality hysteresis: %zu rows,%s; downs %u drops %u -> %s\n",
                    std::size(rows), table.c_str(), r.g.downs, r.g.drops, wrong == 0 ? "PASS" : "CHECK");
        // Control: the old rule (1 s after the drop, no backoff): below DLAA at 6200 already.
        GateRun c;
        for (uint64_t& b : c.rules.backoffMs) b = 1000;
        c.run(10, 6200, running);
        std::printf("d3d12 multiview gate focus quality hysteresis control: no backoff, at 6200 %s -> %s\n",
                    c.g.on ? "below" : "DLAA", c.g.on ? "FAIL as it must" : "CHECK (backed off without it)");
        check(wrong == 0 && c.g.on,
              "focus quality's gate: settle, drop, backoff 1/4/16/60 s, a clean minute resets it");
    }
    {  // A trigger lost and back every 2 s for 2 minutes: drawn size changes x 2 eyes = DLSS features made.
        const auto flapping = [](uint64_t t) { return (t / 2000) % 2 == 0; };
        GateRun r;
        r.run(10, 120000, flapping);
        const mv::UpscaleGateRules rules;
        const uint32_t made = 2 * r.changes, cap = 2 * 2 * rules.perMinute * 2;  // (2 eyes, down and up, 2 minutes)
        // (control: no backoff, no caps)
        GateRun c;
        for (uint64_t& b : c.rules.backoffMs) b = 0;
        c.rules.perMinute = c.rules.perSession = 0;
        c.run(10, 120000, flapping);
        const uint32_t madeCtl = 2 * c.changes;
        const char* lastWhy = nullptr;
        mv::upscale_gate(r.g, 120010, r.frame + 1, r.ranMs, r.ranFrame, lastWhy, r.rules);
        std::printf(
            "d3d12 multiview gate focus quality flapping: a trigger lost and back every 2 s for 2 min: %u size "
            "changes, %u DLSS features made (cap %u: %u a minute each way, both eyes), %u steps below DLAA, hold %d "
            "-> %s\n",
            r.changes, made, cap, rules.perMinute, r.g.downs, static_cast<int>(r.g.hold),
            made <= cap && r.g.downs >= 1 ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate focus quality flapping control: no backoff, no caps: %u features made -> %s\n",
            madeCtl, madeCtl > cap ? "FAIL as it must" : "CHECK (under the cap without the rules)");
        // The session cap: a long flap with backoffs short, the minute cap off: no more than perSession steps down.
        GateRun s;
        for (uint64_t& b : s.rules.backoffMs) b = 1000;
        s.rules.perMinute = 0;
        s.run(10, 600000, flapping);
        std::printf(
            "d3d12 multiview gate focus quality session cap: 10 min of flapping, backoff 1 s, no minute cap: %u steps "
            "below DLAA (cap %u), hold %d -> %s\n",
            s.g.downs, s.rules.perSession, static_cast<int>(s.g.hold),
            s.g.downs == s.rules.perSession ? "PASS" : "CHECK");
        check(made <= cap && r.g.downs >= 1 && madeCtl > cap && s.g.downs == s.rules.perSession,
              "focus quality's gate: a flapping trigger stays under the cap on DLSS feature creations; the session "
              "cap holds; without the rules it doesn't");
    }
    {  // A pause (the game draws no focus views 10 s, focus AA with it) neither drops nor backs off; control: the old
        // rule (every frame counted as drawn) drops and backs off.
        const auto pauseRun = [](bool idleRule, mv::UpscaleGate& g, uint64_t& onAt) {
            uint64_t ranMs[2] = {}, ranFrame[2] = {}, frame = 0;
            onAt = 0;
            for (uint64_t t = 10; t <= 20000; t += 10) {
                ++frame;
                const bool drawing = t < 5000 || t >= 15000;
                if (t < 5000 || t >= 15050)  // (focus AA back 5 frames after the game draws again)
                    for (int e = 0; e < 2; ++e) ranMs[e] = t, ranFrame[e] = frame;
                const char* why = nullptr;
                mv::upscale_gate(g, t, frame, ranMs, ranFrame, why, {}, true, drawing || !idleRule);
                if (t == 15500 && g.on) onAt = t;
            }
        };
        mv::UpscaleGate g, c;
        uint64_t onAt = 0, onAtCtl = 0;
        pauseRun(true, g, onAt);
        pauseRun(false, c, onAtCtl);
        const bool ok = g.drops == 0 && g.downs == 1 && g.on && onAt == 15500;
        std::printf(
            "d3d12 multiview gate focus quality pause: 10 s without focus views: drops %u, steps below %u, below at "
            "15.5 s=%d, below at the end=%d -> %s\n",
            g.drops, g.downs, onAt ? 1 : 0, g.on ? 1 : 0, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate focus quality pause control: every frame counted as drawn: drops %u, steps below %u, "
            "below at 15.5 s=%d -> %s\n",
            c.drops, c.downs, onAtCtl ? 1 : 0, c.drops > 0 ? "FAIL as it must" : "CHECK (no drop without the rule)");
        check(ok && c.drops > 0, "focus quality's gate: a pause in the game's drawing is no drop and no backoff");
    }
    {  // DLAA asked 3 s while focus AA stops, then a lower mode again: the gate watched the eyes, so it stays at DLAA
        // (no focus AA), no drop counted. Control: the gate not run while DLAA is asked (stale): below at once.
        // (the stale gate drops at its first frame back: the player's DLAA visit counted as a drop, a backoff after)
        const auto askRun = [](bool watched, mv::UpscaleGate& g, bool& belowAt6) {
            uint64_t ranMs[2] = {}, ranFrame[2] = {}, frame = 0;
            belowAt6 = false;
            for (uint64_t t = 10; t <= 6500; t += 10) {
                ++frame;
                if (t < 3500)
                    for (int e = 0; e < 2; ++e) ranMs[e] = t, ranFrame[e] = frame;
                const bool asked = t < 3000 || t >= 6000;
                const char* why = nullptr;
                if (asked || watched) mv::upscale_gate(g, t, frame, ranMs, ranFrame, why, {}, asked, true);
                if (t == 6000) belowAt6 = g.on;
            }
        };
        mv::UpscaleGate g, c;
        bool below = true, belowCtl = false;
        askRun(true, g, below);
        askRun(false, c, belowCtl);
        const bool ok = !below && !g.on && g.drops == 0 && g.hold == mv::UpGateHold::kNoFocusAa;
        std::printf(
            "d3d12 multiview gate focus quality dlaa asked: DLAA asked 3 s, focus AA stopped in it, a lower mode "
            "again: below=%d drops %u hold %d -> %s\n",
            below ? 1 : 0, g.drops, static_cast<int>(g.hold), ok ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate focus quality dlaa asked control: the gate not run at DLAA: drops %u -> %s\n",
                    c.drops, c.drops > 0 ? "FAIL as it must" : "CHECK (no drop counted without the rule)");
        // The player's own way back below DLAA isn't the gate's step: 20 DLAA <-> 50% changes in a minute, focus AA
        // running, never capped (the mod's budget covers its features).
        mv::UpscaleGate p;
        uint64_t ranMs[2] = {}, ranFrame[2] = {}, frame = 0;
        int belowAtEnd = 0;
        for (uint64_t t = 10; t <= 60000; t += 10) {
            ++frame;
            for (int e = 0; e < 2; ++e) ranMs[e] = t, ranFrame[e] = frame;
            const bool asked = t < 2000 || (t / 1500) % 2 == 0;
            const char* why = nullptr;
            mv::upscale_gate(p, t, frame, ranMs, ranFrame, why, {}, asked, true);
            if (t == 60000) belowAtEnd = p.on ? 1 : 0;
        }
        const bool playerOk = p.downs == 1 && p.hold != mv::UpGateHold::kCappedMinute && belowAtEnd == 1;
        std::printf(
            "d3d12 multiview gate focus quality player steps: DLAA <-> 50%% every 1.5 s for a minute: gate steps %u, "
            "hold %d, below at the end=%d -> %s\n",
            p.downs, static_cast<int>(p.hold), belowAtEnd, playerOk ? "PASS" : "CHECK");
        (void)belowCtl;
        check(ok && c.drops > 0 && playerOk,
              "focus quality's gate: watched at DLAA (never stale), the player's own steps not capped by it");
    }
    {  // The hold below DLAA: an eye not upscaled holds 3 lists, then the current frame's views until both eyes are
        // upscaled 15 running; an eye that comes and goes never flips the look. Control: the old rule holds forever.
        mv::UpFallback f;
        std::string seq;
        int flips = 0;
        mv::UpLook last = mv::UpLook::kUpscaled;
        // 2 good, 6 out, then alternating out/good 10, then 20 good
        std::vector<bool> both = {true, true};
        for (int i = 0; i < 6; ++i) both.push_back(false);
        for (int i = 0; i < 10; ++i) both.push_back(i % 2 == 1);
        for (int i = 0; i < 20; ++i) both.push_back(true);
        int held = 0, current = 0, heldCtl = 0;
        mv::UpFallback fc;
        for (size_t i = 0; i < both.size(); ++i) {
            const mv::UpLook l = mv::up_fallback_step(f, both[i]);
            seq += l == mv::UpLook::kUpscaled ? 'U' : l == mv::UpLook::kHold ? 'H' : 'C';
            if (i && l != last && (l == mv::UpLook::kUpscaled || last == mv::UpLook::kUpscaled) &&
                l != mv::UpLook::kHold && last != mv::UpLook::kHold)
                ++flips;
            last = l;
            held += l == mv::UpLook::kHold ? 1 : 0;
            current += l == mv::UpLook::kCurrent ? 1 : 0;
            heldCtl += mv::up_fallback_step(fc, both[i], true) == mv::UpLook::kHold ? 1 : 0;
        }
        // (3 held, then the current frame's views through the flapping and 14 good lists, 7 upscaled at the end; one
        // change of look between upscaled and the current frame's)
        const std::string want = "UUHHH" + std::string(26, 'C') + std::string(7, 'U');
        const bool ok = seq == want && flips == 1;
        std::printf(
            "d3d12 multiview gate focus quality hold limit: looks %s (held %d, current %d, look changes %d) -> %s\n",
            seq.c_str(), held, current, flips, ok ? "PASS" : "CHECK (want UUHHH, 26 C, 7 U)");
        std::printf("d3d12 multiview gate focus quality hold limit control: the old rule held %d lists -> %s\n",
                    heldCtl, heldCtl > 3 ? "FAIL as it must" : "CHECK");
        check(ok && heldCtl > 3, "focus quality: a hold lasts 3 lists, then the current frame, no flicker");
    }
    {  // The per-second line speaks when only the game list's holds or skips happened (below DLAA, each frame).
        mv::UpSecond d;
        d.gameHeld = 90, d.skipped = 90;
        const bool speaks = mv::up_second_speaks(d);
        const bool oldRule = d.views || d.published;  // (the old test: views, published, eye holds)
        mv::UpSecond held;
        held.held[mv::kUpHoldRingBusy] = 3, held.held[mv::kUpHoldEye1] = 2, held.longestMs = 140;
        const std::string text = mv::up_second_held(held);
        const bool named = text == "2 eye 1 not upscaled, 3 our ring busy" && mv::up_second_speaks(held) &&
                           !mv::up_second_speaks(mv::UpSecond{}) && mv::up_second_held(mv::UpSecond{}) == "none";
        std::printf(
            "d3d12 multiview gate focus quality second: game list held/skipped only: speaks=%d; holds named \"%s\"; "
            "nothing: silent -> %s\n",
            speaks ? 1 : 0, text.c_str(), speaks && named ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate focus quality second control: the old rule speaks=%d -> %s\n",
                    oldRule ? 1 : 0, !oldRule ? "FAIL as it must" : "CHECK (the old rule spoke)");
        check(speaks && named && !oldRule, "focus quality's per-second line: speaks for the game list's holds alone");
    }
    {  // The DLSS mode by both sizes; a share too small to draw: none (DLAA, the reason said).
        const char* why = nullptr;
        struct Case {
            uint32_t w, h, ow, oh;
            mv::UpscalePair want;
        };
        uint32_t w67, h67, w58, h58, w50, h50, w32, h32;
        mv::focus_drawn_size(3282, 2634, 0.67f, w67, h67);
        mv::focus_drawn_size(3282, 2634, 0.58f, w58, h58);
        mv::focus_drawn_size(3282, 2634, 0.5f, w50, h50);
        mv::focus_drawn_size(32, 32, 0.5f, w32, h32);
        const Case cases[] = {{3282, 2634, 3282, 2634, mv::UpscalePair::kDlaa},
                              {w67, h67, 3282, 2634, mv::UpscalePair::kQuality},
                              {w58, h58, 3282, 2634, mv::UpscalePair::kBalanced},
                              {w50, h50, 3282, 2634, mv::UpscalePair::kPerformance},
                              {w32, h32, 32, 32, mv::UpscalePair::kPerformance},
                              {2068, 1316, 3282, 2634, mv::UpscalePair::kBalanced},  // (63% wide, 50% high)
                              {1640, 2634, 3282, 2634, mv::UpscalePair::kNone},
                              {3300, 2634, 3282, 2634, mv::UpscalePair::kNone},
                              {12, 12, 24, 24, mv::UpscalePair::kNone}};
        int wrong = 0;
        for (const Case& c : cases) wrong += mv::upscale_pair(c.w, c.h, c.ow, c.oh, why) == c.want ? 0 : 1;
        const char* tiny = mv::focus_share_too_small(20, 18, 0.5f);
        const bool fits = !mv::focus_share_too_small(32, 32, 0.5f) && !mv::focus_share_too_small(3282, 2634, 0.5f) &&
                          !mv::focus_share_too_small(20, 18, 1.0f);
        // Control: the width alone (the old rule) for 63% wide, 50% high: quality.
        const double widthOnly = 2068.0 / 3282;
        const bool oldQuality = widthOnly >= 0.62;
        std::printf(
            "d3d12 multiview gate focus quality ngx mode: %zu cases, %d wrong (63%% x 50%%: balanced by the pair); "
            "20x18 at 50%%: %s; 32x32 at 50%% and 3282x2634 fit=%d -> %s\n",
            std::size(cases), wrong, tiny ? tiny : "fits (wrong)", fits ? 1 : 0,
            wrong == 0 && tiny && fits ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate focus quality ngx mode control: the width alone, %.2f: %s -> %s\n", widthOnly,
                    oldQuality ? "quality" : "not quality", oldQuality ? "FAIL as it must" : "CHECK");
        check(wrong == 0 && tiny && fits && oldQuality,
              "focus quality: the DLSS mode by both sizes; a share too small to draw stays DLAA");
    }
}

void root_checks() {
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 4};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[1].Descriptor = {1, 0};
    const std::vector<uint8_t> blob =
        serialize({2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
    std::vector<uint8_t> out;
    uint32_t index = 0;
    std::string why;
    const bool ok = mv::append_root_cbv(blob.data(), blob.size(), 0, 999, out, index, why);
    ComPtr<ID3D12VersionedRootSignatureDeserializer> des;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    bool shape = ok &&
                 SUCCEEDED(D3D12CreateVersionedRootSignatureDeserializer(out.data(), out.size(), IID_PPV_ARGS(&des))) &&
                 SUCCEEDED(des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v));
    if (shape) {
        const D3D12_ROOT_SIGNATURE_DESC1& d = v->Desc_1_1;
        shape = d.NumParameters == 3 && index == 2 && d.pParameters[2].ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV &&
                d.pParameters[2].Descriptor.RegisterSpace == 999 &&
                d.pParameters[2].ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
                d.pParameters[0].Constants.Num32BitValues == 4 &&
                (d.Flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
    }
    check(shape, ("root append: our CBV after the game's two parameters, theirs unchanged" +
                  (why.empty() ? "" : " (" + why + ")"))
                     .c_str());
    p[0].Constants.Num32BitValues = 61;  // 61 + 2 (the CBV) = 63: room for 2 more? no: 63 + 2 = 65
    const std::vector<uint8_t> full = serialize({2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    const bool fullRefused = !mv::append_root_cbv(full.data(), full.size(), 0, 999, out, index, why);
    check(fullRefused && why.find("64") != std::string::npos, ("root append: a full budget refuses: " + why).c_str());
    p[0].Constants = {0, 999, 4};
    const std::vector<uint8_t> clash = serialize({2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    const bool clashRefused = !mv::append_root_cbv(clash.data(), clash.size(), 0, 999, out, index, why);
    check(clashRefused && why.find("999") != std::string::npos,
          ("root append: space 999 in use refuses: " + why).c_str());
}

}  // namespace mv12test
