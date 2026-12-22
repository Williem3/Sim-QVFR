// Offline check of the launcher's state: what the action bar says after Launch (launch_watch.h), the logs folder's
// retention, the session history, the game tabs, per-game settings, older versions' leftovers, and an elevated
// launch's explicit registrations (explicit_layers.h) on a scratch registry key.
#include "launcher_test_kit.h"
#include "launcher/crash_blame.h"
#include "launcher/core_cards.h"
#include "launcher/game_picker.h"
#include "launcher/settings_upgrade.h"
#include "ini.h"
#include "launcher/mod_catalog.h"
#include "launcher/report.h"
#include "launcher/safe_mode.h"
#include "launcher/upscaler_card.h"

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

// The game tabs (game_tabs.h; the Games pane): the hidden list, the colours as text, HSV, readable accents, and the
// settings keeping both launcher-wide.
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

// prune_logs never touches what it can't be sure is Sim-QVFR's own: other names, other content, links, a run folder's
// unknown contents, a linked logs folder. 40 of each kind, so every kind is over its limit.
void log_retention_strict_checks() {
    const fs::path root = temp_path(L"simqvfr-log-retention-strict"), logs = root / L"logs";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(logs);
    const auto put = [](const fs::path& p, const std::string& data) { write_file(p.wstring(), data); return p; };
    wchar_t stamp[32];
    for (int i = 0; i < 40; ++i) {  // ours, 40 of each: the oldest go
        swprintf_s(stamp, L"20261101-%06d", i + 100);
        put(logs / (std::wstring(L"session-") + stamp + L".log"), "log");
        fs::create_directories(logs / (std::wstring(L"run-") + stamp));
        put(logs / (std::wstring(L"run-") + stamp) / L"launch.txt", "run");
        put(logs / (std::wstring(L"sim-qvfr-report-") + stamp + L".zip"), "PKzip");
    }
    // Not ours, by name: a letter in the stamp, a longer stamp, another extension, another case.
    const fs::path badStamp = put(logs / L"session-2026110a-000000.log", "x");
    const fs::path longStamp = put(logs / L"session-20261101-0000000.log", "x");
    const fs::path otherExt = put(logs / L"session-20261101-000000.log.txt", "x");
    const fs::path upper = put(logs / L"SESSION-20261101-000001.LOG", "x");
    // Not ours, by content: a .dmp that isn't a minidump, a .zip that isn't a zip.
    const fs::path notDump = put(logs / L"hang-010101.dmp", "not a minidump");
    for (int i = 0; i < 8; ++i)
        put(logs / (L"hang-02020" + std::to_wstring(i) + L".dmp"), "MDMP");
    const fs::path notZip = put(logs / L"sim-qvfr-report-20261101-000000.zip", "not a zip");
    // The oldest run folders with what a launch doesn't write: a subfolder, a file of the user's.
    const fs::path withSub = logs / L"run-20261101-000100", withFile = logs / L"run-20261101-000101";
    fs::create_directories(withSub / L"mine");
    put(withSub / L"mine" / L"keep.txt", "keep");
    const fs::path userFile = put(withFile / L"my-notes.txt", "keep");
    // A link named like a session log and a run folder, each to something elsewhere.
    const fs::path outside = root / L"outside";
    fs::create_directories(outside);
    const fs::path outsideFile = put(outside / L"precious.txt", "keep"), outsideInner = put(outside / L"launch.txt", "keep");
    std::error_code l1, l2;
    fs::create_symlink(outsideFile, logs / L"session-20261101-000000.log", l1);
    fs::create_directory_symlink(outside, logs / L"run-20261101-000000", l2);

    const PruneResult r = prune_logs(logs.wstring());
    int sessions = 0, runs = 0;
    for (const auto& e : fs::directory_iterator(logs)) {
        const std::wstring n = e.path().filename().wstring();
        sessions += n.rfind(L"session-20261101-0001", 0) == 0 ? 1 : 0;
        runs += n.rfind(L"run-20261101-0001", 0) == 0 ? 1 : 0;
    }
    check(r.removed > 0 && sessions == kKeepSessions, "log retention strict: ours pruned to the newest");
    check(fs::exists(badStamp) && fs::exists(longStamp) && fs::exists(otherExt) && fs::exists(upper),
          "log retention strict: names not exactly ours untouched");
    check(fs::exists(notDump) && fs::exists(notZip), "log retention strict: a .dmp or .zip without its signature untouched");
    check(fs::exists(withSub / L"mine" / L"keep.txt") && fs::exists(userFile) && !fs::exists(withFile / L"launch.txt") &&
              runs == kKeepSessions + 2,
          "log retention strict: a run folder with anything else keeps it, only the launch's files go");
    if (!l1 && !l2)
        check(fs::exists(outsideFile) && fs::exists(outsideInner) && fs::is_symlink(logs / L"session-20261101-000000.log") &&
                  fs::is_symlink(logs / L"run-20261101-000000"),
              "log retention strict: links named like ours, and what they point at, untouched");
    else
        std::printf("note log retention strict: links can't be made here; their checks skipped\n");
    // A captures folder that is a link: never offered to Clear captures.
    std::error_code l4;
    fs::create_directory_symlink(outside, logs / L"captures", l4);
    if (!l4)
        check(diagnostics_paths(logs.wstring()).empty(), "log retention strict: a linked captures folder isn't offered to clear");
    // A logs folder that is itself a link: not looked into.
    std::error_code l3;
    const fs::path linkedLogs = root / L"linked-logs";
    fs::create_directory_symlink(logs, linkedLogs, l3);
    if (!l3) {
        for (int i = 0; i < 40; ++i)
            put(logs / (L"cpu-profile-20261102-0000" + std::to_wstring(10 + i) + L".txt"), "p");
        check(prune_logs(linkedLogs.wstring()).removed == 0 && diagnostics_paths(linkedLogs.wstring()).empty(),
              "log retention strict: a linked logs folder isn't looked into");
    }
    fs::remove_all(root, ec);
}

// The logs folder's retention (launcher/log_retention.h): the newest of each kind kept, the rest removed, the
// registration ledgers and the diagnostics' output never touched.
void log_retention_checks() {
    const fs::path logs = temp_path(L"simqvfr-log-retention-test");
    std::error_code ec;
    fs::remove_all(logs, ec);
    fs::create_directories(logs);
    const auto file = [&](const std::wstring& name, size_t bytes = 10) {
        std::string data(bytes, 'x');  // a minidump's and a zip's own signatures, as prune_logs checks them
        if (name.size() > 4 && name.compare(name.size() - 4, 4, L".dmp") == 0)
            data.replace(0, 4, "MDMP");
        if (name.size() > 4 && name.compare(name.size() - 4, 4, L".zip") == 0)
            data.replace(0, 2, "PK");
        write_file((logs / name).wstring(), data);
        return logs / name;
    };
    wchar_t stamp[32];
    for (int i = 0; i < kKeepSessions + 5; ++i) {  // 20261101-000000 .. : sortable stamps, the oldest first
        swprintf_s(stamp, L"20261101-%06d", i);
        file(std::wstring(L"session-") + stamp + L".log", 100);
        fs::create_directories(logs / (std::wstring(L"run-") + stamp));
        write_file((logs / (std::wstring(L"run-") + stamp) / L"launch.txt").wstring(), "run");
    }
    const auto now = fs::file_time_type::clock::now();
    for (int i = 0; i < kKeepHangDumps + 2; ++i)  // names without a date: their file times decide, hang-5 the newest
        fs::last_write_time(file(L"hang-1" + std::to_wstring(9 - i) + L"0000.dmp"), now - std::chrono::hours(10 - i));
    for (int i = 0; i < kKeepRegistryBackups + 4; ++i) {
        swprintf_s(stamp, L"20261101-%06d", i);
        file(std::wstring(L"openxr-layers-machine-") + stamp + L".reg");
    }
    file(L"openxr-layers-user-20261101-000000.reg");
    for (int i = 0; i < kKeepReports + 2; ++i) {
        swprintf_s(stamp, L"20261101-%06d", i);
        file(std::wstring(L"sim-qvfr-report-") + stamp + L".zip");
    }
    fs::create_directories(logs / L"openxr-registrations");
    write_file((logs / L"openxr-registrations" / L"run-20261101-000000.txt").wstring(), "ledger");
    fs::create_directories(logs / L"captures");
    write_file((logs / L"captures" / L"cap01.png").wstring(), std::string(5000, 'c'));
    {  // an older version's copy of a game's program (leftovers.h): a Windows program by content
        std::string program(3000, '\0');
        program[0] = 'M';
        program[1] = 'Z';
        program[0x3c] = static_cast<char>(0x80);
        program.replace(0x80, 4, std::string("PE\0\0", 4));
        write_file((logs / L"Le Mans Ultimate-0123456789ab-image.dump").wstring(), program);
    }
    file(L"something-else.txt");

    const PruneResult r = prune_logs(logs.wstring());
    const auto count = [&](const wchar_t* prefix) {
        int n = 0;
        for (const auto& e : fs::directory_iterator(logs))
            n += e.path().filename().wstring().rfind(prefix, 0) == 0 ? 1 : 0;
        return n;
    };
    check(count(L"session-") == kKeepSessions && count(L"run-") == kKeepSessions &&
              !fs::exists(logs / L"session-20261101-000004.log") && fs::exists(logs / L"session-20261101-000005.log") &&
              !fs::exists(logs / L"run-20261101-000000") && fs::exists(logs / L"run-20261101-000034"),
          "log retention: the newest session logs and run folders kept, by their stamps");
    check(count(L"hang-") == kKeepHangDumps && fs::exists(logs / L"hang-130000.dmp") && !fs::exists(logs / L"hang-190000.dmp"),
          "log retention: the newest hang dumps kept, by their file times");
    check(count(L"openxr-layers-machine-") == kKeepRegistryBackups + 1 &&
              fs::exists(logs / L"openxr-layers-machine-20261101-000000.reg") &&
              !fs::exists(logs / L"openxr-layers-machine-20261101-000001.reg") &&
              fs::exists(logs / L"openxr-layers-machine-20261101-000013.reg") && count(L"openxr-layers-user-") == 1,
          "log retention: a hive's oldest registry backup and its newest kept");
    check(count(L"sim-qvfr-report-") == kKeepReports, "log retention: the newest report zips kept");
    check(fs::exists(logs / L"openxr-registrations" / L"run-20261101-000000.txt") && fs::exists(logs / L"captures" / L"cap01.png") &&
              fs::exists(logs / L"Le Mans Ultimate-0123456789ab-image.dump") && fs::exists(logs / L"something-else.txt"),
          "log retention: ledgers, captures, image dumps and other files untouched");
    check(r.removed == 5 + 5 + 2 + 3 + 2 && r.bytes >= 5 * 100, "log retention: what was removed, counted");
    check(prune_logs(logs.wstring()).removed == 0, "log retention: a second pass removes nothing");

    const std::vector<std::wstring> paths = diagnostics_paths(logs.wstring());
    check(paths.size() == 2 && paths[0].find(L"Le Mans Ultimate") != std::wstring::npos &&
              paths[1].find(L"captures") != std::wstring::npos,
          "log retention: the captures folder and the image dump as the diagnostics' output");
    const LogsUse use = logs_use(logs.wstring());
    check(use.diagnosticsBytes == 8000 && use.bytes > use.diagnosticsBytes, "log retention: the logs folder's size, the diagnostics' part");
    check(size_text(512) == L"1 KB" && size_text(5ull << 20) == L"5.0 MB" && size_text(3ull << 29) == L"1.5 GB",
          "log retention: sizes as text");
    fs::remove_all(logs, ec);
}

// The session history (launcher/session_history.h): records kept per session, pruned, compared.
void session_history_checks() {
    const fs::path dir = temp_path(L"simqvfr-session-history-test");
    std::error_code ec;
    fs::remove_all(dir, ec);
    check(session_id(L"C:\\q\\logs\\session-20261107-101500.log") == L"session-20261107-101500" && session_id(L"C:\\q\\ace.log").empty() &&
              session_id(L"").empty(),
          "sessions: a session's id is its log's name");
    check(session_run_ini(L"C:\\q\\logs\\session-20261107-101500.log") == L"C:\\q\\logs\\run-20261107-101500\\sim-qvfr.ini",
          "sessions: the run folder's ini next to the log");
    check(baseline_mode(L"Off (the game's own two views)") && !baseline_mode(L"QVFR"), "sessions: a baseline by its mode");

    Settings a;  // the defaults: outer 50, inner 100
    Settings b = a;
    b.outer = 40;
    const std::vector<std::wstring> one = setting_changes(a, b);
    check(one.size() == 1 && one[0] == L"Periphery 50% \u2192 40%", "sessions: one change, as Periphery 50% → 40%");
    check(setting_changes(a, a).empty(), "sessions: no change between the same settings");
    Settings c = b;
    c.crop = true;
    c.inner = 120;
    c.outline = true;
    const std::vector<std::wstring> three = setting_changes(a, c);
    check(three.size() == 4 && three[1] == L"Focus density 100% \u2192 120%" && three[2] == L"Crop on" && three[3] == L"Focus outline on",
          "sessions: changes in the panes' order, a switch as on or off");
    check(changes_text(three, 2) == L"Periphery 50% \u2192 40%, Focus density 100% \u2192 120% and 2 more" &&
              changes_text({L"A", L"B"}) == L"A and B" && changes_text({L"A"}) == L"A",
          "sessions: changes as one phrase, the rest counted");
    Settings hidden = a;
    hidden.cropTop = 10;  // the crop is off: its sides don't count
    check(setting_changes(a, hidden).empty(), "sessions: a crop side with the crop off is not a change");
    {  // Sim-QVFR's own DLSS, DLSS-NR and the CPU core: a comparison and Undo see them (the tuner review's F3)
        Settings d = a, e = a;
        d.dlss.on = e.dlss.on = true;
        e.dlss.focusScale = 67;
        e.dlss.textureSharpening = 1;
        const std::vector<std::wstring> dlss = setting_changes(d, e);
        check(dlss.size() == 2 && dlss[0] == L"Focus views DLAA → Quality" &&
                  dlss[1] == L"Texture sharpening Off → Focus only",
              "sessions: DLSS's options by the DLSS card's names");
        check(setting_changes(a, d) == std::vector<std::wstring>{L"DLSS on"}, "sessions: DLSS on");
        Settings f = d;
        f.dlss.upscaler = 1;
        check(setting_changes(d, f) == std::vector<std::wstring>{L"Upscaler DLSS → FSR"}, "sessions: DLSS to FSR");
        Settings g = a, h = a;
        g.nr.on = h.nr.on = true;
        h.nr.intensity = 50;
        h.cpuIsolateMain = !a.cpuIsolateMain;
        const std::vector<std::wstring> rest = setting_changes(g, h);
        check(rest.size() == 2 && rest[0] == L"DLSS-NR options" && rest[1].rfind(L"Main thread", 0) == 0,
              "sessions: DLSS-NR's options as one line, the main thread's core");
    }

    const auto session = [](const wchar_t* stamp, double fps, double p90, const wchar_t* mode = L"QVFR") {
        SessionInfo s;
        s.log = std::wstring(L"C:\\q\\logs\\session-") + stamp + L".log";
        s.time = L"2026-11-07 10:00";
        s.mode = mode;
        s.fps = fps;
        s.frameP50 = p90 - 2;
        s.frameP90 = p90;
        return s;
    };
    const std::wstring history = dir.wstring();
    check(store_session(history, session_record(session(L"20261107-100000", 80, 14), L"ace", a), L"") &&
              store_session(history, session_record(session(L"20261107-101000", 70, 15, L"Off (the game's own two views)"), L"ace", a), L"") &&
              store_session(history, session_record(session(L"20261107-102000", 60, 16), L"acc", a), L"") &&
              store_session(history, session_record(session(L"20261107-103000", 86, 12.8), L"ace", b), L""),
          "sessions: records written");
    // The same session's newer numbers replace its record.
    check(store_session(history, session_record(session(L"20261107-103000", 86.5, 12.8), L"ace", b), L""), "sessions: a record updated");
    std::vector<SessionRecord> records = load_sessions(history);
    check(records.size() == 4 && records[0].id == L"session-20261107-103000" && std::fabs(records[0].fps - 86.5) < 1e-6 &&
              records[0].settings.outer == 40 && records[1].game == L"acc" && records[2].baseline,
          "sessions: newest first, with their settings and numbers");
    check(records[0].same_numbers(session(L"20261107-103000", 86.5, 12.8)) && !records[0].same_numbers(session(L"20261107-103000", 87, 12.8)),
          "sessions: the same numbers aren't stored again");
    check(previous_session(records, 0) == 3 && other_kind_session(records, 0) == 2 && previous_session(records, 1) == -1 &&
              other_kind_session(records, 2) == 3,
          "sessions: the previous of the same game and kind, and of the other kind");
    check(comparison_text(L"vs previous", records[0], records[3]) ==
              L"vs previous: +6.5 fps, 90th percentile \u22121.20 ms, after Periphery 50% \u2192 40%",
          "sessions: the comparison line");
    check(comparison_text(L"vs without QVFR", records[0], records[2]) == L"vs without QVFR: +16.5 fps, 90th percentile \u22122.20 ms",
          "sessions: against a run without QVFR, without settings");
    // Settings copied from a file: the game's own as the launcher holds them.
    const std::wstring source = (dir / L"source.ini").wstring();
    Settings fromFile;
    fromFile.inner = 150;
    save_settings(source, fromFile);
    check(store_session(history, session_record(session(L"20261107-104000", 90, 12), L"ace", Settings{}), source) &&
              load_sessions(history)[0].settings.inner == 150,
          "sessions: a record's settings copied from the game's file");
    {  // a run's second stint (its record "…-s02") lists before its first: newest first by start, then by stint
        SessionInfo second = session(L"20261107-104000", 91, 12);
        second.stint = 2;
        check(store_session(history, session_record(second, L"ace", a), L""), "sessions: a second stint written");
        records = load_sessions(history);
        check(records.size() >= 2 && records[0].id == L"session-20261107-104000-s02" && records[1].id == L"session-20261107-104000",
              "sessions: a run's later stint before its first");
    }
    for (int i = 0; i < kSessionHistory + 3; ++i)
        store_session(history, session_record(session((L"20261108-1" + std::to_wstring(10000 + i)).c_str(), 90, 12), L"ace", a), L"");
    records = load_sessions(history);
    check(static_cast<int>(records.size()) == kSessionHistory && records[0].id == L"session-20261108-1" + std::to_wstring(10000 + kSessionHistory + 2),
          "sessions: only the newest are kept");
    fs::remove_all(dir, ec);
}

void game_tabs_checks() {
    // [launcher] launch_counts: the tray menu's Run entries, the most launched first (tray.cpp).
    check(launch_count(L"", L"lmu") == 0 && launch_count(L"lmu:12, ACE:3", L"ace") == 3 &&
              launch_count(L"lmu:x,acc:-2", L"lmu") == 0 && launch_count(L"lmu:x,acc:-2", L"acc") == 0,
          "launch counts: read by id (any case); a bad or missing number counts 0");
    check(with_launch_counted(L"", L"LMU") == L"lmu:1" && with_launch_counted(L"lmu:1", L"ace") == L"lmu:1,ace:1" &&
              with_launch_counted(L"lmu:1,ace:1", L"lmu") == L"lmu:2,ace:1" &&
              with_launch_counted(L"lmu:junk,ace:4", L"ace") == L"ace:5",
          "launch counts: counted one up, new ids added at 1, bad pairs dropped");
    check(most_launched(L"ace:2,lmu:9", {L"acc", L"ace", L"lmu", L"ats", L"ets2", L"rf2"}, 5) ==
                  std::vector<std::wstring>{L"lmu", L"ace", L"acc", L"ats", L"ets2"} &&
              most_launched(L"", {L"acc", L"ace"}, 5) == std::vector<std::wstring>{L"acc", L"ace"},
          "launch counts: the most launched first, at most 5; the rest (none launched) in the given order");
    // The rail: a game shown by default (installed, or an approved mod's) unless hidden; any other only when shown.
    check(rail_shows(true, L"", L"", L"idgame") && !rail_shows(true, L"idgame", L"", L"idgame") &&
              !rail_shows(false, L"", L"", L"idgame") && rail_shows(false, L"", L"idgame", L"idgame") &&
              !rail_shows(false, L"idgame", L"", L"idgame"),
          "game tabs: an approved mod's game is in the rail unless hidden; an unapproved one only when shown");
    check(!game_hidden(L"", L"ace") && game_hidden(L"acc, xplane", L"xplane") && game_hidden(L"ACC", L"acc") &&
              !game_hidden(L"acc", L"ace"),
          "game tabs: the hidden list (commas, spaces, any case)");
    check(with_game_hidden(L"", L"acc", true) == L"acc" && with_game_hidden(L"acc", L"xplane", true) == L"acc,xplane" &&
              with_game_hidden(L"acc,xplane", L"acc", false) == L"xplane" && with_game_hidden(L"acc", L"acc", true) == L"acc",
          "game tabs: hiding and showing, no duplicates");
    uint32_t rgb = 0;
    check(parse_color(L"#1A2b3C", rgb) && rgb == 0x1a2b3c && parse_color(L"00ff00", rgb) && rgb == 0x00ff00 &&
              !parse_color(L"12345", rgb) && !parse_color(L"zzzzzz", rgb) && color_text(0x0a0b0c) == L"0A0B0C",
          "game tabs: colours as RRGGBB text");
    check(hsv_rgb(0, 1, 1) == 0xff0000 && hsv_rgb(120, 1, 1) == 0x00ff00 && hsv_rgb(240, 1, 1) == 0x0000ff &&
              hsv_rgb(0, 0, 1) == 0xffffff && hsv_rgb(77, 0.4f, 0) == 0,
          "game tabs: HSV to RGB");
    bool round = true;
    for (const uint32_t c : {0xd2691eu, 0x3dd6c6u, 0x7f00ffu, 0x808080u}) {
        float h = 0, s = 0, v = 0;
        rgb_hsv(c, h, s, v);
        const uint32_t back = hsv_rgb(h, s, v);
        for (int shift = 0; shift <= 16; shift += 8)
            round &= std::abs(static_cast<int>((back >> shift) & 0xff) - static_cast<int>((c >> shift) & 0xff)) <= 1;
    }
    check(round, "game tabs: RGB to HSV and back");
    bool readable = true, fillKept = true, textOnFill = true;
    for (const uint32_t c : {0xffff00u, 0xffffffu, 0x000000u, 0x00ffffu, 0x1010a0u, 0xff5f57u, 0x808080u})
        for (const bool dark : {false, true}) {
            const AccentColors a = accent_from(c, dark);
            readable &= contrast(a.accent, dark ? 0x1c1c1e : 0xf2f2f5) >= 3.0 && a.ring == a.accent;
            fillKept &= a.fill == c;
            textOnFill &= contrast(a.onAccent, a.fill) >= contrast(a.onAccent ^ 0xffffffu, a.fill);
        }
    check(readable, "game tabs: an accent from any colour reads against the window (3:1), light and dark");
    check(fillKept && textOnFill, "game tabs: the fill is the colour picked, with the better of black and white on it");

    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-game-tabs-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    Settings s;
    s.hiddenGames = L"acc";
    s.gameColors[L"xplane"] = 0x7f00ff;
    save_settings(ini, s);
    Settings back = load_settings(ini);
    check(back.hiddenGames == L"acc" && back.gameColors.size() == 1 && back.gameColors[L"xplane"] == 0x7f00ff,
          "game tabs: hidden games and colours round-trip");
    back.gameColors.clear();
    save_settings(ini, back);
    wchar_t value[16] = {};
    GetPrivateProfileStringW(L"launcher", L"color_xplane", L"gone", value, 16, ini.c_str());
    check(std::wstring(value) == L"gone" && load_settings(ini).gameColors.empty(), "game tabs: the default colour back removes the key");
    back.gameColors[L"ace"] = 0x123456;
    save_settings(ini, back);
    const Profile p = settings_profile(load_settings(ini), L"x");
    check(std::none_of(p.keys.begin(), p.keys.end(), [](const ProfileKey& k) { return k.section == L"launcher"; }),
          "game tabs: launcher-wide, never in a profile or a game's own settings");
    WritePrivateProfileStringW(L"launcher", L"game", L"ace", ini.c_str());
    switch_game_settings(ini, L"ace", L"xplane");
    const Settings after = load_settings(ini);
    check(after.hiddenGames == L"acc" && after.gameColors.count(L"ace") == 1, "game tabs: switching games keeps them");
    // Runtime composition (native_quad_views): auto (1) by default, read so from an ini without the key (one from
    // before the setting). No control any more: an off the old card saved reads as auto once, a hand-set value after
    // that is kept.
    {
        const std::wstring old = (dir / L"before-native.ini").wstring();
        WritePrivateProfileStringW(L"experiment", L"periphery_scale", L"40", old.c_str());
        check(Settings{}.nativeQuad == 1 && load_settings(old).nativeQuad == 1,
              "runtime composition: auto by default, also for an ini from before the setting");
        WritePrivateProfileStringW(L"experiment", L"native_quad_views", L"0", old.c_str());  // the old card's off
        check(load_settings(old).nativeQuad == 1, "runtime composition: the old card's off reads as auto");
        save_settings(old, load_settings(old));
        check(GetPrivateProfileIntW(L"experiment", L"native_quad_views", -1, old.c_str()) == 1 &&
                  GetPrivateProfileIntW(L"launcher", L"native_quad_reset", -1, old.c_str()) == 1,
              "runtime composition: saved as auto, the reset marked done");
        WritePrivateProfileStringW(L"experiment", L"native_quad_views", L"0", old.c_str());  // set by hand afterwards
        Settings kept = load_settings(old);
        check(kept.nativeQuad == 0, "runtime composition: a hand-set off after the reset is kept");
        save_settings(old, kept);
        check(load_settings(old).nativeQuad == 0, "runtime composition: and saved back as it was");
    }
    fs::remove_all(dir, ec);
}

// Per-game settings (settings.h store/restore/seed/switch_game_settings, profiles.h game_settings_target): an update
// starts every game from the settings in use, then each game's changes stay its own; the shared keys stay shared.
void per_game_settings_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-per-game-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    // A user's ini before the update: one set of settings, ACE selected, no games folder.
    Settings before;
    before.inner = 160;
    before.outer = 45;
    save_settings(ini, before);
    WritePrivateProfileStringW(L"launcher", L"game", L"ace", ini.c_str());
    WritePrivateProfileStringW(L"menu", L"yaw", L"7", ini.c_str());
    set_current_profile(ini.c_str(), L"Balanced");
    const std::string untouched = read_text(ini);

    std::size_t count = 0;
    games::all_games(count);
    check(seed_game_settings(ini) == static_cast<int>(count), "per-game: the first start after the update makes a copy for every game");
    const std::string afterSeed = read_text(ini);
    check(afterSeed == untouched, "per-game: seeding leaves the ini as it was (nothing changes for the user)");
    bool replicated = true;
    for (const wchar_t* id : {L"ace", L"acc", L"xplane"}) {
        const std::wstring copy = game_settings_file(ini, id);
        replicated &= ini_int(copy, L"experiment", L"focus_density") == 160 && ini_int(copy, L"experiment", L"periphery_scale") == 45 &&
                      current_profile(copy.c_str()) == L"Balanced";
    }
    check(replicated, "per-game: every game's copy holds the settings in use, and the profile in use");
    check(ini_int(game_settings_file(ini, L"xplane"), L"menu", L"yaw") == -1 &&
              ini_int(game_settings_file(ini, L"xplane"), L"launcher", L"game") == -1,
          "per-game: a copy holds no shared keys ([menu], [launcher])");
    check(seed_game_settings(ini) == 0, "per-game: seeding again makes nothing (existing copies are kept)");

    // ACE -> X-Plane: X-Plane starts from the replicated values; a change there stays X-Plane's.
    check(switch_game_settings(ini, L"ace", L"xplane"), "per-game: switching ACE -> X-Plane works");
    WritePrivateProfileStringW(L"launcher", L"game", L"xplane", ini.c_str());
    check(load_settings(ini).inner == 160, "per-game: X-Plane's first values are the replicated ones");
    Settings x = load_settings(ini);
    x.inner = 100;
    x.objectDetail = 50;
    save_settings(ini, x);
    set_current_profile(ini.c_str(), L"Performance");
    check(switch_game_settings(ini, L"xplane", L"ace"), "per-game: switching X-Plane -> ACE works");
    WritePrivateProfileStringW(L"launcher", L"game", L"ace", ini.c_str());
    const Settings ace = load_settings(ini);
    check(ace.inner == 160 && ace.outer == 45, "per-game: back on ACE, its 160% inner is as it was (X-Plane's 100% stayed X-Plane's)");
    check(current_profile(ini.c_str()) == L"Balanced", "per-game: ACE's profile in use comes back with it");
    check(ini_int(ini, L"menu", L"yaw") == 7, "per-game: shared keys ([menu]) aren't swapped");
    check(switch_game_settings(ini, L"ace", L"xplane"), "per-game: and back to X-Plane");
    const Settings xBack = load_settings(ini);
    check(xBack.inner == 100 && xBack.objectDetail == 50 && current_profile(ini.c_str()) == L"Performance",
          "per-game: X-Plane's own 100% inner, 50% object detail and profile come back");
    WritePrivateProfileStringW(L"launcher", L"game", L"xplane", ini.c_str());

    // A game without a copy (a new game in an update): it starts from the values in use.
    DeleteFileW(game_settings_file(ini, L"acc").c_str());
    check(switch_game_settings(ini, L"xplane", L"acc") && load_settings(ini).inner == 100 &&
              ini_int(game_settings_file(ini, L"acc"), L"experiment", L"focus_density") == 100,
          "per-game: a game without a copy starts from the settings in use, and gets its copy");
    WritePrivateProfileStringW(L"launcher", L"game", L"acc", ini.c_str());

    // A copy older than a setting (ACE's, saved before [quad] sharpen_percent): switching to it gives that setting its
    // default, not the value the last game left in the ini; the last game keeps its own.
    WritePrivateProfileStringW(L"quad", L"sharpen_percent", nullptr, game_settings_file(ini, L"ace").c_str());
    Settings sharp = load_settings(ini);
    sharp.sharpen = 100;
    save_settings(ini, sharp);
    check(switch_game_settings(ini, L"acc", L"ace") && load_settings(ini).sharpen == 0 && load_settings(ini).inner == 160,
          "per-game: a setting newer than the game's copy comes back at its default (ACC's 100% sharpening stays ACC's)");
    check(switch_game_settings(ini, L"ace", L"acc") && load_settings(ini).sharpen == 100,
          "per-game: and ACC's own 100% sharpening comes back with it");

    // The headset menu's writes (game_settings_target): the launcher's ini only for the game it shows.
    check(game_settings_target(ini, L"acc") == ini, "per-game: the game the launcher shows writes to the launcher's ini");
    check(game_settings_target(ini, L"ace") == game_settings_file(ini, L"ace"),
          "per-game: another game (running while the launcher shows this one) writes to its own copy");
    const std::wstring fresh = (dir / L"fresh.ini").wstring();
    WritePrivateProfileStringW(L"experiment", L"mode", L"views4", fresh.c_str());
    check(game_settings_target(fresh, L"ace") == fresh && game_settings_target(fresh, L"xplane") == game_settings_file(fresh, L"xplane"),
          "per-game: an ini without [launcher] game means ACE, as the launcher reads it");

    // The launcher's -<game id> (launch_game_settings): -ace while the launcher shows ACC launches with ACE's own
    // settings and [launcher] game=ace in the launch's copy; the ini and the games' copies stay as they are.
    const std::string iniBefore = read_text(ini), aceBefore = read_text(game_settings_file(ini, L"ace"));
    const std::wstring launch = (dir / L"launch.ini").wstring();
    check(launch_game_settings(ini, L"ace", launch) && load_settings(launch).inner == 160 && load_settings(launch).sharpen == 0 &&
              launcher_game_id(launch.c_str()) == L"ace" && ini_int(launch, L"menu", L"yaw") == 7,
          "per-game: -ace launches with ACE's own settings, ACE as its game, the shared keys kept");
    check(read_text(ini) == iniBefore && read_text(game_settings_file(ini, L"ace")) == aceBefore,
          "per-game: -ace writes nothing to the launcher's ini or ACE's copy");
    check(launch_game_settings(ini, L"acc", launch) && load_settings(launch).sharpen == 100 &&
              launcher_game_id(launch.c_str()) == L"acc",
          "per-game: -acc, the game the launcher shows, launches with the ini's own settings");
    DeleteFileW(game_settings_file(ini, L"lmu").c_str());
    check(launch_game_settings(ini, L"lmu", launch) && launcher_game_id(launch.c_str()) == L"lmu" &&
              GetFileAttributesW(game_settings_file(ini, L"lmu").c_str()) == INVALID_FILE_ATTRIBUTES,
          "per-game: -lmu without a copy launches from the settings in use and makes no copy");
    fs::remove_all(dir, ec);
}

// Per-game folders (profiles.h game_settings_file, game_logs_folder, migrate_game_settings): each game's copy is
// games\<id>\sim-qvfr-<id>.ini and its logs games\<id>\logs; an older launcher's games\<id>.ini is copied there once,
// and nothing is deleted or overwritten.
void per_game_folder_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-per-game-folder-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"games");
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    WritePrivateProfileStringW(L"launcher", L"game", L"ats", ini.c_str());

    check(fs::path(game_settings_file(ini, L"ats")) == dir / L"games" / L"ats" / L"sim-qvfr-ats.ini",
          "per-game folder: a game's copy is games\\<id>\\sim-qvfr-<id>.ini");
    check(fs::path(game_logs_folder(ini, L"ats")) == dir / L"games" / L"ats" / L"logs",
          "per-game folder: a game's logs are games\\<id>\\logs");
    check(fs::path(legacy_game_settings_file(ini, L"ats")) == dir / L"games" / L"ats.ini",
          "per-game folder: the older copy was games\\<id>.ini");

    // Before the update: ATS and ACE have older copies; ACE already has a new one too (written by a newer launcher).
    const std::wstring oldAts = legacy_game_settings_file(ini, L"ats"), oldAce = legacy_game_settings_file(ini, L"ace");
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"140", oldAts.c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"120", oldAce.c_str());
    fs::create_directories(dir / L"games" / L"ace");
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"90", game_settings_file(ini, L"ace").c_str());
    // Not a game's copy: a preset's name, and a folder.
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"1", (dir / L"games" / L"Balanced.ini").c_str());
    const std::string atsBefore = read_text(oldAts);

    check(migrate_game_settings(ini) == 1, "per-game folder: only the copy without a new one is moved over");
    check(ini_int(game_settings_file(ini, L"ats"), L"experiment", L"focus_density") == 140,
          "per-game folder: ATS's new copy holds its old settings");
    check(read_text(oldAts) == atsBefore, "per-game folder: the old copy is kept as it was (a backup)");
    check(ini_int(game_settings_file(ini, L"ace"), L"experiment", L"focus_density") == 90,
          "per-game folder: a new copy already there is never overwritten");
    check(!fs::exists(dir / L"games" / L"Balanced" / L"sim-qvfr-Balanced.ini"),
          "per-game folder: a preset's name isn't taken for a game");
    check(migrate_game_settings(ini) == 0, "per-game folder: migrating again copies nothing");

    // Seeding migrates first: a game with an older copy keeps its own settings, not the ones in use.
    fs::remove(game_settings_file(ini, L"ats"), ec);
    Settings inUse;
    inUse.inner = 100;
    save_settings(ini, inUse);
    seed_game_settings(ini);
    check(ini_int(game_settings_file(ini, L"ats"), L"experiment", L"focus_density") == 140,
          "per-game folder: seeding after an update keeps a game's older copy (copied over, not reseeded)");
    fs::remove_all(dir, ec);
}

// Settings from an older Sim-QVFR (settings_upgrade.h): a 1.2.x folder is backed up, each game's settings move, a
// shipped tuning value moves only while it is the old shipped one, what moved is recorded for the notice, it runs once,
// and an import from another folder keeps this folder's mods and backs up what was here.
void settings_upgrade_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-settings-upgrade-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    // A 1.2.4 folder: LMU selected (its settings in the ini), ACC and ATS with older copies, a profile, ACC's session.
    const fs::path old = dir / L"old";
    fs::create_directories(old / L"games");
    fs::create_directories(old / L"profiles");
    fs::create_directories(old / L"sessions");
    const std::wstring oldIni = (old / L"sim-qvfr.ini").wstring();
    WritePrivateProfileStringW(L"launcher", L"game", L"lmu", oldIni.c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"130", oldIni.c_str());
    WritePrivateProfileStringW(L"experiment", L"lmu_dlss_glow_low_x10000", L"100", oldIni.c_str());   // 1.2.4's shipped
    WritePrivateProfileStringW(L"experiment", L"lmu_dlss_glow_high_x10000", L"250", oldIni.c_str());  // a tester's
    WritePrivateProfileStringW(L"experiment", L"views4_callers", L"init,draw", oldIni.c_str());        // no longer read
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"140", (old / L"games" / L"acc.ini").c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"150", (old / L"games" / L"ats.ini").c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"90", (old / L"profiles" / L"Mine.ini").c_str());
    WritePrivateProfileStringW(L"session", L"game", L"acc", (old / L"sessions" / L"session-20261101-100000.ini").c_str());
    WritePrivateProfileStringW(L"session", L"fps", L"72", (old / L"sessions" / L"session-20261101-100000.ini").c_str());
    const fs::path upgraded = dir / L"upgraded";
    fs::copy(old, upgraded, fs::copy_options::recursive, ec);
    const std::wstring ini = (upgraded / L"sim-qvfr.ini").wstring();

    check(settings_version(ini) == 0, "settings upgrade: a 1.2.x ini has no settings_version");
    const SettingsUpgrade u = upgrade_settings(ini);
    check(u.ran && u.error.empty(), "settings upgrade: a 1.2.x ini is upgraded");
    check(settings_version(ini) == kSettingsVersion, "settings upgrade: settings_version written");
    check(fs::path(u.backup) == upgraded / L"backup" / L"settings-before-2.0", "settings upgrade: the backup is backup\\settings-before-2.0");
    check(ini_int((fs::path(u.backup) / L"sim-qvfr.ini").wstring(), L"experiment", L"lmu_dlss_glow_low_x10000") == 100,
          "settings upgrade: the backup holds the ini as it was");
    check(fs::exists(fs::path(u.backup) / L"games" / L"acc.ini"), "settings upgrade: the backup holds each game's copy");
    check(ini_int(game_settings_file(ini, L"acc"), L"experiment", L"focus_density") == 140 &&
              ini_int(game_settings_file(ini, L"ats"), L"experiment", L"focus_density") == 150,
          "settings upgrade: each game's older copy moved to games\\<id>\\sim-qvfr-<id>.ini");
    check(ini_int(ini, L"experiment", L"focus_density") == 130, "settings upgrade: the selected game's settings stay in the ini");
    const auto has = [](const std::vector<std::wstring>& list, const wchar_t* id) {
        return std::find(list.begin(), list.end(), std::wstring(id)) != list.end();
    };
    check(u.games.size() == 3 && u.games.front() == L"lmu" && has(u.games, L"acc") && has(u.games, L"ats"),
          "settings upgrade: the games that came along: the selected one first, then the moved copies");
    check(ini_int(ini, L"experiment", L"lmu_dlss_glow_low_x10000") == 500,
          "settings upgrade: a shipped tuning value never changed takes this release's");
    check(ini_int(ini, L"experiment", L"lmu_dlss_glow_high_x10000") == 250, "settings upgrade: a changed tuning value is kept");
    check(u.updated.size() == 1 && u.updated[0].key == L"lmu_dlss_glow_low_x10000" && u.updated[0].was == L"100" &&
              u.updated[0].now == L"500",
          "settings upgrade: the update is listed with both values");
    check(u.kept.size() == 1 && u.kept[0].key == L"lmu_dlss_glow_high_x10000" && u.kept[0].was == L"250" && u.kept[0].now == L"100",
          "settings upgrade: the kept value is listed with what this release ships");
    check(ini_get(ini.c_str(), L"experiment", L"views4_callers") == L"init,draw",
          "settings upgrade: a key this release no longer reads stays (going back still has it)");
    check(u.profiles == 1 && fs::exists(upgraded / L"profiles" / L"Mine.ini"), "settings upgrade: saved profiles counted and kept");
    check(u.played.size() == 2 && has(u.played, L"lmu") && has(u.played, L"acc"),
          "settings upgrade: used with the selected game and the session history's");
    check(upgrade_played_games(ini).size() == 2, "settings upgrade: the games used are kept for the game picker");

    const SettingsUpgrade note = pending_upgrade_note(ini);
    check(note.ran && note.backup == u.backup && note.games == u.games && note.profiles == 1 && note.updated.size() == 1 &&
              note.kept.size() == 1 && note.kept[0].was == L"250" && !note.updated[0].label.empty(),
          "settings upgrade: the notice reads back what moved");
    check(fs::exists(fs::path(u.backup) / L"what-moved.txt"), "settings upgrade: what moved, to read, beside the backup");
    const std::vector<std::wstring> lines = upgrade_lines(u);
    check(std::any_of(lines.begin(), lines.end(), [](const std::wstring& l) { return l.find(L"updated [experiment] lmu_dlss_glow_low_x10000 100 -> 500") != std::wstring::npos; }),
          "settings upgrade: the log says what was updated");
    clear_upgrade_note(ini);
    check(!pending_upgrade_note(ini).ran, "settings upgrade: the notice shows once");
    check(!upgrade_settings(ini).ran, "settings upgrade: runs once");

    // A fresh ini (the shipped one has settings_version): nothing to upgrade, no backup.
    const fs::path fresh = dir / L"fresh";
    fs::create_directories(fresh);
    const std::wstring freshIni = (fresh / L"sim-qvfr.ini").wstring();
    WritePrivateProfileStringW(L"launcher", L"settings_version", L"2", freshIni.c_str());
    WritePrivateProfileStringW(L"mods", L"picked", L"1", freshIni.c_str());
    WritePrivateProfileStringW(L"mod_acc", L"example_setting", L"50", freshIni.c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"100", freshIni.c_str());
    check(!upgrade_settings(freshIni).ran && !fs::exists(fresh / L"backup"), "settings upgrade: a fresh ini has nothing to upgrade");

    // Import into it from the 1.2.4 folder: ours backed up, our mods kept, theirs upgraded.
    SettingsUpgrade imported;
    std::wstring error;
    check(!import_settings(freshIni, fresh.wstring(), imported, error), "settings import: not from its own folder");
    check(!import_settings(freshIni, (dir / L"nowhere").wstring(), imported, error), "settings import: not from a folder with no ini");
    check(import_settings(freshIni, old.wstring(), imported, error) && imported.ran, "settings import: from a 1.2.x folder");
    check(ini_int((fs::path(imported.backup) / L"sim-qvfr.ini").wstring(), L"experiment", L"focus_density") == 100,
          "settings import: what was here is backed up first");
    check(ini_int(freshIni, L"experiment", L"focus_density") == 130, "settings import: the earlier settings are in use");
    check(ini_int(freshIni, L"mods", L"picked") == 1 && ini_int(freshIni, L"mod_acc", L"example_setting") == 50,
          "settings import: this folder's mods sections stay");
    check(ini_int(game_settings_file(freshIni, L"acc"), L"experiment", L"focus_density") == 140,
          "settings import: each game's copy comes along");
    check(ini_int(freshIni, L"experiment", L"lmu_dlss_glow_low_x10000") == 500 && settings_version(freshIni) == kSettingsVersion,
          "settings import: a 1.2.x ini is upgraded as it comes in");
    check(fs::exists(fresh / L"sessions" / L"session-20261101-100000.ini") && fs::exists(fresh / L"profiles" / L"Mine.ini"),
          "settings import: session history and profiles come along");
    check(ini_int(oldIni, L"experiment", L"lmu_dlss_glow_low_x10000") == 100, "settings import: the other folder is left as it was");
    check(pending_upgrade_note(freshIni).ran, "settings import: what moved is shown");

    // The game picker: the games used are ticked, others not, one that can't be installed not.
    std::vector<PickerEntry> entries(3);
    entries[0].id = L"lmu";
    entries[0].used = true;
    entries[0].release.tag = L"lmu-v1";
    entries[1].id = L"acc";
    entries[1].used = true;  // no release for this Sim-QVFR
    entries[2].id = L"rf2";
    entries[2].release.tag = L"rf2-v1";
    check(select_used(entries) == 1 && entries[0].ticked && !entries[1].ticked && !entries[2].ticked,
          "game picker: the games used are ticked first");
    fs::remove_all(dir, ec);
}

// The Mods card's catalog (mod_catalog.h): mod.json and settings.json read strictly, the mods folder scanned, settings
// in [mod_<id>], and what the core will decide shown before any launch (a third-party mod needs an approval).
// settings.json's richer types (sections, presets, numbers, texts, images, conditions, tooltips): read, refused when
// wrong, and what the card's conditions and presets make of the values.
void mod_settings_types_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-mod-settings-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    std::vector<ModSetting> s;
    std::wstring error;
    const char* rich = R"({"settings":[
        {"type":"section","label":"Look","help":"How it looks.","collapsed":true},
        {"key":"quality","type":"preset","label":"Quality","options":[
            {"value":"fast","label":"Fast","set":{"glare":false,"samples":2,"mode":"fast"}},
            {"value":"fine","label":"Fine","set":{"glare":true,"samples":8,"mode":"fine"}}]},
        {"key":"glare","type":"toggle","label":"Glare","default":true,"tooltip":"Light bloom round bright things."},
        {"key":"mode","type":"choice","label":"Mode","default":"fine","options":[{"value":"fast"},{"value":"fine"}]},
        {"key":"samples","type":"number","label":"Samples","min":1,"max":64,"integer":true,"default":4},
        {"key":"delay","type":"number","label":"Delay","min":0,"max":250,"step":0.5,"unit":" ms","default":12.3,
         "enable_if":{"key":"glare","equals":true}},
        {"key":"strength","type":"slider","label":"Strength","min":0,"max":1,"step":0.1,"default":0.5,
         "show_if":{"key":"mode","in":["fine"]}},
        {"type":"section","label":"About","show_if":{"key":"strength","above":0.2}},
        {"type":"text","text":"Static words."},
        {"key":"fps","type":"text","label":"Now","status":true},
        {"type":"image","file":"diagram.png","caption":"Where the views go."}]})";
    check(parse_mod_settings(rich, s, error) && s.size() == 11, "mod settings: every new type is read");
    check(s[0].kind == ModSetting::Kind::Section && s[0].collapsed && s[0].help == L"How it looks." && s[0].section == -1 &&
              s[2].section == 0 && s[8].section == 7,
          "mod settings: a section's heading and description, and the entries after it are in it");
    check(s[1].kind == ModSetting::Kind::Preset && s[1].options.size() == 2 && s[1].options[1].set.size() == 3 &&
              s[1].options[0].set[0] == std::pair<std::string, std::string>{"glare", "0"} &&
              s[1].options[0].set[1] == std::pair<std::string, std::string>{"samples", "2"},
          "mod settings: a preset's options and the values they set, as the ini holds them");
    check(s[2].tooltip == L"Light bloom round bright things.", "mod settings: a tooltip");
    check(s[4].kind == ModSetting::Kind::Number && s[4].integer && s[4].step == 1 && s[4].def == "4",
          "mod settings: an integer number (step 1)");
    check(s[5].def == "12.5" && s[5].unit == L" ms" && s[5].step_count() == 500, "mod settings: a number on its step");
    check(s[9].kind == ModSetting::Kind::Text && s[9].status && s[8].text == L"Static words." && !s[8].status,
          "mod settings: a static text and a status line");
    check(s[10].kind == ModSetting::Kind::Image && s[10].image == L"diagram.png" && s[10].help == L"Where the views go.",
          "mod settings: an image and its caption");
    check(s[5].enableIf.op == ModCondition::Op::In && s[5].enableIf.values == std::vector<std::string>{"1"} &&
              s[6].showIf.values == std::vector<std::string>{"fine"} && s[7].showIf.op == ModCondition::Op::Above,
          "mod settings: conditions read into the ini's values");

    // Conditions and presets against values.
    ModValues v{{"glare", "1"}, {"mode", "fine"}, {"samples", "8"}, {"delay", "12.5"}, {"strength", "0.5"}};
    check(mod_setting_shown(s, 6, v) && mod_setting_enabled(s, 5, v), "mod settings: conditions met");
    check(mod_setting_shown(s, 8, v), "mod settings: a section's show_if met shows its entries");
    check(mod_preset_selected(s[1], v) == 1, "mod settings: the preset whose values all match is chosen");
    v["samples"] = "6";
    check(mod_preset_selected(s[1], v) == -1, "mod settings: a value off every preset is Custom");
    v["glare"] = "0";
    check(!mod_setting_enabled(s, 5, v) && mod_setting_shown(s, 5, v), "mod settings: enable_if not met greys it out");
    v["mode"] = "fast";
    check(!mod_setting_shown(s, 6, v), "mod settings: show_if not met hides it");
    v["strength"] = "0.1";
    check(!mod_setting_shown(s, 7, v) && !mod_setting_shown(s, 8, v) && !mod_setting_shown(s, 10, v),
          "mod settings: a hidden section hides its entries");
    check(mod_condition_text(s[5].enableIf, s) == L"Glare is On" && mod_condition_text(s[7].showIf, s) == L"Strength is above 0.2",
          "mod settings: what a condition asks, for players");
    check(mod_value_text(s[5], "12.5") == L"12.5 ms" && mod_value_text(s[3], "fine") == L"fine",
          "mod settings: a value as players read it");

    // In the ini: a preset writes its settings, a number is kept on its step and range.
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    check(apply_mod_preset(ini, L"demo", s, s[1], 0), "mod settings: a preset is written");
    const ModValues written = mod_values(ini, L"demo", s);
    check(written.at("glare") == "0" && written.at("samples") == "2" && written.at("mode") == "fast" &&
              mod_preset_selected(s[1], written) == 0 && written.count("quality") == 0,
          "mod settings: a preset's settings written, the preset itself not stored");
    check(!apply_mod_preset(ini, L"demo", s, s[1], 2), "mod settings: no such preset option");
    check(write_mod_setting(ini, L"demo", s[5], "100.26") && mod_setting_value(ini, L"demo", s[5]) == "100.5" &&
              write_mod_setting(ini, L"demo", s[5], "9999") && mod_setting_value(ini, L"demo", s[5]) == "250.0",
          "mod settings: a number written on its step, within its range");
    check(write_mod_setting(ini, L"demo", s[4], "33.6") && mod_setting_value(ini, L"demo", s[4]) == "34" &&
              !write_mod_setting(ini, L"demo", s[4], "lots"),
          "mod settings: an integer number rounds; text isn't a number");
    check(!write_mod_setting(ini, L"demo", s[0], "1") && !write_mod_setting(ini, L"demo", s[1], "fast"),
          "mod settings: a section or preset has no value of its own");

    // A number with a wide range: no step limit.
    check(parse_mod_settings(R"({"settings":[{"key":"n","type":"number","min":0,"max":1000000,"step":0.01}]})", s, error) &&
              s[0].step_count() == 100000000,
          "mod settings: a number may have far more steps than a slider");

    // Bad input refuses the file.
    for (const char* bad : {
             R"({"settings":[{"type":"section"}]})",                                             // no label
             R"({"settings":[{"key":"p","type":"preset","options":[{"value":"a","set":{"x":true}},{"value":"b","set":{"x":false}}]}]})",
             R"({"settings":[{"key":"t","type":"toggle"},{"key":"p","type":"preset","options":[{"value":"a","set":{"t":3}},{"value":"b","set":{"t":false}}]}]})",
             R"({"settings":[{"key":"t","type":"toggle"},{"key":"p","type":"preset","options":[{"value":"a","set":{}},{"value":"b","set":{"t":false}}]}]})",
             R"({"settings":[{"key":"n","type":"number","min":5,"max":5}]})",
             R"({"settings":[{"key":"n","type":"number","min":0,"max":10,"step":0.5,"integer":true}]})",
             R"({"settings":[{"key":"n","type":"number","min":0,"max":1e12,"step":0.0001}]})",
             R"({"settings":[{"type":"text"}]})",
             R"({"settings":[{"type":"text","status":true}]})",
             R"({"settings":[{"type":"image","file":"..\\x.png"}]})",
             R"({"settings":[{"type":"image","file":"x.jpg"}]})",
             R"({"settings":[{"key":"a","type":"toggle","show_if":{"key":"b","equals":true}}]})",
             R"({"settings":[{"key":"a","type":"toggle","show_if":{"key":"a","equals":true}}]})",
             R"({"settings":[{"key":"a","type":"toggle"},{"key":"b","type":"toggle","show_if":{"key":"a","equals":"yes"}}]})",
             R"({"settings":[{"key":"a","type":"toggle"},{"key":"b","type":"toggle","show_if":{"key":"a","above":1}}]})",
             R"({"settings":[{"key":"a","type":"toggle"},{"key":"b","type":"toggle","show_if":{"key":"a","equals":true,"in":[false]}}]})",
             R"({"settings":[{"key":"a","type":"toggle"},{"key":"b","type":"toggle","enable_if":{"key":"a"}}]})",
             R"({"settings":["toggle"]})"}) {
        check(!parse_mod_settings(bad, s, error) && s.empty() && !error.empty(), "mod settings: bad input refuses the file");
    }
    {
        std::string many = R"({"settings":[)";
        for (int k = 0; k <= kModSettingsMax; ++k)
            many += std::string(k ? "," : "") + R"({"type":"text","text":"x"})";
        many += "]}";
        check(!parse_mod_settings(many, s, error), "mod settings: more entries than the card takes refuse the file");
        many = R"({"settings":[)";
        for (int k = 0; k < kModSettingsMax; ++k)
            many += std::string(k ? "," : "") + R"({"type":"text","text":"x"})";
        many += "]}";
        check(kModSettingsMax == 64 && parse_mod_settings(many, s, error) && s.size() == 64,
              "mod settings: 64 entries are taken");
    }
    // A choice of up to 8 options (a pop-up past 4); a preset stays at 4.
    {
        const auto options = [](int n, bool set) {
            std::string o;
            for (int k = 0; k < n; ++k)
                o += std::string(k ? "," : "") + R"({"value":"o)" + std::to_string(k) + R"(","label":"Option )" +
                     std::to_string(k) + "\"" + (set ? R"(,"set":{"t":true})" : "") + "}";
            return o;
        };
        check(parse_mod_settings(R"({"settings":[{"key":"c","type":"choice","default":"o7","options":[)" + options(8, false) + "]}]}",
                                 s, error) &&
                  s.size() == 1 && s[0].options.size() == 8 && s[0].def == "o7" && s[0].options[5].label == L"Option 5",
              "mod settings: a choice of 8 options, its default the last");
        check(!parse_mod_settings(R"({"settings":[{"key":"c","type":"choice","options":[)" + options(9, false) + "]}]}", s, error) &&
                  error.find(L"2 to 8") != std::wstring::npos,
              "mod settings: 9 options refuse the file");
        check(parse_mod_settings(R"({"settings":[{"key":"t","type":"toggle"},{"key":"p","type":"preset","options":[)" +
                                     options(4, true) + "]}]}",
                                 s, error) &&
                  !parse_mod_settings(R"({"settings":[{"key":"t","type":"toggle"},{"key":"p","type":"preset","options":[)" +
                                          options(5, true) + "]}]}",
                                      s, error) &&
                  error.find(L"2 to 4") != std::wstring::npos,
              "mod settings: a preset still takes 2 to 4");
    }
    // The old three types read as before (schema version 1 unchanged).
    check(parse_mod_settings(R"({"settings":[{"key":"glare","type":"toggle","default":true}]})", s, error) && s[0].section == -1 &&
              !s[0].showIf.any() && s[0].tooltip.empty(),
          "mod settings: a version 1 file reads as it did");

    // The SDK demo mod's settings.json (every type) reads, its preset and conditions as the README says.
    {
        const fs::path demo = fs::path(__FILE__).parent_path().parent_path() / L"sdk" / L"examples" / L"demo-mod" / L"settings.json";
        std::ifstream in(demo, std::ios::binary);
        if (in) {
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            std::vector<ModSetting> d;
            check(parse_mod_settings(text, d, error) && d.size() == 10, "mod settings: the SDK demo's settings.json reads");
            const auto at = [&](const char* key) {
                for (size_t k = 0; k < d.size(); ++k)
                    if (d[k].key == key)
                        return k;
                return d.size();
            };
            if (d.size() == 10) {
                ModValues dv{{"qvfr", "1"}, {"focus_views", "marked"}, {"frame_width", "12"}, {"log_every", "10"}};
                check(mod_preset_selected(d[at("look")], dv) == 0 && mod_setting_shown(d, at("frame_width"), dv),
                      "mod settings: the demo's preset and show_if");
                dv["focus_views"] = "drawn";
                check(mod_preset_selected(d[at("look")], dv) == 2 && !mod_setting_shown(d, at("frame_width"), dv),
                      "mod settings: the demo's Clean preset hides the frame width");
                dv["qvfr"] = "0";
                check(!mod_setting_enabled(d, at("focus_views"), dv), "mod settings: the demo's enable_if");
            }
        }
    }
    // The status file the mod writes (mod_status.hpp).
    std::map<std::string, std::wstring> lines;
    check(parse_mod_status(R"({"status":{"fps":"90 fps","Bad Key":"x","n":3}})", lines) && lines.size() == 1 &&
              lines["fps"] == L"90 fps",
          "mod settings: status lines read, a bad key or a non-text value left out");
    check(!parse_mod_status("[]", lines) && !parse_mod_status(R"({"fps":"x"})", lines),
          "mod settings: a status.json that isn't one");
    check(parse_mod_status(R"({"status":{"long":")" + std::string(500, 'a') + R"("}})", lines) &&
              lines["long"].size() == kModStatusLine,
          "mod settings: a long status line is cut");
    fs::create_directories(dir / L"mods" / L"demo");
    ModEntry m;
    m.id = L"demo";
    m.folder = (dir / L"mods" / L"demo").wstring();
    parse_mod_settings(rich, m.settings, error);
    check(m.wants_status() && !refresh_mod_status(m), "mod settings: no status.json yet: nothing to show");
    std::ofstream(dir / L"mods" / L"demo" / L"status.json", std::ios::binary) << R"({"status":{"fps":"QVFR on"}})";
    check(refresh_mod_status(m) && m.status["fps"] == L"QVFR on" && !refresh_mod_status(m),
          "mod settings: status.json read when it changes, not again when it hasn't");

    // Images: a plain PNG name in the mod's folder, small enough.
    std::ofstream(dir / L"mods" / L"demo" / L"diagram.png", std::ios::binary) << "png";
    check(!mod_image_path(m.folder, L"diagram.png").empty() && mod_image_path(m.folder, L"..\\diagram.png").empty() &&
              mod_image_path(m.folder, L"missing.png").empty() && mod_image_path(m.folder, L"diagram.bmp").empty(),
          "mod settings: an image is a PNG of the mod's own folder");
    std::ofstream(dir / L"mods" / L"demo" / L"big.png", std::ios::binary) << std::string(kModImageBytes + 1, 'x');
    check(mod_image_path(m.folder, L"big.png").empty(), "mod settings: an image over 512 KB isn't shown");
    fs::remove_all(dir, ec);
}

// A mod's own game tabs (layout.json), its sections placed by id or on a tab of a game it doesn't add, the default
// layout (today's tabs) and the first-party mods' layout files that reproduce it; where reports go.
void mod_layout_checks() {
    std::vector<ModSetting> s;
    std::wstring error;
    check(parse_mod_settings(R"({"settings":[
        {"type":"section","id":"look","label":"Look","tab":"picture"},
        {"key":"glare","type":"toggle"},
        {"type":"section","id":"diag","label":"Diagnostics","tab":"headset"},
        {"type":"section","label":"Plain"}]})", s, error) &&
              s[0].sectionId == "look" && s[0].tab == 0 && s[2].tab == 1 && s[3].tab == 2 && s[3].sectionId.empty(),
          "layout: a section's id and tab (default game)");
    check(!parse_mod_settings(R"({"settings":[{"type":"section","label":"A","tab":"overview"}]})", s, error) &&
              !parse_mod_settings(R"({"settings":[{"type":"section","id":"a","label":"A"},{"type":"section","id":"a","label":"B"}]})", s, error) &&
              !parse_mod_settings(R"({"settings":[{"type":"section","id":"Bad Id","label":"A"}]})", s, error),
          "layout: a bad tab, a section id twice or not a name refuses settings.json");
    parse_mod_settings(R"({"settings":[{"type":"section","id":"look","label":"Look"},{"key":"glare","type":"toggle"},
        {"type":"section","id":"diag","label":"Diagnostics"}]})", s, error);

    std::vector<ModPage> pages;
    std::vector<std::wstring> notes;
    check(parse_mod_layout(R"({"pages":[
        {"id":"look","label":"Look","icon":"square","cards":[{"mod":"look"},{"core":"resolution"},{"core":"foveation"}]},
        {"id":"diag","label":"Diagnostics","icon":"circle","cards":[{"mod":"diag"},{"core":"overlay"}]}]})",
                           s, pages, notes, error) &&
              pages.size() == 2 && notes.empty() && pages[0].label == L"Look" && pages[0].icon == 0 && pages[1].icon == 1 &&
              pages[0].cards.size() == 3 && !pages[0].cards[0].core && pages[0].cards[0].id == "look" &&
              pages[0].cards[1].core && pages[0].cards[1].id == "resolution",
          "layout: tabs of core and mod cards, in order");
    check(parse_mod_layout(R"({"pages":[{"id":"a","label":"A","cards":[{"core":"warp_drive"},{"core":"launch_checks"},
        {"core":"openxr_layers"},{"mod":"nothing"},{"core":"clock"},{"core":"clock"},{"core":"clock","mod":"look"},{}]}]})",
                           s, pages, notes, error) &&
              pages.size() == 1 && pages[0].cards.size() == 1 && pages[0].cards[0].id == "clock" && notes.size() == 7,
          "layout: unknown ids, Game tab cards, missing sections, twice and malformed cards left out, each said");
    check(notes[0].find(L"core:warp_drive") != std::wstring::npos && notes[1].find(L"Game tab") != std::wstring::npos,
          "layout: the notes name the card and why");
    // Cheeky's cards (gone in 2.0.1): a layout that still names them loads as before, no note, the cards kept by id.
    check(parse_mod_layout(R"({"pages":[{"id":"a","label":"A","cards":[{"core":"dlss"},{"core":"foveated_dlss"},
        {"core":"frame_generation"}]}]})", s, pages, notes, error) &&
              pages.size() == 1 && pages[0].cards.size() == 3 && notes.empty() && pages[0].cards[1].id == "foveated_dlss",
          "layout: foveated_dlss and frame_generation still load (Cheeky's cards, shown as nothing)");
    // More tabs than Picture and Headset: up to five, each with its own mark (a shape and a colour), defaults by place.
    check(parse_mod_layout(R"({"pages":[{"id":"a","label":"A","cards":[]},{"id":"b","label":"B","cards":[]},
        {"id":"c","label":"C","icon":"ring","color":"yellow","cards":[{"core":"clock"}]},{"id":"d","label":"D","cards":[]},
        {"id":"e","label":"E","icon":"hexagon","color":"pink","cards":[]}]})", s, pages, notes, error) &&
              pages.size() == 5 && pages[0].icon == 0 && pages[0].color == 0 && pages[1].icon == 1 && pages[1].color == 1 &&
              pages[2].icon == 3 && pages[2].color == 4 && pages[3].icon == 3 && pages[3].color == 3 && pages[4].icon == 2 &&
              pages[4].color == 4 && notes.size() == 2,
          "layout: five tabs, their marks chosen or by place, an unknown icon or colour said and its default used");
    for (const char* bad : {R"({"pages":[]})", R"({"pages":[{"id":"a","label":"A","cards":[]},{"id":"b","label":"B","cards":[]},
                                                 {"id":"c","label":"C","cards":[]},{"id":"d","label":"D","cards":[]},
                                                 {"id":"e","label":"E","cards":[]},{"id":"f","label":"F","cards":[]}]})",
                            R"({"pages":[{"id":"a","cards":[]}]})", R"({"pages":[{"id":"a","label":"A"}]})",
                            R"({"pages":[{"id":"a","label":"A","cards":[]},{"id":"a","label":"B","cards":[]}]})",
                            R"({"pages":[{"label":"A","cards":[]}]})", "not json", R"({"tabs":[]})"})
        check(!parse_mod_layout(bad, s, pages, notes, error) && pages.empty() && !error.empty(),
              "layout: no tabs, more than five, no label, no cards, an id twice or none refuse layout.json");

    // The default layout: today's Picture and Headset tabs, every card of core_cards.h in its order.
    const std::vector<ModPage> def = default_layout();
    size_t picture = 0, headset = 0;
    for (const CoreCardId& c : kCoreCards) {
        picture += c.page == 0 ? 1 : 0;
        headset += c.page == 1 ? 1 : 0;
    }
    check(def.size() == 2 && def[0].label == L"Picture" && def[1].label == L"Headset" && def[0].cards.size() == picture &&
              def[1].cards.size() == headset && def[0].cards.front().id == "resolution" && def[1].cards.back().id == "hotkeys",
          "layout: the default is today's Picture and Headset tabs");
    // Sim-QVFR's own mods' layout.json: the default, exactly (the reference examples).
    const fs::path games = fs::path(__FILE__).parent_path().parent_path() / L"src" / L"games";
    int read = 0;
    for (const wchar_t* game : {L"ace", L"lmu", L"rf2", L"scssoftware", L"xplane"}) {
        std::ifstream in(games / game / L"layout.json", std::ios::binary);
        if (!in)
            continue;
        ++read;
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<ModSetting> none;
        check(parse_mod_layout(text, none, pages, notes, error) && notes.empty() && pages == def,
              "layout: a first-party mod's layout.json reproduces today's tabs");
    }
    check(read == 5 || read == 0, "layout: every first-party mod has its layout.json");
    check(known_core_card("dlss_nr") && !known_core_card("games") && guardrail_card("get_help") && !guardrail_card("clock"),
          "layout: the core card ids; the guardrail cards");

    // mod.json "issues": its repository, form and field ids.
    ModEntry m;
    check(parse_mod_manifest(R"({"id":"ams2","dll":"a.dll","source":"https://github.com/oxhype/ams2-qvfr/tree/main/src",
        "license":"MIT"})", m, error) &&
              m.issuesRepo == L"oxhype/ams2-qvfr" && m.issuesTemplate.empty() && !m.issuesBlock,
          "issues: without a block, the source's GitHub repository and a plain issue");
    check(parse_mod_manifest(R"({"id":"ams2","dll":"a.dll","source":"https://github.com/oxhype/ams2-qvfr","license":"MIT",
        "issues":{"repo":"oxhype/ams2-issues","template":"sqvfr-report.yml","fields":{"what":"description","gpu":"graphics",
        "Bad Key":"x","crash":"has space"}}})", m, error) &&
              m.issuesRepo == L"oxhype/ams2-issues" && m.issuesTemplate == "sqvfr-report.yml" && m.issuesFields.size() == 2 &&
              m.issuesFields["what"] == "description",
          "issues: the block's repository, form and field map (bad entries left out)");
    check(parse_mod_manifest(R"({"id":"ams2","dll":"a.dll","source":"https://gitlab.com/x/y","license":"MIT",
        "issues":{"template":"../evil.yml"}})", m, error) &&
              m.issuesRepo.empty() && m.issuesTemplate.empty(),
          "issues: no GitHub repository, and a form name that isn't a plain file name, left out");
    check(github_repo_of(L"https://github.com/a/b/tree/x") == L"a/b" && github_repo_of(L"https://github.com/a").empty() &&
              github_repo_of(L"https://example.org/a/b").empty(),
          "issues: a GitHub link's repository");

    // Where reports go.
    check(issue_route(false, true, false) == IssueRoute::Ours && issue_route(false, false, true) == IssueRoute::Ours,
          "report: Sim-QVFR's own games and mods report to Sim-QVFR");
    check(issue_route(true, true, false) == IssueRoute::Modder && issue_route(true, false, false) == IssueRoute::ModderNoRepo,
          "report: a community mod's game reports to its author, never to Sim-QVFR");
    check(issue_route(true, true, true) == IssueRoute::OursCoreFault && issue_route(true, false, true) == IssueRoute::OursCoreFault,
          "report: a crash in Sim-QVFR's core goes to Sim-QVFR, even for a community mod's game");
    check(core_fault_note(L"AMS2 QVFR").find(L"AMS2 QVFR") != std::wstring::npos, "report: and it says so");

    IssueReport r;
    r.version = L"1.2.4-nightly.20261126";
    r.description = L"The focus view flickers";
    r.zipName = L"sim-qvfr-report.zip";
    r.lastCrash = L"AMS2, 2026-11-26 21:00: 0xC0000005 in ams2-qvfr.dll+0x10";
    ModIssueTarget t;
    t.repo = L"oxhype/ams2-qvfr";
    t.form = "sqvfr-report.yml";
    t.fields = {{"what", "description"}};
    t.modId = L"ams2";
    t.modName = L"AMS2 QVFR";
    t.modVersion = L"0.3.0";
    t.game = L"Automobilista 2";
    const std::vector<IssueField> fields = mod_issue_fields(r, t);
    check(fields.size() == std::size(kModIssueKeys) && fields[0].id == "description" && fields[0].value == r.description &&
              fields[2].id == "version" && fields[3].value == L"AMS2 QVFR (ams2) v0.3.0" && fields[4].value == L"Automobilista 2" &&
              fields[9].value == r.lastCrash,
          "report: the author's form gets every key, under its own ids where it maps them");
    const std::string url = mod_issue_url(r, t);
    check(url.rfind("https://github.com/oxhype/ams2-qvfr/issues/new?template=sqvfr-report.yml&title=", 0) == 0 &&
              url.find("&description=The%20focus%20view%20flickers") != std::string::npos &&
              url.find("&mod=AMS2%20QVFR") != std::string::npos,
          "report: the new-issue link on the author's form, prefilled");
    t.form.clear();
    const std::string plain = mod_issue_url(r, t);
    check(plain.rfind("https://github.com/oxhype/ams2-qvfr/issues/new?title=", 0) == 0 &&
              plain.find("template=") == std::string::npos && plain.find("&body=") != std::string::npos &&
              plain.find("Last%20crash") != std::string::npos,
          "report: no form of theirs: a plain issue, every field in its body");
    r.description = std::wstring(20000, L'x') + L"\n";
    for (int k = 0; k < 400; ++k)
        r.description += L"a long line of what happened, over and over\n";
    t.form = "sqvfr-report.yml";
    const std::string longUrl = mod_issue_url(r, t, 2000);
    check(longUrl.size() <= 2000 && longUrl.find("Trimmed") != std::string::npos, "report: a long report is trimmed to fit, and says so");
    t.form.clear();
    const std::string longPlain = mod_issue_url(r, t, 2000);
    check(longPlain.size() <= 2000, "report: a long plain issue fits too");

    // The author's form, checked before a link names it: there, its link; missing or not checkable, the plain issue.
    check(issue_form_api_path(L"oxhype/ams2-qvfr", "sqvfr-report.yml") ==
              L"/repos/oxhype/ams2-qvfr/contents/.github/ISSUE_TEMPLATE/sqvfr-report.yml",
          "report: the form's place on the repository's default branch");
    check(issue_form_found(true, R"({"type":"file","name":"sqvfr-report.yml"})") &&
              !issue_form_found(false, R"({"message":"Not Found"})") && !issue_form_found(true, R"({"type":"dir"})") &&
              !issue_form_found(true, "not json") && !issue_form_found(false, ""),
          "report: the form found only when GitHub answers with its file");
    r.description = L"The focus view flickers";
    t.form = usable_issue_form("sqvfr-report.yml", true);
    check(mod_issue_url(r, t).find("template=sqvfr-report.yml") != std::string::npos,
          "report: a form that is there: the link names it");
    t.form = usable_issue_form("sqvfr-report.yml", false);
    const std::string fallback = mod_issue_url(r, t);
    check(t.form.empty() && fallback.find("template=") == std::string::npos && fallback.find("&body=") != std::string::npos,
          "report: a form that isn't there (or no answer): the plain issue, every field in its body");

    // The last crash's owner, kept for the routing.
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-layout-test";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::wstring runtime = (dir / L"runtime.ini").wstring();
    DeleteFileW(runtime.c_str());
    CrashBlame core;
    core.owner = CrashOwner::Core;
    core.fault = CrashFault{CrashFault::From::Windows, L"E:\\pkg\\layer\\sim-qvfr.dll", 0xC0000005, 0x10};
    save_last_crash(runtime, L"Automobilista 2", core, false);
    check(last_crash_in_core(runtime, L"Automobilista 2") && !last_crash_in_core(runtime, L"Le Mans Ultimate"),
          "report: a crash in the core is known as that game's");
    core.owner = CrashOwner::TheirMod;
    save_last_crash(runtime, L"Automobilista 2", core, false);
    check(!last_crash_in_core(runtime, L"Automobilista 2"), "report: a crash in the mod isn't the core's");
    fs::remove_all(dir, ec);
}

void mod_catalog_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-mod-catalog-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"mods" / L"demo");
    fs::create_directories(dir / L"mods" / L"broken");
    fs::create_directories(dir / L"mods" / L"empty");  // no mod.json: not a mod

    ModEntry m;
    std::wstring error;
    check(parse_mod_manifest(R"({"id":"demo","name":"Demo mod","author":"Someone","version":"0.1","dll":"demo.dll",
                                "source":"https://github.com/someone/demo","license":"MIT",
                                "games":[{"id":"ats"},{"id":"bad id"}]})",
                             m, error) &&
              m.id == L"demo" && m.name == L"Demo mod" && m.dll == L"demo.dll" && m.games.size() == 1,
          "mods: a good mod.json is read (a game with a bad id left out)");
    check(m.source == L"https://github.com/someone/demo" && m.license == L"MIT", "mods: its source link and licence");
    check(m.sdk.empty() && m.abi == 0, "mods: no sdk or abi: unknown");
    check(!m.patchesGameCode, "mods: a mod.json without patchesGameCode doesn't patch game code");
    {
        ModEntry p;
        check(parse_mod_manifest(R"({"id":"demo","dll":"demo.dll","source":"https://github.com/someone/demo","license":"MIT",
                                    "patchesGameCode":true})", p, error) && p.patchesGameCode,
              "mods: patchesGameCode is read");
        ModEntry q;
        check(!parse_mod_manifest(R"({"id":"demo","dll":"demo.dll","source":"https://github.com/someone/demo","license":"MIT",
                                     "patchesGameCode":"yes"})", q, error),
              "mods: a patchesGameCode that isn't true or false refuses the mod.json");
    }
    ModEntry stamped;
    check(parse_mod_manifest(R"({"sdk":"1.2.3-nightly.20261124","abi":1,"id":"demo","dll":"demo.dll",
                                "source":"https://github.com/someone/demo","license":"MIT"})",
                             stamped, error) &&
              stamped.sdk == L"1.2.3-nightly.20261124" && stamped.abi == 1,
          "mods: the SDK it was built with (stamped by SqvfrMod.cmake)");
    for (const char* closed : {R"({"id":"demo","dll":"demo.dll"})", R"({"id":"demo","dll":"demo.dll","source":"https://github.com/a/b"})",
                               R"({"id":"demo","dll":"demo.dll","source":"http://github.com/a/b","license":"MIT"})",
                               R"({"id":"demo","dll":"demo.dll","source":"https://github.com","license":"MIT"})"}) {
        ModEntry c;
        check(!parse_mod_manifest(closed, c, error), "mods: a mod without a source link (https, to a project) and licence is refused");
    }
    ModEntry own;
    check(parse_mod_manifest(R"({"id":"scs","dll":"sim-qvfr-scs.dll"})", own, error), "mods: Sim-QVFR's own needs neither");
    for (const char* bad : {R"({"source":"https://github.com/someone/demo","license":"MIT","id":"demo","dll":"..\\x.dll"})", R"({"source":"https://github.com/someone/demo","license":"MIT","id":"demo","dll":"C:/x.dll"})",
                            R"({"source":"https://github.com/someone/demo","license":"MIT","id":"demo","dll":"demo.exe"})", R"({"source":"https://github.com/someone/demo","license":"MIT","id":"Demo!","dll":"d.dll"})", "not json"}) {
        ModEntry b;
        check(!parse_mod_manifest(bad, b, error), "mods: a mod.json with a bad id or dll is refused");
    }
    ModEntry wrongFolder;
    wrongFolder.id = L"other";
    check(!parse_mod_manifest(R"({"id":"demo","dll":"d.dll"})", wrongFolder, error),
          "mods: an id that isn't its folder's name is refused");

    std::vector<ModSetting> settings;
    check(parse_mod_settings(R"({"settings":[{"key":"glare","type":"toggle","label":"Glare","default":true},
        {"key":"mode","type":"choice","label":"Mode","default":"fine",
         "options":[{"value":"fast","label":"Fast"},{"value":"fine","label":"Fine"}]}]})",
                             settings, error) &&
              settings.size() == 2 && settings[0].def == "1" && settings[1].def == "fine" && settings[1].options.size() == 2,
          "mods: settings.json's toggle and choice are read");
    check(!parse_mod_settings(R"({"settings":[{"key":"a","type":"dial"}]})", settings, error) && settings.empty(),
          "mods: an unknown setting type refuses the file");
    // Sliders: a range, a step, a unit; the number kept on the step and within the range.
    check(parse_mod_settings(R"({"settings":[{"key":"gain","type":"slider","label":"Gain","min":0,"max":2,"step":0.05,
        "default":0.5,"unit":" x"}]})",
                             settings, error) &&
              settings.size() == 1 && settings[0].kind == ModSetting::Kind::Slider && settings[0].steps() == 40 &&
              settings[0].def == "0.50" && settings[0].unit == L" x",
          "mods: a slider is read, its default on its step");
    check(!parse_mod_settings(R"({"settings":[{"key":"a","type":"slider","min":1,"max":1,"step":0.1}]})", settings, error),
          "mods: a slider with no range refuses the file");
    check(!parse_mod_settings(R"({"settings":[{"key":"a","type":"slider","min":0,"max":100,"step":0.01}]})", settings, error),
          "mods: a slider with more than 1000 steps refuses the file");
    check(!parse_mod_settings(R"({"settings":[{"key":"a","type":"slider","min":0,"max":1}]})", settings, error),
          "mods: a slider without a step refuses the file");
    {
        ModSetting sl;
        sl.kind = ModSetting::Kind::Slider;
        sl.min = -10;
        sl.max = 10;
        sl.step = 2.5;
        double v = 0;
        check(mod_number_text(3.6, sl) == "2.5" && mod_number_text(99, sl) == "10.0" && mod_number_text(-0.4, sl) == "0.0",
              "mods: a slider's number on its step, within its range, never -0");
        check(mod_slider_value("7.4", sl, v) && v == 7.5 && !mod_slider_value("loud", sl, v) && !mod_slider_value("", sl, v),
              "mods: a slider's value from text");
        sl.step = 1;
        check(mod_number_text(4.4, sl) == "4", "mods: a whole-number step has no decimals");
    }
    check(!parse_mod_settings(R"({"settings":[{"key":"a","type":"toggle"},{"key":"a","type":"toggle"}]})", settings, error),
          "mods: two settings with one key refuse the file");
    check(!parse_mod_settings(R"({"settings":[{"key":"m","type":"choice","options":[{"value":"x"}]}]})", settings, error),
          "mods: a choice with one option refuses the file");

    auto put = [](const fs::path& p, const std::string& text) {
        std::ofstream(p, std::ios::binary) << text;
    };
    put(dir / L"mods" / L"demo" / L"mod.json", R"({"id":"demo","name":"Demo","author":"Someone","dll":"demo.dll","source":"https://github.com/someone/demo","license":"MIT"})");
    put(dir / L"mods" / L"demo" / L"demo.dll", "not really a dll");
    put(dir / L"mods" / L"demo" / L"settings.json",
        R"({"settings":[{"key":"glare","type":"toggle","label":"Glare","default":true},
            {"key":"gain","type":"slider","label":"Gain","min":0,"max":1,"step":0.1,"default":0.3}]})");
    put(dir / L"mods" / L"broken" / L"mod.json", R"({"id":"broken"})");
    const std::vector<ModEntry> mods = scan_mods((dir / L"mods").wstring());
    check(mods.size() == 2 && mods[0].id == L"broken" && !mods[0].error.empty() && mods[1].id == L"demo" &&
              mods[1].error.empty() && mods[1].settings.size() == 2,
          "mods: the folder's mods are found by id, a broken one says why");
    const std::wstring demoFolder = (dir / L"mods" / L"demo").wstring();
    check(mod_listed(mods, L"DEMO", demoFolder) && mod_listed(mods, L"broken", (dir / L"mods" / L"broken").wstring()) &&
              !mod_listed(mods, L"demo", (dir / L"elsewhere" / L"demo").wstring()) &&
              !mod_listed(mods, L"gone", (dir / L"mods" / L"gone").wstring()) && !mod_listed({}, L"demo", demoFolder),
          "mods: a mod is listed by its id and folder; a removed one isn't (its game leaves the rail)");
    std::vector<ModEntry> full(static_cast<size_t>(kModsMax));
    check(mod_listed(full, L"demo", demoFolder) && !mod_listed(full, L"gone", (dir / L"mods" / L"gone").wstring()),
          "mods: past a full list (kModsMax), a mod whose mod.json is there counts; a removed one doesn't");

    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    WritePrivateProfileStringW(L"launcher", L"game", L"ats", ini.c_str());
    const ModEntry& demo = mods[1];
    const ModSetting& glare = demo.settings[0];
    check(mod_setting_value(ini, L"demo", glare) == "1", "mods: an unset setting is its default");
    check(write_mod_setting(ini, L"demo", glare, "0") && mod_setting_value(ini, L"demo", glare) == "0",
          "mods: a setting is written to [mod_<id>]");
    check(!write_mod_setting(ini, L"demo", glare, "maybe"), "mods: a value the setting doesn't have isn't written");
    const ModSetting& gain = demo.settings[1];
    check(mod_setting_value(ini, L"demo", gain) == "0.3", "mods: an unset slider is its default");
    check(write_mod_setting(ini, L"demo", gain, "0.66") && mod_setting_value(ini, L"demo", gain) == "0.7",
          "mods: a slider is written on its step");
    check(write_mod_setting(ini, L"demo", gain, "5") && mod_setting_value(ini, L"demo", gain) == "1.0",
          "mods: a slider is written within its range");
    check(!write_mod_setting(ini, L"demo", gain, "loud"), "mods: a slider's text that isn't a number isn't written");
    WritePrivateProfileStringW(L"mod_demo", L"gain", L"nonsense", ini.c_str());
    check(mod_setting_value(ini, L"demo", gain) == "0.3", "mods: a slider's bad ini value reads as its default");
    check(!per_game_key(L"mod_demo", L"glare") && !per_game_key(L"mods", L"demo_sha256"),
          "mods: mods' settings and approvals are shared, not per game");

    ModStatus st = mod_status(demo, ini, false);
    check(st.approvable && st.offline.trust == mod_api::ModTrust::Refused && !st.facts.signatureTrusted,
          "mods: an unsigned third-party mod needs an approval");
    mod_api::ModApproval a;
    a.sha256 = st.facts.sha256;
    a.online = true;
    mod_api::write_mod_approval(ini, L"demo", a);
    st = mod_status(demo, ini, false);
    check(st.offline.trust == mod_api::ModTrust::Community && st.online.trust == mod_api::ModTrust::Refused,
          "mods: approved, it loads offline; unsigned, never online");
    put(dir / L"mods" / L"demo" / L"demo.dll", "an update");
    st = mod_status(demo, ini, false);
    check(st.offline.trust == mod_api::ModTrust::Refused && st.approvable, "mods: a changed DLL needs approving again");
    {
        ModEntry patching = demo;
        patching.patchesGameCode = true;
        mod_api::ModApproval again;
        again.sha256 = mod_status(patching, ini, false).facts.sha256;
        again.online = true;
        mod_api::write_mod_approval(ini, L"demo", again);
        const ModStatus ps = mod_status(patching, ini, false);
        check(ps.offline.trust == mod_api::ModTrust::Community && ps.online.trust == mod_api::ModTrust::Refused &&
                  ps.online.why.find("patches game code") != std::string::npos,
              "mods: a mod that patches game code, approved: offline yes, online never");
    }
    fs::remove_all(dir, ec);
}

// A standalone mod's own ini imported into [mod_<id>] once (mod.json "importIni"; mod_catalog.h import_mod_ini): each
// value converted to its setting's type, the ones it can't take skipped and said, the standalone ini never written.
void mod_import_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-mod-import-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"game" / L"x64" / L"qvfr");
    ModEntry m;
    std::wstring error;
    check(parse_mod_manifest(R"({"id":"ams2","dll":"ams2.dll","source":"https://github.com/someone/ams2","license":"MIT",
                                "games":[{"id":"ams2"}],
                                "importIni":{"path":"x64\\qvfr\\qvfr.ini","map":{
                                  "quad.eye_tracking":"gaze","quad.mode":"mode","quad.periphery":"periphery",
                                  "quad.focus":"focus","quad.count":"count","quad.missing":"gaze2","quad.note":"about",
                                  "quad.bad_toggle":"gaze3","quad.bad_mode":"mode2","dlss.v1.sharp":"sharp"}}})",
                             m, error) &&
              m.importPath == L"x64\\qvfr\\qvfr.ini" && m.importMap.size() == 10 && m.importProblem.empty(),
          "import: importIni read (path, and 10 entries)");
    // A bad block is left out (the mod still reads), and said.
    for (const char* bad : {R"("importIni":{"path":"C:\\x.ini","map":{"a.b":"c"}})", R"("importIni":{"path":"..\\x.ini","map":{"a.b":"c"}})",
                            R"("importIni":{"path":"x.ini","map":{}})", R"("importIni":{"path":"x.ini","map":{"nodot":"c"}})",
                            R"("importIni":{"path":"x.ini","map":{"a.b":"Not A Key"}})", R"("importIni":"x.ini")"}) {
        ModEntry b;
        check(parse_mod_manifest(std::string(R"({"id":"ams2","dll":"ams2.dll","source":"https://github.com/someone/ams2","license":"MIT",)") +
                                     bad + "}",
                                 b, error) &&
                  b.importPath.empty() && b.importMap.empty() && !b.importProblem.empty(),
              "import: a bad importIni is left out and said; the mod still reads");
    }
    check(parse_mod_settings(R"({"settings":[
            {"key":"gaze","type":"toggle"},{"key":"gaze2","type":"toggle"},{"key":"gaze3","type":"toggle","default":true},
            {"key":"mode","type":"choice","default":"fixed","options":[{"value":"fixed","label":"Fixed"},{"value":"eye","label":"Eye tracked"}]},
            {"key":"mode2","type":"choice","options":[{"value":"a"},{"value":"b"}]},
            {"key":"periphery","type":"slider","min":10,"max":100,"step":5,"default":50,"unit":"%"},
            {"key":"focus","type":"slider","min":10,"max":100,"step":5,"default":50},
            {"key":"count","type":"number","min":1,"max":8,"integer":true,"default":2},
            {"key":"sharp","type":"number","min":0,"max":1,"step":0.01,"default":0.5},
            {"key":"about","type":"text","label":"About","text":"x"}]})",
                             m.settings, error),
          "import: the mod's settings.json");
    const std::wstring standalone = (dir / L"game" / L"x64" / L"qvfr" / L"qvfr.ini").wstring();
    const std::string standaloneText = "[quad]\r\neye_tracking=true\r\nmode=Eye Tracked\r\nperiphery=37\r\nfocus=250\r\ncount= 3 \r\n"
                                       "note=hello\r\nbad_toggle=maybe\r\nbad_mode=c\r\n[dlss.v1]\r\nsharp=0.333\r\n";
    write_file(standalone, standaloneText);
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    write_file(ini, "[mods]\r\n[mod_ams2]\r\n");
    std::string value;
    check(mod_import_value(m.settings[0], L"ON", value) && value == "1" && mod_import_value(m.settings[0], L"no", value) &&
              value == "0" && !mod_import_value(m.settings[0], L"2", value),
          "import: a toggle from 1/0, true/false, on/off, yes/no");
    check(mod_import_value(m.settings[3], L"EYE", value) && value == "eye" && mod_import_value(m.settings[3], L"eye tracked", value) &&
              value == "eye" && !mod_import_value(m.settings[3], L"auto", value),
          "import: a choice by its value or label, any case");
    check(mod_import_value(m.settings[5], L"37", value) && value == "35" && !mod_import_value(m.settings[5], L"5", value) &&
              !mod_import_value(m.settings[5], L"37x", value),
          "import: a slider on its step, out of range or not a number refused");

    check(mod_import_due(ini, m), "import: due before the first launch");
    const std::vector<std::wstring> lines = import_mod_ini(ini, m, (dir / L"game").wstring());
    const ModValues v = mod_values(ini, L"ams2", m.settings);
    check(v.at("gaze") == "1" && v.at("mode") == "eye" && v.at("periphery") == "35" && v.at("count") == "3" &&
              v.at("sharp") == "0.33",
          "import: toggle, choice (by label), slider (on its step), number, a dotted section");
    check(v.at("focus") == "50" && v.at("gaze2") == "0" && v.at("gaze3") == "1" && v.at("mode2") == "a",
          "import: out of range, missing and unknown values leave the defaults");
    const auto said = [&](const wchar_t* what) {
        return std::any_of(lines.begin(), lines.end(), [&](const std::wstring& l) { return l.find(what) != std::wstring::npos; });
    };
    check(!lines.empty() && lines[0].find(L"5 of 10 settings") != std::wstring::npos && said(L"quad.focus -> focus skipped") &&
              said(L"quad.missing -> gaze2 skipped (not in the file)") && said(L"quad.note -> about skipped") &&
              said(L"\"maybe\"") && said(L"\"c\""),
          "import: what it took, and each skip said for the log");
    check(read_text(standalone) == standaloneText, "import: the standalone mod's ini is never written");
    check(!mod_import_due(ini, m) && import_mod_ini(ini, m, (dir / L"game").wstring()).empty(),
          "import: once (recorded), nothing on the next launch");
    write_mod_setting(ini, L"ams2", m.settings[0], "0");
    check(!mod_import_due(ini, m) && mod_values(ini, L"ams2", m.settings).at("gaze") == "0",
          "import: the player's own change since stays");
    write_file(ini, "[mods]\r\nams2_imported=1\r\n");
    check(mod_import_due(ini, m), "import: due again when [mod_ams2] holds none of the mapped settings");
    write_file(ini, "[mods]\r\n");
    ModEntry none = m;
    check(import_mod_ini(ini, none, (dir / L"elsewhere").wstring()).size() == 1 && mod_import_due(ini, none),
          "import: no file to read: said, not recorded (the next launch looks again)");
    fs::remove_all(dir, ec);
}

// An elevated launch's registrations (explicit_layers.h), on a scratch key holding someone else's values: only ours
// are added and taken out, nothing else changes, the key stays, and only what the ledger lists comes out.
// What older versions left in their log folders (launcher/leftovers.h): only the copies of a game's program, by name,
// content, place and kind; nothing else, whatever it is called.
void leftovers_checks() {
    const fs::path root = temp_path(L"simqvfr-leftovers-test"), logs = root / L"logs", layerLogs = root / L"layer" / L"logs";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(logs / L"captures");
    fs::create_directories(layerLogs);
    // A Windows program as the old copy was: "MZ", the PE header's offset at 0x3c, "PE\0\0" there.
    std::string program(0x200, '\0');
    program[0] = 'M';
    program[1] = 'Z';
    program[0x3c] = static_cast<char>(0x80);
    program.replace(0x80, 4, std::string("PE\0\0", 4));
    const auto put = [](const fs::path& p, const std::string& data) { write_file(p.wstring(), data); return p; };
    const fs::path lmu = put(logs / L"Le Mans Ultimate-66942337813b-image.dump", program);
    const fs::path ace = put(layerLogs / L"AssettoCorsaEVO-0123456789ab-image.dump", program);
    const fs::path lowerName = put(logs / L"le mans ultimate-aaaaaaaaaaaa-image.dump", program);  // the file's own case
    const fs::path otherGame = put(logs / L"Some Other Game-66942337813b-image.dump", program);
    // Windows names ignore case: the case variants get hashes of their own, or they would be the copy itself.
    const fs::path upperHash = put(logs / L"Le Mans Ultimate-ABCDEF123456-image.dump", program);
    const fs::path shortHash = put(logs / L"Le Mans Ultimate-66942337813-image.dump", program);
    const fs::path noHash = put(logs / L"Le Mans Ultimate-image.dump", program);
    const fs::path upperSuffix = put(logs / L"Le Mans Ultimate-888888888888-IMAGE.DUMP", program);
    const fs::path extra = put(logs / L"Le Mans Ultimate-66942337813b-image.dump.bak", program);
    const fs::path notProgram = put(logs / L"Le Mans Ultimate-111111111111-image.dump", std::string(4096, 'x'));
    std::string mzOnly = program;
    mzOnly.replace(0x80, 4, "XXXX");
    const fs::path noPe = put(logs / L"Le Mans Ultimate-222222222222-image.dump", mzOnly);
    const fs::path tiny = put(logs / L"Le Mans Ultimate-333333333333-image.dump", "MZ");
    const fs::path nested = put(logs / L"captures" / L"Le Mans Ultimate-444444444444-image.dump", program);
    const fs::path session = put(logs / L"session-20261113-090000.log", "log");
    const fs::path hang = put(logs / L"hang-120000.dmp", program);
    fs::create_directories(logs / L"X-Plane-555555555555-image.dump");  // a folder by that name
    // A link by that name to a program elsewhere: the link isn't removed, nor what it points at (if links can be made).
    const fs::path target = put(root / L"target.exe", program);
    std::error_code linkError;
    fs::create_symlink(target, logs / L"Le Mans Ultimate-666666666666-image.dump", linkError);

    check(is_leftover(lmu) && is_leftover(ace) && is_leftover(lowerName), "leftovers: the old copies' names and content match");
    check(!is_leftover(otherGame) && !is_leftover(upperHash) && !is_leftover(shortHash) && !is_leftover(noHash) &&
              !is_leftover(upperSuffix) && !is_leftover(extra),
          "leftovers: any other name doesn't (another game, the hash's case or length, the suffix)");
    check(!is_leftover(notProgram) && !is_leftover(noPe) && !is_leftover(tiny),
          "leftovers: the right name with other content doesn't");

    const Leftovers r = remove_leftovers({logs.wstring(), layerLogs.wstring(), (root / L"missing").wstring()});
    check(r.removed == 3 && r.bytes == 3 * program.size() && r.files.size() == 3 && !fs::exists(lmu) && !fs::exists(ace) &&
              !fs::exists(lowerName),
          "leftovers: the copies in both log folders removed, each named, sizes counted");
    bool kept = true;
    for (const fs::path& p : {otherGame, upperHash, shortHash, noHash, upperSuffix, extra, notProgram, noPe, tiny, nested,
                              session, hang, target})
        kept = kept && fs::exists(p);
    check(kept && fs::is_directory(logs / L"X-Plane-555555555555-image.dump"),
          "leftovers: every other file, subfolders and folders by that name untouched");
    if (!linkError) {
        check(fs::is_symlink(fs::symlink_status(logs / L"Le Mans Ultimate-666666666666-image.dump")) && fs::exists(target),
              "leftovers: a link by that name and its target untouched");
        // A log folder that is itself a link: not looked into.
        const fs::path linked = root / L"linked-logs";
        std::error_code dirLinkError;
        fs::create_directory_symlink(layerLogs, linked, dirLinkError);
        const fs::path behind = put(layerLogs / L"Le Mans Ultimate-777777777777-image.dump", program);
        if (!dirLinkError)
            check(remove_leftovers({linked.wstring()}).removed == 0 && fs::exists(behind),
                  "leftovers: a log folder that is a link isn't looked into");
    } else {
        std::printf("note leftovers: links can't be made here (no symlink right); their checks skipped\n");
    }
    check(remove_leftovers({logs.wstring(), layerLogs.wstring()}).removed == (linkError ? 0 : 1),
          "leftovers: a second pass finds only what was added since");
    fs::remove_all(root, ec);
}

void explicit_layers_checks() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path() / L"simqvfr-explicit-test";
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"ledgers");
    const wchar_t* scratch = L"Software\\simqvfr-launcher-test-explicit";
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch);
    HKEY base = nullptr, key = nullptr, sub = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, scratch, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &base, nullptr);
    RegCreateKeyExW(base, L"Explicit", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr);
    const auto put = [&](const std::wstring& name, DWORD v) {
        RegSetValueExW(key, name.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    };
    const auto value = [&](const std::wstring& name, DWORD& v) {
        DWORD type = 0, size = sizeof(v);
        return RegQueryValueExW(key, name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(&v), &size) == ERROR_SUCCESS &&
               type == REG_DWORD;
    };
    // Every value of the key as stored (name, type, bytes), and its subkeys.
    const auto snapshot = [&]() {
        std::vector<std::wstring> out;
        for (DWORD i = 0;; ++i) {
            wchar_t name[1024];
            BYTE data[1024];
            DWORD nameLength = 1024, type = 0, size = sizeof(data);
            if (RegEnumValueW(key, i, name, &nameLength, nullptr, &type, data, &size) != ERROR_SUCCESS)
                break;
            std::wstring line = std::wstring(name, nameLength) + L"|" + std::to_wstring(type) + L"|";
            for (DWORD b = 0; b < size; ++b)
                line += std::to_wstring(data[b]) + L",";
            out.push_back(line);
        }
        for (DWORD i = 0;; ++i) {
            wchar_t name[256];
            DWORD length = 256;
            if (RegEnumKeyExW(key, i, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
                break;
            out.push_back(L"[" + std::wstring(name, length) + L"]");
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    const auto key_exists = [&]() {
        HKEY k = nullptr;
        const bool there = RegOpenKeyExW(base, L"Explicit", 0, KEY_READ, &k) == ERROR_SUCCESS;
        if (there)
            RegCloseKey(k);
        return there;
    };

    // Someone else's: an enabled and a disabled layer, a string value and a subkey.
    const std::wstring theirs = L"C:\\Program Files\\Other\\layer.json", theirsOff = L"C:\\Other\\off.json";
    put(theirs, 0);
    put(theirsOff, 1);
    const std::wstring text = L"not a layer";
    RegSetValueExW(key, L"Note", 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
                   static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    RegCreateKeyExW(key, L"Sub", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &sub, nullptr);
    RegCloseKey(sub);
    const std::vector<std::wstring> before = snapshot();

    const std::wstring ours = (dir / L"run-1" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                       below = (dir / L"run-1" / L"XR_APILAYER_MBUCCHIA_toolkit.json").wstring();
    const std::wstring ledger = (dir / L"ledgers" / L"run-1.txt").wstring(), backup = (dir / L"before.reg").wstring();
    std::vector<std::wstring> notes;
    std::wstring error;
    const bool registered = register_layers(base, L"Explicit", false, {ours, below, theirs}, ledger, backup, notes, error);
    DWORD v = 1;
    check(registered && value(ours, v) && v == 0 && value(below, v) && v == 0, "explicit: the launch's manifests added, enabled");
    std::string ledgerText;
    Ledger listed;
    check(read_file(ledger, ledgerText) && parse_ledger(ledgerText, listed) && listed.values == std::vector<std::wstring>{ours, below} &&
              listed.launcher == process_stamp(GetCurrentProcess()) && listed.game.pid == 0,
          "explicit: the ledger lists ours and this launcher; a value already there isn't ours, so it isn't listed");
    check(value(theirs, v) && v == 0 &&
              std::any_of(notes.begin(), notes.end(), [&](const std::wstring& n) { return n.find(L"not ours") != std::wstring::npos; }),
          "explicit: a manifest already registered is left as it is, and said");
    std::vector<std::wstring> now = snapshot();
    std::vector<std::wstring> others;
    std::copy_if(now.begin(), now.end(), std::back_inserter(others), [&](const std::wstring& line) {
        return line.rfind(ours + L"|", 0) != 0 && line.rfind(below + L"|", 0) != 0;
    });
    check(others == before, "explicit: every other value and the subkey unchanged, byte for byte");
    std::string reg;
    check(read_file(backup, reg) && reg.size() > 2 && reg[0] == '\xff' && reg[1] == '\xfe', "explicit: a .reg backup of the key as it was");

    const ProcessStamp game{4242, 99};
    check(ledger_game_started(ledger, game) && read_file(ledger, ledgerText) && parse_ledger(ledgerText, listed) && listed.game == game &&
              listed.values.size() == 2,
          "explicit: the game written into the ledger, the values kept");

    // The user switched one off meanwhile: that one is theirs now and stays.
    put(below, 1);
    notes.clear();
    check(unregister_layers(base, L"Explicit", ledger, notes) && !value(ours, v) && value(below, v) && v == 1 && !fs::exists(ledger),
          "explicit: ours taken out; one changed since is left as it is; the ledger goes");
    RegDeleteValueW(key, below.c_str());
    check(snapshot() == before && key_exists(), "explicit: after the launch the key holds exactly what it held, and stays");
    notes.clear();
    check(unregister_layers(base, L"Explicit", ledger, notes) && snapshot() == before, "explicit: no ledger, nothing to do");

    // A value that looks like ours but no ledger lists: never taken out.
    const std::wstring lookalike = (dir / L"run-0" / L"XR_APILAYER_SIM_qvfr.json").wstring();
    put(lookalike, 0);
    const std::wstring ledger2 = (dir / L"ledgers" / L"run-2.txt").wstring(), ledger3 = (dir / L"ledgers" / L"run-3.txt").wstring();
    const std::wstring ours2 = (dir / L"run-2" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                       ours3 = (dir / L"run-3" / L"XR_APILAYER_SIM_qvfr.json").wstring();
    notes.clear();
    check(register_layers(base, L"Explicit", false, {ours2}, ledger2, L"", notes, error) &&
              register_layers(base, L"Explicit", false, {ours3}, ledger3, L"", notes, error) &&
              ledger_game_started(ledger2, {1, 1}) && ledger_game_started(ledger3, {2, 2}),
          "explicit: two launches registered");
    write_file((dir / L"ledgers" / L"notes.txt").wstring(), "something else\r\nvalue " + narrow(lookalike) + "\r\n");
    // The sweep: launch 2's game still runs, launch 3's is gone.
    notes.clear();
    sweep_ledgers(base, L"Explicit", (dir / L"ledgers").wstring(), notes, [](const ProcessStamp& p) { return p.pid == 1; });
    check(value(ours2, v) && fs::exists(ledger2) && !value(ours3, v) && !fs::exists(ledger3),
          "explicit: the sweep takes out a finished launch's values only, and leaves a running one's");
    check(value(lookalike, v) && fs::exists(dir / L"ledgers" / L"notes.txt"),
          "explicit: a lookalike value no ledger lists stays, and a file that isn't a ledger is ignored");
    notes.clear();
    sweep_ledgers(base, L"Explicit", (dir / L"ledgers").wstring(), notes, [](const ProcessStamp&) { return false; });
    check(!value(ours2, v) && !fs::exists(ledger2) && value(lookalike, v), "explicit: once its game is gone, the other goes too");
    RegDeleteValueW(key, lookalike.c_str());
    check(snapshot() == before, "explicit: the key back to exactly what it held");

    // A ledger is a user-writable file read as administrator: only a .json straight in one of our run folders comes
    // out, whatever else it lists at DWORD 0.
    {
        const std::wstring climbs = (dir / L"run-5" / L".." / L"climbs.json").wstring(),
                           elsewhere = (dir / L"other" / L"layer.json").wstring(), notJson = (dir / L"run-5" / L"layer.dll").wstring(),
                           relative = L"run-5\\relative.json", real = (dir / L"run-5" / L"XR_APILAYER_SIM_qvfr.json").wstring();
        for (const std::wstring& forged : {climbs, elsewhere, notJson, relative, real})
            put(forged, 0);
        const std::wstring forgedLedger = (dir / L"ledgers" / L"run-5.txt").wstring();
        write_file(forgedLedger, ledger_text(Ledger{{}, {}, {theirs, climbs, elsewhere, notJson, relative, real}}));
        notes.clear();
        check(unregister_layers(base, L"Explicit", forgedLedger, notes) && !value(real, v) && value(theirs, v) && v == 0 &&
                  value(climbs, v) && value(elsewhere, v) && value(notJson, v) && value(relative, v) && !fs::exists(forgedLedger) &&
                  std::count_if(notes.begin(), notes.end(), [](const std::wstring& n) { return n.find(L"ignored") != std::wstring::npos; }) == 5,
              "explicit: a ledger's values outside our run folders are ignored, said, and left as they are");
        for (const std::wstring& forged : {climbs, elsewhere, notJson, relative})
            RegDeleteValueW(key, forged.c_str());
        check(snapshot() == before, "explicit: the key back to exactly what it held after a forged ledger");
    }

    // Since 2.0 a launch's run folder is <launcher>\games\<id>\logs\run-* (the ledgers stay in <launcher>\logs): those
    // values come out too, and a games\ folder that isn't a game's logs is still ignored.
    {
        const fs::path launcherDir = dir.parent_path();
        const std::wstring gameRun = (launcherDir / L"games" / L"lmu" / L"logs" / L"run-6" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           notLogs = (launcherDir / L"games" / L"lmu" / L"other" / L"run-6" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           noGame = (launcherDir / L"games" / L"logs" / L"run-6" / L"XR_APILAYER_SIM_qvfr.json").wstring();
        for (const std::wstring& name : {gameRun, notLogs, noGame})
            put(name, 0);
        const std::wstring gameLedger = (dir / L"ledgers" / L"run-6.txt").wstring();
        write_file(gameLedger, ledger_text(Ledger{{}, {}, {gameRun, notLogs, noGame}}));
        notes.clear();
        check(unregister_layers(base, L"Explicit", gameLedger, notes) && !value(gameRun, v) && value(notLogs, v) &&
                  value(noGame, v) && !fs::exists(gameLedger),
              "explicit: a run folder in a game's logs (2.0) is ours and comes out; other folders under games\\ don't");
        for (const std::wstring& name : {notLogs, noGame})
            RegDeleteValueW(key, name.c_str());
        check(snapshot() == before, "explicit: the key back to exactly what it held after a game's run folder");
    }

    // What 2.0.0 left (its ledgers gone, its values not): recover_unlisted takes out a value of ours no ledger lists, and
    // keeps one a live launch's ledger lists, one changed since (DWORD 1), and anything not in our run folders.
    {
        const fs::path launcherDir = dir.parent_path();
        const std::wstring orphan = (launcherDir / L"games" / L"lmu" / L"logs" / L"run-7" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           oldOrphan = (dir / L"run-7" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           live = (launcherDir / L"games" / L"acc" / L"logs" / L"run-8" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           switchedOff = (launcherDir / L"games" / L"lmu" / L"logs" / L"run-9" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           foreign = (dir / L"other" / L"layer.json").wstring();
        for (const std::wstring& name : {orphan, oldOrphan, live, foreign})
            put(name, 0);
        put(switchedOff, 1);
        const std::wstring liveLedger = (dir / L"ledgers" / L"run-8.txt").wstring();
        write_file(liveLedger, ledger_text(Ledger{process_stamp(GetCurrentProcess()), {}, {live}}));
        notes.clear();
        recover_unlisted(base, L"Explicit", (dir / L"ledgers").wstring(), notes);
        check(!value(orphan, v) && !value(oldOrphan, v) && value(live, v) && v == 0 && value(switchedOff, v) && v == 1 &&
                  value(foreign, v) && value(theirs, v) && fs::exists(liveLedger) &&
                  std::count_if(notes.begin(), notes.end(), [](const std::wstring& n) { return n.find(L"recovered") != std::wstring::npos; }) == 2,
              "explicit: values of ours no ledger lists are recovered; a live launch's, a changed one and others' stay");
        for (const std::wstring& name : {live, switchedOff, foreign})
            RegDeleteValueW(key, name.c_str());
        fs::remove(liveLedger);
        check(snapshot() == before, "explicit: the key back to exactly what it held after the recovery");
    }

    // No key yet: created (never replaced), and it stays after, empty.
    RegCloseKey(key);
    RegDeleteTreeW(base, L"Explicit");
    notes.clear();
    const std::wstring ledger4 = (dir / L"ledgers" / L"run-4.txt").wstring();
    check(register_layers(base, L"Explicit", false, {ours}, ledger4, backup + L"2", notes, error) && key_exists() &&
              !fs::exists(backup + L"2") &&
              std::any_of(notes.begin(), notes.end(), [](const std::wstring& n) { return n.find(L"created") == 0; }),
          "explicit: a missing key is created (nothing to back up), and said");
    notes.clear();
    RegOpenKeyExW(base, L"Explicit", 0, KEY_ALL_ACCESS, &key);
    check(unregister_layers(base, L"Explicit", ledger4, notes) && key_exists() && snapshot().empty(),
          "explicit: the key it created stays, empty");
    RegCloseKey(key);

    // Ledger text and process stamps.
    Ledger round{{7, 8}, {9, 10}, {L"C:\\a b\\x.json", L"D:\\y.json"}}, back;
    check(parse_ledger(ledger_text(round), back) && back == round, "explicit: the ledger round trips");
    check(!parse_ledger("value C:\\x.json\r\n", back) && !parse_ledger(narrow(L"Sim-QVFR OpenXR registrations\r\nlauncher x\r\n"), back),
          "explicit: a file without the ledger's header, or a broken line, isn't a ledger");
    const ProcessStamp self = process_stamp(GetCurrentProcess());
    check(stamp_running(self) && !stamp_running({self.pid, self.created + 1}) && !stamp_running({}),
          "explicit: a process is known by its id and start time");

    RegCloseKey(base);
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch);
    fs::remove_all(dir, ec);
}

// The implicit registration (implicit_layer.h), on a scratch key holding someone else's values (and another install's
// Sim-QVFR): the ledger first, only this install's value added and taken out, every other value byte for byte as it was,
// twice is once, a value the user switched off or the ledger doesn't list stays, the key stays. Then the launcher's
// refusal to start a game another program starts.
void implicit_layer_checks() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path() / L"simqvfr-implicit-test";
    fs::remove_all(dir, ec);
    const fs::path pkg = dir / L"Sim-QVFR";
    fs::create_directories(pkg / L"layer");
    write_file((pkg / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring(), "{}");
    const std::wstring scratch = L"Software\\simqvfr-launcher-test-implicit-" + std::to_wstring(GetCurrentProcessId());
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
    HKEY base = nullptr, machine = nullptr, key = nullptr, sub = nullptr, machineKey = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, scratch.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &base, nullptr);
    RegCreateKeyExW(base, L"Machine", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &machine, nullptr);
    RegCreateKeyExW(base, L"Implicit", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr);
    RegCreateKeyExW(machine, L"Implicit", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &machineKey, nullptr);
    const auto put = [](HKEY k, const std::wstring& name, DWORD v) {
        RegSetValueExW(k, name.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    };
    const auto value = [&](const std::wstring& name, DWORD& v) {
        DWORD type = 0, size = sizeof(v);
        return RegQueryValueExW(key, name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(&v), &size) == ERROR_SUCCESS &&
               type == REG_DWORD;
    };
    const auto snapshot = [&]() {
        std::vector<std::wstring> out;
        for (DWORD i = 0;; ++i) {
            wchar_t name[1024];
            BYTE data[1024];
            DWORD nameLength = 1024, type = 0, size = sizeof(data);
            if (RegEnumValueW(key, i, name, &nameLength, nullptr, &type, data, &size) != ERROR_SUCCESS)
                break;
            std::wstring line = std::wstring(name, nameLength) + L"|" + std::to_wstring(type) + L"|";
            for (DWORD b = 0; b < size; ++b)
                line += std::to_wstring(data[b]) + L",";
            out.push_back(line);
        }
        for (DWORD i = 0;; ++i) {
            wchar_t name[256];
            DWORD length = 256;
            if (RegEnumKeyExW(key, i, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
                break;
            out.push_back(L"[" + std::wstring(name, length) + L"]");
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    const auto has = [](const std::vector<std::wstring>& notes, const wchar_t* text) {
        return std::any_of(notes.begin(), notes.end(), [&](const std::wstring& n) { return n.find(text) != std::wstring::npos; });
    };

    ImplicitTarget t = implicit_target(pkg.wstring(), (pkg / L"layer").wstring());
    check(t.manifest == (pkg / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring() &&
              t.ledger == (pkg / L"logs" / L"openxr-implicit" / L"HKCU.txt").wstring() && t.root == HKEY_CURRENT_USER &&
              t.subkey == kImplicitLayersKey,
          "implicit: this install's value is its layer's manifest, its ledger in logs\\openxr-implicit");
    const ImplicitTarget build = implicit_target(L"E:\\repo\\build\\Release", L"E:\\repo\\build\\Release");
    check(build.manifest == L"E:\\repo\\build\\Release\\XR_APILAYER_SIM_qvfr.json",
          "implicit: a build folder's manifest is the one beside its layer");
    t.root = base;
    t.subkey = L"Implicit";
    t.machineRoot = machine;

    // Someone else's: an enabled and a disabled layer, a string value, a subkey, another install's Sim-QVFR.
    const std::wstring theirs = L"C:\\Program Files\\Other\\layer.json", theirsOff = L"C:\\Other\\off.json",
                       otherInstall = L"D:\\Old Sim-QVFR\\layer\\XR_APILAYER_SIM_qvfr.json";
    put(key, theirs, 0);
    put(key, theirsOff, 1);
    put(key, otherInstall, 0);
    put(machineKey, L"C:\\Program Files\\Sim-QVFR\\layer\\XR_APILAYER_SIM_qvfr.json", 1);
    const std::wstring text = L"not a layer";
    RegSetValueExW(key, L"Note", 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
                   static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    RegCreateKeyExW(key, L"Sub", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &sub, nullptr);
    RegCloseKey(sub);
    const std::vector<std::wstring> before = snapshot();

    ImplicitStatus s = implicit_status(t);
    check(s.manifestFound && !s.registered && !s.listed && s.others.size() == 2 && has(s.others, L"HKCU: D:\\Old Sim-QVFR") &&
              has(s.others, L"HKLM: C:\\Program Files\\Sim-QVFR") && has(s.others, L"(off)"),
          "implicit: status before: not registered; another install's registrations named, with their state");

    // The ledger is written before the value: a ledger that can't be written registers nothing.
    {
        ImplicitTarget blocked = t;
        blocked.ledger = (dir / L"blocked" / L"HKCU.txt").wstring();
        fs::create_directories(blocked.ledger);  // a folder where the ledger goes: it can't be written
        std::vector<std::wstring> notes;
        std::wstring error;
        check(!register_implicit(blocked, notes, error) && error.find(L"cannot write " + blocked.ledger) == 0 &&
                  snapshot() == before,
              "implicit: no ledger, no value: the key exactly as it was");
    }

    std::vector<std::wstring> notes;
    std::wstring error;
    DWORD v = 1;
    check(register_implicit(t, notes, error) && value(t.manifest, v) && v == 0, "implicit: registered, on (DWORD 0)");
    std::string ledgerText;
    Ledger listed;
    check(read_file(t.ledger, ledgerText) && parse_ledger(ledgerText, listed) &&
              listed.values == std::vector<std::wstring>{t.manifest} && ledgerText.find("Implicit") != std::string::npos,
          "implicit: the ledger lists this install's value, and names the key");
    std::vector<std::wstring> now = snapshot(), others;
    std::copy_if(now.begin(), now.end(), std::back_inserter(others),
                 [&](const std::wstring& line) { return line.rfind(t.manifest + L"|", 0) != 0; });
    check(others == before && now.size() == before.size() + 1,
          "implicit: every other value and the subkey unchanged, byte for byte");
    bool backedUp = false;
    for (fs::directory_iterator it(fs::path(t.ledger).parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        std::string reg;
        backedUp |= it->path().extension() == L".reg" && read_file(it->path().wstring(), reg) && reg.size() > 2 &&
                    reg[0] == '\xff' && reg[1] == '\xfe';
    }
    check(backedUp, "implicit: a .reg backup of the key as it was, beside the ledger");
    s = implicit_status(t);
    check(s.registered && s.on && s.listed && s.others.size() == 2, "implicit: status: registered, on, added by this launcher");
    const std::vector<std::wstring> lines = implicit_status_lines(t, s);
    check(lines.size() == 6 && lines[2].find(L"yes, on") != std::wstring::npos &&
              lines[2].find(L"added by this launcher") != std::wstring::npos,
          "implicit: the status lines say so");

    // Twice is once: nothing changes, the ledger stays as it was.
    notes.clear();
    std::string ledgerAgain;
    check(register_implicit(t, notes, error) && snapshot() == now && read_file(t.ledger, ledgerAgain) &&
              ledgerAgain == ledgerText && has(notes, L"already registered by this launcher"),
          "implicit: registering again changes nothing");

    // A ledger names other values (it is a user-writable file): only this install's own manifest ever comes out.
    {
        const std::wstring forged = (dir / L"forged.txt").wstring();
        write_file(forged, ledger_text(Ledger{{}, {}, {theirs, otherInstall}}));
        ImplicitTarget f = t;
        f.ledger = forged;
        notes.clear();
        check(unregister_implicit(f, notes) && snapshot() == now && has(notes, L"ignored"),
              "implicit: values the ledger lists that aren't this install's are left, and said");
    }

    notes.clear();
    check(unregister_implicit(t, notes) && !value(t.manifest, v) && snapshot() == before && !fs::exists(t.ledger),
          "implicit: unregistered: the value out, the key exactly as it was, the ledger gone");
    notes.clear();
    check(unregister_implicit(t, notes) && snapshot() == before && has(notes, L"nothing registered"),
          "implicit: unregistering again does nothing");

    // Switched off by the user (DWORD 1): theirs now, left as it is.
    notes.clear();
    check(register_implicit(t, notes, error), "implicit: registered again");
    put(key, t.manifest, 1);
    notes.clear();
    check(unregister_implicit(t, notes) && value(t.manifest, v) && v == 1 && has(notes, L"changed since") && !fs::exists(t.ledger),
          "implicit: a value switched off is left as it is");
    s = implicit_status(t);
    check(s.registered && !s.on && !s.listed, "implicit: status: registered, switched off, not this launcher's any more");
    notes.clear();
    check(register_implicit(t, notes, error) && value(t.manifest, v) && v == 1 && has(notes, L"not by this launcher") &&
              !fs::exists(t.ledger),
          "implicit: registering over a value that isn't ours leaves it, and lists nothing");
    RegDeleteValueW(key, t.manifest.c_str());
    check(snapshot() == before, "implicit: the key back to exactly what it held");

    // No manifest: nothing.
    {
        ImplicitTarget missing = t;
        missing.manifest = (pkg / L"nowhere" / L"XR_APILAYER_SIM_qvfr.json").wstring();
        notes.clear();
        check(!register_implicit(missing, notes, error) && error.find(L"missing") != std::wstring::npos && snapshot() == before,
              "implicit: a missing manifest registers nothing");
    }

    // No key yet: created (never replaced), and it stays after, empty.
    RegCloseKey(key);
    RegDeleteTreeW(base, L"Implicit");
    notes.clear();
    check(register_implicit(t, notes, error) && has(notes, L"created"), "implicit: a missing key is created, and said");
    notes.clear();
    check(unregister_implicit(t, notes), "implicit: and unregistered");
    const bool keyStays = RegOpenKeyExW(base, L"Implicit", 0, KEY_ALL_ACCESS, &key) == ERROR_SUCCESS;
    check(keyStays && snapshot().empty(), "implicit: the key it created stays, empty");
    if (keyStays)
        RegCloseKey(key);

    // A launch from the launcher with the implicit registration there too: one copy only, its own explicit one. The
    // shipped manifest names the variable the launch sets (DISABLE_<layer>=1), which silences the registered copy, and
    // the launch's own copy drops it.
    {
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path shipped = fs::path(self).parent_path() / L"XR_APILAYER_SIM_qvfr.json";
        std::string manifest;
        json::Value parsed;
        const bool read = read_file(shipped.wstring(), manifest) && json::parse(manifest, parsed) && parsed.find("api_layer");
        const std::string disable = read ? parsed.find("api_layer")->string_at("disable_environment") : "";
        const LayerPlan none{};
        const auto vars = launch_variables(none, (dir / L"run-1").wstring(), L"i", L"l", L"r");
        std::string copied;
        json::Value copy;
        const bool written = write_run_folder((dir / L"run-1").wstring(), shipped.wstring(), L"C:\\layer\\sim-qvfr.dll", none, error) &&
                             read_file((dir / L"run-1" / L"XR_APILAYER_SIM_qvfr.json").wstring(), copied) &&
                             json::parse(copied, copy) && copy.find("api_layer");
        check(read && disable == std::string("DISABLE_") + kLayerName && value_of(vars, widen(disable)) == L"1" && written &&
                  !copy.find("api_layer")->find("disable_environment"),
              "implicit: a launch silences the registered copy (its disable variable) and loads its own, which has none");
    }

    // The launcher never starts a game another program starts.
    const std::wstring refusal = external_start_refusal(ac::kGame);
    check(refusal.find(L"started from Content Manager; Sim-QVFR loads by itself once registered") != std::wstring::npos &&
              external_start_refusal(ace::kGame).empty() && external_start_refusal(lmu::kGame).empty() &&
              external_start_refusal(acc::kGame).empty(),
          "implicit: the launcher refuses Assetto Corsa only, saying why");
    {
        // The launcher itself, on the command line: a dry run of AC refuses and starts nothing.
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path launcher = fs::path(self).parent_path() / L"sim-qvfr-launcher.exe";
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE read = nullptr, write = nullptr;
        CreatePipe(&read, &write, &sa, 0);
        SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW si{sizeof(si)};
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = write;
        PROCESS_INFORMATION pi{};
        std::wstring command = L"\"" + launcher.wstring() + L"\" --dry-run -ac";
        const bool started = CreateProcessW(launcher.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                            nullptr, nullptr, &si, &pi) != FALSE;
        CloseHandle(write);
        std::string out;
        char buffer[4096];
        DWORD got = 0;
        while (started && ReadFile(read, buffer, sizeof(buffer), &got, nullptr) && got)
            out.append(buffer, got);
        DWORD code = 0;
        if (started) {
            WaitForSingleObject(pi.hProcess, 30000);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        CloseHandle(read);
        check(started && code == 1 && out.find("ERROR: Assetto Corsa is started from Content Manager") != std::string::npos,
              "implicit: sim-qvfr-launcher --dry-run -ac refuses, saying why");
    }

    RegCloseKey(machineKey);
    RegCloseKey(machine);
    RegCloseKey(base);
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
    fs::remove_all(dir, ec);
}

// Release preparation for Assetto Corsa (implicit_layer.h): the machine-wide registration's target and its whole
// register/unregister on a scratch key standing in for HKLM (nothing is ever written to HKLM: its target is only
// inspected, and the command line refuses it unelevated), moving the registration from another Sim-QVFR folder by that
// folder's own ledger (refused for one no ledger lists), the card's states, and the "run as administrator" hints from
// scratch compatibility keys.
void implicit_release_checks() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path() / L"simqvfr-implicit-release-test";
    fs::remove_all(dir, ec);
    const fs::path pkg = dir / L"Sim-QVFR", other = dir / L"Old Sim-QVFR", foreign = dir / L"Copied";
    for (const fs::path& p : {pkg, other, foreign}) {
        fs::create_directories(p / L"layer");
        write_file((p / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring(), "{}");
    }
    const std::wstring scratch = L"Software\\simqvfr-launcher-test-implicit2-" + std::to_wstring(GetCurrentProcessId());
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
    HKEY base = nullptr, user = nullptr, machine = nullptr, compat = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, scratch.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &base, nullptr);
    RegCreateKeyExW(base, L"User\\Implicit", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &user, nullptr);
    RegCreateKeyExW(base, L"Machine\\Implicit", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &machine, nullptr);
    RegCreateKeyExW(base, L"Compat", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &compat, nullptr);
    HKEY userRoot = nullptr, machineRoot = nullptr;
    RegOpenKeyExW(base, L"User", 0, KEY_ALL_ACCESS, &userRoot);
    RegOpenKeyExW(base, L"Machine", 0, KEY_ALL_ACCESS, &machineRoot);
    const auto put = [](HKEY k, const std::wstring& name, DWORD v) {
        RegSetValueExW(k, name.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    };
    const auto value = [](HKEY k, const std::wstring& name, DWORD& v) {
        DWORD type = 0, size = sizeof(v);
        return RegQueryValueExW(k, name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(&v), &size) == ERROR_SUCCESS &&
               type == REG_DWORD;
    };
    const auto count = [](HKEY k) {
        DWORD n = 0;
        RegQueryInfoKeyW(k, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &n, nullptr, nullptr, nullptr, nullptr);
        return n;
    };
    const auto has = [](const std::vector<std::wstring>& lines, const wchar_t* text) {
        return std::any_of(lines.begin(), lines.end(), [&](const std::wstring& n) { return n.find(text) != std::wstring::npos; });
    };
    const auto retarget = [&](ImplicitTarget t, HKEY root) {
        t.root = root;
        t.subkey = L"Implicit";
        t.machineRoot = nullptr;
        return t;
    };

    // The machine-wide target: HKLM, the same manifest, its own ledger. Only inspected.
    const ImplicitTarget machineTarget = implicit_machine_target(pkg.wstring(), (pkg / L"layer").wstring());
    check(machineTarget.root == HKEY_LOCAL_MACHINE && machineTarget.machine && machineTarget.subkey == kImplicitLayersKey &&
              machineTarget.manifest == (pkg / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring() &&
              machineTarget.ledger == (pkg / L"logs" / L"openxr-implicit" / L"HKLM.txt").wstring() &&
              !implicit_target(pkg.wstring(), (pkg / L"layer").wstring()).machine,
          "implicit HKLM: its target is HKLM's implicit key, this install's manifest, its ledger HKLM.txt");
    check(install_of_manifest(L"D:\\Sim-QVFR\\layer\\XR_APILAYER_SIM_qvfr.json") == L"D:\\Sim-QVFR" &&
              install_of_manifest(L"E:\\repo\\build\\Release\\XR_APILAYER_SIM_qvfr.json") == L"E:\\repo\\build\\Release" &&
              ledger_of_manifest(L"D:\\Sim-QVFR\\layer\\XR_APILAYER_SIM_qvfr.json", true) ==
                  L"D:\\Sim-QVFR\\logs\\openxr-implicit\\HKLM.txt" &&
              ledger_of_manifest(L"D:\\Sim-QVFR\\layer\\XR_APILAYER_SIM_qvfr.json", false) ==
                  L"D:\\Sim-QVFR\\logs\\openxr-implicit\\HKCU.txt",
          "implicit: a manifest's install and ledgers (a package's layer\\ folder's parent, a build folder itself)");

    // Its register and unregister, on the scratch key standing in for HKLM.
    {
        const ImplicitTarget m = retarget(machineTarget, machineRoot);
        put(machine, L"C:\\Program Files\\Vendor\\vendor.json", 0);
        std::vector<std::wstring> notes;
        std::wstring error;
        DWORD v = 1;
        check(register_implicit(m, notes, error) && value(machine, m.manifest, v) && v == 0 && fs::exists(m.ledger),
              "implicit HKLM: registered on its key, its ledger HKLM.txt written");
        bool backup = false;
        for (const auto& e : fs::directory_iterator(fs::path(m.ledger).parent_path(), ec))
            backup |= e.path().filename().wstring().rfind(L"HKLM-", 0) == 0 && e.path().extension() == L".reg";
        check(backup && !fs::exists(fs::path(m.ledger).parent_path() / L"HKCU.txt"), "implicit HKLM: its backup is HKLM-<stamp>.reg");
        const ImplicitStatus s = implicit_status(m);
        check(s.registered && s.on && s.listed && implicit_status_lines(m, s).front().find(L"(HKLM\\") != std::wstring::npos,
              "implicit HKLM: its status says HKLM");
        notes.clear();
        check(unregister_implicit(m, notes) && !value(machine, m.manifest, v) && value(machine, L"C:\\Program Files\\Vendor\\vendor.json", v) &&
                  v == 0 && count(machine) == 1 && !fs::exists(m.ledger),
              "implicit HKLM: unregistered: only its value out, the vendor's stays");
    }

    // The card's states, and moving the registration from another folder.
    const ImplicitTarget t = retarget(implicit_target(pkg.wstring(), (pkg / L"layer").wstring()), userRoot);
    const ImplicitTarget old = retarget(implicit_target(other.wstring(), (other / L"layer").wstring()), userRoot);
    check(implicit_state(implicit_status(t)) == ImplicitState::NotEnabled, "implicit card: nothing registered: Not enabled");
    {
        std::vector<std::wstring> notes;
        std::wstring error;
        check(register_implicit(old, notes, error), "implicit card: another folder registered by its own launcher");
    }
    ImplicitStatus s = implicit_status(t);
    check(implicit_state(s) == ImplicitState::OtherFolder && implicit_other_folder(s) &&
              install_of_manifest(implicit_other_folder(s)->manifest) == other.wstring(),
          "implicit card: another folder's, its ledger listing it: Other folder (it may move here), named");
    {
        std::vector<std::wstring> notes;
        std::wstring error;
        DWORD v = 1;
        check(move_implicit(t, old.manifest, notes, error) && !value(user, old.manifest, v) && value(user, t.manifest, v) &&
                  v == 0 && !fs::exists(old.ledger) && fs::exists(t.ledger) && count(user) == 1,
              "implicit move: the other folder's value out by its own ledger, this one's in (one Sim-QVFR registered)");
    }
    check(implicit_state(implicit_status(t)) == ImplicitState::Enabled, "implicit card: Enabled");
    put(user, t.manifest, 1);
    check(implicit_state(implicit_status(t)) == ImplicitState::SwitchedOff, "implicit card: switched off in Windows' list");
    put(user, t.manifest, 0);
    {
        std::vector<std::wstring> notes;
        check(unregister_implicit(t, notes) && count(user) == 0, "implicit card: disabled again");
    }
    // A Sim-QVFR folder's value no ledger lists (copied by hand): named, never touched.
    const std::wstring copied = (foreign / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring();
    put(user, copied, 0);
    s = implicit_status(t);
    {
        std::vector<std::wstring> notes;
        std::wstring error;
        DWORD v = 1;
        check(implicit_state(s) == ImplicitState::OtherFolderForeign && !move_implicit(t, copied, notes, error) &&
                  !error.empty() && value(user, copied, v) && v == 0 && count(user) == 1 && !fs::exists(t.ledger),
              "implicit move: refused for a value no ledger lists: nothing changed");
    }
    RegDeleteValueW(user, copied.c_str());
    // A folder gone (its manifest missing): its value is ignored, this one may be enabled.
    put(user, (dir / L"Gone" / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring(), 0);
    check(implicit_state(implicit_status(t)) == ImplicitState::NotEnabled, "implicit card: a gone folder's value doesn't block");
    {
        ImplicitTarget missing = t;
        missing.manifest = (dir / L"nowhere" / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring();
        check(implicit_state(implicit_status(missing)) == ImplicitState::ManifestMissing, "implicit card: this folder's manifest missing");
    }

    // Run as administrator: Windows' compatibility flag on Content Manager or acs.exe.
    check(compat_runs_as_admin(L"~ RUNASADMIN") && compat_runs_as_admin(L"~ HIGHDPIAWARE RUNASADMIN WIN8RTM") &&
              !compat_runs_as_admin(L"~ HIGHDPIAWARE") && !compat_runs_as_admin(L"~ RUNASADMINX") && !compat_runs_as_admin(L""),
          "implicit admin: RUNASADMIN as a word of the compatibility value");
    check(ac_starter_exe(L"C:\\CM\\Content Manager.exe") && ac_starter_exe(L"C:\\CM\\Content Manager Safe.exe") &&
              ac_starter_exe(L"K:\\steam\\assettocorsa\\ACS.EXE") && !ac_starter_exe(L"C:\\Games\\other.exe") &&
              !ac_starter_exe(L"C:\\Content Manager\\readme.txt"),
          "implicit admin: Content Manager (any name with it) and acs.exe start Assetto Corsa");
    const auto put_text = [](HKEY k, const std::wstring& name, const std::wstring& text) {
        RegSetValueExW(k, name.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
                       static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    };
    ElevationHints h = elevation_hints(base, nullptr, L"Compat", false);
    check(!h.any() && h.lines.empty(), "implicit admin: no compatibility values: nothing found");
    put_text(compat, L"C:\\Tools\\other.exe", L"~ RUNASADMIN");
    put_text(compat, L"K:\\assettocorsa\\acs.exe", L"~ HIGHDPIAWARE");
    h = elevation_hints(base, nullptr, L"Compat", false);
    check(!h.any(), "implicit admin: another program's flag, or acs.exe without RUNASADMIN: nothing found");
    put_text(compat, L"C:\\CM\\Content Manager.exe", L"~ RUNASADMIN");
    h = elevation_hints(base, nullptr, L"Compat", false);
    check(h.runAsAdminFlag && !h.runningElevated && h.lines.size() == 1 && has(h.lines, L"Content Manager.exe"),
          "implicit admin: Content Manager set to run as administrator: found, and named");

    // UAC off (EnableLUA=0 under the machine root's policy key): an administrator's programs all run elevated.
    {
        HKEY policy = nullptr;
        RegCreateKeyExW(base, L"Policy", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &policy, nullptr);
        put(policy, L"EnableLUA", 1);
        ElevationHints u = elevation_hints(nullptr, base, L"Compat", false, L"Policy");
        check(!u.uacOff, "implicit admin: EnableLUA=1: UAC on, nothing found for it");
        put(policy, L"EnableLUA", 0);
        u = elevation_hints(nullptr, base, L"Compat", false, L"Policy");
        check(u.uacOff && u.any() && has(u.lines, L"EnableLUA=0"), "implicit admin: EnableLUA=0: UAC off found, named");
        RegCloseKey(policy);
    }

    // The machine-wide part of the card and Enable / Disable across both hives (scratch keys standing in for both).
    {
        const ImplicitTarget um = retarget(implicit_target(pkg.wstring(), (pkg / L"layer").wstring()), userRoot);
        const ImplicitTarget mm = retarget(machineTarget, machineRoot);
        RegDeleteValueW(user, (dir / L"Gone" / L"layer" / L"XR_APILAYER_SIM_qvfr.json").c_str());
        const ElevationHints none, flagged = h;  // h: Content Manager flagged "Run as administrator" (above)
        check(machine_section(false, none, implicit_status(mm)) == MachineSection::Hidden,
              "implicit machine card: normal launcher, nothing flagged, nothing machine-wide: hidden");
        check(machine_section(false, flagged, implicit_status(mm)) == MachineSection::OptIn,
              "implicit machine card: normal launcher, Content Manager flagged: the opt-in row shows");
        ElevationHints uac;
        uac.uacOff = true;
        check(machine_section(false, uac, implicit_status(mm)) == MachineSection::OptIn,
              "implicit machine card: normal launcher on a PC with UAC off: the opt-in row shows");
        check(machine_section(true, none, implicit_status(mm)) == MachineSection::Elevated,
              "implicit machine card: launcher running as administrator: both hives in one click");

        // A normal launcher's Enable: this user's only.
        std::vector<std::wstring> notes;
        std::wstring error;
        bool skipped = true, needsAdmin = false;
        DWORD v = 1;
        check(enable_implicit(um, mm, false, notes, error, &skipped) && value(user, um.manifest, v) && v == 0 &&
                  !value(machine, mm.manifest, v) && !skipped,
              "implicit enable, normal launcher: this user's registration only");
        check(disable_implicit(um, mm, false, notes, needsAdmin) && !value(user, um.manifest, v) && !needsAdmin,
              "implicit disable, normal launcher, nothing machine-wide: this user's out, no UAC hop");

        // An elevated launcher's Enable: both written, each with its own ledger; the card shows both.
        notes.clear();
        check(enable_implicit(um, mm, true, notes, error, &skipped) && value(user, um.manifest, v) && v == 0 &&
                  value(machine, mm.manifest, v) && v == 0 && fs::exists(um.ledger) && fs::exists(mm.ledger) && !skipped,
              "implicit enable, elevated launcher: this user's and the machine-wide registration, both ledgers");
        const ImplicitStatus ms = implicit_status(mm);
        check(implicit_state(implicit_status(um)) == ImplicitState::Enabled && ms.registered && ms.on && ms.listed &&
                  machine_section(false, none, ms) == MachineSection::OptIn,
              "implicit enable, elevated: both enabled; a later normal launcher still shows the machine-wide row");
        // A normal launcher's Disable: this user's here, the machine-wide one left for the elevated copy.
        notes.clear();
        check(disable_implicit(um, mm, false, notes, needsAdmin) && !value(user, um.manifest, v) &&
                  value(machine, mm.manifest, v) && needsAdmin,
              "implicit disable, normal launcher: this user's out, the machine-wide one through the elevated copy");
        // An elevated launcher's Disable: both out, the vendor's value stays.
        notes.clear();
        check(enable_implicit(um, mm, true, notes, error) && disable_implicit(um, mm, true, notes, needsAdmin) &&
                  !value(user, um.manifest, v) && !value(machine, mm.manifest, v) && !needsAdmin &&
                  !fs::exists(um.ledger) && !fs::exists(mm.ledger) &&
                  value(machine, L"C:\\Program Files\\Vendor\\vendor.json", v),
              "implicit disable, elevated launcher: both out by their ledgers, someone else's value stays");

        // Another Sim-QVFR folder's machine-wide registration (its own ledger lists it): as this user's other-folder
        // case, Enable leaves it (two would both load) and the card's Use This Folder Instead moves it.
        const ImplicitTarget oldMachine = retarget(implicit_machine_target(other.wstring(), (other / L"layer").wstring()), machineRoot);
        notes.clear();
        check(register_implicit(oldMachine, notes, error), "implicit machine: another folder registered machine-wide");
        notes.clear();
        check(enable_implicit(um, mm, true, notes, error, &skipped) && skipped && !value(machine, mm.manifest, v) &&
                  value(machine, oldMachine.manifest, v) && implicit_other_machine_folder(implicit_status(mm)) &&
                  machine_section(false, none, implicit_status(mm)) == MachineSection::OptIn,
              "implicit enable, elevated, another folder machine-wide: this user's in, the machine-wide one left (shown)");
        notes.clear();
        check(move_implicit(mm, oldMachine.manifest, notes, error) && !value(machine, oldMachine.manifest, v) &&
                  value(machine, mm.manifest, v) && !fs::exists(oldMachine.ledger),
              "implicit machine: Use This Folder Instead moves the machine-wide one by the other folder's ledger");
        notes.clear();
        check(disable_implicit(um, mm, true, notes, needsAdmin) && !value(user, um.manifest, v) &&
                  !value(machine, mm.manifest, v),
              "implicit machine: both out again");
    }

    // The command line's machine-wide verbs refuse without administrator rights, writing nothing (only checked when
    // this test isn't elevated itself: elevated it would really write HKLM).
    if (!launcher_elevated()) {
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path launcher = fs::path(self).parent_path() / L"sim-qvfr-launcher.exe";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        std::wstring command = L"\"" + launcher.wstring() + L"\" --register-implicit-machine";
        DWORD code = 0;
        const bool started = CreateProcessW(launcher.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                            nullptr, nullptr, &si, &pi) != FALSE;
        if (started) {
            WaitForSingleObject(pi.hProcess, 30000);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        check(started && code == 3, "implicit HKLM: --register-implicit-machine refuses without administrator rights (exit 3)");
    }

    for (HKEY k : {user, machine, compat, userRoot, machineRoot, base})
        RegCloseKey(k);
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
    fs::remove_all(dir, ec);
}

// The layer DLL's signature before an anti-cheat launch (signature_check.h): the words for each outcome, then the
// live check on this unsigned test program, a missing file, and a signed program where this PC has one.
void signature_checks() {
    SignatureCheck c;
    c.state = SignatureState::Trusted;
    c.signer = L"Publisher";
    c.root = L"Certum Trusted Network CA 2";
    check(signature_problem(c).empty() && anticheat_signature_error(c, L"x.dll").empty() &&
              signature_line(c) == L"trusted, signed by Publisher, root Certum Trusted Network CA 2",
          "signature: trusted: no problem, no refusal, signer and root in the report");
    c.state = SignatureState::Untrusted;
    c.status = static_cast<long>(CERT_E_UNTRUSTEDROOT);
    check(signature_problem(c) == L"Windows doesn't trust the root certificate (Certum Trusted Network CA 2)" &&
              anticheat_signature_error(c, L"x.dll").find(L"Connect to the internet") != std::wstring::npos &&
              signature_line(c).rfind(L"NOT trusted: ", 0) == 0,
          "signature: an untrusted root: named, and the refusal says to launch again online");
    c.status = static_cast<long>(TRUST_E_BAD_DIGEST);
    check(anticheat_signature_error(c, L"x.dll").find(L"Unpack the release ZIP again") != std::wstring::npos,
          "signature: a changed file: unpack the release again");
    c.status = 0x12345678;
    check(signature_problem(c) == L"Windows doesn't trust the signature (0x12345678)", "signature: any other code in hex");
    c.state = SignatureState::Unsigned;
    const std::wstring unsignedError = anticheat_signature_error(c, L"x.dll");
    check(unsignedError.find(L"isn't signed") != std::wstring::npos && unsignedError.find(L"signed files from the release") != std::wstring::npos &&
              unsignedError.find(L'\n') == std::wstring::npos,
          "signature: unsigned: the release's signed files, on one line (the action bar shows the first)");

    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    check(check_signature(self).state == SignatureState::Unsigned, "signature: this test program is unsigned");
    check(check_signature(L"C:\\no\\such\\sim-qvfr.dll").state == SignatureState::Missing, "signature: a missing file");
    for (const wchar_t* signedFile : {L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
                                      L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe"}) {
        std::error_code ec;
        if (!fs::exists(signedFile, ec))
            continue;
        const SignatureCheck edge = check_signature(signedFile);
        check(edge.state == SignatureState::Trusted && !edge.signer.empty() && !edge.root.empty(),
              "signature: a signed program is trusted, with its signer and root");
        break;
    }
}

}  // namespace

// The upscaler service for a game a mod brings (mod.json "features": {"upscaler": true}): the launcher's DLSS / FSR card
// rows from its features (launcher/upscaler_card.h, as ui/picture.cpp reads them), and its first settings copy with
// DLSS off whatever another game left in use; later copies keep the player's choice; nothing changes for Sim-QVFR's own
// games or for a mod's game without the key.
void upscaler_service_game_checks() {
    using simqvfr::launcher::own_tuning_rows;
    using simqvfr::launcher::upscaler_card_game;
    using simqvfr::launcher::upscaler_service_game;
    using simqvfr::launcher::upscaler_switch_game;
    games::GameFeatures service{};
    service.upscalerService = true;
    games::GameFeatures plain{};
    check(upscaler_card_game(service) && upscaler_service_game(service) && upscaler_switch_game(service) &&
              !own_tuning_rows(service),
          "service game: the DLSS / FSR card, under one switch with the Upscaler row, no light glow, cars' motion or "
          "DLSS-NR");
    check(upscaler_card_game(::lmu::kGame.features) && !upscaler_service_game(::lmu::kGame.features) &&
              !upscaler_switch_game(::lmu::kGame.features) && own_tuning_rows(::lmu::kGame.features) &&
              upscaler_card_game(::ats::kGame.features) && upscaler_switch_game(::ats::kGame.features) &&
              !own_tuning_rows(::ats::kGame.features) && !upscaler_card_game(plain),
          "card control: LMU's card with its own rows, the SCS games' switch without them, a game without the key: no "
          "card (as before)");
    // Assetto Corsa (mod 0.9.22): the service's card, as a mod's service game gets it; frame generation offered, as for
    // LMU and ACE (GameFeatures::frameGen), and for no other game of Sim-QVFR's own.
    check(
        upscaler_card_game(::ac::kGame.features) && upscaler_service_game(::ac::kGame.features) &&
            upscaler_switch_game(::ac::kGame.features) && !own_tuning_rows(::ac::kGame.features),
        "Assetto Corsa: the DLSS / FSR card of the upscaler service, one switch with the Upscaler row, no light glow, "
        "cars' motion or DLSS-NR");
    check(::ac::kGame.features.frameGen && ::lmu::kGame.features.frameGen && ::ace::kGame.features.frameGen &&
              !::acc::kGame.features.frameGen && !::ats::kGame.features.frameGen && !plain.frameGen,
          "frame generation offered: Assetto Corsa, LMU and ACE; not ACC, the SCS games or a mod's game");

    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-upscaler-default-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"mods" / L"svcmod");
    {
        std::ofstream m(dir / L"mods" / L"svcmod" / L"mod.json", std::ios::binary);
        m << R"({"id":"svcmod","dll":"sim-qvfr-svcmod.dll","source":"https://github.com/someone/svc","license":"MIT",)"
          << R"("games":[{"id":"svcgame","exe":"SvcGame.exe","features":{"upscaler":true}},)"
          << R"({"id":"plaingame","exe":"PlainGame.exe"}]})";
    }
    games::add_mod_games_from((dir / L"mods").wstring());
    const games::GameInfo* svc = games::game_by_id("svcgame");
    check(svc && svc->features.upscalerService && games::game_by_id("plaingame") &&
              !games::game_by_id("plaingame")->features.upscalerService,
          "the mod's games: one declaring the upscaler service, one not");
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    Settings inUse;
    inUse.dlss.on = true;  // the player had DLSS on in the game last played
    save_settings(ini, inUse);
    WritePrivateProfileStringW(L"launcher", L"game", L"lmu", ini.c_str());
    check(switch_game_settings(ini, L"lmu", L"svcgame") && !load_settings(ini).dlss.on,
          "a service game's first copy: DLSS off, though the settings in use had it on");
    Settings mine = load_settings(ini);
    mine.dlss.on = true;  // the player turns it on for this game
    save_settings(ini, mine);
    check(switch_game_settings(ini, L"svcgame", L"lmu") && load_settings(ini).dlss.on &&
              switch_game_settings(ini, L"lmu", L"svcgame") && load_settings(ini).dlss.on,
          "its later launches keep the player's choice (on)");
    check(switch_game_settings(ini, L"svcgame", L"plaingame") && load_settings(ini).dlss.on,
          "control: a mod's game without the key starts from the settings in use (on), as before");
    DeleteFileW(game_settings_file(ini, L"acc").c_str());
    check(switch_game_settings(ini, L"plaingame", L"acc") && load_settings(ini).dlss.on,
          "control: a first-party game's first copy is unchanged (the settings in use, on)");
    // Assetto Corsa (mod 0.9.22): its first copy with DLSS and frame generation off, whatever the settings in use hold.
    {
        Settings fgOn = load_settings(ini);
        fgOn.dlss.on = fgOn.ownFg = true;
        save_settings(ini, fgOn);
        DeleteFileW(game_settings_file(ini, L"ac").c_str());
        const bool first = switch_game_settings(ini, L"acc", L"ac");
        const Settings acFirst = load_settings(ini);
        check(first && !acFirst.dlss.on && !acFirst.ownFg,
              "Assetto Corsa's first copy: DLSS and frame generation off, though the settings in use had both on");
        check(switch_game_settings(ini, L"ac", L"acc") && load_settings(ini).dlss.on && load_settings(ini).ownFg,
              "control: ACC's copy keeps both on (the settings in use)");
        // 0.9.24: LMU's first copy keeps the settings in use, as in 0.9.22 (the frame generation rule is Assetto
        // Corsa's own, profiles.h own_switches_game, not every frame generation game's).
        DeleteFileW(game_settings_file(ini, L"lmu").c_str());
        const bool lmuFirst = switch_game_settings(ini, L"acc", L"lmu");
        check(lmuFirst && load_settings(ini).ownFg && switch_game_settings(ini, L"lmu", L"acc"),
              "LMU's first copy, ACC shown with frame generation on: frame generation kept on (control: Assetto "
              "Corsa's first copy above, off)");
    }
    // A copy of Assetto Corsa's made before 0.9.22 (another game's DLSS and frame generation in it): both off once, in the
    // copy and in the ini while it is the game in use; the player's own choice after that is kept. 0.9.23: a line per
    // file changed naming each switch's old value, the marker only after every write, a game counted only then.
    {
        const std::wstring acCopy = game_settings_file(ini, L"ac");
        const auto line_has = [](const SwitchesReset& r, const wchar_t* text) {
            return std::any_of(r.lines.begin(), r.lines.end(),
                               [&](const std::wstring& l) { return l.find(text) != std::wstring::npos; });
        };
        const auto older_copy = [&]() {  // Assetto Corsa's copy as an older launcher left it, the marker gone
            WritePrivateProfileStringW(L"dlss", L"on", L"1", acCopy.c_str());
            WritePrivateProfileStringW(L"experiment", L"framegen", L"1", acCopy.c_str());
            WritePrivateProfileStringW(L"launcher", L"switches_reset_ac", nullptr, ini.c_str());
        };
        older_copy();
        check(new_switches_due(ini) && switch_game_settings(ini, L"acc", L"ac") && load_settings(ini).dlss.on &&
                  load_settings(ini).ownFg,
              "an older Assetto Corsa copy: both on (another game's) before the reset, the reset due");
        // Another game in use (ACC, both on in the ini): its switches are left alone, only Assetto Corsa's copy reset.
        check(switch_game_settings(ini, L"ac", L"acc"), "ACC in use");
        WritePrivateProfileStringW(L"launcher", L"game", L"acc", ini.c_str());
        older_copy();
        Settings accOn = load_settings(ini);
        accOn.dlss.on = accOn.ownFg = true;
        save_settings(ini, accOn);
        const SwitchesReset other = reset_new_switches(ini);
        for (const std::wstring& l : other.lines) std::printf("    %ls\n", l.c_str());
        check(other.games == 1 && ini_get(acCopy.c_str(), L"dlss", L"on", L"?") == L"0" &&
                  ini_get(acCopy.c_str(), L"experiment", L"framegen", L"?") == L"0" && load_settings(ini).dlss.on &&
                  load_settings(ini).ownFg && ini_get(ini.c_str(), L"launcher", L"switches_reset_ac", L"") == L"1",
              "another game in use: its [dlss] on and [experiment] framegen in the ini left alone, only Assetto "
              "Corsa's copy reset, the marker written");
        check(other.lines.size() == 2 &&
                  line_has(other, L"settings upgrade: Assetto Corsa's DLSS and frame generation, once") &&
                  line_has(other, L": its copy sim-qvfr-ac.ini: [dlss] on 1 -> 0, [experiment] framegen 1 -> 0") &&
                  line_has(other, L"done; [launcher] switches_reset_ac=1 written") &&
                  !line_has(other, L"sim-qvfr.ini (") &&
                  ini_get(ini.c_str(), L"launcher", L"switches_reset_ac_did", L"") ==
                      L"copy: dlss on 1, framegen 1; ini: another game's, left alone" &&
                  take_new_switches_lines().size() >= 2 && take_new_switches_lines().empty(),
              "its lines: one for the copy naming each old value, one for the marker; none for the ini; taken once "
              "for launch.txt; [launcher] switches_reset_ac_did says what it turned off");
        // Never twice; a switch the player turns on after the reset kept.
        check(switch_game_settings(ini, L"acc", L"ac"), "Assetto Corsa in use");
        WritePrivateProfileStringW(L"launcher", L"game", L"ac", ini.c_str());
        Settings mine2 = load_settings(ini);
        mine2.dlss.on = mine2.ownFg = true;  // the player turns both on for Assetto Corsa
        save_settings(ini, mine2);
        const SwitchesReset again = reset_new_switches(ini);
        check(again.games == 0 && again.lines.empty() && !new_switches_due(ini) && load_settings(ini).dlss.on &&
                  load_settings(ini).ownFg,
              "once done it never runs again: the player's own choice after it (both on) kept, no line");
        // Assetto Corsa in use: both off in its copy and in the ini, a line for each.
        older_copy();
        save_settings(ini, mine2);  // (both on in the ini, Assetto Corsa's game in use)
        const SwitchesReset acInUse = reset_new_switches(ini);
        check(acInUse.games == 1 && !load_settings(ini).dlss.on && !load_settings(ini).ownFg &&
                  line_has(acInUse, L": sim-qvfr.ini (Assetto Corsa the game in use): [dlss] on 1 -> 0") &&
                  ini_get(ini.c_str(), L"launcher", L"switches_reset_ac", L"") == L"1",
              "Assetto Corsa in use: both off in its copy and in the ini, each file's line, the marker");
        // A failed write (the copy read-only): the marker unset, said, tried again at the next start.
        check(switch_game_settings(ini, L"ac", L"acc"), "ACC in use again");
        WritePrivateProfileStringW(L"launcher", L"game", L"acc", ini.c_str());
        older_copy();
        SetFileAttributesW(acCopy.c_str(), FILE_ATTRIBUTE_READONLY);
        const SwitchesReset failed = reset_new_switches(ini);
        for (const std::wstring& l : failed.lines) std::printf("    %ls\n", l.c_str());
        check(failed.games == 0 && ini_get(ini.c_str(), L"launcher", L"switches_reset_ac", L"") != L"1" &&
                  new_switches_due(ini) && line_has(failed, L"FAILED") &&
                  line_has(failed, L"not marked done, tried again at the next start"),
              "a failed write: the marker left unset, the line says FAILED and that it is tried again");
        SetFileAttributesW(acCopy.c_str(), FILE_ATTRIBUTE_NORMAL);
        const SwitchesReset retried = reset_new_switches(ini);
        check(retried.games == 1 && ini_get(acCopy.c_str(), L"dlss", L"on", L"?") == L"0" && !new_switches_due(ini),
              "the next start: the copy writable again, reset and marked");
        // Assetto Corsa without a copy (never played), another game in use: nothing to change, the marker written.
        older_copy();
        DeleteFileW(acCopy.c_str());
        const SwitchesReset noCopy = reset_new_switches(ini);
        check(noCopy.games == 1 && GetFileAttributesW(acCopy.c_str()) == INVALID_FILE_ATTRIBUTES &&
                  load_settings(ini).dlss.on && line_has(noCopy, L"nothing on to turn off") && !new_switches_due(ini) &&
                  ini_get(ini.c_str(), L"launcher", L"switches_reset_ac_did", L"") == L"nothing on",
              "Assetto Corsa without a copy: nothing written but the marker, counted as reset");
        // The start paths: a launch's settings (-ac, and Content Manager's copy of the ini) carry the ini's marker.
        const std::wstring launchIni = (dir / L"launch-ac.ini").wstring();
        check(launch_game_settings(ini, L"ac", launchIni) &&
                  ini_get(launchIni.c_str(), L"launcher", L"switches_reset_ac", L"") == L"1" &&
                  ini_get(launchIni.c_str(), L"dlss", L"on", L"?") == L"0",
              "a -ac launch after the reset: its settings carry [launcher] switches_reset_ac=1, DLSS off (the first "
              "copy's)");
        // 0.9.24: a partial copy of Assetto Corsa's (the headset menu writes only what it changes): the switches it
        // lacks are off in the -ac launch's settings, never the shown game's (ACC's, both on).
        WritePrivateProfileStringW(L"quad", L"sharpen_percent", L"30", acCopy.c_str());
        check(load_settings(ini).dlss.on && load_settings(ini).ownFg && launch_game_settings(ini, L"ac", launchIni) &&
                  ini_get(launchIni.c_str(), L"dlss", L"on", L"?") == L"0" &&
                  ini_get(launchIni.c_str(), L"experiment", L"framegen", L"?") == L"0",
              "a -ac launch from a partial copy, ACC shown with both on: both off in its settings");
        DeleteFileW(acCopy.c_str());
        WritePrivateProfileStringW(L"launcher", L"switches_reset_ac", nullptr, ini.c_str());
        check(launch_game_settings(ini, L"ac", launchIni) &&
                  ini_get(launchIni.c_str(), L"launcher", L"switches_reset_ac", L"") != L"1",
              "control: settings never reset carry no marker (Assetto Corsa's mod then counts neither switch)");
        DeleteFileW(launchIni.c_str());
    }
    // The Texture sharpening row (picture.cpp, the headset's page): not for Assetto Corsa, whose mod applies no mip bias;
    // kept for a mod's game declaring the service (its mod may apply it) and LMU.
    check(!texture_sharpening_row(::ac::kGame.features) && texture_sharpening_row(svc->features) &&
              texture_sharpening_row(::lmu::kGame.features),
          "Texture sharpening: hidden for Assetto Corsa, shown for a mod's service game and LMU");
    fs::remove_all(dir, ec);
}

int SIM_QVFR_TEST_MAIN() {
    signature_checks();
    per_game_settings_checks();
    per_game_folder_checks();
    settings_upgrade_checks();
    mod_catalog_checks();
    mod_import_checks();
    mod_settings_types_checks();
    mod_layout_checks();
    game_tabs_checks();
    launch_status_checks();
    crash_blame_checks();
    session_history_checks();
    log_retention_checks();
    log_retention_strict_checks();
    explicit_layers_checks();
    implicit_layer_checks();
    implicit_release_checks();
    leftovers_checks();
    upscaler_service_game_checks();  // last: it adds a mod's games to the process's list
    return test_result();
}
