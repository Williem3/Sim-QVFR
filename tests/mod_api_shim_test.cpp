// Offline check of a first-party game mod's shim (src/mod_api/core_shim.cpp) against older cores' host tables: what
// bind takes and refuses, its log lines, and every service it forwards answering its default where the core's table
// ends or its entry is null, never reading past the table's size. Its own program: the shim defines the same functions
// as the core (log_line, the hooks, ...), so it can't sit in the one test program, which links the core.
#include <windows.h>
#include <d3d11.h>

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/engine/code_patch.h"
#include "../src/engine/context_hooks.h"
#include "../src/engine/dxbc_patch.h"
#include "../src/engine/framegen_wanted.h"
#include "../src/engine/multi_view_shaders.h"
#include "../src/engine/nvapi_stereo.h"
#include "../src/games/game_notice.h"
#include "../src/games/qvfr_off.h"
#include "../src/log.h"
#include "../src/mod_api/core_shim.h"
#include "../src/probe/aftermath.h"
#include "../src/probe/d3d11_capture.h"
#include "../src/probe/frame_parts.h"
#include "../src/probe/gpu_load.h"
#include "../src/probe/hang_watch.h"
#include "../src/probe/pass_census.h"
#include "../src/quad/car_lighting.h"
#include "../src/quad/eye_off.h"
#include "../src/quad/showcase.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

std::vector<std::string> lines;
void capture_log(int32_t, const char* message) { lines.emplace_back(message ? message : ""); }

// Stands in for every entry past a table's size: a shim that reads that far calls it.
int beyondCalls = 0;
int64_t past_the_table() {
    ++beyondCalls;
    return 0;
}

// The end of `field` in the table: a host table cut there is one of a core that had entries up to it.
#define SQVFR_END_OF(field) static_cast<std::uint32_t>(offsetof(SqvfrHost, field) + sizeof(SqvfrHost::field))

// A host table of `size` bytes: header filled, entries null (log the capture, when asked), every pointer-sized slot
// past `size` holding past_the_table. Lives for the process (the shim keeps the pointer).
const SqvfrHost* cut_table(std::uint32_t size, bool withLog, std::uint32_t abi = SQVFR_ABI_VERSION) {
    auto* t = new SqvfrHost{};
    t->size = size;
    t->abi = abi;
    t->gameId = "testgame";
    t->modId = "testmod";
    if (withLog)
        t->log = capture_log;
    auto* bytes = reinterpret_cast<unsigned char*>(t);
    void* poison = reinterpret_cast<void*>(&past_the_table);
    for (std::size_t at = (size + sizeof(void*) - 1) / sizeof(void*) * sizeof(void*);
         at + sizeof(void*) <= sizeof(SqvfrHost); at += sizeof(void*))
        std::memcpy(bytes + at, &poison, sizeof poison);
    return t;
}

// Every service the shim forwards, each checked for the answer its header documents without the core.
void every_service_answers_its_default(const char* when) {
    using namespace simqvfr;
    std::printf("  services at their defaults: %s\n", when);
    check(!framegen_wanted(L"none.ini"), "framegen_wanted: false");
    log_line("a line nobody takes");
    logf("a line nobody takes: %d", 1);
    logd("a debug line nobody takes: %d", 1);
    check(!log_debug(), "log_debug: false");
    check(!games::qvfr_off(games::QvfrOffReason::Rendering, "test"), "qvfr_off: false");
    games::qvfr_off_test_load(L"none.ini");
    check(!games::qvfr_off_test_start() && !games::qvfr_off_test_due() && games::qvfr_off_test_value() == 0,
          "qvfr_off_test: off");
    games::test_label_set("title", "line");
    games::game_notice("title", "line", 1000);
    check(log_directory().empty() && captures_directory().empty() && core_directory().empty(), "folders: empty");
    frame_part_add(FramePart::menu, 1);
    check(d3d11_capture_armed() == 0, "d3d11_capture_armed: 0");
    context_hooks::Observers observers;
    check(!context_hooks::install(nullptr, 0, observers), "context_hooks::install: refused");
    check(!context_hooks::retarget(nullptr), "context_hooks::retarget: false");
    context_hooks::rescan();
    context_hooks::uninstall();
    check(!context_hooks::installed(), "context_hooks::installed: false");
    { context_hooks::Bypass bypass; }
    const nvapi::Support s = nvapi::query(nullptr);
    check(!s.loaded && !s.singlePassStereo && !s.xyzw && !s.multiView && s.status == 0, "nvapi::query: nothing");
    check(nvapi::set_two_views(nullptr, true, true, 0) == -1, "nvapi::set_two_views: -1");
    check(std::strcmp(nvapi::status_name(0), "unknown") == 0, "nvapi::status_name: unknown");
    dxbc::SecondView converted;
    ID3D11VertexShader* shader = nullptr;
    check(nvapi::create_second_view_shader(nullptr, converted, &shader) == -1 && !shader,
          "nvapi::create_second_view_shader: -1");
    check(!aftermath::built() && !aftermath::enable_dumps() && !aftermath::attach(nullptr, nullptr, false) &&
              !aftermath::marking(),
          "aftermath: off");
    aftermath::mark(1);
    aftermath::set_marker_names(nullptr);
    aftermath::after_removal(0);
    aftermath::detach();
    hang_watch_on_fire(nullptr);
    check(!gpu_load_latest().valid, "gpu_load_latest: none");
    check(!stock_wanted(), "stock_wanted: false");
    set_stock_active(false);
    note_scene_frame();
    check(eye_off() == kEyeOffNone, "eye_off: both eyes on");
    check(car_lighting_current_bits() == car_lighting_bits(CarLighting{}), "car lighting: the defaults");
    check(!mvs::mvr_probe_install(L"none.ini", true, true), "mvr_probe_install: false");
    mvs::mvr_probe_device(nullptr);
    mvs::mvr_probe_shader_observer(nullptr);
    mvs::mvr_probe_position_twins(true);
    mvs::mvr_probe_own_pixel_loads(true);
    mvs::mvr_probe_tint_rows(true);
    mvs::mvr_probe_cb_rows(true);
    mvs::mvr_probe_screen_mark_twins(true);  // (LMU's dash digits: no sqvfr.screen_marks on an older core)
    check(!mvs::mvr_probe_screen_mark_twins_available(),
          "mvr_probe_screen_mark_twins: none on an older core, nothing "
          "called");
    mvs::mvr_probe_frame_end();
    check(!mvs::mvr_probe_usable() && !mvs::mvr_probe_instanced() && mvs::mvr_probe_instanced_layouts() == 0 &&
              !mvs::mvr_probe_layouts_to_check() && mvs::mvr_probe_layout_generation() == 0 &&
              mvs::mvr_shader_generation() == 0 && mvs::mvr_pixel_shader_generation() == 0,
          "multi-view shader counts: 0");
    const mvs::MvrProbeStats st = mvs::mvr_probe_stats();
    check(mvs::mvr_probe_yebis_copies() == 0 && mvs::mvr_probe_final_blits() == 0 && st.yebisCopies == 0 &&
              st.yebisComposites == 0 && st.finalBlits == 0,
          "multi-view counters: 0");
    check(mvs::mvr_probe_backend() == mvs::MvrBackend::none, "mvr_probe_backend: none");
    const std::uint8_t anchor[1] = {0x90};
    check(module_base() == 0 && !code_matches(0, anchor, 1) && !code_write(0, anchor, 1) &&
              !code_redirect(0, anchor, 1, anchor, 1) && vtable_slot(0) == 0 && !vtable_slot_replace(0, 0, nullptr) &&
              !readable(anchor, 1) && !hook_function(nullptr, nullptr, nullptr) && !unhook_function(nullptr) &&
              !minhook_ready("test"),
          "game code: unavailable");
    check(hook_create(nullptr, nullptr, nullptr) == 2 && hook_enable(nullptr) == 2 && hook_disable(nullptr) == 2 &&
              hook_remove(nullptr) == 2 && hook_queue_enable(nullptr) == 2 && hook_apply_queued() == 2 &&
              std::strcmp(hook_status_name(0), "MH_ERROR_NOT_INITIALIZED") == 0,
          "hooks: MinHook's not initialized");
    check(!pass_census_installed(), "pass_census_installed: false");
    pass_census_barrier_after_next_dispatch();
    const int left[4] = {}, width[4] = {};
    pass_census_set_view_columns(left, width);
    check(beyondCalls == 0, "no entry past the table's size was called");
}

// A full table's services: the core's own answers pass through (stubs that say they were asked).
int stubLogs = 0;
void stub_log(int32_t, const char*) { ++stubLogs; }
int32_t stub_one() { return 1; }
int32_t stub_eye_off() { return 1; }
int32_t stub_qvfr_off(const SqvfrHost*, int32_t, const char*) { return 1; }
int32_t stub_qvfr_off_test(int32_t when) { return when == SQVFR_QVFR_OFF_TEST_VALUE ? 7 : 1; }
int32_t stub_backend() { return SQVFR_MVS_BACKEND_NVAPI; }
int32_t stub_two_views(void*, int32_t, int32_t, uint32_t) { return 0; }
const char* stub_status_name(int32_t) { return "stub"; }
const wchar_t* stub_dir() { return L"C:\\stub"; }
uint64_t stub_count(int32_t what) { return what == SQVFR_MVS_COUNT_SHADER_GENERATION ? 5 : 0; }

}  // namespace

int main() {
    using sqvfr_shim::kOldestHostSize;
    // The table Sim-QVFR 2.0.0 to 2.0.3 shipped (tests/sdk_abi1_snapshot_v2.0.1's SqvfrHost: 312 bytes on x64): the
    // first entry appended after it starts where the shim's minimum ends.
    check(kOldestHostSize == offsetof(SqvfrHost, multi_view_shaders_slots), "the minimum ends at 2.0.0's last entry");
    check(kOldestHostSize == 312, "the minimum is 2.0.0's 312 bytes");

    // Before bind: every service answers its default.
    every_service_answers_its_default("before bind");
    check(sqvfr_shim::bound_host() == nullptr, "nothing bound");

    // Refused: no table, another ABI, a table older than 2.0.0 (each historical end before it). Logged with the sizes.
    check(!sqvfr_shim::bind(nullptr), "no table: refused");
    lines.clear();
    check(!sqvfr_shim::bind(cut_table(sizeof(SqvfrHost), true, SQVFR_ABI_VERSION + 1)) && lines.empty(),
          "another ABI: refused, without a line (its layout isn't this one)");
    struct Cut {
        const char* name;
        std::uint32_t size;
    };
    const Cut older[] = {
        {"the first table (to extension)", SQVFR_END_OF(extension)},
        {"2026-11-27 (to qvfr_off_test)", SQVFR_END_OF(qvfr_off_test)},
        {"2026-11-28 (to fixation_metres)", SQVFR_END_OF(fixation_metres)},
    };
    for (const Cut& c : older) {
        lines.clear();
        const bool bound = sqvfr_shim::bind(cut_table(c.size, true));
        const std::string expected = "testmod: this core's host table is " + std::to_string(c.size) +
                                     " bytes, shorter than Sim-QVFR 2.0.0's 312: the mod refuses this core";
        std::printf("  %s, %u bytes: %s\n    %s\n", c.name, c.size, bound ? "bound" : "refused",
                    lines.empty() ? "(no line)" : lines[0].c_str());
        check(!bound && lines.size() == 1 && lines[0] == expected,
              "a pre-2.0.0 table: refused, one line with its size");
        check(sqvfr_shim::bound_host() == nullptr, "a refused table isn't bound");
    }
    {
        lines.clear();
        auto* t = const_cast<SqvfrHost*>(cut_table(SQVFR_END_OF(fixation_metres), true));
        t->modId = "";
        sqvfr_shim::bind(t);
        check(lines.size() == 1 && lines[0].rfind("testgame: ", 0) == 0, "no mod id: the game's id names the line");
    }

    // Taken: every historical end from 2.0.0's on; shorter than this mod's table, one line saying so.
    const Cut taken[] = {
        {"2.0.0 to 2.0.3 (to framegen_wanted)", SQVFR_END_OF(framegen_wanted)},
        {"2026-12-06 multi-view (to view_rect_in_image)", SQVFR_END_OF(view_rect_in_image)},
        {"2026-12-06 compare (to compare_regions)", SQVFR_END_OF(compare_regions)},
        {"2026-12-06 compare back (to save_region)", SQVFR_END_OF(save_region)},
        {"2026-12-06 widening, 2.0.4 (to texture_widened)", SQVFR_END_OF(texture_widened)},
        {"2026-12-12 focus mask mesh (to focus_mask_mesh)", SQVFR_END_OF(focus_mask_mesh)},
        {"2026-12-12 vectors (to vectors_make)", SQVFR_END_OF(vectors_make)},
        {"2026-12-16 upscaler (to upscale_stop)", SQVFR_END_OF(upscale_stop)},
    };
    for (const Cut& c : taken) {
        lines.clear();
        const SqvfrHost* t = cut_table(c.size, true);
        const bool bound = sqvfr_shim::bind(t);
        std::printf("  %s, %u bytes: %s\n    %s\n", c.name, c.size, bound ? "bound" : "refused",
                    lines.empty() ? "(no line)" : lines[0].c_str());
        check(bound && sqvfr_shim::bound_host() == t, "a table from 2.0.0's on: bound");
        if (c.size < sizeof(SqvfrHost)) {
            const std::string expected = "testmod: this core's host table is " + std::to_string(c.size) +
                                         " bytes, the mod was built for " + std::to_string(sizeof(SqvfrHost)) +
                                         ": entries beyond it answer their defaults";
            check(lines.size() == 1 && lines[0] == expected, "shorter than the mod's: one line with both sizes");
        } else {
            check(lines.empty(), "the mod's own size: no line");
        }
    }

    // The shortest table taken, every entry null (log too) and the slots past it poisoned: each service its default.
    beyondCalls = 0;
    check(sqvfr_shim::bind(cut_table(kOldestHostSize, false)), "2.0.0's table, entries null: bound");
    every_service_answers_its_default("2.0.0's table, entries null");

    // The full table as today: the core's answers come through, and bind says nothing.
    auto* full = const_cast<SqvfrHost*>(cut_table(sizeof(SqvfrHost), false));
    full->log = stub_log;
    full->log_debug_on = stub_one;
    full->log_dir = full->captures_dir = full->core_dir = stub_dir;
    full->framegen_wanted = stub_one;
    full->eye_off = stub_eye_off;
    full->qvfr_off = stub_qvfr_off;
    full->qvfr_off_test = stub_qvfr_off_test;
    full->multi_view_shaders_backend = stub_backend;
    full->multi_view_shaders_count = stub_count;
    full->nvapi_set_two_views = stub_two_views;
    full->nvapi_status_name = stub_status_name;
    full->d3d11_hooks_installed = stub_one;
    stubLogs = 0;
    check(sqvfr_shim::bind(full) && stubLogs == 0, "the full table: bound, no line");
    using namespace simqvfr;
    check(framegen_wanted(L"none.ini") && log_debug() && eye_off() == 1 &&
              games::qvfr_off(games::QvfrOffReason::Rendering, "test") && games::qvfr_off_test_start() &&
              games::qvfr_off_test_value() == 7 && mvs::mvr_probe_backend() == mvs::MvrBackend::nvapi &&
              mvs::mvr_shader_generation() == 5 && nvapi::set_two_views(nullptr, true, true, 0) == 0 &&
              std::strcmp(nvapi::status_name(0), "stub") == 0 && context_hooks::installed() &&
              log_directory() == L"C:\\stub" && core_directory() == L"C:\\stub",
          "the full table: the core's answers");
    logd("a debug line: %d", 1);
    log_line("a line");
    check(stubLogs == 2, "the full table: lines go to the core's log");

    // Control: the rule before (a table at least the mod's own size) refuses 2.0.0's table, the fault fixed here.
    const bool oldRuleTakes2_0_0 = SQVFR_END_OF(framegen_wanted) >= sizeof(SqvfrHost);
    std::printf("core shim gate older-cores control: old rule on 2.0.0's %u bytes takes=%d -> %s\n",
                SQVFR_END_OF(framegen_wanted), oldRuleTakes2_0_0 ? 1 : 0,
                oldRuleTakes2_0_0 ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
    std::printf("core shim gate older-cores: refused=%zu taken=%zu minimum=%zu built=%zu failures=%d -> %s\n",
                sizeof(older) / sizeof(older[0]), sizeof(taken) / sizeof(taken[0]), kOldestHostSize,
                sizeof(SqvfrHost), failures, failures ? "CHECK (failures above)" : "PASS");
    return failures ? 1 : 0;
}
