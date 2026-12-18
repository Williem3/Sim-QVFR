// The layer's own start in a game the launcher never starts (GameInfo::externalStart: Assetto Corsa, which Content
// Manager starts anew each session), loaded through its implicit registration (launcher/implicit_layer.h). The launcher
// would hand a launch its context in SIM_QVFR_* variables (launch_plan.h launch_variables); here the layer makes that
// context itself, the launcher's way, before anything reads them: a run folder games\<id>\logs\run-<stamp>\ with the
// game's settings copied in and a launch.txt, the session log beside it, and the variables set in this process.
// Run first thing in xrNegotiateLoaderApiLayerInterface, before the first log line. Anything that fails leaves no
// variable set, so the layer stays pass-through (games::current_game names no game) and the game runs as without it.
#pragma once

#include <string>

#include "../games/game.h"
#include "../log_prune.h"

namespace simqvfr::layer::implicit {

// The package's root for a layer DLL in `layerDir`: its parent when that folder is "layer" (a package), else the
// folder itself (a development build: build\Release holds the launcher and the layer). As games.cpp finds mods\.
std::wstring package_root(const std::wstring& layerDir);

// Everything the start makes or names, from the layer's folder, the game's id and the stamp ("<yyyymmdd>-<hhmmss>").
struct Paths {
    std::wstring root;         // package_root
    std::wstring settings;     // <root>\sim-qvfr.ini, the launcher's own (SIM_QVFR_SETTINGS)
    std::wstring runFolder;    // <root>\games\<id>\logs\run-<stamp>
    std::wstring ini;          // <runFolder>\sim-qvfr.ini (SIM_QVFR_INI)
    std::wstring launchText;   // <runFolder>\launch.txt
    std::wstring log;          // <root>\games\<id>\logs\session-<stamp>.log (SIM_QVFR_LOG)
    std::wstring runtimeInfo;  // <root>\runtime.ini (SIM_QVFR_RUNTIME_INFO)
};
Paths paths_for(const std::wstring& layerDir, const std::wstring& gameId, const std::wstring& stamp);

// The game the implicit start sets up in a process with the exe `exeName`: a built-in externalStart game, only without
// the launcher's variables (a launch from the launcher has its own context). Null: nothing to do.
const games::GameInfo* start_game(const wchar_t* exeName, bool launcherVariables);

// The game's logs folder (games\<id>\logs) kept as the launcher keeps it at a launch (log_prune.h: the newest 30
// sessions and run folders, 5 hang dumps, ...), at each start before it adds its own run: a game another program starts
// never has a launch of the launcher's to prune it. Bounded: at most kImplicitPruneMax removals a start (it runs inside
// the game's process as it loads), the oldest first; the rest at the next start. Never throws.
inline constexpr int kImplicitPruneMax = 24;
PruneResult prune_logs(const std::wstring& logsFolder);

// The run copy of the settings, as a launch from the launcher makes it: the launcher's ini whole, with the game's own
// copy's keys over it when the launcher shows another game (profile/profiles.h game_settings_target); without a copy
// yet, the launcher's settings as they are (a game's first copy: the settings in use), but for a game whose DLSS and
// frame generation switches are its own (Assetto Corsa: profiles.h own_switches_off_where_missing) each switch its copy
// doesn't hold is off. False if nothing was copied.
bool copy_settings(const std::wstring& settings, const std::wstring& gameId, const std::wstring& into);

// Once per process, from the negotiation: sets this process up when start_game names its game. True when it did (now
// or before).
bool run();

}  // namespace simqvfr::layer::implicit
