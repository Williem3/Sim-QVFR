// The test's entry: the pairs tool for a shader dump and the order the checks run in.
#include "multiview/common.h"
#include "multiview/logic_pure.h"
#include "multiview/post_logic.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/focus_aa_logic.h"
#include "multiview/focus_aa_jitter_fsr.h"
#include "multiview/warp_shared_logic.h"
#include "multiview/ghost_mask_cache.h"
#include "multiview/service.h"
#include "multiview/leave_out_logic.h"
#include "multiview/sky_eye_logic.h"
#include "crash_print.h"

int sim_qvfr_test_failures = 0;  // (test_util.h, SIM_QVFR_TEST_SHARED_COUNT: the one count of all the files)

namespace {
// The parts, each a section of the gates (CMakeLists.txt registers one ctest test per part, the same names: the
// d3d12_multiview_parts check compares the two lists).
constexpr const char* kParts[] = {"logic",        "service", "screen-masks", "screen-ao", "screen-tiles",
                                  "screen-reads", "sky-a",   "sky-b",        "sky-c",     "sky-d"};
const char* part = nullptr;  // (--part: this process's; null: every part)
std::map<std::string, double> sectionMs;
std::string sectionNow;
std::chrono::steady_clock::time_point sectionFrom;
void section_end() {
    if (sectionNow.empty()) return;
    sectionMs[sectionNow] +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sectionFrom).count();
    sectionNow.clear();
}
}  // namespace

bool mv12test::section(const char* name) {
    bool known = false;
    for (const char* p : kParts) known = known || std::strcmp(p, name) == 0;
    if (!known) {
        std::printf("d3d12 multiview parts: section \"%s\" is in no part -> CHECK\n", name);
        check(false, "parts: every section of gates is in a part");
        return true;  // (run here: never lost)
    }
    if (part && std::strcmp(part, name) != 0) return false;
    if (sectionNow != name) section_end(), sectionNow = name, sectionFrom = std::chrono::steady_clock::now();
    return true;
}

// --check-parts <names...>: the parts ctest runs are exactly this program's parts, each once.
int check_parts(int argc, char** argv, int from) {
    std::map<std::string, int> seen;
    for (int i = from; i < argc; ++i) ++seen[argv[i]];
    bool ok = true;
    for (const char* p : kParts) ok = ok && seen[p] == 1;
    ok = ok && seen.size() == std::size(kParts);
    std::printf("d3d12 multiview gate parts: %zu part(s) registered, %zu in the test -> %s\n", seen.size(),
                std::size(kParts),
                ok ? "PASS" : "CHECK (CMakeLists.txt's parts differ from tests/multiview/main.cpp's)");
    std::map<std::string, int> wrong = {{"logic", 1}};
    bool caught = true;
    for (const char* p : kParts) caught = caught && wrong[p] == 1;
    std::printf("d3d12 multiview gate parts control: one part registered -> %s\n",
                !caught ? "FAIL as it must" : "CHECK (the control didn't fail)");
    return ok && !caught ? 0 : 1;
}

// --pairs <shaders folder> <session log>: a game's stereo pipelines as a shader_dump run logged them ("shader dump: pso
// P vs H ps H"), each pair's twin shaders made (no cache): the F1a rewrite on the game's own shaders (local only).
int pairs(const std::filesystem::path& folder, const std::filesystem::path& logFile) {
    std::ifstream in(logFile);
    std::string line;
    std::map<std::string, std::string> seen;  // vs+ps -> outcome
    std::map<std::string, int> reasons;
    int ok = 0, refused = 0;
    auto read = [&](const std::string& h, std::vector<uint8_t>& out) {
        std::ifstream f(folder / (h + ".dxil"), std::ios::binary);
        out.assign(std::istreambuf_iterator<char>(f), {});
        return !out.empty();
    };
    while (std::getline(in, line)) {
        const size_t at = line.find("shader dump: pso ");
        if (at == std::string::npos) continue;
        char pso[32] = {}, vs[64] = {}, ps[64] = {};
        if (sscanf_s(line.c_str() + at, "shader dump: pso %31s vs %63s ps %63s", pso, 32u, vs, 64u, ps, 64u) != 3)
            continue;
        const std::string key = std::string(vs) + "+" + ps;
        if (seen.count(key)) continue;
        std::vector<uint8_t> v, p;
        if (!read(vs, v)) continue;
        if (std::strcmp(ps, "-") != 0) read(ps, p);
        const D3D12_SHADER_BYTECODE vb{v.data(), v.size()}, pb{p.data(), p.size()};
        if (!mv::is_stereo_vs(vb)) {
            seen[key] = "not stereo";
            continue;
        }
        const mv::TwinShaders t = mv::twin_shaders(vb, pb, 999, 0, L"");
        seen[key] = t.why.empty() ? "ok" : t.why;
        if (t.why.empty()) {
            ++ok;
        } else {
            ++refused;
            ++reasons[t.why.substr(0, 140)];
        }
    }
    for (const auto& [why, n] : reasons) std::printf("  refused %3d: %s\n", n, why.c_str());
    std::printf("d3d12 multiview gate F1a pairs: stereo pipelines (distinct VS+PS) %d, twins ok %d, refused %d -> %s\n",
                ok + refused, ok, refused, ok + refused > 0 && !refused ? "PASS" : "CHECK (see the refusals)");
    return refused || !ok ? 1 : 0;
}

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    if (argc > 3 && std::strcmp(argv[1], "--pairs") == 0) return pairs(argv[2], argv[3]);
    if (argc > 1 && std::strcmp(argv[1], "--check-parts") == 0) return check_parts(argc, argv, 2);
    if (argc > 2 && std::strcmp(argv[1], "--part") == 0) part = argv[2];
    const auto started = std::chrono::steady_clock::now();
    auto times = [&] {  // (each section's time, and the process's)
        section_end();
        for (const auto& [name, ms] : sectionMs)
            std::printf("d3d12 multiview part %s: %.1f s\n", name.c_str(), ms / 1000);
        std::printf("d3d12 multiview parts: %s took %.1f s\n", part ? part : "every part",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    };
    {  // (this process's own log, its id in the name: copies run at once never count each other's lines)
        wchar_t lp[MAX_PATH];
        const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_LOG", lp, MAX_PATH);
        if (n > 0 && n < MAX_PATH - 16) {
            const std::wstring own = std::wstring(lp) + L"-" + std::to_wstring(GetCurrentProcessId()) + L".log";
            DeleteFileW(own.c_str());  // (an earlier run with the same id left its lines there: read as this run's)
            SetEnvironmentVariableW(L"SIM_QVFR_LOG", own.c_str());
        }
    }
    simqvfr::log_async(false);                 // (every line in the test's log, also when a check ends the run)
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // (every printed line out, also when the run ends abruptly)
    install_crash_print();
    if (section("logic")) {
        logic_checks();
        post_logic_checks();
        dlss_logic_checks();
        focus_quality_logic_checks();
        validate_logic_checks();
        vram_logic_checks();
        doubling_logic_checks();
        focus_aa_logic_checks();
        focus_aa_mv_checks();
        msaa_patch_checks();
        msaa_resolve_again_checks();
        focus_aa_strict_checks();
        carried_state_checks();
        state_book_checks();
        focus_aa_jitter_checks();
        focus_quality_jitter_checks();
        focus_aa_offset_jitter_checks();
        focus_aa_pick_checks();
        fsr_smoke_checks();
        placement_checks();
        root_checks();
        leave_out_logic_checks();
        sky_eye_logic_checks();
    }
    if (!dxil::dxc_load().compiler) {
        std::puts("note no dxcompiler.dll (SIM_QVFR_DXC_DIR or the Windows SDK): the service run skipped");
        times();
        return test_result();
    }
    if (section("logic")) {
        signature_checks();
        live_declared_checks();
        mask_cache_checks();
        mask_logic_checks();
        ghost_logic_checks();
        ghost_depth_checks();
    }
    // (every part but the logic's: the service's device and session, then its sections; each part's process passes
    // every section's name, so a section in no part is caught)
    if (!part || std::strcmp(part, "logic") != 0) service_checks();
    if (section(
            "service")) {  // With ace_multiview_focus_upscale=0 the gate isn't run (nor its lines said). Control: the key on.
        const int lines0 = log_count("focus upscale: gate:");
        mv::set_focus_quality_keys(false, true, true);
        uint64_t runsOff = 0, runsOn = 0;
        const float offShare = mv::comp_share_for_tests(0.5f, runsOff) + mv::comp_share_for_tests(1.0f, runsOff);
        const int linesOff = log_count("focus upscale: gate:") - lines0;
        mv::set_focus_quality_keys(true, true, true);
        (void)mv::comp_share_for_tests(0.5f, runsOn);
        const bool ok = offShare == 2.0f && runsOff == 0 && linesOff == 0;
        std::printf(
            "d3d12 multiview gate focus upscale key off: shares %.2f (two calls), gate runs %llu, lines %d -> %s\n",
            offShare, static_cast<unsigned long long>(runsOff), linesOff, ok ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate focus upscale key off control: the key on, gate runs %llu -> %s\n",
                    static_cast<unsigned long long>(runsOn), runsOn == 1 ? "FAIL as it must" : "CHECK");
        check(ok && runsOn == 1, "focus quality: with the upscale key off the gate isn't run");
    }
    std::error_code gone;  // (this process's own caches: proc_temp)
    std::filesystem::remove_all(proc_temp(L"mv12-twin-cache"), gone);
    std::filesystem::remove_all(proc_temp(L"mv12-mask-cache"), gone);
    times();
    const int result = test_result();
    // With GPU-based validation on, the process's static teardown faults after every check has passed (the service's
    // device and queues released after the debug layer's own teardown); skipped, the result as it is.
    std::fflush(stdout);
    std::quick_exit(result);
}
