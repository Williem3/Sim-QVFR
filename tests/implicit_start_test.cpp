// Offline check of the layer's implicit start (layer/implicit_start.h) and the gate that keeps it inert elsewhere
// (games/game.h current_game): the package paths for a package and a build folder, which process counts as a game with
// and without the launcher's variables, the run copy of the settings, and the built sim-qvfr.dll negotiated in a copy of
// this program named acs.exe (set up: run folder, settings, launch.txt, session log) and AssettoCorsaEVO.exe (nothing
// made anywhere).
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "games/ac/game.h"
#include "games/ace/game.h"
#include "games/lmu/game.h"
#include "games/rf2/game.h"
#include "layer/implicit_start.h"
#include "layer_chain.h"
#include "test_util.h"

using namespace simqvfr;
namespace fs = std::filesystem;
namespace implicit = simqvfr::layer::implicit;

namespace {

constexpr const wchar_t* kVariables[] = {L"SIM_QVFR_INI", L"SIM_QVFR_LOG", L"SIM_QVFR_RUNTIME_INFO", L"SIM_QVFR_SETTINGS",
                                         L"SIM_QVFR_LOG_LEVEL", L"SIM_QVFR_CHAIN", L"SIM_QVFR_LAUNCH"};

void put_file(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

std::wstring ini_value(const fs::path& ini, const wchar_t* section, const wchar_t* key) {
    wchar_t value[256] = {};
    GetPrivateProfileStringW(section, key, L"<none>", value, 256, ini.c_str());
    return value;
}

// Every file and folder under `root`, relative, sorted.
std::vector<std::wstring> listing(const fs::path& root) {
    std::vector<std::wstring> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        out.push_back(fs::relative(it->path(), root, ec).wstring());
    std::sort(out.begin(), out.end());
    return out;
}

// This program as `exe`, started with `arguments`, waited for; its exit code (-1: it didn't start).
int run_copy(const fs::path& exe, const std::wstring& arguments) {
    for (const wchar_t* v : kVariables)  // a start without the launcher: none of its variables
        SetEnvironmentVariableW(v, nullptr);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;  // the child's diagnostics in this program's output
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    for (HANDLE h : {si.hStdOutput, si.hStdError})
        SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    PROCESS_INFORMATION pi{};
    std::wstring command = L"\"" + exe.wstring() + L"\" " + arguments;
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi))
        return -1;
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}


// A thread of this process: its id and where it started (NtQueryInformationThread's Win32 start address).
struct ThreadInfo {
    DWORD id;
    uintptr_t start;
};

// This process's threads now, by ntdll's NtGetNextThread: this process's own list, in microseconds (a toolhelp
// snapshot walks every thread of the machine, ~60 ms).
std::vector<ThreadInfo> threads_now() {
    using Next = LONG(NTAPI*)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
    using Query = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    static const auto next = reinterpret_cast<Next>(GetProcAddress(ntdll, "NtGetNextThread"));
    static const auto query = reinterpret_cast<Query>(GetProcAddress(ntdll, "NtQueryInformationThread"));
    std::vector<ThreadInfo> out;
    HANDLE thread = nullptr, following = nullptr;
    while (next && next(GetCurrentProcess(), thread, THREAD_QUERY_INFORMATION, 0, 0, &following) == 0) {
        if (thread)
            CloseHandle(thread);
        thread = following;
        uintptr_t start = 0;
        if (query)
            query(thread, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr);
        out.push_back({GetThreadId(thread), start});
    }
    if (thread)
        CloseHandle(thread);
    return out;
}

bool has_thread(const std::vector<ThreadInfo>& threads, DWORD id) {
    return std::any_of(threads.begin(), threads.end(), [&](const ThreadInfo& t) { return t.id == id; });
}

// This process's threads once no thread has come for 300 ms (at most 5 s). Before the layer: the process's own start
// is over by then (the loader's parallel-load workers, a system DLL's asynchronous start), also on a loaded machine: a
// count taken at once missed those still coming and blamed the layer for them. After it: a thread the layer started
// late is still seen. A thread that ends meanwhile doesn't count: only one that comes resets the wait.
std::vector<ThreadInfo> threads_settled() {
    std::vector<ThreadInfo> now = threads_now();
    for (DWORD quiet = 0, waited = 0; quiet < 300 && waited < 5000; waited += 25) {
        Sleep(25);
        std::vector<ThreadInfo> next = threads_now();
        const bool came = std::any_of(next.begin(), next.end(), [&](const ThreadInfo& t) { return !has_thread(now, t.id); });
        quiet = came ? 0 : quiet + 25;
        now = std::move(next);
    }
    return now;
}

// The module a code address lies in (null: none).
HMODULE module_of(uintptr_t address) {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(address), &module);
    return module;
}

// "module+0xRVA" for a code address (a thread's start), "?" outside every module.
std::string where(uintptr_t address) {
    const HMODULE module = module_of(address);
    char path[MAX_PATH] = "?";
    if (module)
        GetModuleFileNameA(module, path, MAX_PATH);
    char out[MAX_PATH + 32];
    std::snprintf(out, sizeof(out), "%s+0x%llx", fs::path(path).filename().string().c_str(),
                  static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(module)));
    return out;
}

// The runtime below the layer, faked: every function it hands out is this one, an instance is made.
XrResult XRAPI_CALL fake_function() { return XR_SUCCESS; }
XrResult XRAPI_CALL fake_get_proc(XrInstance, const char*, PFN_xrVoidFunction* function) {
    *function = reinterpret_cast<PFN_xrVoidFunction>(&fake_function);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_create(const XrInstanceCreateInfo*, const XrApiLayerCreateInfo*, XrInstance* instance) {
    *instance = reinterpret_cast<XrInstance>(static_cast<uintptr_t>(0x5157));
    return XR_SUCCESS;
}

// The child's exit code for a run in which the only new threads were thread pool workers (kPoolWorkerOnly): the parent
// runs it once more (see the loop below).
constexpr int kPoolWorkerOnly = 64;

// The child for another OpenXR program (no game, no launcher): the layer negotiated and an instance made through it
// over a fake runtime. Exit code: 0 inert; bits set for what wasn't: 1 not loaded, 2 no instance, 4 a frame function
// not passed straight to the runtime, 8 a thread started, 16 d3d11's code changed (a hook), 32 dinput8.dll loaded (it
// starts two threads of its own at load, inputhost.dll's and a thread pool worker: the layer delay-loads it), 64 a
// thread pool worker came (ntdll's worker routine) and nothing else.
// A thread is one there after the layer's calls and not before, both lists taken once the process has settled
// (threads_settled). Each is named on stderr by where it started: a thread of the layer's own code starts in
// sim-qvfr.dll, one a system DLL starts in that DLL. A thread pool worker starts in ntdll whoever queued the work, and
// this program gets one now and then with no layer loaded at all (2026-12-09: about 1 in 500 runs of the child, with
// the layer and without it alike), hence bit 64 and its one rerun.
int other_program(const char* folder) {
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    const BYTE* entry = d3d11 ? reinterpret_cast<const BYTE*>(GetProcAddress(d3d11, "D3D11CreateDevice")) : nullptr;
    BYTE before[16] = {};
    if (entry)
        std::memcpy(before, entry, sizeof(before));
    const std::vector<ThreadInfo> threads = threads_settled();
    chain::Layer layer;
    std::string why;
    if (!chain::load(fs::path(folder).wstring(), "XR_APILAYER_SIM_qvfr", layer, why)) {
        std::fprintf(stderr, "  not loaded: %s\n", why.c_str());
        return 1;
    }
    int result = 0;
    XrApiLayerNextInfo next{};
    next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
    next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
    next.structSize = sizeof(next);
    strcpy_s(next.layerName, "XR_APILAYER_SIM_qvfr");
    next.nextGetInstanceProcAddr = &fake_get_proc;
    next.nextCreateApiLayerInstance = &fake_create;
    XrApiLayerCreateInfo info{};
    info.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO;
    info.structVersion = XR_API_LAYER_CREATE_INFO_STRUCT_VERSION;
    info.structSize = sizeof(info);
    info.nextInfo = &next;
    XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
    XrInstance instance = XR_NULL_HANDLE;
    if (XR_FAILED(layer.createApiLayerInstance(&create, &info, &instance)) || instance == XR_NULL_HANDLE)
        result |= 2;
    for (const char* name : {"xrEndFrame", "xrBeginFrame", "xrWaitFrame", "xrCreateSession", "xrLocateViews",
                             "xrCreateSwapchain", "xrPollEvent"}) {
        PFN_xrVoidFunction f = nullptr;
        if (XR_FAILED(layer.getInstanceProcAddr(instance, name, &f)) || f != reinterpret_cast<PFN_xrVoidFunction>(&fake_function))
            result |= 4;
    }
    Sleep(200);  // a thread it might start would show by now
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    bool poolWorker = false;
    for (const ThreadInfo& t : threads_settled())
        if (!has_thread(threads, t.id)) {
            const bool pool = module_of(t.start) == ntdll;
            poolWorker |= pool;
            std::fprintf(stderr, "  a thread came: %lu, started at %s%s\n", t.id, where(t.start).c_str(),
                         pool ? " (a thread pool worker)" : "");
            if (!pool)
                result |= 8;
        }
    if (entry && std::memcmp(before, entry, sizeof(before)) != 0)
        result |= 16;
    if (GetModuleHandleW(L"dinput8.dll"))
        result |= 32;
    return result == 0 && poolWorker ? kPoolWorkerOnly : result;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    // The child (a copy of this program under a game's name): the layer from the manifest folder argv[2], negotiated.
    if (argc > 2 && std::strcmp(argv[1], "--negotiate") == 0) {
        chain::Layer layer;
        std::string why;
        return chain::load(fs::path(argv[2]).wstring(), "XR_APILAYER_SIM_qvfr", layer, why) ? 0 : 3;
    }
    if (argc > 2 && std::strcmp(argv[1], "--other-program") == 0)
        return other_program(argv[2]);

    // The package's root: a package's layer\ folder's parent, a build folder itself.
    check(implicit::package_root(L"C:\\Sim-QVFR\\layer") == L"C:\\Sim-QVFR" &&
              implicit::package_root(L"C:\\Sim-QVFR\\Layer\\") == L"C:\\Sim-QVFR" &&
              implicit::package_root(L"E:\\repo\\build\\Release") == L"E:\\repo\\build\\Release",
          "implicit: the package root of a package's layer folder, and of a build folder");
    {
        const implicit::Paths p = implicit::paths_for(L"C:\\Sim-QVFR\\layer", L"ac", L"20261206-101112");
        check(p.root == L"C:\\Sim-QVFR" && p.settings == L"C:\\Sim-QVFR\\sim-qvfr.ini" &&
                  p.runFolder == L"C:\\Sim-QVFR\\games\\ac\\logs\\run-20261206-101112" &&
                  p.ini == L"C:\\Sim-QVFR\\games\\ac\\logs\\run-20261206-101112\\sim-qvfr.ini" &&
                  p.launchText == L"C:\\Sim-QVFR\\games\\ac\\logs\\run-20261206-101112\\launch.txt" &&
                  p.log == L"C:\\Sim-QVFR\\games\\ac\\logs\\session-20261206-101112.log" &&
                  p.runtimeInfo == L"C:\\Sim-QVFR\\runtime.ini",
              "implicit: a package's paths, as the launcher's own launch lays them out");
        const implicit::Paths b = implicit::paths_for(L"E:\\repo\\build\\Release", L"ac", L"20261206-101112");
        check(b.root == L"E:\\repo\\build\\Release" && b.settings == L"E:\\repo\\build\\Release\\sim-qvfr.ini" &&
                  b.log == L"E:\\repo\\build\\Release\\games\\ac\\logs\\session-20261206-101112.log" &&
                  b.runtimeInfo == L"E:\\repo\\build\\Release\\runtime.ini",
              "implicit: a build folder's paths (the launcher and the layer side by side)");
    }

    // The gate: without the launcher's variables only Assetto Corsa (externalStart) is a game; with them, any.
    check(games::gate_game(L"acs.exe", false) == &ac::kGame && games::gate_game(L"ACS.EXE", false) == &ac::kGame &&
              games::gate_game(L"acs.exe", true) == &ac::kGame,
          "gate: acs.exe is a game without the launcher's variables (and with them)");
    check(!games::gate_game(L"AssettoCorsaEVO.exe", false) && !games::gate_game(L"Le Mans Ultimate.exe", false) &&
              !games::gate_game(L"rFactor2.exe", false) && !games::gate_game(L"explorer.exe", false) &&
              !games::gate_game(nullptr, false),
          "gate: ACE, LMU, rF2 and any other process are no game without the launcher's variables");
    check(games::gate_game(L"AssettoCorsaEVO.exe", true) == &ace::kGame &&
              games::gate_game(L"Le Mans Ultimate.exe", true) == &lmu::kGame &&
              games::gate_game(L"rFactor2.exe", true) == &rf2::kGame && !games::gate_game(L"explorer.exe", true),
          "gate: with the launcher's variables they are, as before");
    check(implicit::start_game(L"acs.exe", false) == &ac::kGame && !implicit::start_game(L"acs.exe", true) &&
              !implicit::start_game(L"AssettoCorsaEVO.exe", false) && !implicit::start_game(L"rFactor2.exe", false),
          "implicit: the start runs in acs.exe without the launcher's variables only");
    check(ac::kGame.externalStart && !ace::kGame.externalStart && !lmu::kGame.externalStart && !rf2::kGame.externalStart &&
              std::wstring(ac::kGame.exeName) == L"acs.exe" && std::wstring(ac::kGame.steamAppId) == L"244210" &&
              std::wstring(ac::kGame.openComposite) == L"system\\x64\\openvr_api.dll" && ac::kGame.anyBuild,
          "games: Assetto Corsa's identity (externalStart, acs.exe, 244210, OpenComposite in system\\x64)");
    check(!games::current_game(), "gate: this test program is no game");

    const fs::path dir = temp_path(L"simqvfr-implicit-start-test");
    std::error_code ec;
    fs::remove_all(dir, ec);

    // The run copy of the settings: the launcher's ini, the game's own copy's keys over it when the launcher shows
    // another game, [launcher] game the game's.
    {
        const fs::path settings = dir / L"copy" / L"sim-qvfr.ini", into = dir / L"copy" / L"run.ini";
        put_file(settings, "[launcher]\r\ngame=lmu\r\n[experiment]\r\nmode=views4\r\nperiphery_scale=50\r\n[quad]\r\ngaze=1\r\n");
        check(implicit::copy_settings(settings.wstring(), L"ac", into.wstring()) &&
                  ini_value(into, L"experiment", L"periphery_scale") == L"50" && ini_value(into, L"launcher", L"game") == L"ac" &&
                  ini_value(into, L"quad", L"gaze") == L"1",
              "implicit: no copy of the game's yet: the launcher's settings as they are, the game named");
        put_file(dir / L"copy" / L"games" / L"ac" / L"sim-qvfr-ac.ini",
                 "[experiment]\r\nperiphery_scale=70\r\n[profiles]\r\ncurrent=Mine\r\n");
        check(implicit::copy_settings(settings.wstring(), L"ac", into.wstring()) &&
                  ini_value(into, L"experiment", L"periphery_scale") == L"70" &&
                  ini_value(into, L"experiment", L"mode") == L"views4" && ini_value(into, L"profiles", L"current") == L"Mine" &&
                  ini_value(into, L"launcher", L"game") == L"ac" && ini_value(settings, L"experiment", L"periphery_scale") == L"50",
              "implicit: the game's own copy over the launcher's settings, the launcher's ini untouched");
        put_file(settings, "[launcher]\r\ngame=ac\r\n[experiment]\r\nperiphery_scale=55\r\n");
        check(implicit::copy_settings(settings.wstring(), L"ac", into.wstring()) && read_text(into.wstring()) == read_text(settings.wstring()),
              "implicit: the launcher showing the game: its ini copied as it is");
        check(!implicit::copy_settings((dir / L"copy" / L"none.ini").wstring(), L"ac", (dir / L"copy" / L"none-run.ini").wstring()),
              "implicit: no launcher settings, no copy");
        // 2026-12-17 (Assetto Corsa's mod 0.9.23): Content Manager's start carries the ini's [launcher]
        // switches_reset_ac, the game's own copy laid over it or not; without it the mod counts neither DLSS nor frame
        // generation (an older copy's [dlss] on=1 turns nothing on).
        put_file(settings, "[launcher]\r\ngame=lmu\r\nswitches_reset_ac=1\r\n[dlss]\r\non=1\r\n");
        put_file(dir / L"copy" / L"games" / L"ac" / L"sim-qvfr-ac.ini", "[dlss]\r\non=0\r\n[experiment]\r\nframegen=0\r\n");
        const bool reset = implicit::copy_settings(settings.wstring(), L"ac", into.wstring()) &&
                           ini_value(into, L"launcher", L"switches_reset_ac") == L"1" && ini_value(into, L"dlss", L"on") == L"0";
        put_file(settings, "[launcher]\r\ngame=lmu\r\n[dlss]\r\non=1\r\n");
        put_file(dir / L"copy" / L"games" / L"ac" / L"sim-qvfr-ac.ini", "[dlss]\r\non=1\r\n");
        const bool older = implicit::copy_settings(settings.wstring(), L"ac", into.wstring()) &&
                           ini_value(into, L"launcher", L"switches_reset_ac") == L"<none>" && ini_value(into, L"dlss", L"on") == L"1";
        check(reset && older,
              "implicit: the run copy carries [launcher] switches_reset_ac=1 after the launcher's reset (its DLSS off), "
              "and none from an older launcher (its DLSS on=1 then not counted by the mod)");
        // 0.9.24: Assetto Corsa's switches its copy doesn't hold are off in the run copy, never the shown game's.
        const fs::path acCopy = dir / L"copy" / L"games" / L"ac" / L"sim-qvfr-ac.ini";
        const char* lmuShown =
            "[launcher]\r\ngame=lmu\r\nswitches_reset_ac=1\r\n[dlss]\r\non=1\r\n[experiment]\r\nframegen=1\r\n";
        const auto both = [&](const wchar_t* on, const wchar_t* fg) {
            return implicit::copy_settings(settings.wstring(), L"ac", into.wstring()) &&
                   ini_value(into, L"dlss", L"on") == on && ini_value(into, L"experiment", L"framegen") == fg &&
                   ini_value(into, L"launcher", L"switches_reset_ac") == L"1";
        };
        put_file(settings, lmuShown);
        fs::remove(acCopy, ec);
        const bool noCopy = both(L"0", L"0");
        put_file(acCopy, "[quad]\r\nsharpen_percent=30\r\n");
        const bool partial = both(L"0", L"0");
        put_file(acCopy, "[dlss]\r\non=1\r\n");
        const bool ownOn = both(L"1", L"0");
        put_file(settings,
                 "[launcher]\r\ngame=ac\r\nswitches_reset_ac=1\r\n[dlss]\r\non=1\r\n[experiment]\r\nframegen=1\r\n");
        const bool shown = both(L"1", L"1");
        check(noCopy && partial && ownOn && shown,
              "implicit: Assetto Corsa's run copy, LMU shown with both on: no copy, both 0; a copy without the keys, "
              "both 0; its copy's on=1 kept (framegen 0); Assetto Corsa itself shown: the ini's values kept");
        // Control: another game's run copy exactly as before (the ini, its copy's keys over it, [launcher] game).
        put_file(settings, lmuShown);
        const fs::path accCopy = dir / L"copy" / L"games" / L"acc" / L"sim-qvfr-acc.ini",
                       ref = dir / L"copy" / L"ref.ini";
        bool same = true;
        for (const bool withCopy : {false, true}) {
            fs::remove(accCopy, ec);
            if (withCopy) put_file(accCopy, "[quad]\r\nsharpen_percent=30\r\n");
            CopyFileW(settings.c_str(), ref.c_str(), FALSE);
            if (withCopy) WritePrivateProfileStringW(L"quad", L"sharpen_percent", L"30", ref.c_str());
            WritePrivateProfileStringW(L"launcher", L"game", L"acc", ref.c_str());
            same = same && implicit::copy_settings(settings.wstring(), L"acc", into.wstring()) &&
                   read_text(into.wstring()) == read_text(ref.wstring()) && ini_value(into, L"dlss", L"on") == L"1";
        }
        check(same,
              "implicit control: another game's run copy byte for byte as before (the shown game's [dlss] on=1 "
              "carried, with and without a partial copy)");
    }

    // The logs folder kept as a launch from the launcher keeps it (log_prune.h), at most kImplicitPruneMax removals a
    // start, the oldest first; only Sim-QVFR's own names, a run folder only emptied of a launch's own files.
    {
        const fs::path logs = dir / L"prune" / L"games" / L"ac" / L"logs";
        const auto stamp = [](int i) {
            wchar_t s[32];
            swprintf_s(s, L"202512%02d-%06d", 1 + i / 10, 100000 + i);
            return std::wstring(s);
        };
        for (int i = 0; i < 50; ++i) {
            put_file(logs / (L"session-" + stamp(i) + L".log"), "log");
            put_file(logs / (L"run-" + stamp(i)) / L"launch.txt", "launch");
            put_file(logs / (L"run-" + stamp(i)) / L"sim-qvfr.ini", "[launcher]\r\n");
        }
        put_file(logs / (L"run-" + stamp(0)) / L"mine.txt", "the player's");  // not a launch's: the folder stays
        put_file(logs / L"captures" / L"frame.png", "png");
        put_file(logs / L"session-old.log", "not a stamp");
        put_file(logs / L"hang-000001.dmp", "not a minidump");
        const PruneResult first = implicit::prune_logs(logs.wstring());
        const PruneResult second = implicit::prune_logs(logs.wstring());
        const PruneResult third = implicit::prune_logs(logs.wstring());
        int sessions = 0, runs = 0;
        for (fs::directory_iterator it(logs, ec), end; !ec && it != end; it.increment(ec)) {
            const std::wstring name = it->path().filename().wstring();
            sessions += name.rfind(L"session-2025", 0) == 0 ? 1 : 0;
            runs += name.rfind(L"run-2025", 0) == 0 ? 1 : 0;
        }
        char what[256];
        std::snprintf(what, sizeof(what), "implicit: pruned in bounded steps: %d (cut %d), %d (cut %d), %d removed",
                      first.removed, first.cut ? 1 : 0, second.removed, second.cut ? 1 : 0, third.removed);
        // 40 to go: the first start takes kImplicitPruneMax of them (one of those the run folder that stays), the next the rest.
        check(first.cut && first.removed == implicit::kImplicitPruneMax - 1 && !second.cut &&
                  first.removed + second.removed == 39 && third.removed == 0,
              what);
        check(sessions == 30 && runs == 31 && !fs::exists(logs / (L"session-" + stamp(19) + L".log")) &&
                  fs::exists(logs / (L"session-" + stamp(20) + L".log")) && fs::exists(logs / (L"run-" + stamp(20))) &&
                  !fs::exists(logs / (L"run-" + stamp(19))),
              "implicit: the newest 30 sessions and run folders kept, the oldest gone");
        check(fs::exists(logs / (L"run-" + stamp(0)) / L"mine.txt") &&
                  !fs::exists(logs / (L"run-" + stamp(0)) / L"launch.txt") && fs::exists(logs / L"captures" / L"frame.png") &&
                  fs::exists(logs / L"session-old.log") && fs::exists(logs / L"hang-000001.dmp"),
              "implicit: a run folder with a file of the player's kept (only the launch's files gone), captures and "
              "other names untouched, a dump without its signature left");
        check(implicit::prune_logs((dir / L"prune" / L"none").wstring()).removed == 0,
              "implicit: no logs folder, nothing done");
    }

    // The built layer in a package (layer\ beside the launcher's settings), negotiated by a copy of this program.
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const fs::path pkg = dir / L"pkg", layerDir = pkg / L"layer";
    fs::create_directories(layerDir);
    fs::copy_file(fs::path(self).parent_path() / L"sim-qvfr.dll", layerDir / L"sim-qvfr.dll", ec);
    put_file(layerDir / L"XR_APILAYER_SIM_qvfr.json",
             "{\"file_format_version\":\"1.0.0\",\"api_layer\":{\"name\":\"XR_APILAYER_SIM_qvfr\",\"library_path\":\".\\\\sim-qvfr.dll\","
             "\"api_version\":\"1.0\",\"implementation_version\":\"1\",\"disable_environment\":\"DISABLE_XR_APILAYER_SIM_qvfr\"}}");
    put_file(pkg / L"sim-qvfr.ini", "[launcher]\r\ngame=ace\r\ndebug_logs=2\r\n[experiment]\r\nmode=off\r\n");
    const fs::path games = dir / L"game";
    fs::create_directories(games);
    fs::copy_file(self, games / L"AssettoCorsaEVO.exe", ec);
    fs::copy_file(self, games / L"acs.exe", ec);
    const std::wstring arguments = L"--negotiate \"" + layerDir.wstring() + L"\"";

    const std::vector<std::wstring> before = listing(dir);
    check(run_copy(games / L"AssettoCorsaEVO.exe", arguments) == 0 && listing(dir) == before,
          "inert: ACE started without the launcher negotiates the layer and nothing is made anywhere");

    // Any other OpenXR program (registered implicitly, the layer loads in all of them): an instance made through the
    // layer, every frame function handed straight to the runtime, no thread, no hook, nothing written anywhere.
    for (const wchar_t* program : {L"SomeOpenXrApp.exe", L"AssettoCorsaEVO.exe", L"acs_x86.exe", L"Content Manager.exe"}) {
        fs::copy_file(self, games / program, fs::copy_options::overwrite_existing, ec);
        const std::wstring otherArguments = L"--other-program \"" + layerDir.wstring() + L"\"";
        // Only a thread pool worker came (64): once more, in a new process. The layer's own would come every time.
        const int first = run_copy(games / program, otherArguments);
        const int code = first == kPoolWorkerOnly ? run_copy(games / program, otherArguments) : first;
        const std::string what = "inert: " + fs::path(program).string() + " (not the game) passes straight through: code " +
                                 std::to_string(code) + (first != code ? " (run twice: a thread pool worker came the first time)" : "") +
                                 " (0: loaded, instance made, frame functions the runtime's, no thread, no hook, no dinput8)";
        check(code == 0, what.c_str());
    }
    check(listing(dir) == [&] {
        std::vector<std::wstring> l = before;
        for (const wchar_t* program : {L"SomeOpenXrApp.exe", L"acs_x86.exe", L"Content Manager.exe"})
            l.push_back((fs::path(L"game") / program).wstring());
        std::sort(l.begin(), l.end());
        return l;
    }(), "inert: nothing written anywhere by those programs (only the test's own copies of itself)");

    // Earlier races' logs (35 of each, older than any stamp now): the start keeps the newest 30 before adding its own.
    const fs::path logs = pkg / L"games" / L"ac" / L"logs";
    for (int i = 0; i < 35; ++i) {
        wchar_t s[32];
        swprintf_s(s, L"20251101-%06d", 100000 + i);
        put_file(logs / (std::wstring(L"session-") + s + L".log"), "log");
        put_file(logs / (std::wstring(L"run-") + s) / L"launch.txt", "launch");
    }
    check(run_copy(games / L"acs.exe", arguments) == 0, "implicit: acs.exe negotiates the layer");
    fs::path run, session;
    int oldSessions = 0, oldRuns = 0;
    for (fs::directory_iterator it(logs, ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring name = it->path().filename().wstring();
        oldSessions += name.rfind(L"session-2025", 0) == 0 ? 1 : 0;
        oldRuns += name.rfind(L"run-2025", 0) == 0 ? 1 : 0;
        if (name.rfind(L"run-", 0) == 0 && name > run.filename().wstring())
            run = it->path();
        else if (name.rfind(L"session-", 0) == 0 && name > session.filename().wstring())
            session = it->path();
    }
    check(oldSessions == 30 && oldRuns == 30 && run.filename().wstring().rfind(L"run-2025", 0) != 0,
          "implicit: the start kept the newest 30 earlier sessions and run folders, then added its own");
    check(!run.empty() && !session.empty() &&
              run.filename().wstring().substr(4) + L".log" == session.filename().wstring().substr(8),
          "implicit: a run folder and its session log, paired by their stamp");
    check(ini_value(run / L"sim-qvfr.ini", L"launcher", L"game") == L"ac" &&
              ini_value(run / L"sim-qvfr.ini", L"experiment", L"mode") == L"off",
          "implicit: the settings copied into the run folder, for the game");
    const std::string launch = read_text((run / L"launch.txt").wstring());
    check(launch.find("implicit start") != std::string::npos && launch.find("acs.exe") != std::string::npos &&
              launch.find("sim_qvfr_tests.exe") != std::string::npos && launch.find("rights:") != std::string::npos,
          "implicit: launch.txt says implicit start, the game, who started it and its rights");
    const std::string log = read_text(session.wstring());
    check(log.find("debug level") != std::string::npos && log.find("implicit start: Assetto Corsa") != std::string::npos &&
              log.find("Loader negotiated") != std::string::npos,
          "implicit: the session log at debug level ([launcher] debug_logs), the start's line first, then the layer's");
    check(log.find("implicit start: logs folder kept to the newest 30 sessions") != std::string::npos &&
              log.find("10 removed") != std::string::npos &&
              log.find("implicit start: detailed logs ([launcher] debug_logs): every start logs in detail") != std::string::npos,
          "implicit: the log says what the pruning removed, and that detailed logs aren't counted down here");
    const std::string last = "] process ending: the game exited by itself\r\n";  // DllMain's, the real DLL in a program
    check(log.size() > last.size() && log.compare(log.size() - last.size(), last.size(), last) == 0,
          "implicit: a game that exits by itself says so, as its log's last line");
    check(!fs::exists(layerDir / L"logs") && !fs::exists(pkg / L"logs"), "implicit: nothing logged beside the layer");

    fs::remove_all(dir, ec);
    return test_result();
}
