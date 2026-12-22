// After Launch: what became of the game the launcher started, for the action bar. The window follows the launched
// process on its timer (LaunchWatch::poll); launch_outcome turns what it saw into the status, pure, for the test.
//
// - Running: Sim-QVFR loaded in it (the layer writes its process id as runtime.ini's live_pid at xrCreateInstance).
// - Started without Sim-QVFR: the OpenXR loader printed an error (the run folder's openxr-loader.log) and the layer
//   never loaded: the game runs flat. Still not loaded after kLayerLoadSeconds, the status says so, softer.
// - Closed: its time, and the session's frame rate when the layer measured this launch (runtime.ini's session_log is
//   this launch's log).
// - Crashed: a crash exit code, or a new crash report from the game's crash reporter (GameInfo::crashReports); it
//   stopped responding: the layer's hang watch dumped it and it never went on or quit by itself (launch_hung).
// - Closed without loading Sim-QVFR.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <windows.h>

#include "crash_blame.h"

namespace simqvfr::games {
struct GameInfo;
}

namespace simqvfr::launcher {

// How long a game may run before the status says Sim-QVFR hasn't loaded (a game can load a while before OpenXR).
inline constexpr double kLayerLoadSeconds = 180;
// After the game exits, how long its crash reporter has to write its report.
inline constexpr double kCrashReportSeconds = 15;

// What the launch's log says after the last hang its watch logged (probe/hang_watch.h, log.h log_process_ending).
enum class HangEnd {
    None,          // nothing: the game was stuck to its end, as far as the log shows
    Recovered,     // frames came again
    SessionEnded,  // the VR session ended after it: the game was quitting, or went on to
    Exited,        // the game exited by itself, its session left open
};
HangEnd hang_end(const std::string& log);

// What the watch saw of the launched game.
struct LaunchSeen {
    double seconds = 0;         // since the launch
    bool exited = false;
    uint32_t exitCode = 0;
    double ranSeconds = 0;      // exited: how long it ran
    bool layerLoaded = false;   // Sim-QVFR loaded in it
    std::wstring loaderError;   // the OpenXR loader's first error (loader_error); empty: none
    bool crashReport = false;   // the game wrote a crash report since the launch
    bool hang = false;          // the layer's hang watch dumped it (logs\hang-*.dmp) since the launch
    HangEnd hangEnd = HangEnd::None;  // and what came after its last hang
    double fps = -1;            // this launch's measured frame rate, -1: not measured
    // Whose a crash was (crash_blame.h), and what the launch's log says of its mod: which loaded, and a fault the
    // core's guard stopped (the game ran on).
    LayerModLog modLog;
    BlameMod loadedMod;        // the mod that loaded, when the launcher knows it (its id empty: none)
    CrashBlame blame;          // a crash's, from a dump or Windows' record; else the guard's
    int crashStreak = 0;       // crashes in a row with this community mod loaded, this launch's counted (safe_mode.h)
    bool thirdPartyLoaded() const { return !loadedMod.id.empty() && loadedMod.thirdParty; }
    bool operator==(const LaunchSeen&) const = default;
};

enum class LaunchState { Starting, Running, NotLoaded, NoLayer, Closed, ClosedNoLayer, Crashed };
// Where the status leads when clicked.
// Mod: the crash or fault was a community mod's, or safe mode is offered: a sheet says whose it was, where to report
// it, and offers one launch without the mod.
enum class LaunchLink { None, Diagnostics, Report, Mod };

struct LaunchOutcome {
    LaunchState state = LaunchState::Starting;
    int tone = 3;  // the badge's: 0 good, 1 warning, 2 problem, 3 in progress
    std::wstring text;
    LaunchLink link = LaunchLink::None;
    // The badge's word when it isn't the state's own ("Mod problem", "Crashed"); empty: the state's.
    std::wstring word;
    // Something broke and the badge leads to what and whose: a warning sign and "Details ›" on it.
    bool details = false;
    bool finished() const { return state == LaunchState::Closed || state == LaunchState::ClosedNoLayer || state == LaunchState::Crashed; }
};

// The status for what was seen of `gameName` ("Assetto Corsa EVO").
LaunchOutcome launch_outcome(const LaunchSeen& seen, const std::wstring& gameName);
// Whether the game was stuck to its end: a hang dump, with no frame, session end or exit of its own after the hang. A
// game terminated from outside (Task Manager, Windows' "not responding") has an exit code other than 0; one that exits
// with 0 ended itself. A pause (a minimized game, a long load) and a slow quit write the same dump and aren't.
bool launch_hung(const LaunchSeen& seen);
// Whether the launch crashed (a crash exit code, a crash report or a hang) / closed clean after Sim-QVFR loaded (after a
// hang: only if it went on or ended its session; an exit alone neither counts as a crash nor clears the streak).
bool launch_crashed(const LaunchSeen& seen);
bool launch_clean(const LaunchSeen& seen);

// The OpenXR loader's first error in `output` (the game's stdout and stderr): its message, from a line like
// "Error [GENERAL | xrCreateInstance | OpenXR-Loader] : <message>"; empty if none. The game's own lines, mixed in
// ("Fossilize ERROR: ..."), don't count.
std::wstring loader_error(const std::string& output);

// "45 s", "23 min", "1 h 05 min".
std::wstring duration_text(double seconds);

// A crash exit code: an NTSTATUS error (0xC0000005, an access violation; 0xC0000409, a fast fail).
bool crash_exit_code(uint32_t code);

// The game launch_game started, handed to the window (which closes the handle).
struct LaunchedGame {
    HANDLE process = nullptr;
    DWORD pid = 0;
    std::wstring runFolder;  // logs\run-<time>: openxr-loader.log
    std::wstring log;        // the layer's log for this launch (SIM_QVFR_LOG)
};

// Following one launch (the window's timer calls poll).
class LaunchWatch {
public:
    LaunchWatch() = default;
    LaunchWatch(const LaunchWatch&) = delete;
    LaunchWatch& operator=(const LaunchWatch&) = delete;
    ~LaunchWatch() { stop(); }

    // Follows `launched` (taking its handle) of `game`; runtime.ini is `runtimeIni`, the game's crash reports
    // are in `crashFolder` (empty: none). `mods`: the installed mods, for whose a crash was; `streak`: the game's
    // crashes in a row with a community mod before this launch (safe_mode.h).
    void start(const LaunchedGame& launched, const games::GameInfo& game, const std::wstring& runtimeIni,
               const std::wstring& crashFolder, std::vector<BlameMod> mods = {}, int streak = 0);
    // Looks again; true if what it saw changed.
    bool poll();
    // Stops following (the status goes).
    void stop();

    bool active() const { return game_ != nullptr; }
    const games::GameInfo* game() const { return game_; }
    LaunchOutcome outcome() const;
    const LaunchSeen& seen() const { return seen_; }
    // Settled: the game exited and its crash reporter's time is up (nothing more to learn about this launch).
    bool settled() const;

private:
    const games::GameInfo* game_ = nullptr;
    HANDLE process_ = nullptr;
    DWORD pid_ = 0;
    std::wstring runFolder_, log_, runtimeIni_, crashFolder_;
    uint64_t started_ = 0, exitedAt_ = 0;  // FILETIME units
    uint64_t loaderRead_ = 0;              // openxr-loader.log's bytes read so far
    std::string loaderTail_;               // its last line, until it ends
    LaunchSeen seen_;
    std::vector<BlameMod> mods_;
    int priorStreak_ = 0;
    std::wstring exe_;    // the game's exe file name (Windows' LocalDumps: <exe>.<pid>.dmp)
    bool logRead_ = false;
};

}  // namespace simqvfr::launcher
