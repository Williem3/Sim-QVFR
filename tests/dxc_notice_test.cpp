// Offline check of the shader compiler's notice (engine/multiview/dxc_notice.cpp) and the loader's report
// (dxil_rewrite.cpp dxc_load), each in a child process of its own (the loader runs once a process): with a damaged
// dxcompiler.dll as the only place (SIM_QVFR_DXC_DIR + SIM_QVFR_DXC_DIR_ONLY), the loader's line names the place, the
// file and what is wrong, and two refused twins give one notice on the headset's card and one log line. Control: the
// shader compiler's real folder: loaded, no notice.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "engine/dxil_rewrite.h"
#include "engine/multiview/dxc_notice.h"
#include "games/game_notice.h"
#include "log.h"
#include "test_util.h"

namespace {

namespace fs = std::filesystem;

// The child: the loader, then two twins refused (dxc_twin_refused, what twins.cpp and live_consts.cpp call), the
// notices counted.
int child() {
    const simqvfr::dxil::DxcStatus& d = simqvfr::dxil::dxc_load();
    // (two twins refused, by what twins.cpp and live_consts.cpp call: the notice by the loader's answer, either way)
    simqvfr::mv12::impl::dxc_twin_refused();
    simqvfr::mv12::impl::dxc_twin_refused();
    unsigned seen = 0;
    simqvfr::games::GameNotice n;
    int notices = 0;
    std::wstring title;
    while (simqvfr::games::game_notice_take(seen, n)) ++notices, title = n.title;
    simqvfr::logf("dxc notice test child: compiler %d, notices %d, title %s", d.compiler ? 1 : 0, notices,
                  title.empty() ? "none" : "Focus view off");
    return 0;
}

DWORD run_child(const fs::path& log, const std::wstring& dxcDir, bool only) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", log.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_DXC_DIR", dxcDir.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_DXC_DIR_ONLY", only ? L"1" : nullptr);
    std::wstring command = L"\"" + std::wstring(exe) + L"\" dxc_notice_test child";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 0xFFFFFFFF;
    if (WaitForSingleObject(pi.hProcess, 60000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 0xFFFFFFFE);
    DWORD code = 0xFFFFFFFD;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    SetEnvironmentVariableW(L"SIM_QVFR_DXC_DIR_ONLY", nullptr);
    return code;
}
int count_of(const std::string& text, const char* needle) {
    int n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
    return n;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[argc - 1], "child") == 0) return child();
    const fs::path dir = temp_path(L"simqvfr-dxc-notice-test");
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"damaged", ec);
    {
        std::ofstream junk(dir / L"damaged" / L"dxcompiler.dll", std::ios::binary);
        junk << "not a DLL";
    }
    const fs::path log = dir / L"missing.log";
    const DWORD code = run_child(log, (dir / L"damaged").wstring(), true);
    const std::string text = read_text(log.wstring());
    const int loaderLines = count_of(text, "dxil rewrite: no dxcompiler.dll found: ");
    const bool named = text.find("SIM_QVFR_DXC_DIR: ") != std::string::npos &&
                       text.find("dxcompiler.dll not a DLL (damaged)") != std::string::npos &&
                       text.find("Sim-QVFR's folder: none") != std::string::npos;
    const int noticeLines = count_of(text, "d3d12 multiview: shader compiler missing: ");
    const bool oneNotice =
        text.find("dxc notice test child: compiler 0, notices 1, title Focus view off") != std::string::npos;
    const bool ok = code == 0 && loaderLines == 1 && named && noticeLines == 1 && oneNotice;
    std::printf(
        "dxc notice gate missing: child exit 0x%08lX; the loader's line %d (place, file and why named=%d); the "
        "notice's line %d and headset notices 1=%d after two refused twins -> %s\n",
        static_cast<unsigned long>(code), loaderLines, named ? 1 : 0, noticeLines, oneNotice ? 1 : 0,
        ok ? "PASS" : "CHECK");
    check(ok, "dxc notice: the compiler missing is named with its place and file, and said once a session");
    if (!ok) std::printf("%s\n", text.c_str());
    // Control: the folder the parent's own loader found (the shader compiler there): loaded, no notice.
    const simqvfr::dxil::DxcStatus& mine = simqvfr::dxil::dxc_load();
    if (!mine.compiler) {
        std::puts("note no dxcompiler.dll on this PC for the control: not run");
        check(false, "dxc notice: the control's shader compiler found");
        return test_result();
    }
    const fs::path logOk = dir / L"there.log";
    const DWORD codeOk = run_child(logOk, mine.folder, true);
    const std::string textOk = read_text(logOk.wstring());
    const bool loaded = textOk.find("dxil rewrite: shader compiler: ") != std::string::npos &&
                        textOk.find("dxc notice test child: compiler 1, notices 0, title none") != std::string::npos &&
                        count_of(textOk, "shader compiler missing") == 0;
    std::printf(
        "dxc notice gate missing control: the compiler's own folder, exit 0x%08lX, loaded and no notice=%d -> %s\n",
        static_cast<unsigned long>(codeOk), loaded ? 1 : 0, loaded ? "FAIL as it must" : "CHECK");
    check(codeOk == 0 && loaded, "dxc notice: the control: with the compiler there, no notice");
    return test_result();
}
