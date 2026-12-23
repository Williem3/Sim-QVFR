// launcher_state_test: whose a crash was and safe mode, and what the action bar says after Launch.
#include "common.h"

#include <dbghelp.h>

namespace {

// A minidump of this process at an access violation of its own (MiniDumpWriteDump with the exception), at `path`.
// (dbghelp loaded here, not linked: the one test program's other tests check it never loads in their processes)
volatile int* volatile nowhere = nullptr;
decltype(&MiniDumpWriteDump) writeDump = nullptr;
LONG dump_here(EXCEPTION_POINTERS* p, const wchar_t* path) {
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION e{GetCurrentThreadId(), p, FALSE};
        if (writeDump)
            writeDump(GetCurrentProcess(), GetCurrentProcessId(), f, MiniDumpNormal, &e, nullptr, nullptr);
        CloseHandle(f);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}
bool fault_into_dump(const wchar_t* path) {
    if (HMODULE dbghelp = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        writeDump = reinterpret_cast<decltype(&MiniDumpWriteDump)>(GetProcAddress(dbghelp, "MiniDumpWriteDump"));
    __try {
        *nowhere = 1;
    } __except (dump_here(GetExceptionInformation(), path)) {
        return true;
    }
    return false;
}

}  // namespace

namespace launcher_state_test_impl {

// Whose a crash was (crash_blame.h), what the action bar says of it, and safe mode (safe_mode.h).
void crash_blame_checks() {
    // The layer's log: the mod that loaded and the guard's fault.
    const std::string log =
        "[10:00:00.100] game: Test Game's mod loaded from E:\\pkg\\mods\\hello\\sqvfr-mod-hello.dll: third-party (approved "
        "by hash), ABI 1, its table 400 bytes\n"
        "[10:00:05.000] mod: hello faulted in frame_end (exception 0xC0000005 at sqvfr-mod-hello.dll+0x1a2b0): it is off "
        "for the rest of this session, the game runs on without it\n"
        "[10:00:05.001] mod: hello faulted in frame_end (exception 0xC000001D at sqvfr-mod-hello.dll+0x10): second\n";
    const LayerModLog l = read_layer_mod_log(log);
    check(l.modPath == L"E:\\pkg\\mods\\hello\\sqvfr-mod-hello.dll" && l.trust == "third-party",
          "crash blame: the log's loaded mod and its trust");
    check(l.guard.known() && l.guard.modId == "hello" && l.guard.entry == "frame_end" && l.guard.code == 0xC0000005 &&
              l.guard.module == L"sqvfr-mod-hello.dll" && l.guard.offset == 0x1a2b0 && !l.guard.ours,
          "crash blame: the guard's first fault, whole");
    const LayerModLog ours = read_layer_mod_log(
        "mod: hello faulted in qvfr_start (exception 0xC0000005 at sim-qvfr.dll+0x99, Sim-QVFR's own code, called by "
        "the mod): it is off\n");
    check(ours.guard.ours && ours.guard.module == L"sim-qvfr.dll" && ours.guard.offset == 0x99,
          "crash blame: a fault in sim-qvfr.dll during a mod's call is marked ours");
    check(!read_layer_mod_log("game: Test Game's mod hello left out of this launch (safe mode, ...)\n").guard.known() &&
              read_layer_mod_log("game: Test Game's mod hello left out of this launch (safe mode, ...)\n").safeModeMod ==
                  L"hello",
          "crash blame: the log's safe-mode line");

    std::vector<BlameMod> mods(2);
    mods[0] = {L"hello", L"Hello", L"0.1.0", L"Ann", L"https://example.org/hello", L"E:\\pkg\\mods\\hello", true, false};
    mods[1] = {L"scs", L"SCS games", L"1.0", L"Sim-QVFR", L"", L"E:\\pkg\\mods\\scs", false, false};
    CrashFault f;
    f.from = CrashFault::From::Windows;
    f.module = L"E:\\pkg\\mods\\hello\\sqvfr-mod-hello.dll";
    f.code = 0xC0000005;
    CrashBlame b = blame_fault(f, mods);
    check(b.owner == CrashOwner::TheirMod && b.mod.id == L"hello" && b.moduleName == L"sqvfr-mod-hello.dll",
          "crash blame: a fault in a community mod's DLL is its author's");
    {
        CrashBlame patched = b;
        patched.mod.patchesGameCode = true;
        check(blame_text(patched).find(L"which patches game code") != std::wstring::npos &&
                  blame_text(b).find(L"patches") == std::wstring::npos,
              "crash blame: the report says a mod patches game code");
    }
    check(blame_text(b).find(L"community mod Hello v0.1.0 by Ann") != std::wstring::npos &&
              blame_text(b).find(L"https://example.org/hello") != std::wstring::npos,
          "crash blame: the report line names the mod, its version, author and link");
    f.module = L"E:\\pkg\\mods\\scs\\sim-qvfr-scs.dll";
    check(blame_fault(f, mods).owner == CrashOwner::OurMod, "crash blame: our own mod's fault is ours");
    f.module = L"E:\\pkg\\layer\\sim-qvfr.dll";
    check(blame_fault(f, mods).owner == CrashOwner::Core, "crash blame: sim-qvfr.dll is ours");
    f.module = L"C:\\Windows\\System32\\DriverStore\\nvwgf2umx.dll";
    check(blame_fault(f, mods).owner == CrashOwner::Other, "crash blame: a driver's fault is nobody's here");
    f.module = L"E:\\pkg\\mods\\hello2\\x.dll";
    check(blame_fault(f, mods).owner == CrashOwner::Other, "crash blame: a folder that only starts with a mod's isn't it");
    check(blame_fault(l.guard, mods).owner == CrashOwner::TheirMod, "crash blame: the guard's fault in a community mod");
    check(blame_fault(ours.guard, mods).owner == CrashOwner::Core, "crash blame: the guard's fault in our host entry");

    // A real minidump: its exception and the module holding the address.
    const fs::path scratch = temp_path(L"simqvfr-crash-blame-test");
    std::error_code made;
    fs::create_directories(scratch, made);
    const fs::path dump = scratch / L"fault.dmp";
    check(fault_into_dump(dump.c_str()), "crash blame: the test faulted");
    CrashFault d;
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    check(dump_fault(dump.wstring(), d) && d.from == CrashFault::From::Dump && d.code == 0xC0000005 &&
              _wcsicmp(fs::path(d.module).filename().c_str(), fs::path(self).filename().c_str()) == 0 && d.offset > 0,
          "crash blame: a minidump's fault and module");
    std::vector<BlameMod> asMod(1);
    asMod[0] = {L"tests", L"Tests", L"1", L"Bob", L"https://example.org/t", fs::path(self).parent_path().wstring(), true, false};
    check(blame_fault(d, asMod).owner == CrashOwner::TheirMod, "crash blame: a dump's module in a mod's folder");
    check(!dump_fault((scratch / L"none.dmp").wstring(), d), "crash blame: no dump, no fault");

    // What the action bar says.
    const std::wstring game = L"Test Game";
    LaunchSeen s;
    s.exited = true;
    s.layerLoaded = true;
    s.ranSeconds = 120;
    s.exitCode = 0xC0000005;
    s.loadedMod = mods[0];
    s.blame = b;  // in the community mod's DLL (Windows' record)
    LaunchOutcome o = launch_outcome(s, game);
    check(o.state == LaunchState::Crashed && o.link == LaunchLink::Mod &&
              o.text == L"Test Game crashed in the mod Hello by Ann" && o.word == L"Crashed" && o.details,
          "launch status: a crash in a community mod sends the player to its author");
    s.crashStreak = 2;
    o = launch_outcome(s, game);
    check(o.link == LaunchLink::Mod && o.text == L"Test Game crashed in the mod Hello by Ann. Launch once without Hello?",
          "launch status: the second crash in a row offers a launch without the mod");
    s.crashStreak = 1;
    s.blame = blame_fault(CrashFault{CrashFault::From::Dump, L"E:\\pkg\\layer\\sim-qvfr.dll", 0xC0000005, 0x10}, mods);
    o = launch_outcome(s, game);
    check(o.link == LaunchLink::Report && o.text == L"Test Game crashed in Sim-QVFR (sim-qvfr.dll) after 2 min. Report an issue",
          "launch status: a crash in the core stays ours");
    s.exitCode = 0;
    s.modLog = l;
    s.blame = blame_fault(l.guard, mods);
    o = launch_outcome(s, game);
    check(o.state == LaunchState::Closed && o.tone == 1 && o.link == LaunchLink::Mod &&
              o.text == L"Test Game closed after 2 min, the mod Hello by Ann faulted and was turned off" &&
              o.word == L"Mod problem" && o.details,
          "launch status: a fault the guard stopped, the game ran on");
    s.modLog = ours;
    s.blame = blame_fault(ours.guard, mods);
    o = launch_outcome(s, game);
    check(o.link == LaunchLink::Report && o.text.find(L"Sim-QVFR stopped a fault in Hello and turned it off") != std::wstring::npos,
          "launch status: a fault in our host entry stays ours");
    check(launch_clean(s) && !launch_crashed(s), "launch status: a run the guard kept going is clean");
    check(o.word == L"Mod problem" && o.details, "launch status: our own mod's fault shows as a mod problem too");
    LaunchSeen plain;
    plain.exited = true;
    plain.layerLoaded = true;
    check(launch_outcome(plain, game).word.empty() && !launch_outcome(plain, game).details,
          "launch status: a plain close keeps its badge (no warning, no Details)");
    plain.exitCode = 0xC0000005;
    check(launch_outcome(plain, game).word == L"Crashed" && launch_outcome(plain, game).details,
          "launch status: a crash nobody is named for: Crashed, with Details");

    // Safe mode.
    SafeMode m;
    m = after_launch(m, true, false, L"hello");
    check(m.streak == 1 && m.modId == L"hello" && !m.offered(), "safe mode: one crash, no offer yet");
    m = after_launch(m, true, false, L"hello");
    check(m.streak == 2 && m.offered(), "safe mode: two crashes in a row with the mod: offered");
    m = after_launch(m, true, false, L"");
    check(m.streak == 2, "safe mode: a crash without a community mod counts for nothing");
    m = after_launch(m, true, false, L"other");
    check(m.streak == 1 && m.modId == L"other", "safe mode: another mod starts its own count");
    m = after_launch(m, false, true, L"other");
    check(m == SafeMode{}, "safe mode: a clean run clears it");
    m = after_launch(m, false, false, L"hello");
    check(m.streak == 0, "safe mode: a close without Sim-QVFR neither counts nor clears");
    const std::wstring ini = (scratch / L"safe-mode.ini").wstring();
    SafeMode w{2, L"hello", true};
    check(write_safe_mode(ini, L"testgame", w) && read_safe_mode(ini, L"testgame") == w &&
              read_safe_mode(ini, L"other") == SafeMode{},
          "safe mode: kept per game in the ini");
}

// After Launch (launch_watch.h): what the action bar says became of the game, from what the watch saw; the watch
// itself on a real process; Restore Defaults' keeps; Choose folder…'s folder.
void launch_status_checks() {
    const std::wstring ace = L"Assetto Corsa EVO";
    LaunchSeen s;
    LaunchOutcome o = launch_outcome(s, ace);
    check(o.state == LaunchState::Starting && o.tone == 3 && o.text == L"Starting Assetto Corsa EVO…" && o.link == LaunchLink::None,
          "launch status: just launched, starting");
    s.layerLoaded = true;
    o = launch_outcome(s, ace);
    check(o.state == LaunchState::Running && o.tone == 0 && o.text == L"Assetto Corsa EVO is running with Sim-QVFR" &&
              o.link == LaunchLink::Diagnostics,
          "launch status: Sim-QVFR loaded: running with it, leading to Diagnostics");
    s.loaderError = L"something later";
    check(launch_outcome(s, ace).state == LaunchState::Running, "launch status: a loader error after Sim-QVFR loaded doesn't count");
    s = {};
    s.loaderError = L"xrCreateInstance failed";
    o = launch_outcome(s, ace);
    check(o.state == LaunchState::NoLayer && o.tone == 2 && o.link == LaunchLink::Report &&
              o.text == L"Assetto Corsa EVO started without Sim-QVFR. OpenXR: xrCreateInstance failed",
          "launch status: the OpenXR loader's error and no layer: started without Sim-QVFR, with the loader's reason");
    s = {};
    s.seconds = kLayerLoadSeconds - 1;
    check(launch_outcome(s, ace).state == LaunchState::Starting, "launch status: still starting before the wait is up");
    s.seconds = kLayerLoadSeconds;
    o = launch_outcome(s, ace);
    check(o.state == LaunchState::NotLoaded && o.tone == 1 && o.link == LaunchLink::Report && !o.finished(),
          "launch status: no layer after the wait: a warning, not yet a verdict");

    s = {};
    s.exited = true;
    s.layerLoaded = true;
    s.ranSeconds = 23 * 60 + 5;
    o = launch_outcome(s, ace);
    check(o.state == LaunchState::Closed && o.tone == 0 && o.finished() && o.text == L"Assetto Corsa EVO closed after 23 min" &&
              o.link == LaunchLink::Diagnostics,
          "launch status: closed, how long it ran");
    s.fps = 88.24;
    check(launch_outcome(s, ace).text == L"Assetto Corsa EVO closed after 23 min, 88.2 fps",
          "launch status: closed, with this launch's frame rate");
    s.exitCode = 0xC0000005;
    o = launch_outcome(s, ace);
    check(o.state == LaunchState::Crashed && o.tone == 2 && o.link == LaunchLink::Report &&
              o.text == L"Assetto Corsa EVO crashed after 23 min. Report an issue",
          "launch status: an access violation is a crash");
    s.exitCode = 0xC000013A;
    check(launch_outcome(s, ace).state == LaunchState::Closed, "launch status: a closed console isn't a crash");
    s.exitCode = 1;  // Task Manager's
    s.hang = true;
    check(launch_outcome(s, ace).text == L"Assetto Corsa EVO stopped responding after 23 min. Report an issue" &&
              launch_crashed(s) && !launch_clean(s),
          "launch status: a hang dump and nothing after it, terminated: stopped responding");
    s.exitCode = 0xCFFFFFFF;
    check(launch_outcome(s, ace).word == L"Not responding" && launch_crashed(s),
          "launch status: a hang Windows closed: stopped responding");
    for (const HangEnd end : {HangEnd::Recovered, HangEnd::SessionEnded, HangEnd::Exited}) {
        s.exitCode = 1;
        s.hangEnd = end;
        o = launch_outcome(s, ace);
        check(o.state == LaunchState::Closed && o.tone == 0 && !o.details && !launch_crashed(s) &&
                  launch_clean(s) == (end != HangEnd::Exited),
              "launch status: a pause the game got over, or a slow quit: closed (an exit alone leaves the streak be)");
        s.exitCode = 0xC0000005;
        check(launch_outcome(s, ace).word == L"Crashed" && launch_crashed(s) && !launch_clean(s),
              "launch status: a crash after a hang it got over is still a crash");
    }
    s.hangEnd = HangEnd::None;
    s.exitCode = 0;
    check(launch_outcome(s, ace).state == LaunchState::Closed && !launch_crashed(s) && !launch_clean(s),
          "launch status: a hang, then an exit with 0: the game ended itself, neither counted nor cleared");
    s.hang = false;

    // What the log says after the last hang, on lines as the layer and its helper write them.
    {
        const std::string hang =
            "18:09:37.411 [33276] hang watch: no xrEndFrame for 30 s mid-session; the game looks stuck\r\n"
            "18:09:37.786 [5936] hang dump: E:\\logs\\hang-180937.dmp written from outside the game (980 KB, 0.3 s)\r\n"
            "18:09:37.794 [33276] hang watch: minidump written (helper exit 0, 0.4 s)\r\n";
        const std::string again = "18:10:34.100 [33276] hang watch: frames again after 86.8 s; not a hang\r\n";
        const std::string down =
            "18:14:21.634 [14172] hang watch: stands down: the session is ending (STOPPING), 0.1 s after the last "
            "frame\r\n";
        const std::string stopping = "18:14:21.634 [14172] session state: STOPPING\r\n";
        const std::string destroyed = "18:14:21.637 [14172] xrDestroySession\r\n";
        const std::string swapchain = "18:14:21.383 [14172] xrDestroySwapchain handle=00000001446E61E0\r\n";
        const std::string ending = "18:14:25.000 [14172] process ending: the game exited by itself\r\n";
        check(hang_end(hang + again) == HangEnd::Recovered &&
                  hang_end(hang + again + destroyed + ending) == HangEnd::Recovered,
              "hang end: frames again");
        check(hang_end(hang + down) == HangEnd::SessionEnded && hang_end(hang + stopping) == HangEnd::SessionEnded &&
                  hang_end(hang + destroyed) == HangEnd::SessionEnded &&
                  hang_end(hang + destroyed + ending) == HangEnd::SessionEnded,
              "hang end: the session ended after it");
        check(hang_end(hang + ending) == HangEnd::Exited, "hang end: the game exited by itself");
        check(hang_end(hang) == HangEnd::None && hang_end(hang + swapchain) == HangEnd::None &&
                  hang_end("") == HangEnd::None && hang_end(ending) == HangEnd::None,
              "hang end: nothing after it, or no hang in the log");
        check(hang_end(destroyed + hang) == HangEnd::None && hang_end(hang + again + hang) == HangEnd::None,
              "hang end: only what follows the last hang counts (an earlier session's end, an earlier pause don't)");
        check(hang_end(hang.substr(hang.find("18:09:37.786")) + ending) == HangEnd::Exited,
              "hang end: the layer's log was full: the helper's own line marks the hang");
    }
    s.layerLoaded = false;
    s.crashReport = true;
    o = launch_outcome(s, ace);
    check(o.state == LaunchState::Crashed && o.text == L"Assetto Corsa EVO crashed while starting. Report an issue",
          "launch status: the game's crash report before Sim-QVFR loaded: crashed while starting");
    s.crashReport = false;
    o = launch_outcome(s, ace);
    check(o.state == LaunchState::ClosedNoLayer && o.tone == 1 && o.link == LaunchLink::Report &&
              o.text == L"Assetto Corsa EVO closed without loading Sim-QVFR. Report an issue",
          "launch status: closed without Sim-QVFR ever loading");
    s.loaderError = L"failed to find layer";
    check(launch_outcome(s, ace).text == L"Assetto Corsa EVO closed without loading Sim-QVFR. OpenXR: failed to find layer",
          "launch status: closed without it, with the loader's reason");

    check(duration_text(45) == L"45 s" && duration_text(23 * 60 + 5) == L"23 min" && duration_text(65 * 60) == L"1 h 05 min" &&
              duration_text(-3) == L"0 s",
          "launch status: durations");
    check(crash_exit_code(0xC0000005) && crash_exit_code(0xC0000409) && !crash_exit_code(0) && !crash_exit_code(1) &&
              !crash_exit_code(0xC000013A),
          "launch status: crash exit codes are NTSTATUS errors");

    // The loader's own error lines only; the game's output is mixed in.
    check(loader_error("Fossilize ERROR: Failed to parse ApplicationInfoFilter\n"
                       "Warning [GENERAL |  | OpenXR-Loader] : a warning\n"
                       "Error: not the loader\n"
                       "Error [GENERAL | xrCreateInstance | OpenXR-Loader] : xrCreateInstance failed\r\n"
                       "Error [GENERAL | xrCreateInstance | OpenXR-Loader] : the second\n") == L"xrCreateInstance failed",
          "loader error: the loader's first Error line, not the game's ERROR or the loader's warnings");
    check(loader_error("Fossilize ERROR: x\nWarning [GENERAL | | OpenXR-Loader] : y\n").empty() && loader_error("").empty(),
          "loader error: none in the game's own output");
    check(loader_error("Error [GENERAL | xrCreateInstance]") == L"Error [GENERAL | xrCreateInstance]",
          "loader error: a line without a message is kept whole");
    check(loader_error("Error [GENERAL | platform_utils | OpenXR-Loader] : !!! WARNING !!! Environment variable "
                       "XR_API_LAYER_PATH is being ignored due to running from an elevated context. The value 'x' will NOT "
                       "be used.\n"
                       "Error [GENERAL | xrCreateInstance | OpenXR-Loader] : the real one\n") == L"the real one",
          "loader error: the elevated XR_API_LAYER_PATH warning isn't a reason (the launch registers in HKLM)");

    // The watch on real processes: a fake run folder, runtime.ini and logs beside it.
    const fs::path dir = fs::temp_directory_path() / ("sim-qvfr-launch-watch-" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    const fs::path run = dir / "logs" / "run-1";
    fs::create_directories(run);
    const std::wstring runtimeIni = (dir / "runtime.ini").wstring(), log = (dir / "logs" / "session-1.log").wstring();
    const auto start = [&](const wchar_t* commandLine, LaunchWatch& watch) {
        std::wstring command = commandLine;
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
            return DWORD(0);
        CloseHandle(pi.hThread);
        watch.start({pi.hProcess, pi.dwProcessId, run.wstring(), log}, ace::kGame, runtimeIni, (dir / "crashes").wstring());
        return pi.dwProcessId;
    };
    const auto settle = [](LaunchWatch& watch) {
        for (int i = 0; i < 200 && !watch.outcome().finished(); ++i) {
            watch.poll();
            Sleep(25);
        }
        watch.poll();
    };
    {
        // Flat: the loader's error in openxr-loader.log, then a crash exit code.
        write_file((run / kLoaderOutputName).wstring(),
                   "game output\nError [GENERAL | xrCreateInstance | OpenXR-Loader] : xrCreateInstance failed\n");
        LaunchWatch watch;
        const DWORD pid = start(L"cmd.exe /c exit 3221225477", watch);  // 0xC0000005
        settle(watch);
        const LaunchOutcome w = watch.outcome();
        check(pid != 0 && w.state == LaunchState::Crashed && w.text.find(L"crashed while starting") != std::wstring::npos,
              "launch watch: a process that exits with an access violation before Sim-QVFR loads crashed while starting");
    }
    {
        // Loaded and closed: runtime.ini names its process and this launch's session.
        write_file((run / kLoaderOutputName).wstring(), "game output only\n");
        LaunchWatch watch;
        const DWORD pid = start(L"cmd.exe /c ping -n 2 127.0.0.1 >nul", watch);
        WritePrivateProfileStringW(L"runtime", L"live_pid", std::to_wstring(pid).c_str(), runtimeIni.c_str());
        WritePrivateProfileStringW(L"runtime", L"session_log", log.c_str(), runtimeIni.c_str());
        WritePrivateProfileStringW(L"runtime", L"session_fps", L"90.0", runtimeIni.c_str());
        watch.poll();
        const LaunchOutcome running = watch.outcome();
        settle(watch);
        const LaunchOutcome w = watch.outcome();
        check(pid != 0 && running.state == LaunchState::Running && w.state == LaunchState::Closed &&
                  w.text.find(L"90.0 fps") != std::wstring::npos,
              "launch watch: live_pid is the launched process: running, then closed with the session's frame rate");
        // Another launch's session (another log) doesn't lend it its frame rate.
        WritePrivateProfileStringW(L"runtime", L"session_log", L"C:\\elsewhere\\session-0.log", runtimeIni.c_str());
        LaunchWatch other;
        const DWORD pid2 = start(L"cmd.exe /c exit 0", other);
        WritePrivateProfileStringW(L"runtime", L"live_pid", std::to_wstring(pid2).c_str(), runtimeIni.c_str());
        settle(other);
        check(other.outcome().state == LaunchState::Closed && other.outcome().text.find(L"fps") == std::wstring::npos,
              "launch watch: the frame rate only from this launch's own session");
    }
    {
        // A crash report folder written since the launch.
        write_file((run / kLoaderOutputName).wstring(), "");
        WritePrivateProfileStringW(L"runtime", L"live_pid", L"0", runtimeIni.c_str());
        LaunchWatch watch;
        const DWORD pid = start(L"cmd.exe /c exit 0", watch);
        fs::create_directories(dir / "crashes" / "UE4CC-Windows-1");
        settle(watch);
        check(pid != 0 && watch.outcome().state == LaunchState::Crashed, "launch watch: a new crash report folder means it crashed");
        watch.stop();
        check(!watch.active(), "launch watch: stopped, it follows nothing");
        fs::remove_all(dir / "crashes", ec);
    }
    {
        // A hang dump beside the run folder: stuck, unless the launch's log says the game went on.
        const char* const hung =
            "10:00:30.000 [7] hang watch: no xrEndFrame for 30 s mid-session; the game looks stuck\r\n";
        write_file((dir / "logs" / "hang-100030.dmp").wstring(), "MDMP");
        write_file(log, hung);
        LaunchWatch stuck;
        const DWORD pid = start(L"cmd.exe /c exit 1", stuck);
        WritePrivateProfileStringW(L"runtime", L"live_pid", std::to_wstring(pid).c_str(), runtimeIni.c_str());
        write_file((dir / "logs" / "hang-100030.dmp").wstring(), "MDMP");  // since the launch
        settle(stuck);
        check(pid != 0 && stuck.seen().hang && stuck.outcome().word == L"Not responding",
              "launch watch: a hang dump and nothing after it in the log: stopped responding");
        write_file(log, std::string(hung) + "10:01:57.000 [7] hang watch: frames again after 86.8 s; not a hang\r\n");
        LaunchWatch paused;
        const DWORD pid2 = start(L"cmd.exe /c exit 1", paused);
        WritePrivateProfileStringW(L"runtime", L"live_pid", std::to_wstring(pid2).c_str(), runtimeIni.c_str());
        write_file((dir / "logs" / "hang-100030.dmp").wstring(), "MDMP");
        settle(paused);
        check(pid2 != 0 && paused.seen().hang && paused.outcome().state == LaunchState::Closed &&
                  launch_clean(paused.seen()),
              "launch watch: a pause the game got over: closed");
    }
    fs::remove_all(dir, ec);

    // Restore Defaults keeps the hotkeys, the update check and the game tabs; everything else goes back.
    {
        Settings mine;
        mine.outer = 30;
        mine.menuYaw = 12;
        mine.crop = true;
        mine.hotkeys[0].key = KeyCombo{'K', true, false, false};
        mine.updateCheck = true;
        mine.hiddenGames = L"acc";
        mine.gameColors[L"ace"] = 0x123456;
        const Settings back = restored_defaults(mine);
        const Settings d;
        check(back.outer == d.outer && back.menuYaw == d.menuYaw && back.crop == d.crop,
              "restore defaults: the game's settings go back to the defaults");
        check(back.hotkeys == mine.hotkeys && back.updateCheck && back.hiddenGames == L"acc" && back.gameColors.size() == 1 &&
                  back.gameColors.at(L"ace") == 0x123456,
              "restore defaults: the hotkeys, the update check, the hidden tabs and the colours stay");
    }

    // Choose folder…: the game's folder from the folder the user picks.
    {
        const fs::path lib = fs::temp_directory_path() / ("sim-qvfr-game-folder-" + std::to_string(GetCurrentProcessId()));
        fs::remove_all(lib, ec);
        const fs::path game = lib / "steamapps" / "common" / acc::kGame.steamFolder;
        const fs::path exeDir = game / acc::kGame.exeFolder;
        fs::create_directories(exeDir);
        write_file((exeDir / acc::kGame.exeName).wstring(), "MZ");
        const std::wstring want = game.lexically_normal().wstring();
        check(game_folder_from(game.wstring(), acc::kGame) == want && game_folder_from(game.wstring() + L"\\", acc::kGame) == want,
              "game folder: the game's own folder, with or without a trailing backslash");
        check(game_folder_from(exeDir.wstring(), acc::kGame) == want, "game folder: the exe's folder is taken up to the game's");
        check(game_folder_from((lib / "steamapps" / "common").wstring(), acc::kGame) == want &&
                  game_folder_from(lib.wstring(), acc::kGame) == want,
              "game folder: steamapps\\common, or the Steam library above it");
        check(game_folder_from((lib / "steamapps").wstring(), acc::kGame).empty() && game_folder_from(L"", acc::kGame).empty() &&
                  game_folder_from((exeDir / "missing").wstring(), acc::kGame).empty() &&
                  game_folder_from(game.wstring(), ace::kGame).empty(),
              "game folder: a folder without the game's exe, or another game's folder, is none");
        fs::remove_all(lib, ec);
    }
}

// This file's failed checks (test_util.h counts them per source file), added up by main.
int crash_launch_failures() {
    return failures;
}

}  // namespace launcher_state_test_impl
