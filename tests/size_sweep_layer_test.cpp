// The scripted size sweep's layer entry points (layer/live_ini.cpp size_sweep_session_start, size_sweep_tick,
// size_sweep_session_end; layer/config.cpp views4_sizes): with the key off, or no ini, or the layer's four views off,
// nothing happens and views4_sizes answers as the ini says; the density override changes the density alone and, back
// at 0, leaves it exactly as before; a session's end with nothing swept changes nothing.
#include <windows.h>

#include <string>

#include "dev_build.h"
#include "layer/config.h"
#include "layer/layer.h"
#include "log.h"
#include "test_util.h"

using namespace simqvfr::layer;

namespace {

bool same(const simqvfr::layer::Views4Sizes& a, const simqvfr::layer::Views4Sizes& b) {
    return a.outer == b.outer && a.density == b.density && a.focus == b.focus && a.focusHeight == b.focusHeight &&
           a.fromEyeScale == b.fromEyeScale;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring ini = temp_path(L"simqvfr-size-sweep-layer-test.ini");
    DeleteFileW(ini.c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"150", ini.c_str());
    WritePrivateProfileStringW(L"experiment", L"periphery_scale", L"60", ini.c_str());
    const Views4Sizes before = views4_sizes(ini.c_str(), 0.35, 0.30);
    size_sweep_density(250);
    const Views4Sizes swept = views4_sizes(ini.c_str(), 0.35, 0.30);
    size_sweep_density(0);
    const Views4Sizes after = views4_sizes(ini.c_str(), 0.35, 0.30);
    check(same(before, after) && close_to(before.density, 1.5, 1e-9) && close_to(swept.density, 2.5, 1e-9) &&
              close_to(swept.focus, 2.5 * 0.35, 1e-9) && swept.outer == before.outer,
          "views4_sizes: the override changes the density alone; at 0 the ini's sizes exactly as before");

    // No ini: the entry points do nothing.
    const std::wstring kept = live.ini;
    live.ini.clear();
    size_sweep_session_start();
    size_sweep_tick();
    size_sweep_session_end();
    check(same(views4_sizes(ini.c_str(), 0.35, 0.30), before), "the sweep's entry points without an ini: nothing");

    // The key at 0, then set with the layer's four views off: nothing armed, nothing applied, one line why.
    live.ini = ini;
    const bool views4 = experiment.views4;
    experiment.views4 = false;
    const size_t logStart = read_text(simqvfr::log_file()).size();
    size_sweep_session_start();
    size_sweep_tick();
    WritePrivateProfileStringW(L"experiment", L"size_sweep", L"5", ini.c_str());
    size_sweep_session_start();
    for (int i = 0; i < 10; ++i)
        size_sweep_tick();
    size_sweep_session_end();
    const std::string log = read_text(simqvfr::log_file()).substr(logStart);
    // A release build ignores the key before it looks at the four views (live_ini.cpp): its line says so instead.
    const char* why = simqvfr::kDevBuild ? "size sweep: [experiment] size_sweep=5: not run:"
                                         : "size sweep: [experiment] size_sweep=5 ignored: development builds only";
    check(same(views4_sizes(ini.c_str(), 0.35, 0.30), before) && log.find(why) != std::string::npos &&
              log.find("size sweep: armed") == std::string::npos && log.find("size sweep: step") == std::string::npos,
          "the sweep off, or its key set with the four views off: nothing armed or applied, one line why");
    experiment.views4 = views4;
    live.ini = kept;
    DeleteFileW(ini.c_str());
    return test_result();
}
