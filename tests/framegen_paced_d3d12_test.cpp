// Offline check of the D3D12 paced frame generator's rules (layer/framegen_paced_d3d12/), without a device or a runtime:
// which frame a refresh shows and that a refresh never goes without a picture once one was shown (rules.h pick_newest),
// how long the presenter waits for a due frame given our queue's measured lateness (QueueDelay), which stand-in the game
// may draw into (free_stand_in), the order of the reasons that keep it off (engine.h decide), and which launches run it
// (hooks.h selected: the game's mod and the ini key, default core). Each check has a control with the rule broken.
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "games/identity_adapter.h"
#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "layer/framegen_paced_d3d12/memory.h"
#include "layer/framegen_paced_d3d12/rules.h"
#include "layer/state.h"
#include "test_util.h"

namespace {

namespace fg = simqvfr::layer::framegen_paced_d3d12;

void gate(const char* rung, bool ok, const std::string& values) {
    std::printf("framegen_paced_d3d12 gate %s: %s -> %s\n", rung, values.c_str(), ok ? "PASS" : "CHECK");
    check(ok, rung);
}
void control(const char* rung, bool failed, const std::string& values) {
    std::printf("framegen_paced_d3d12 gate %s control: %s -> %s\n", rung, values.c_str(),
                failed ? "FAIL as it must" : "PASSED (CHECK: the check can't fail)");
    check(failed, (std::string(rung) + " control").c_str());
}

// A presenter over made-up slots: the game finishes its frames late for a stretch (a slow queue); what does each slot
// show? `probeRule`: the probe's rule (nothing new done: no picture) instead of the engine's.
struct Shown {
    int blank = 0, back = 0, shown = 0;
};
Shown play(bool probeRule) {
    Shown out;
    std::vector<fg::Waiting> waiting;
    std::vector<int> frameOf;  // the frame number of each waiting one
    int current = -1, next = 0;
    for (int64_t slot = 1; slot <= 200; ++slot) {
        if (slot % 2 == 1) {  // the game starts a frame every other slot, due two slots later
            waiting.push_back({false, slot + 2});
            frameOf.push_back(next++);
        }
        // Finished two slots after it started, but from slot 60 to 110 the queue is slow: nothing finishes.
        for (size_t i = 0; i < waiting.size(); ++i)
            if (waiting[i].first + 0 <= slot && (slot < 60 || slot > 110)) waiting[i].finished = true;
        bool unfinished = false;
        const int take = fg::pick_newest(waiting, slot, unfinished);
        bool fresh = false;
        if (take >= 0) {
            const int f = frameOf[take];
            out.back += current >= 0 && f < current;
            current = f;
            fresh = true;
            waiting.erase(waiting.begin(), waiting.begin() + take + 1);
            frameOf.erase(frameOf.begin(), frameOf.begin() + take + 1);
        }
        const bool picture = current >= 0 && (!probeRule || fresh);
        if (current >= 0) out.blank += !picture;
        out.shown += picture;
    }
    return out;
}

void never_blank() {
    const Shown ok = play(false), probe = play(true);
    gate("never_blank", ok.blank == 0 && ok.back == 0 && ok.shown > 150,
         "slow queue for 50 slots: blank " + std::to_string(ok.blank) + ", went back " + std::to_string(ok.back) +
             ", with a picture " + std::to_string(ok.shown) + " of 200");
    control("never_blank", probe.blank > 0,
            "the probe's rule (no new copy, no picture): blank " + std::to_string(probe.blank));
}

// The newest due one that is finished; a rule that forgets "finished" would show a frame still being drawn.
int pick_ignoring_finished(const std::vector<fg::Waiting>& w, int64_t slot) {
    int take = -1;
    for (int i = 0; i < (int)w.size(); ++i)
        if (w[i].first <= slot) take = i;
    return take;
}

void pick_rule() {
    bool unfinished = false;
    const std::vector<fg::Waiting> w = {{true, 3}, {true, 5}, {false, 6}, {true, 9}};
    const int at6 = fg::pick_newest(w, 6, unfinished);
    gate("pick", at6 == 1 && unfinished,
         "slot 6 takes " + std::to_string(at6) + ", a due one unfinished " + std::to_string(unfinished));
    const int broken = pick_ignoring_finished(w, 6);
    control("pick", broken != 1, "\"finished\" left out: slot 6 takes " + std::to_string(broken));
}

void queue_delay() {
    fg::QueueDelay d;
    constexpr int64_t kMs = 1'000'000, kPeriod = 11'111'111;
    for (int i = 0; i < 90; ++i) d.add(i * kPeriod, (i % 20 == 0 ? 9 : 2) * kMs);  // mostly 2, one in 20 at 9
    const int64_t p90 = d.p90(), limit = d.pick_limit(0, kPeriod, 0.4);
    gate("queue_delay", p90 >= 2 * kMs && p90 <= 9 * kMs && limit == (int64_t)(0.4 * kPeriod) - p90,
         "p90 " + std::to_string(p90 / 1000) + " us, the pick's wait " + std::to_string(limit / 1000) + " us of " +
             std::to_string((int64_t)(0.4 * kPeriod) / 1000));
    fg::QueueDelay late;
    for (int i = 0; i < 20; ++i) late.add(i * kPeriod, 20 * kMs);  // later than the whole budget
    control("queue_delay", late.pick_limit(0, kPeriod, 0.4) != (int64_t)(0.4 * kPeriod),
            "our queue 20 ms late: the wait " + std::to_string(late.pick_limit(0, kPeriod, 0.4) / 1000) + " us");
    fg::QueueDelay old;
    old.add(0, 30 * kMs);
    old.add(2'000'000'000, 1 * kMs);  // two seconds later: the old sample is out of the window
    check(old.p90() == 1 * kMs, "queue delay: a sample older than a second is dropped");
}

void stand_ins() {
    std::vector<fg::StandIn> s = {{true, false, 5}, {false, true, 6}, {false, false, 9}};
    gate("stand_in", fg::free_stand_in(s, 9) == 2 && fg::free_stand_in(s, 8) == -1,
         "in a frame, published, copy at 9: free with our queue at 9 -> " + std::to_string(fg::free_stand_in(s, 9)) +
             ", at 8 -> " + std::to_string(fg::free_stand_in(s, 8)));
    control("stand_in", fg::free_stand_in(s, 8, true) == 2,
            "the read check dropped: at 8 -> " + std::to_string(fg::free_stand_in(s, 8, true)));
    std::vector<fg::StandIn> one = {{false, true, 3}};
    check(fg::free_stand_in(one, 3) == 0, "stand-in: a static swapchain's one image is free once read");
}

void reasons() {
    fg::Guards g;
    check(fg::decide(g) == fg::Block::Off, "decide: not wanted: off");
    g.wanted = true;
    check(fg::decide(g) == fg::Block::Starting, "decide: no frame yet: starting");
    g.started = true;
    check(fg::decide(g) == fg::Block::None, "decide: on");
    g.memory = false;
    check(fg::decide(g) == fg::Block::NoMemory, "decide: memory short: off, the density as it is");
    g.failed = true;
    check(fg::decide(g) == fg::Block::Failed, "decide: a presenter that never came back beats the rest");
}

class Asks final : public simqvfr::games::IdentityAdapter {
  public:
    explicit Asks(bool yes) : IdentityAdapter(nullptr), yes_(yes) {}
    bool framegen_paced_d3d12() const override { return yes_; }

  private:
    bool yes_;
};

std::wstring ini_with(const wchar_t* value) {
    const std::wstring path = temp_path((std::wstring(L"sqvfr_paced_d3d12_") + value + L".ini").c_str());
    WritePrivateProfileStringW(L"experiment", L"framegen_engine_d3d12", value, path.c_str());
    return path;
}

void selection() {
    const Asks yes(true), no(false);
    const std::wstring core = ini_with(L"core"), paced = ini_with(L"paced"), unset = ini_with(L"unset");
    WritePrivateProfileStringW(L"experiment", L"framegen_engine_d3d12", nullptr, unset.c_str());
    const bool pacedYes = fg::selected(paced.c_str(), &yes);
    const bool coreYes = fg::selected(core.c_str(), &yes);
    const bool pacedNo = fg::selected(paced.c_str(), &no);
    const bool unsetYes = fg::selected(unset.c_str(), &yes);
    const bool none = fg::selected(paced.c_str(), nullptr);
    gate("selected", pacedYes && !coreYes && !pacedNo && !unsetYes && !none,
         "paced+asks " + std::to_string(pacedYes) + ", core+asks " + std::to_string(coreYes) + ", paced+older mod " +
             std::to_string(pacedNo) + ", key unset+asks " + std::to_string(unsetYes) + ", no game " +
             std::to_string(none));
    // The control: a planted defect, a choice that ignores the key, must turn the key-at-core case on.
    fg::Faults f;
    f.selectIgnoresKey = true;
    fg::set_faults(f);
    const bool broken = fg::selected(core.c_str(), &yes);
    fg::set_faults({});
    control("selected", broken, "the key ignored: core+asks selected " + std::to_string(broken));

    // Not selected, the dispatch is left exactly as it was: every call reaches the runtime unchanged.
    simqvfr::layer::Dispatch d{};
    d.WaitFrame = reinterpret_cast<PFN_xrWaitFrame>(0x1111);
    d.EndFrame = reinterpret_cast<PFN_xrEndFrame>(0x2222);
    const simqvfr::layer::Dispatch before = d;
    simqvfr::layer::LiveSettings live;
    const bool wrappedCore = fg::wrap_if_selected(d, core.c_str(), &yes, live);
    const bool wrappedOlder = fg::wrap_if_selected(d, paced.c_str(), &no, live);
    const bool same = std::memcmp(&d, &before, sizeof(d)) == 0;
    gate("dispatch_unchanged", !wrappedCore && !wrappedOlder && same,
         "key core, and an older mod with the key at paced: wrapped " + std::to_string(wrappedCore || wrappedOlder) +
             ", the table byte for byte as before " + std::to_string(same));
    fg::set_faults(f);
    simqvfr::layer::Dispatch planted = before;
    fg::wrap_if_selected(planted, core.c_str(), &yes, live);
    fg::set_faults({});
    control(
        "dispatch_unchanged", std::memcmp(&planted, &before, sizeof(planted)) != 0,
        "the key ignored: the table changed " + std::to_string(std::memcmp(&planted, &before, sizeof(planted)) != 0));
    for (const std::wstring& file : {core, paced, unset}) DeleteFileW(file.c_str());
}

// The start's memory plan against the swapchains the layer really makes for three headsets, made here the way the layer
// makes them: the game's eye target at its own resolution setting (5% above what it was offered, which the plan can't
// know), the output through the layer's own sizing (quad/output_density.h, as quad_adopt_chain), the focus layer at the
// focus views' size, the menu and the overlay; each texture on D3D12's 64 KiB.
struct Headset {
    const char* name;
    fg::SessionShape shape;
};
uint64_t really_made(const fg::SessionShape& s, double gameScale) {
    std::vector<fg::ChainPlan> made;
    const double eyeW = s.outer * s.cropWidth + s.focus, eyeH = std::max(s.outer * s.cropHeight, s.focusHeight);
    made.push_back({"game", 2 * fg::scaled(s.nativeW, eyeW * gameScale), fg::scaled(s.nativeH, eyeH * gameScale)});
    double density = std::max({1.0, s.focus / s.focusFraction, s.focusHeight / s.focusY});
    const simqvfr::OutputChainSize o = simqvfr::output_chain_size(s.nativeW, s.nativeH, s.maxW, s.maxH,
                                                                  s.outputDensityMax, 0, density, 1, false, false);
    made.push_back({"output", 2 * o.eyeW, o.eyeH});
    if (s.focusLayer)
        made.push_back({"focus", 2 * fg::scaled(s.nativeW, s.focus), fg::scaled(s.nativeH, s.focusHeight)});
    made.push_back({"menu", s.panelW, s.panelH});
    made.push_back({"overlay", s.osdW, s.osdH});
    return fg::plan_bytes(made);
}
void memory_estimate() {
    fg::SessionShape base;
    base.panelW = 1024, base.panelH = 1072, base.osdW = 1344, base.osdH = 496;
    Headset pimax{"Pimax-like large eyes 5190x4168", base};
    pimax.shape.nativeW = 5190, pimax.shape.nativeH = 4168, pimax.shape.maxW = 16384, pimax.shape.maxH = 16384;
    pimax.shape.outer = 0.6, pimax.shape.focus = 0.35, pimax.shape.focusHeight = 0.35;
    Headset dense{"focus density 200%, 2888x2320", base};
    dense.shape.nativeW = 2888, dense.shape.nativeH = 2320, dense.shape.maxW = 16384, dense.shape.maxH = 16384;
    dense.shape.outputDensityMax = 200, dense.shape.outer = 0.5, dense.shape.focus = 0.7, dense.shape.focusHeight = 0.7;
    dense.shape.focusLayer = true;
    Headset little{"small eyes 1440x1600", base};
    little.shape.nativeW = 1440, little.shape.nativeH = 1600, little.shape.maxW = 8192, little.shape.maxH = 8192;
    little.shape.outer = 1.0, little.shape.focus = 0.35, little.shape.focusHeight = 0.35;
    bool all = true, oldOut = true;
    std::string text;
    for (const Headset& h : {pimax, dense, little}) {
        const double made = (double)really_made(h.shape, 1.05);
        const double plan = (double)fg::plan_bytes(fg::plan_session(h.shape));
        const double old = (double)fg::old_estimate(h.shape);
        const double off = plan / made - 1, oldOff = old / made - 1;
        all = all && off > -0.10 && off < 0.10;
        oldOut = oldOut && (oldOff <= -0.10 || oldOff >= 0.10);
        char line[200];
        std::snprintf(line, sizeof(line), "%s%s: made %.0f MB, planned %.0f (%+.0f%%), the old estimate %.0f (%+.0f%%)",
                      text.empty() ? "" : "; ", h.name, made / 1e6, plan / 1e6, 100 * off, old / 1e6, 100 * oldOff);
        text += line;
    }
    gate("memory_estimate", all, text);
    control("memory_estimate", oldOut, "the recommended-size estimate is off by 10% or more on every one");
}

void memory_rules() {
    check(fg::stand_ins_for(false, false) == 2, "memory: two stand-ins a swapchain");
    check(fg::stand_ins_for(true, false) == 1, "memory: one for a static image");
    check(fg::stand_ins_for(false, true) == 1, "memory: one each while memory is short");
    check(fg::texture_bytes(64, 32, 1, 4) == 65536 && fg::texture_bytes(1024, 1024, 1, 4) == 4194304,
          "memory: textures on 64 KiB");
}

// A frame far past its due slot is shown as drawn; one or two late ones still move on.
void move_limit() {
    const bool ok = fg::may_move(1) && fg::may_move(2) && fg::may_move(4) && !fg::may_move(5) && !fg::may_move(101);
    gate("move_limit", ok,
         "slots past due 1, 2, 4 moved: " + std::to_string(fg::may_move(1) && fg::may_move(2) && fg::may_move(4)) +
             "; 5 and 101 as drawn: " + std::to_string(!fg::may_move(5) && !fg::may_move(101)));
    // The control: the rule before it (any lateness moved on, capped by move_on) moves the frame 101 slots late; the
    // hook-up test's late_frame has the control through the whole engine (moveAnyLate).
    const auto before = [](int64_t past) { return past >= 0; };
    control("move_limit", before(101), "any lateness moved on: 101 slots past moved " + std::to_string(before(101)));
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    never_blank();
    pick_rule();
    queue_delay();
    stand_ins();
    reasons();
    selection();
    memory_estimate();
    memory_rules();
    move_limit();
    return test_result();
}
