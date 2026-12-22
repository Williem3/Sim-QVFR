// Offline check of the focus views' home beyond slice 1 (engine/focus_home_logic.h, reported by d3d12_multiview.cpp's
// "focus home: report:" line): three 2.0.6 players whose asked size didn't fit slice 1 get a companion texture drawn
// at the asked size; a fitting setting stays in the slice; the 8192 px view limit and the memory guard upscale from the
// largest size they leave; the hysteresis holds over dithering; bad inputs plan nothing or stay in bounds; and
// focus_size's asked size (Geometry::askedW/H) leaves focusW/H/capped as they were. Each rung prints its verdict line
// and a control.
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

#include "engine/d3d12_multiview_logic.h"
#include "engine/focus_home_logic.h"
#include "test_util.h"

namespace mv = simqvfr::mv12;

namespace {

constexpr uint64_t kNoLimit = UINT64_MAX;
constexpr double kBytes = 16;  // bytes per focus pixel over all rooms (a colour, a depth and a velocity target, say)

uint64_t up(uint64_t v) {
    return (v + 63) / 64 * 64;
}
uint64_t bytes_of(uint64_t tw, uint64_t th, double b) {
    return static_cast<uint64_t>(std::ceil(2.0 * tw * th * b));
}
bool same(const mv::FocusHomePlan& a, const mv::FocusHomePlan& b) {
    return a.valid == b.valid && a.home == b.home && a.drawnW == b.drawnW && a.drawnH == b.drawnH && a.texW == b.texW &&
           a.texH == b.texH && a.extraBytes == b.extraBytes && a.limit == b.limit && a.sliceInstead == b.sliceInstead &&
           a.held == b.held;
}
std::string verdict(bool pass, const char* what) {
    return pass ? "PASS" : std::string("CHECK (") + what + ")";
}
const char* control_verdict(bool controlHolds) {
    return controlHolds ? "PASS (CHECK: the control should fail)" : "FAIL as it must";
}

// A player's companion: drawn = asked (even) in full, textures 64 steps at least the asked size, bytes as the formula.
bool companion_ok(const mv::FocusHomePlan& p, uint32_t askedW, uint32_t askedH) {
    return p.valid && p.home == mv::FocusHome::kCompanion && p.drawnW == (askedW & ~1u) && p.drawnH == (askedH & ~1u) &&
           p.texW % 64 == 0 && p.texH % 64 == 0 && p.texW >= askedW && p.texH >= askedH && p.texW == up(askedW & ~1u) &&
           p.texH == up(askedH & ~1u) && p.extraBytes == bytes_of(p.texW, p.texH, kBytes) &&
           p.limit == mv::HomeLimit::kNone && !p.held && close_to(p.share, 1.0, 0.001);
}

void player_checks() {
    struct Player {
        const char* name;
        uint32_t eyeW, eyeH, askedW, askedH;
    };
    // The eye here is what slice 1 drew in each player's log (the asked size scaled down whole to fit): the asked size
    // is larger than it both ways. PSVR2: the log said about 67% fit; an eye of 1000x800 asked at 1.5x gives that.
    const Player players[] = {
        {"quest2-30/57/165", 492, 474, 2347, 2262},
        {"quest3-40/55/117", 858, 840, 1606, 1572},
        {"psvr2-20/25/120", 1000, 800, 1500, 1200},
    };
    for (const Player& pl : players) {
        const mv::FocusHomePlan p = mv::plan_focus_home(pl.eyeW, pl.eyeH, pl.askedW, pl.askedH, 3, kBytes, kNoLimit);
        uint32_t sw, sh;
        mv::focus_slice_size(pl.eyeW, pl.eyeH, pl.askedW, pl.askedH, sw, sh);
        const bool pass = companion_ok(p, pl.askedW, pl.askedH);
        std::printf(
            "ace gate focus-home-player: player=%s eye=%ux%u asked=%ux%u home=%s drawn=%ux%u tex=%ux%u "
            "extraMB=%.1f slice=%ux%u (%.0f%%) -> %s\n",
            pl.name, pl.eyeW, pl.eyeH, pl.askedW, pl.askedH, mv::focus_home_name(p.home), p.drawnW, p.drawnH, p.texW,
            p.texH, p.extraBytes / 1048576.0, sw, sh, 100.0 * sw / pl.askedW,
            verdict(pass, "not a companion at the asked size").c_str());
        check(pass,
              (std::string("player ") + pl.name + ": a companion drawn at the asked size, 64-step textures").c_str());
        // Control: slice 1 alone (focus_size's rule) draws the capped size, never the asked one.
        const bool control = sw >= (pl.askedW & ~1u) && sh >= (pl.askedH & ~1u);
        std::printf("ace gate focus-home-player control: player=%s slice draws=%ux%u of %ux%u -> %s\n", pl.name, sw, sh,
                    pl.askedW, pl.askedH, control_verdict(control));
        check(!control,
              (std::string("player ") + pl.name + " control: slice 1 alone can't draw the asked size").c_str());
    }
    check(mv::plan_focus_home(1000, 800, 1500, 1200, 3, kBytes, kNoLimit).share > 0.99 &&
              std::fabs(1000.0 / 1500 - 0.667) < 0.001,
          "psvr2: the slice held 67% of asked; the companion draws all of it");

    // focus_size itself (Quest 3's numbers): the slice's cap, and the asked size it now keeps.
    mv::Geometry g;
    g.eyeW = 858;
    g.eyeH = 840;
    g.box = 0.5;
    g.boxY = 0.5;
    mv::focus_size(g, 1606.5 / 429, 1572.5 / 420);  // (asks 1606.5 x 1572.5 pixels)
    uint32_t sw, sh;
    mv::focus_slice_size(g.eyeW, g.eyeH, g.askedW, g.askedH, sw, sh);
    const bool fsOk = g.capped && g.askedW == 1606 && g.askedH == 1572 && g.focusW == 858 && g.focusH == 838 &&
                      sw == g.focusW && sh == g.focusH;
    std::printf("ace gate focus-home-focus-size: eye=%ux%u asked=%ux%u focus=%ux%u capped=%d slice-rule=%ux%u -> %s\n",
                g.eyeW, g.eyeH, g.askedW, g.askedH, g.focusW, g.focusH, g.capped ? 1 : 0, sw, sh,
                verdict(fsOk, "focus_size's cap or asked size off").c_str());
    check(fsOk,
          "focus_size: Quest 3 asks 1606x1572, slice 1 holds 858x838 (the log's 858x840 before even rounding); "
          "focus_slice_size agrees");
}

void fitting_checks() {
    // A Dream Air like setting (periphery 50, focus 35, density 100): the asked size fits the eye.
    const mv::FocusHomePlan p = mv::plan_focus_home(3000, 2900, 1050, 1016, 3, kBytes, kNoLimit);
    const bool pass = p.valid && p.home == mv::FocusHome::kSlice && p.drawnW == 1050 && p.drawnH == 1016 &&
                      p.texW == 0 && p.texH == 0 && p.extraBytes == 0 && !p.sliceInstead &&
                      p.limit == mv::HomeLimit::kNone && close_to(p.share, 1.0, 1e-9);
    std::printf("ace gate focus-home-fits: eye=3000x2900 asked=1050x1016 home=%s drawn=%ux%u extra=%llu -> %s\n",
                mv::focus_home_name(p.home), p.drawnW, p.drawnH, static_cast<unsigned long long>(p.extraBytes),
                verdict(pass, "a fitting size left the slice").c_str());
    check(pass, "fits: asked within the eye stays in slice 1, no extra memory");
    const bool control = p.home == mv::FocusHome::kCompanion;
    std::printf("ace gate focus-home-fits control: companion for a fitting size=%d -> %s\n", control ? 1 : 0,
                control_verdict(control));
    check(!control, "fits control: no companion made for a size slice 1 holds");
}

void limit_checks() {
    // Exactly at the view limit: two 8192 views side by side are D3D12's 16384.
    const mv::FocusHomePlan at = mv::plan_focus_home(2000, 2000, 8192, 4096, 3, kBytes, kNoLimit);
    const bool atOk = at.home == mv::FocusHome::kCompanion && at.texW == 8192 && at.texH == 4096 && at.drawnW == 8192 &&
                      at.limit == mv::HomeLimit::kNone;
    const mv::FocusHomePlan past = mv::plan_focus_home(2000, 2000, 8194, 4098, 3, kBytes, kNoLimit);
    const double aspect = double(past.drawnW) / past.drawnH, asked = 8194.0 / 4098.0;
    const bool pastOk = past.home == mv::FocusHome::kUpscale && past.limit == mv::HomeLimit::kSize &&
                        past.drawnW == 8192 && past.texW == 8192 && past.texH <= 8192 && past.drawnW % 2 == 0 &&
                        past.drawnH % 2 == 0 && std::fabs(aspect - asked) < 0.001 && past.share < 1;
    std::printf(
        "ace gate focus-home-8192: at=%s %ux%u tex %ux%u; past=%s %ux%u tex %ux%u limit=%s aspect=%.4f/%.4f -> %s\n",
        mv::focus_home_name(at.home), at.drawnW, at.drawnH, at.texW, at.texH, mv::focus_home_name(past.home),
        past.drawnW, past.drawnH, past.texW, past.texH, mv::home_limit_name(past.limit), aspect, asked,
        verdict(atOk && pastOk, "the 8192 view limit").c_str());
    check(atOk, "8192: a view of exactly 8192 gets its companion (16384 wide)");
    check(pastOk, "8192: past it, upscaled from the largest size within it, aspect kept, limited by size");
    // Control: the asked size past the limit as a texture would be wider than D3D12 allows side by side.
    const bool control = 2 * up(8194) <= 16384;
    std::printf("ace gate focus-home-8192 control: asked 8194 as texture=%llu wide -> %s\n",
                static_cast<unsigned long long>(2 * up(8194)), control_verdict(control));
    check(!control, "8192 control: the asked size itself would pass D3D12's 16384");
    // A long thin view past the limit one way: the other way scaled with it.
    const mv::FocusHomePlan tall = mv::plan_focus_home(500, 500, 600, 16384, 3, kBytes, kNoLimit);
    check(tall.home == mv::FocusHome::kUpscale && tall.drawnH == 8192 && tall.drawnW == 300 && tall.texH == 8192,
          "8192: a tall view past it scaled whole (600x16384 -> 300x8192)");
}

void guard_checks() {
    // Quest 2 at 16 bytes per focus pixel: the companion takes 2 x 2368 x 2304 x 16 = about 167 MB.
    const uint64_t budget = 10ull << 30;  // the OS's budget for the process
    const uint32_t pct = 85;
    const uint64_t guard = mv::vram_guard_bytes(budget, pct);
    auto freeAt = [&](uint64_t usage) { return mv::vram_less(guard, usage); };
    const uint64_t need = bytes_of(2368, 2304, kBytes);
    const mv::FocusHomePlan enough = mv::plan_focus_home(492, 474, 2347, 2262, 3, kBytes, freeAt(6ull << 30));
    const uint64_t little = 100ull << 20;
    const mv::FocusHomePlan some = mv::plan_focus_home(492, 474, 2347, 2262, 3, kBytes, freeAt(guard - little));
    const mv::FocusHomePlan none = mv::plan_focus_home(492, 474, 2347, 2262, 3, kBytes, freeAt(guard + 1));
    const mv::FocusHomePlan off = mv::plan_focus_home(492, 474, 2347, 2262, 3, kBytes, kNoLimit);  // (pct 0)
    const bool enoughOk = companion_ok(enough, 2347, 2262) && enough.extraBytes == need;
    const double aspect = double(some.drawnW) / some.drawnH, asked = 2346.0 / 2262.0;
    const bool someOk = some.home == mv::FocusHome::kUpscale && some.limit == mv::HomeLimit::kMemory &&
                        some.extraBytes <= little && some.extraBytes > little * 8 / 10 && some.drawnW > 492 &&
                        some.drawnW < 2346 && std::fabs(aspect - asked) < 0.01 && some.texW % 64 == 0 &&
                        some.texH % 64 == 0 && some.texW >= some.drawnW && some.texH >= some.drawnH;
    uint32_t sw, sh;
    mv::focus_slice_size(492, 474, 2347, 2262, sw, sh);
    const bool noneOk = none.home == mv::FocusHome::kSlice && none.sliceInstead && none.drawnW == sw &&
                        none.drawnH == sh && none.extraBytes == 0 && none.texW == 0 &&
                        none.limit == mv::HomeLimit::kMemory;
    const bool offOk = companion_ok(off, 2347, 2262);
    std::printf(
        "ace gate focus-home-guard: need=%.1fMB enough=%s; free=100MB -> %s %ux%u tex %ux%u %.1fMB limit=%s; "
        "free=0 -> %s %ux%u extra=%llu instead=%d; off -> %s -> %s\n",
        need / 1048576.0, mv::focus_home_name(enough.home), mv::focus_home_name(some.home), some.drawnW, some.drawnH,
        some.texW, some.texH, some.extraBytes / 1048576.0, mv::home_limit_name(some.limit),
        mv::focus_home_name(none.home), none.drawnW, none.drawnH, static_cast<unsigned long long>(none.extraBytes),
        none.sliceInstead ? 1 : 0, mv::focus_home_name(off.home),
        verdict(enoughOk && someOk && noneOk && offOk, "a home past the guard").c_str());
    check(enoughOk, "guard: enough free memory: the companion at the asked size");
    check(someOk, "guard: 100 MB free: upscaled from the largest size that fits it, aspect kept");
    check(noneOk, "guard: nothing free: the slice's own size, no extra memory, said so");
    check(offOk, "guard: off (no limit): the companion at the asked size");
    // Control: the asked size's companion ignoring the guard needs more than the 100 MB left.
    const bool control = need <= little;
    std::printf("ace gate focus-home-guard control: asked companion=%.1fMB within free=100MB -> %s\n", need / 1048576.0,
                control_verdict(control));
    check(!control, "guard control: the asked companion doesn't fit 100 MB");
    // The memory unknown (no rooms yet): never the limit, the bytes 0.
    const mv::FocusHomePlan unknown = mv::plan_focus_home(492, 474, 2347, 2262, 0, 0, 0);
    check(unknown.home == mv::FocusHome::kCompanion && unknown.extraBytes == 0 && unknown.texW == 2368,
          "guard: no rooms yet: the home reported, its memory not known (0), never limited by it");
}

void hysteresis_checks() {
    const uint32_t eyeW = 1000, eyeH = 800;
    auto plan = [&](uint32_t w, uint32_t h, const mv::FocusHomePlan* prev, uint64_t budget = kNoLimit) {
        return mv::plan_focus_home(eyeW, eyeH, w, h, 3, kBytes, budget, prev);
    };
    // Around the eye size: off the slice at once, back only a step below it.
    const mv::FocusHomePlan a = plan(990, 790, nullptr);
    const mv::FocusHomePlan b = plan(1010, 790, &a);
    const mv::FocusHomePlan c = plan(990, 790, &b);
    const mv::FocusHomePlan d = plan(936, 790, &c);  // (a step below in width, not in height)
    const mv::FocusHomePlan e = plan(930, 730, &d);
    const bool eyeOk = a.home == mv::FocusHome::kSlice && b.home == mv::FocusHome::kCompanion && b.drawnW == 1010 &&
                       c.home == mv::FocusHome::kCompanion && c.held && c.drawnW == 990 && c.texW == b.texW &&
                       d.home == mv::FocusHome::kCompanion && d.held && e.home == mv::FocusHome::kSlice && !e.held;
    std::printf("ace gate focus-home-hysteresis-eye: 990=%s 1010=%s 990=%s%s 936x790=%s 930x730=%s -> %s\n",
                mv::focus_home_name(a.home), mv::focus_home_name(b.home), mv::focus_home_name(c.home),
                c.held ? "(held)" : "", mv::focus_home_name(d.home), mv::focus_home_name(e.home),
                verdict(eyeOk, "the home flipped around the eye").c_str());
    check(eyeOk, "hysteresis: off the slice once asked exceeds the eye, back only a step below it each way");
    // A held companion never breaks the memory limit: no budget, the slice (which holds it).
    const mv::FocusHomePlan cb = plan(990, 790, &b, 0);
    check(cb.home == mv::FocusHome::kSlice && cb.extraBytes == 0 && cb.drawnW == 990,
          "hysteresis: held off the slice only while the memory allows; else the slice, which holds it");

    // Dithering around the eye: one change, then steady.
    mv::FocusHomePlan p = plan(990, 790, nullptr), q = p;
    int flips = 0, texChanges = 0, flipsBare = 0;
    for (int i = 0; i < 40; ++i) {
        const uint32_t w = i % 2 ? 990 : 1010;
        const mv::FocusHomePlan n = plan(w, 790, &p), bare = plan(w, 790, nullptr);
        flips += n.home != p.home;
        texChanges += n.home == p.home && n.texW != p.texW;
        flipsBare += bare.home != q.home;
        p = n;
        q = bare;
    }
    std::printf("ace gate focus-home-hysteresis-dither: flips=%d texture-changes=%d -> %s\n", flips, texChanges,
                verdict(flips == 1 && texChanges == 0, "flip-flop over dithering").c_str());
    check(flips == 1 && texChanges == 0,
          "hysteresis: a dithering size around the eye leaves the slice once, then holds");
    std::printf("ace gate focus-home-hysteresis-dither control: no previous, flips=%d -> %s\n", flipsBare,
                control_verdict(flipsBare <= 1));
    check(flipsBare > 1, "hysteresis control: without the previous plan the home flips each frame");

    // Around a 64 step: kept a step larger, grown at once, shrunk only past a step.
    const mv::FocusHomePlan s1 = plan(1100, 900, nullptr);
    const mv::FocusHomePlan s2 = plan(1080, 900, &s1);
    const mv::FocusHomePlan s3 = plan(1150, 900, &s2);
    const mv::FocusHomePlan s4 = plan(1160, 900, &s3);
    const mv::FocusHomePlan s5 = plan(1150, 900, &s4);
    const mv::FocusHomePlan s6 = plan(1080, 900, &s5);
    const bool stepOk = s1.texW == 1152 && s2.texW == 1152 && s3.texW == 1152 && s4.texW == 1216 && s5.texW == 1216 &&
                        s6.texW == 1088 && s6.drawnW == 1080 && s1.texH == 960 && s6.texH == 960 &&
                        s2.extraBytes == bytes_of(1152, 960, kBytes);
    std::printf("ace gate focus-home-hysteresis-step: tex 1100=%u 1080=%u 1150=%u 1160=%u 1150=%u 1080=%u -> %s\n",
                s1.texW, s2.texW, s3.texW, s4.texW, s5.texW, s6.texW,
                verdict(stepOk, "a texture reallocated within a step").c_str());
    check(stepOk, "hysteresis: a companion kept within a step, grown at once, made smaller past a step");
    const mv::FocusHomePlan s2bare = plan(1080, 900, nullptr);
    std::printf("ace gate focus-home-hysteresis-step control: 1080 without previous tex=%u -> %s\n", s2bare.texW,
                control_verdict(s2bare.texW == 1152));
    check(s2bare.texW != 1152, "hysteresis control: without the previous plan 1080 would reallocate");
    // The kept texture never breaks the memory limit: a budget for 1152 only, not 1216.
    const mv::FocusHomePlan tight = plan(1150, 900, &s4, bytes_of(1152, 960, kBytes));
    check(tight.home == mv::FocusHome::kCompanion && tight.texW == 1152,
          "hysteresis: a kept texture over the budget is made smaller instead");
    // A previous plan of another eye carries nothing.
    const mv::FocusHomePlan other = mv::plan_focus_home(2000, 2000, 990, 790, 3, kBytes, kNoLimit, &b);
    check(other.home == mv::FocusHome::kSlice && !other.held, "hysteresis: a previous plan of another eye is ignored");

    // Stable: the same input with its own result as the previous gives the same result.
    bool stable = true;
    const uint32_t sizes[][2] = {{990, 790}, {1010, 790}, {1100, 900}, {8194, 4098}, {2347, 2262}, {600, 16384}};
    const uint64_t budgets[] = {kNoLimit, 100ull << 20, 0, bytes_of(1152, 960, kBytes)};
    for (const auto& s : sizes)
        for (const uint64_t bu : budgets) {
            const mv::FocusHomePlan once = plan(s[0], s[1], nullptr, bu);
            const mv::FocusHomePlan twice = plan(s[0], s[1], &once, bu);
            const mv::FocusHomePlan thrice = plan(s[0], s[1], &twice, bu);
            stable = stable && same(once, twice) && same(twice, thrice);
        }
    std::printf("ace gate focus-home-stable: %zu inputs x %zu budgets re-planned with their own result -> %s\n",
                std::size(sizes), std::size(budgets),
                verdict(stable, "a plan changed with its own result as previous").c_str());
    check(stable, "hysteresis: the same input with its own result as previous is stable");
}

void bad_input_checks() {
    const mv::FocusHomePlan z1 = mv::plan_focus_home(0, 800, 1000, 800, 3, kBytes, kNoLimit);
    const mv::FocusHomePlan z2 = mv::plan_focus_home(1000, 800, 0, 0, 3, kBytes, kNoLimit);
    check(!z1.valid && !z2.valid && z1.drawnW == 0 && z2.extraBytes == 0,
          "bad input: an eye or asked size of 0 plans nothing");
    const mv::FocusHomePlan nan = mv::plan_focus_home(500, 500, 1000, 1000, 3, std::nan(""), 1000);
    const mv::FocusHomePlan neg = mv::plan_focus_home(500, 500, 1000, 1000, 3, -5, 1000);
    const mv::FocusHomePlan inf =
        mv::plan_focus_home(500, 500, 1000, 1000, 3, std::numeric_limits<double>::infinity(), 1000);
    check(nan.home == mv::FocusHome::kCompanion && nan.extraBytes == 0 && neg.extraBytes == 0 && inf.extraBytes == 0,
          "bad input: NaN, negative or infinite bytes count as memory not known");
    const mv::FocusHomePlan huge = mv::plan_focus_home(500, 500, UINT32_MAX, UINT32_MAX, 3, kBytes, kNoLimit);
    check(huge.valid && huge.home == mv::FocusHome::kUpscale && huge.drawnW <= 8192 && huge.drawnH <= 8192 &&
              huge.texW <= 8192 && huge.texH <= 8192,
          "bad input: a huge asked size upscaled within the view limit");
    const mv::FocusHomePlan thin = mv::plan_focus_home(500, 500, UINT32_MAX, 16, 3, kBytes, kNoLimit);
    check(thin.valid && thin.home == mv::FocusHome::kSlice && thin.sliceInstead && thin.drawnW <= 500,
          "bad input: a size too thin to scale whole stays in the slice");
    const mv::FocusHomePlan heavy = mv::plan_focus_home(500, 500, 1000, 1000, 3, 1e300, 1ull << 40);
    const mv::FocusHomePlan heavyOpen = mv::plan_focus_home(500, 500, 1000, 1000, 3, 1e300, kNoLimit);
    check(heavy.home == mv::FocusHome::kSlice && heavy.sliceInstead && heavy.extraBytes == 0 &&
              heavyOpen.home == mv::FocusHome::kCompanion && heavyOpen.extraBytes == UINT64_MAX,
          "bad input: bytes that overflow saturate (refused by a budget, kept with no limit)");
    const mv::FocusHomePlan odd = mv::plan_focus_home(1001, 801, 1003, 803, 3, kBytes, kNoLimit);
    check(odd.home == mv::FocusHome::kCompanion && odd.drawnW == 1002 && odd.drawnH == 802,
          "bad input: odd sizes drawn even");
    std::printf("ace gate focus-home-bad-input: zero=%d/%d nan-extra=%llu huge=%ux%u thin=%s heavy=%s -> %s\n",
                z1.valid ? 1 : 0, z2.valid ? 1 : 0, static_cast<unsigned long long>(nan.extraBytes), huge.drawnW,
                huge.drawnH, mv::focus_home_name(thin.home), mv::focus_home_name(heavy.home),
                verdict(!z1.valid && !z2.valid && huge.drawnW <= 8192, "a bad input planned").c_str());
    // Control: the same bytes unsaturated are past what a uint64 holds (why they saturate).
    const bool control = 2.0 * 1024 * 1024 * 1e300 <= 18446744073709549568.0;
    std::printf("ace gate focus-home-bad-input control: unsaturated bytes fit a uint64=%d -> %s\n", control ? 1 : 0,
                control_verdict(control));
    check(!control, "bad input control: 1e300 bytes per pixel overflow a uint64 unless saturated");
}

// ---- the memory watch after a first report (HomeWatch), on the numbers of Willie's 2026-12-21 runs ----

constexpr uint64_t kMB = 1ull << 20;
constexpr uint32_t kGuardPct = 85;

mv::HomeWatch::Sample mem(uint64_t usedMB, uint64_t budgetMB) {
    const uint64_t used = usedMB * kMB, budget = budgetMB * kMB;
    return {used, budget, mv::vram_less(mv::vram_guard_bytes(budget, kGuardPct), used)};
}

struct WatchRun {
    uint32_t eyeW, eyeH, askedW, askedH, rooms;
    double bytes;
};
// Run C (periphery 30, focus 57, density 165) and run B, as their first reports logged them.
constexpr WatchRun kRunC = {1557, 1250, 4880, 3918, 10, 40.91};
constexpr WatchRun kRunB = {1038, 833, 1556, 1248, 10, 43.20};

// The first report as focus_home_frame makes it, then the watch started from it.
mv::FocusHomePlan first_report(mv::HomeWatch& w, const WatchRun& r, mv::HomeWatch::Sample s) {
    const mv::FocusHomePlan anchor;  // (no previous plan: the first sizes of a session)
    const mv::FocusHomePlan p =
        mv::plan_focus_home(r.eyeW, r.eyeH, r.askedW, r.askedH, r.rooms, r.bytes, s.free, &anchor);
    w.start(r.eyeW, r.eyeH, r.askedW, r.askedH, r.rooms, r.bytes, anchor, p, s);
    return p;
}

struct Fed {
    int fed = 0, reports = 0, firstAt = -1, lastAt = -1;  // (firstAt, lastAt: 1-based over every feed into it)
    mv::HomeWatch::Step first, last;
};
template <size_t N>
Fed feed(mv::HomeWatch& w, const mv::HomeWatch::Sample (&seq)[N], int repeat = 1, Fed f = {}) {
    int& i = f.fed;
    for (int k = 0; k < repeat; ++k)
        for (const auto& s : seq) {
            const mv::HomeWatch::Step st = w.sample(s);
            ++i;
            if (st.why == mv::HomeWhy::kNone) continue;
            if (!f.reports++) {
                f.first = st;
                f.firstAt = i;
            }
            f.last = st;
            f.lastAt = i;
        }
    return f;
}

void watch_checks() {
    // Run C: 8840 of 15227 MB at 14:08:07 (a 1526 MB companion fits 4103 MB free); then the game fills its memory
    // (12185 MB used two seconds later, 12715 of 12625 MB at 14:08:24) while the budget jumps 12175 / 12625 / 13046.
    {
        mv::HomeWatch w;
        const mv::FocusHomePlan p = first_report(w, kRunC, mem(8840, 15227));
        const mv::HomeWatch::Sample filled[] = {mem(12185, 12175), mem(12185, 12625), mem(12185, 13046),
                                                mem(12185, 12175), mem(12715, 12625), mem(12517, 13046),
                                                mem(12593, 12175), mem(12686, 12625), mem(12593, 13046)};
        const mv::HomeWatch::Sample start[] = {mem(11353, 12981)};
        Fed f = feed(w, start);
        f = feed(w, filled, 6, f);  // (55 samples: about a minute)
        const mv::FocusHomePlan& q = f.first.plan;
        const bool firstOk =
            p.home == mv::FocusHome::kCompanion && std::lround(p.extraBytes / double(kMB)) == 1526 && p.texW == 4928;
        const bool pass = firstOk && f.reports == 1 && f.first.why == mv::HomeWhy::kMoved &&
                          q.home != mv::FocusHome::kCompanion && q.limit == mv::HomeLimit::kMemory &&
                          f.first.lowest.free == 0 && f.firstAt == 7 && q.neededBytes == p.extraBytes;
        std::printf(
            "ace gate focus-home-watch-run-c: first=%s %lluMB; re-reports=%d at sample %d why=%s home=%s limit=%s "
            "lowest-free=%lluMB of %u samples needed=%.0fMB -> %s\n",
            mv::focus_home_name(p.home), static_cast<unsigned long long>(std::lround(p.extraBytes / double(kMB))),
            f.reports, f.firstAt, mv::home_why_name(f.first.why), mv::focus_home_name(q.home),
            mv::home_limit_name(q.limit), static_cast<unsigned long long>(f.first.lowest.free / kMB), f.first.samples,
            q.neededBytes / double(kMB), verdict(pass, "not one re-report to a memory limited home").c_str());
        check(firstOk, "watch run C: the first report as logged (a 1526 MB companion, 4928 wide)");
        check(pass, "watch run C: one re-report, memory moved, to a memory limited home; no flapping after it");
    }

    // Run B: 7695 of 15227 MB (a 169 MB companion), then 10363 MB used and steady: one settled re-report, still the
    // companion (2580 MB free), at the tenth steady sample.
    {
        mv::HomeWatch w;
        const mv::FocusHomePlan p = first_report(w, kRunB, mem(7695, 15227));
        const mv::HomeWatch::Sample steady[] = {mem(10363, 15227)};
        const Fed f = feed(w, steady, 40);
        const bool pass = p.home == mv::FocusHome::kCompanion && p.extraBytes / kMB == 168 && f.reports == 1 &&
                          f.first.why == mv::HomeWhy::kSettled && f.first.plan.home == mv::FocusHome::kCompanion &&
                          f.first.plan.extraBytes == p.extraBytes && f.firstAt == 10 &&
                          f.first.now.usage == 10363 * kMB;
        std::printf(
            "ace gate focus-home-watch-run-b: first=%s %.0fMB; re-reports=%d at sample %d why=%s home=%s "
            "lowest-free=%lluMB -> %s\n",
            mv::focus_home_name(p.home), p.extraBytes / double(kMB), f.reports, f.firstAt,
            mv::home_why_name(f.first.why), mv::focus_home_name(f.first.plan.home),
            static_cast<unsigned long long>(f.first.lowest.free / kMB),
            verdict(pass, "not one settled re-report, still companion").c_str());
        check(pass, "watch run B: one settled re-report at the tenth steady sample, still the companion");
        // Control: a watch that only reports a changed answer (no settled rule) never corrects the 7695 MB figure.
        mv::HomeWatch c;
        c.movedPct = 1000;
        first_report(c, kRunB, mem(7695, 15227));
        const Fed fc = feed(c, steady, 40);
        std::printf("ace gate focus-home-watch-run-b control: no settled rule, re-reports=%d -> %s\n", fc.reports,
                    control_verdict(fc.reports == 1));
        check(fc.reports == 0, "watch run B control: without the settled rule the reading is never corrected");
    }

    // Steady memory: nothing. A budget that jumps up for a reading: nothing (the lowest counts).
    {
        mv::HomeWatch w;
        first_report(w, kRunB, mem(7695, 15227));
        const mv::HomeWatch::Sample steady[] = {mem(7695, 15227), mem(7712, 15227), mem(7690, 15227)};
        const Fed f = feed(w, steady, 20);
        mv::HomeWatch u;
        first_report(u, kRunC, mem(12185, 12625));
        const mv::HomeWatch::Sample up[] = {mem(12185, 12625), mem(12185, 15227), mem(12185, 12625), mem(12185, 12625),
                                            mem(12185, 12625)};
        const Fed fu = feed(u, up, 10);
        const bool pass = f.reports == 0 && fu.reports == 0;
        std::printf("ace gate focus-home-watch-steady: steady re-reports=%d, budget up a reading re-reports=%d -> %s\n",
                    f.reports, fu.reports, verdict(pass, "a re-report with nothing moved").c_str());
        check(pass, "watch: steady memory, or a budget up for one reading, never reports again");
    }

    // A spike of one or two samples (the game loads something, or the budget dips): nothing; one that stays: once,
    // and once more when it is gone (there the usage settles back at the tenth sample, a sample before the changed
    // answer's own hold would say it).
    {
        const mv::HomeWatch::Sample calm[] = {mem(7695, 15227)}, high[] = {mem(12900, 15227)};
        int spikes[3] = {};
        for (int len = 1; len <= 2; ++len) {
            mv::HomeWatch w;
            first_report(w, kRunB, mem(7695, 15227));
            Fed f = feed(w, calm, 3);
            f = feed(w, high, len, f);
            f = feed(w, calm, 20, f);
            spikes[len] = f.reports;
        }
        mv::HomeWatch w;
        first_report(w, kRunB, mem(7695, 15227));
        Fed f = feed(w, calm, 3);
        f = feed(w, high, 12, f);
        const Fed back = feed(w, calm, 30);
        const bool pass = spikes[1] == 0 && spikes[2] == 0 && f.reports == 1 &&
                          f.first.plan.limit == mv::HomeLimit::kMemory && back.reports == 1 &&
                          back.first.plan.home == mv::FocusHome::kCompanion && back.firstAt == 10;
        std::printf(
            "ace gate focus-home-watch-spike: 1-sample=%d 2-sample=%d re-reports; 12 samples high=%d (%s, limit %s), "
            "back=%d at sample %d (%s) -> %s\n",
            spikes[1], spikes[2], f.reports, mv::focus_home_name(f.first.plan.home),
            mv::home_limit_name(f.first.plan.limit), back.reports, back.firstAt,
            mv::focus_home_name(back.first.plan.home), verdict(pass, "a spike re-reported, or a move not").c_str());
        check(pass, "watch: a one or two sample spike says nothing; a lasting move says it once, its end once");
        // Control: without the spike's allowance a one-sample spike reports (and its end again: a flap).
        mv::HomeWatch c;
        c.spike = 0;
        first_report(c, kRunB, mem(7695, 15227));
        Fed fc = feed(c, calm, 3);
        fc = feed(c, high, 1, fc);
        fc = feed(c, calm, 20, fc);
        std::printf("ace gate focus-home-watch-spike control: no spike allowance, 1-sample re-reports=%d -> %s\n",
                    fc.reports, control_verdict(fc.reports == 0));
        check(fc.reports > 0, "watch control: without the spike allowance a one-sample spike re-reports");
    }

    // A budget that is low every third reading at a usage where only its low reading refuses the companion: the
    // lowest decides, said once; never flapping. Control: each reading alone flaps.
    {
        const mv::HomeWatch::Sample jumping[] = {mem(10300, 12175), mem(10300, 12625), mem(10300, 13046)};
        mv::HomeWatch w;
        first_report(w, kRunB, mem(7695, 15227));
        const Fed f = feed(w, jumping, 20);
        mv::HomeWatch c;
        c.window = 1;
        c.hold = 1;
        c.spike = 0;
        first_report(c, kRunB, mem(7695, 15227));
        const Fed fc = feed(c, jumping, 20);
        const bool pass = f.reports == 1 && f.first.plan.limit == mv::HomeLimit::kMemory &&
                          f.first.plan.home != mv::FocusHome::kCompanion && f.first.lowest.budget == 12175 * kMB;
        std::printf("ace gate focus-home-watch-jumping: re-reports=%d (%s, limit %s, lowest budget %lluMB) -> %s\n",
                    f.reports, mv::focus_home_name(f.first.plan.home), mv::home_limit_name(f.first.plan.limit),
                    static_cast<unsigned long long>(f.first.lowest.budget / kMB),
                    verdict(pass, "a jumping budget flapped or went unsaid").c_str());
        check(pass, "watch: a jumping budget's lowest reading decides, said once");
        std::printf("ace gate focus-home-watch-jumping control: each reading alone, re-reports=%d -> %s\n", fc.reports,
                    control_verdict(fc.reports <= 1));
        check(fc.reports > 1, "watch control: each reading alone flaps with a jumping budget");
    }

    // The guard off or the memory not known: no watch (the caller starts none; a start without a budget arms none),
    // and a sample whose budget isn't known is skipped.
    {
        mv::HomeWatch w;
        const mv::HomeWatch::Sample unknownFirst{8840 * kMB, 0, 0};
        const mv::FocusHomePlan anchor;
        const mv::FocusHomePlan p = mv::plan_focus_home(kRunC.eyeW, kRunC.eyeH, kRunC.askedW, kRunC.askedH, kRunC.rooms,
                                                        kRunC.bytes, kNoLimit, &anchor);
        w.start(kRunC.eyeW, kRunC.eyeH, kRunC.askedW, kRunC.askedH, kRunC.rooms, kRunC.bytes, anchor, p, unknownFirst);
        const mv::HomeWatch::Sample full[] = {mem(12715, 12625)};
        const Fed f = feed(w, full, 20);
        mv::HomeWatch s;
        first_report(s, kRunC, mem(8840, 15227));
        const mv::HomeWatch::Sample unknown[] = {{12715 * kMB, 0, 0}};
        const Fed fs = feed(s, unknown, 20);
        mv::HomeWatch t;
        first_report(t, kRunC, mem(8840, 15227));
        t.stop();
        const Fed ft = feed(t, full, 20);
        const bool pass = !w.armed && f.reports == 0 && fs.reports == 0 && ft.reports == 0;
        std::printf("ace gate focus-home-watch-off: unknown at the report=%d, unknown samples=%d, stopped=%d -> %s\n",
                    f.reports, fs.reports, ft.reports, verdict(pass, "a re-report with no limit to watch").c_str());
        check(pass, "watch: the memory not known (or stopped: guard off) never re-reports");
    }

    // A size change restarts the watch (focus_home_frame's new report starts it again): a move counted before it
    // counts nothing after it.
    {
        const mv::HomeWatch::Sample full[] = {mem(12185, 12625)};
        mv::HomeWatch w;
        first_report(w, kRunC, mem(8840, 15227));
        Fed before = feed(w, full, 6);
        WatchRun r = kRunC;
        r.askedW = 4800;
        r.askedH = 3854;
        first_report(w, r, mem(8840, 15227));  // (the new size's first report: memory read as low as at the start)
        const Fed after = feed(w, full, 12);
        mv::HomeWatch c;
        first_report(c, kRunC, mem(8840, 15227));
        feed(c, full, 6);
        const Fed fc = feed(c, full, 12);  // (no restart: the count before the size change carried on)
        const bool pass = before.reports == 0 && after.reports == 1 && after.firstAt == 7 &&
                          after.first.plan.limit == mv::HomeLimit::kMemory && w.askedW == 4800;
        std::printf(
            "ace gate focus-home-watch-restart: 6 before=%d, after the size change re-report at sample %d (%d) -> "
            "%s\n",
            before.reports, after.firstAt, after.reports,
            verdict(pass, "the count carried over a size change").c_str());
        check(pass, "watch: a size change restarts the count");
        std::printf("ace gate focus-home-watch-restart control: no restart, re-report at sample %d -> %s\n", fc.firstAt,
                    control_verdict(fc.firstAt == 7));
        check(fc.firstAt == 1, "watch control: without the restart the first sample after the change reports");
    }

    // The figure a memory refusal prints: 3282x2634 per view at 42.77 bytes per pixel (eye 2076x1667, 0 MB free)
    // needs two views of 3328x2688.
    {
        const mv::FocusHomePlan p = mv::plan_focus_home(2076, 1667, 3282, 2634, 10, 42.77, 0);
        const uint64_t want = static_cast<uint64_t>(std::ceil(2.0 * 3328 * 2688 * 42.77));
        const double neededMB = p.neededBytes / double(kMB);
        const bool pass = p.limit == mv::HomeLimit::kMemory && p.home == mv::FocusHome::kSlice && p.sliceInstead &&
                          p.neededBytes == want && std::lround(neededMB) == 730;
        std::printf("ace gate focus-home-needed: 3282x2634 at 42.77 B/px limit=%s needed=%.1fMB (%llu bytes) -> %s\n",
                    mv::home_limit_name(p.limit), neededMB, static_cast<unsigned long long>(p.neededBytes),
                    verdict(pass, "the full companion's figure off").c_str());
        check(pass, "needed: the full companion 3328x2688 x2 x 42.77 B = 730 MB");
        // Past 8192: the figure is the size-limited companion's (what memory refused), never the asked one's.
        const mv::FocusHomePlan big = mv::plan_focus_home(500, 500, 16384, 8192, 1, 16, 0);
        check(big.neededBytes == bytes_of(8192, 4096, 16), "needed: past 8192 the size-limited companion's bytes");
        std::printf("ace gate focus-home-needed control: the drawn size's bytes=%llu -> %s\n",
                    static_cast<unsigned long long>(p.extraBytes), control_verdict(p.extraBytes == want));
        check(p.extraBytes != want, "needed control: the refused plan's own bytes are not the figure");
    }
}

// focus_size as it was before askedW/H (the rule kept bit for bit).
void old_focus_size(mv::Geometry& g, double scale, double scaleY) {
    if (!(scaleY > 0) || !std::isfinite(scaleY)) scaleY = scale;
    const double boxY = g.boxY > 0 ? g.boxY : g.box;
    double w = g.eyeW * g.box * scale, h = g.eyeH * boxY * scaleY;
    if (!std::isfinite(w) || !(w > 0)) w = 16;
    if (!std::isfinite(h) || !(h > 0)) h = 16;
    g.capped = false;
    const double fit = std::min(w > g.eyeW ? g.eyeW / w : 1.0, h > g.eyeH ? g.eyeH / h : 1.0);
    if (fit < 1.0) {
        w *= fit;
        h *= fit;
        g.capped = true;
    }
    w = std::clamp(w, 16.0, static_cast<double>(std::max<uint32_t>(16, g.eyeW)));
    h = std::clamp(h, 16.0, static_cast<double>(std::max<uint32_t>(16, g.eyeH)));
    auto even = [](double v) { return std::max<uint32_t>(16, static_cast<uint32_t>(v) & ~1u); };
    g.focusW = std::min(even(w), std::max<uint32_t>(16, g.eyeW & ~1u));
    g.focusH = std::min(even(h), std::max<uint32_t>(16, g.eyeH & ~1u));
}

void focus_size_checks() {
    const uint32_t eyes[][2] = {{2076, 1667}, {492, 474}, {858, 840}, {1001, 799}, {16, 16}, {7, 9}, {0, 0}};
    const double boxes[] = {0.05, 0.23, 0.5, 1.0};
    const double scales[] = {0.0, -1.0,  0.3,   1.0,          2.75,
                             6.0, 400.0, 1e300, std::nan(""), std::numeric_limits<double>::infinity()};
    int cases = 0, differ = 0, askedBad = 0;
    for (const auto& e : eyes)
        for (const double box : boxes)
            for (const double sx : scales)
                for (const double sy : {0.0, 1.5, std::nan("")}) {
                    mv::Geometry a, b;
                    a.eyeW = b.eyeW = e[0];
                    a.eyeH = b.eyeH = e[1];
                    a.box = b.box = box;
                    mv::focus_size(a, sx, sy);
                    old_focus_size(b, sx, sy);
                    ++cases;
                    differ += a.focusW != b.focusW || a.focusH != b.focusH || a.capped != b.capped;
                    // asked: even, at least 16, at least the focus size, and the focus size itself when not capped
                    askedBad +=
                        a.askedW % 2 || a.askedH % 2 || a.askedW < 16 || a.askedH < 16 ||
                        (!a.capped && e[0] >= 16 && e[1] >= 16 && (a.askedW != a.focusW || a.askedH != a.focusH)) ||
                        (a.capped && a.askedW < a.focusW && a.askedH < a.focusH);
                }
    std::printf("ace gate focus-home-asked: cases=%d focus-size-differs=%d asked-bad=%d -> %s\n", cases, differ,
                askedBad, verdict(!differ && !askedBad, "focus_size changed or asked size bad").c_str());
    check(!differ, "focus_size: focusW/H and capped bit-identical to the rule before askedW/H, every input");
    check(!askedBad, "focus_size: askedW/H even, at least 16, the focus size when uncapped, saturated");
    mv::Geometry g;
    g.eyeW = 2076;
    g.eyeH = 1667;
    g.box = 0.23;
    mv::focus_size(g, 2.75, 0);
    check(!g.capped && g.askedW == 1312 && g.askedH == 1054 && g.focusW == 1312,
          "focus_size: uncapped, asked = the focus size");
    mv::focus_size(g, 6.0, 0);
    check(g.capped && g.askedW == 2864 && g.focusW < g.askedW, "focus_size: capped, asked = the size before the cap");
    mv::focus_size(g, 1e300, 0);
    check(g.capped && g.askedW == 2147483646u && g.askedH == 2147483646u, "focus_size: a huge asked size saturates");
    // Control: the capped focus size isn't the asked one (why askedW/H is kept).
    mv::focus_size(g, 6.0, 0);
    std::printf("ace gate focus-home-asked control: capped focus=%u asked=%u -> %s\n", g.focusW, g.askedW,
                control_verdict(g.focusW == g.askedW));
    check(g.focusW != g.askedW, "focus_size control: a capped focus size loses the asked size");
}

// Focus textures ([experiment] ace_multiview_focus_textures): needed only when slice 1 can't hold the asked size; drawn
// at the asked size up to 8192 a view; made once a new size held 500 ms, again at once for rooms that came or went,
// let go when the size fits again; a failed creation asked again only after 300 frames or for another size.
void focus_textures_checks() {
    const bool need = mv::focus_textures_needed(64, 32, 96, 48) && mv::focus_textures_needed(64, 32, 64, 40) &&
                      !mv::focus_textures_needed(64, 32, 64, 32) && !mv::focus_textures_needed(0, 32, 96, 48);
    uint32_t w = 0, h = 0;
    bool limited = true;
    mv::focus_texture_size(97, 49, w, h, limited);
    const bool asked = w == 96 && h == 48 && !limited;
    mv::focus_texture_size(16384, 4096, w, h, limited);
    const bool big = w == 8192 && h == 2048 && limited;
    std::printf("ace gate focus-textures size: need=%d asked=%ux%u big=%ux%u -> %s\n", need, 96u, 48u, w, h,
                verdict(need && asked && big, "a size or the need wrong").c_str());
    check(need && asked && big, "focus textures: needed past the eye only; drawn as asked, 8192 a view at most");

    mv::FocusTexturesPlan p;
    // a drag: 80 -> 96 -> 128 within 500 ms, then held
    bool steps = p.step(true, 80, 40, 0, 1, false) == mv::TexAction::kKeep &&
                 p.step(true, 96, 48, 100, 2, false) == mv::TexAction::kKeep &&
                 p.step(true, 128, 64, 200, 3, false) == mv::TexAction::kKeep &&
                 p.step(true, 128, 64, 699, 4, false) == mv::TexAction::kKeep &&
                 p.step(true, 128, 64, 700, 5, false) == mv::TexAction::kMake;
    p.made(128, 64);
    steps = steps && p.step(true, 128, 64, 800, 6, false) == mv::TexAction::kKeep &&
            p.step(true, 128, 64, 810, 7, true) == mv::TexAction::kMake;  // (a room came: at once)
    // back to fitting: let go once it held
    steps = steps && p.step(false, 0, 0, 900, 8, false) == mv::TexAction::kKeep &&
            p.step(false, 0, 0, 1400, 9, false) == mv::TexAction::kDrop;
    p.dropped();
    // a failed creation: not asked again for 300 frames at that size; at once (once settled) for another
    steps = steps && p.step(true, 160, 80, 2000, 10, false) == mv::TexAction::kKeep &&
            p.step(true, 160, 80, 2500, 11, false) == mv::TexAction::kMake;
    const bool firstNotice = p.failed_at(160, 80, 2500);
    // (5 s, then 15 s, then 60 s apart; one notice per failed size; rooms or freed memory at once)
    steps = steps && firstNotice && p.step(true, 160, 80, 2600, 100, false) == mv::TexAction::kKeep &&
            p.step(true, 160, 80, 7499, 400, false) == mv::TexAction::kKeep &&
            p.step(true, 160, 80, 7500, 401, false) == mv::TexAction::kMake;
    const bool secondNotice = p.failed_at(160, 80, 7500);
    steps = steps && !secondNotice && p.step(true, 160, 80, 22499, 900, false) == mv::TexAction::kKeep &&
            p.step(true, 160, 80, 22500, 901, false) == mv::TexAction::kMake;
    p.failed_at(160, 80, 22500);
    p.failed_at(160, 80, 22500);
    steps = steps && p.step(true, 160, 80, 82499, 2000, false) == mv::TexAction::kKeep &&
            p.step(true, 160, 80, 82500, 2001, false) == mv::TexAction::kMake &&
            p.step(true, 160, 80, 82600, 2002, true) == mv::TexAction::kMake &&         // (rooms came or went)
            p.step(true, 160, 80, 82700, 2003, false, true) == mv::TexAction::kMake &&  // (usage dropped)
            p.step(true, 192, 96, 82800, 2004, false) == mv::TexAction::kKeep &&
            p.step(true, 192, 96, 83300, 2005, false) == mv::TexAction::kMake;
    // a growing set failed while a smaller one was in use: once after it is freed (frame 3000), then the waits
    const bool grow = p.failed_at(192, 96, 83300, 3000);
    steps = steps && grow && p.step(true, 192, 96, 83400, 2999, false) == mv::TexAction::kKeep &&
            p.step(true, 192, 96, 83500, 3000, false) == mv::TexAction::kMake &&
            p.step(true, 192, 96, 83600, 3001, false) == mv::TexAction::kKeep;  // (once only; then 5 s)
    std::printf(
        "ace gate focus-textures plan: drag_once, rooms_at_once, drop, retry 5/15/60 s, notice once a size, grow retry "
        "after free=%d -> %s\n",
        steps ? 1 : 0, verdict(steps, "a step wrong").c_str());
    check(steps,
          "focus textures: made once a size held, at once for rooms, let go when it fits, retried at growing "
          "intervals, one notice per failed size");
    // Control: without the settle time every step of a drag would make a set.
    mv::FocusTexturesPlan c;
    c.settleMs = 0;
    const bool control = c.step(true, 80, 40, 0, 1, false) == mv::TexAction::kKeep;
    std::printf("ace gate focus-textures plan control: no settle time, kept=%d -> %s\n", control,
                control_verdict(control));
    check(!control, "focus textures control: with no settle time a drag's first size is made");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    player_checks();
    fitting_checks();
    limit_checks();
    guard_checks();
    hysteresis_checks();
    bad_input_checks();
    watch_checks();
    focus_size_checks();
    focus_textures_checks();
    return test_result();
}
