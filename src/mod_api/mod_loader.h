// Game mods from their own DLLs (docs/architecture/mod-manager-plan.md): where the package keeps them, and loading one
// into the game's process, after the trust check (mod_trust.h).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "mod_settings.h"
#include "mod_trust.h"
#include "plugin_adapter.h"

namespace simqvfr::mod_api {

// The package's mods folder: <package>\mods beside the core's layer folder (sim-qvfr.dll in <package>\layer), or
// <core's folder>\mods for a development build (sim-qvfr.dll in build\Release).
std::wstring mods_folder();
// <mods folder>\<folder>\<dll>.
std::wstring mod_dll_path(const wchar_t* folder, const wchar_t* dll);

// Loads the mod DLL at `path` (a full path: only its own folder and System32 are searched for what it needs), calls its
// sqvfr_mod_entry with the host table naming `game`, and returns its adapter. Null, with the reason in `why`, when the
// file isn't there, won't load, has no entry, or its table is refused (PluginAdapter::create). The DLL stays loaded for
// the process either way.
// No trust check: load_checked_mod's last step (and the tests').
// `modId`: its mods\\<id> folder, which names its settings (SqvfrHost::modId); empty: none. `firstParty`: one of
// Sim-QVFR's own (PluginAdapter::load).
std::unique_ptr<PluginAdapter> load_mod_dll(const std::wstring& path, const games::GameInfo* game, std::string& why,
                                           const std::string& modId = {}, bool firstParty = false);

// This core's version (SIM_QVFR_VERSION: "2.0.0-nightly (abc1234)" in a package, "dev" in a development build).
std::wstring core_version();
// Why the mod in `modFolder` can't run on Sim-QVFR `core`: its mod.json "minSimQvfr" is newer (version_compare.h,
// the launcher's comparison). Empty when it can: no floor, no mod.json, or a core of no known version (a development
// build).
std::string mod_needs_newer_core(const std::wstring& modFolder, const std::wstring& core);

// The trust check for the mod at `path` (already loaded, offline) as if the launch were protected by an anti-cheat:
// whether it may stay once one shows up (games/adapters.cpp anticheat_drop_if_running). Its files aren't held.
TrustVerdict recheck_online(const std::wstring& path, const std::wstring& id, const std::wstring& ini,
                            const games::GameInfo* game, bool firstPartyPath);

// Mod `id` at `path`, checked first (mod_trust.h decide_mod_trust): its file held open against changes from the check
// until it is loaded, its approval read from `ini`. `verdict` says what it was taken for, or why it was refused (then
// null, nothing loaded). A mod that needs a newer Sim-QVFR than `core` (mod_needs_newer_core) is refused before the
// trust check.
std::unique_ptr<PluginAdapter> load_checked_mod(const std::wstring& path, const std::wstring& id, const std::wstring& ini,
                                                const games::GameInfo* game, bool firstPartyPath, bool onlineLaunch,
                                                TrustVerdict& verdict, std::string& why,
                                                const std::wstring& core = core_version());

// A loaded mod's own settings, for the headset menu (quad/settings_menu.h MenuMod): its id (its mods\<id> folder, its
// ini section [mod_<id>]), its name (mod.json "name"; its id without one) and settings.json's entries (none: no file,
// or one that can't be used, said in `error`).
struct LoadedModSettings {
    std::wstring id, name;
    std::vector<ModSetting> settings;
    std::wstring error;
};
// Mod `id`'s settings.json and mod.json in `folder` (the folder its DLL is in), as the launcher reads them
// (mod_settings.h parse_mod_settings).
LoadedModSettings read_loaded_mod_settings(const std::wstring& id, const std::wstring& folder);
// Mods that loaded into this process (load_checked_mod notes each), in load order, for the headset menu.
void note_loaded_mod(LoadedModSettings mod);
std::vector<LoadedModSettings> loaded_mod_settings();

}  // namespace simqvfr::mod_api
