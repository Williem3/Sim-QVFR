// Frame generation with live eyes (engine/multiview/framegen_live.h), pure: who holds the launch size, an eye's copy
// from its list's region, the jitter's size, the switching frame, and the sizes of textures made on a thread of their
// own (at most one being made, the newest wanted next, never more than two sizes alive), each with its control.
#include <algorithm>
#include <cstdio>
#include <vector>

#include "engine/multiview/framegen_live.h"
#include "test_util.h"

namespace {

using simqvfr::mv12::SizeKey;
using simqvfr::mv12::SizePlan;
constexpr const char* kName = "framegen_live";

void holds() {
    std::printf(" who holds the launch size\n");
    using simqvfr::mv12::framegen_holds_live;
    const bool ok = framegen_holds_live(true, false) && !framegen_holds_live(true, true) &&
                    !framegen_holds_live(false, false) && !framegen_holds_live(false, true);
    std::printf("%s gate holds: core engine=%d paced engine=%d off=%d -> %s\n", kName, framegen_holds_live(true, false),
                framegen_holds_live(true, true), framegen_holds_live(false, false), ok ? "PASS" : "CHECK");
    check(ok, "frame generation holds the launch size only when its engine can't take live sizes");
    const bool old = true;  // (the rule before: frame generation on holds, whatever the engine)
    std::printf("%s gate holds control: the old rule under the paced engine holds=%d -> %s\n", kName, old,
                old != framegen_holds_live(true, true) ? "FAIL as it must" : "CHECK");
    check(old != framegen_holds_live(true, true), "the control: the old rule would hold under the paced engine");
}

void copies() {
    std::printf(" an eye's copy from its list's region\n");
    using simqvfr::mv12::fg_live_copy;
    const uint32_t base[3][2] = {{2000, 0}, {2000, 0}, {2000, 0}};  // (the right eye of a double-wide target)
    const float uv[2] = {2000, 1600}, px[2] = {1, 1};
    // DLAA, pixels: the region 1000 x 800 of a 2000 x 1600 launch eye.
    const auto dlaa = fg_live_copy(2000, 1600, base, px, false, 2000, 1600, 1000, 800, true);
    // FSR, uv: the told scale by the share too.
    const auto fsr = fg_live_copy(2000, 1600, base, uv, true, 2000, 1600, 1000, 800, true);
    const auto launch = fg_live_copy(2000, 1600, base, px, false, 2000, 1600, 0, 0, true);
    const auto core = fg_live_copy(2000, 1600, base, px, false, 2000, 1600, 1000, 800, false);
    const bool ok = dlaa.live && dlaa.w == 1000 && dlaa.h == 800 && dlaa.base[1][0] == 1000 && dlaa.scale[0] == 1 &&
                    fsr.scale[0] == 1000 && fsr.scale[1] == 800 && !launch.live && launch.w == 2000 && !core.live &&
                    core.w == 2000 && core.base[1][0] == 2000;
    std::printf(
        "%s gate copies: dlaa %ux%u base %u scale %.0f; fsr scale %.0f,%.0f; launch size %ux%u; core engine %ux%u -> "
        "%s\n",
        kName, dlaa.w, dlaa.h, dlaa.base[1][0], dlaa.scale[0], fsr.scale[0], fsr.scale[1], launch.w, launch.h, core.w,
        core.h, ok ? "PASS" : "CHECK");
    check(ok, "the copy's size, bases and uv scale by the region's share, only with live eyes taken");
    // Control: the region not taken (the mod's launch values used as they are): the copy reaches past the region.
    const auto wrong = fg_live_copy(2000, 1600, base, px, false, 2000, 1600, 0, 0, true);
    const bool fails = !(wrong.w == 1000 && wrong.base[1][0] == 1000);
    std::printf("%s gate copies control: fault=region_not_taken %ux%u base %u -> %s\n", kName, wrong.w, wrong.h,
                wrong.base[1][0], fails ? "FAIL as it must" : "CHECK");
    check(fails, "the control: without the region the copy is the launch rect");
    uint32_t w = 0, h = 0;
    simqvfr::mv12::fg_jitter_size(2000, 1600, 1000, 800, true, w, h);
    const bool jl = w == 1000 && h == 800;
    simqvfr::mv12::fg_jitter_size(2000, 1600, 1000, 800, false, w, h);
    check(jl && w == 2000 && h == 1600,
          "the jitter in the region's texels with live eyes taken, else the launch eye's");
    check(simqvfr::mv12::fg_size_switched(1000, 800, 1024, 800) &&
              !simqvfr::mv12::fg_size_switched(1000, 800, 1000, 800) &&
              !simqvfr::mv12::fg_size_switched(0, 0, 1000, 800),
          "the switching frame: a size other than the copy before's (not the first)");
}

// 20 sizes asked one after the other, a frame each; the worker's make takes 2 frames, the old size is read for 3 more.
struct Run {
    int aliveMax = 0, makes = 0;
    SizeKey last, inUse;
};
Run sizes_run(bool rule) {
    SizePlan plan(rule);
    Run r;
    struct Job {
        SizeKey key;
        int frames;
    };
    std::vector<Job> jobs;
    std::vector<int> letGo;  // frames left until a size let go is read no more
    for (int frame = 0; frame < 80; ++frame) {
        const SizeKey want = frame < 20 ? SizeKey{1000u + 16u * frame, 800u, 1} : r.last;
        if (frame < 20) r.last = want;
        // the worker: a job done after 2 frames
        for (size_t i = 0; i < jobs.size();)
            if (--jobs[i].frames <= 0) {
                const SizeKey done = jobs[i].key;
                jobs.erase(jobs.begin() + static_cast<long>(i));
                if (plan.current().any()) letGo.push_back(3);
                if (plan.made(done, true)) jobs.push_back({plan.to_make(), 2}), ++r.makes;
            } else {
                ++i;
            }
        for (size_t i = 0; i < letGo.size();)
            if (--letGo[i] <= 0) {
                letGo.erase(letGo.begin() + static_cast<long>(i));
                plan.freed();
            } else {
                ++i;
            }
        if (plan.ask(want) == SizePlan::Ask::Start) jobs.push_back({plan.to_make(), 2}), ++r.makes;
        r.aliveMax = std::max(r.aliveMax, plan.alive());
    }
    r.inUse = plan.current();
    return r;
}

void sizes() {
    std::printf(" sizes made on a thread of their own\n");
    const Run r = sizes_run(true);
    const bool ok = r.aliveMax <= 2 && r.inUse == r.last && r.makes < 20;
    std::printf("%s gate sizes_20: changes=20 alive_max=%d makes=%d newest_in_use=%d -> %s\n", kName, r.aliveMax,
                r.makes, r.inUse == r.last, ok ? "PASS" : "CHECK (sizes piled up, or not the newest in the end)");
    check(ok, "20 changes in a row: never more than two sizes alive, the newest one in use in the end");
    const Run c = sizes_run(false);
    const bool fails = c.aliveMax > 2;
    std::printf("%s gate sizes_20 control: fault=no_rule alive_max=%d makes=%d -> %s\n", kName, c.aliveMax, c.makes,
                fails ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(fails, "the control: without the rule sizes pile up");
    // A size that can't be made: shown twice (Failed) until another one is asked.
    SizePlan p;
    const SizeKey a{1000, 800, 1}, b{900, 720, 1};
    const bool started = p.ask(a) == SizePlan::Ask::Start;
    p.made(a, false);
    const bool failed = p.ask(a) == SizePlan::Ask::Failed, other = p.ask(b) == SizePlan::Ask::Start;
    check(started && failed && other, "a size that couldn't be made: not asked again until another size is wanted");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    holds();
    copies();
    sizes();
    return test_result();
}
