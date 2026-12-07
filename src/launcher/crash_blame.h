// Whose a crash was (docs/architecture/mod-manager-plan.md, "A crash in a mod is its author's"). After a launch ends,
// the launcher reads where the game faulted from, in order:
//   1. a crash dump written since the launch: the game's crash reporter's (GameInfo::crashReports) or Windows'
//      LocalDumps (%LOCALAPPDATA%\CrashDumps\<exe>.<pid>.dmp), its exception stream and module list;
//   2. Windows' own record of the crash (the Application log's "Application Error", event 1000, of that process id);
//   3. the layer's fail-soft guard (mod_api/mod_guard.h) in the launch's log: a mod that faulted in a call from the
//      core and was turned off, the game running on.
// The faulting module then says whose it is: a mod's DLL (in its mods\<id> or developer folder) is that mod's, ours
// for Sim-QVFR's own mods, its author's for a community mod; sim-qvfr.dll is ours, even when a mod called into it;
// anything else (the game, a driver, Windows) is named as it is, never put on a mod without evidence.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace simqvfr::launcher {

// A fault as one record of it saw it.
struct CrashFault {
    enum class From { None, Dump, Windows, Guard };
    From from = From::None;
    std::wstring module;  // the faulting module's full path (a dump, Windows), else its file name (the guard)
    uint32_t code = 0;    // the exception code
    uint64_t offset = 0;  // in that module
    std::string entry;    // the guard: the mod's entry that faulted ("frame_end")
    std::string modId;    // the guard: the mod it turned off
    bool ours = false;    // the guard: the fault was in sim-qvfr.dll (a host entry the mod called)
    bool known() const { return from != From::None; }
    bool operator==(const CrashFault&) const = default;
};

// What a launch's layer log says about its game's mod.
struct LayerModLog {
    std::wstring modPath;     // "game: <name>'s mod loaded from <path>: <trust> (...)"
    std::string trust;        // that line's trust label (mod_trust.h trust_label): "third-party", "official", ...
    std::wstring safeModeMod; // "game: <name>'s mod <id> left out of this launch (safe mode ...)"
    CrashFault guard;         // the first "mod: <id> faulted in <entry> (exception 0x... at <module>+0x...)"
    bool operator==(const LayerModLog&) const = default;
};
LayerModLog read_layer_mod_log(const std::string& log);

// The fault in the minidump at `path` (its exception and the module holding its address). False: no dump, no
// exception stream (a hang dump), or not a minidump.
bool dump_fault(const std::wstring& path, CrashFault& fault);
// Windows' record of process `pid`'s crash (Application Error, event 1000) since `since` (FILETIME units).
bool windows_fault(DWORD pid, uint64_t since, CrashFault& fault);

// A mod as the attribution knows it (the launcher's mod catalog, mod_catalog.h).
struct BlameMod {
    std::wstring id, name, version, author, source;  // source: its source / support link (https)
    std::wstring folder;                              // where its DLL is
    bool thirdParty = false;                          // not Sim-QVFR's: its author's (a developer folder's too)
    bool developer = false;                           // from developer mode's developer folder
    bool patchesGameCode = false;                     // its mod.json's "patchesGameCode" (mod_catalog.h)
    bool operator==(const BlameMod&) const = default;
};

enum class CrashOwner { Unknown, Core, OurMod, TheirMod, Other };

struct CrashBlame {
    CrashOwner owner = CrashOwner::Unknown;
    CrashFault fault;
    std::wstring moduleName;  // the faulting module's file name
    BlameMod mod;             // OurMod / TheirMod: the mod
    bool operator==(const CrashBlame&) const = default;
};

// Whose `fault` is among `mods` (pure, for the test).
CrashBlame blame_fault(const CrashFault& fault, const std::vector<BlameMod>& mods);
// The mod among `mods` whose DLL is at `path` (a layer log's "mod loaded from"), or null.
const BlameMod* mod_at(const std::wstring& path, const std::vector<BlameMod>& mods);
// "0xC0000005 (access violation) in sim-qvfr-ats.dll+0x1a2b0", for the report and the sheets.
std::wstring fault_text(const CrashFault& fault);
// One line for the report: whose the crash was, the module, and the mod's id, version, author and link.
std::wstring blame_text(const CrashBlame& blame);

// The last crash's attribution, kept for the report (runtime.ini [last_crash]).
void save_last_crash(const std::wstring& runtimeIni, const std::wstring& game, const CrashBlame& blame, bool guarded);
// "" when none was kept.
std::wstring last_crash_text(const std::wstring& runtimeIni);
// Whether the last crash kept is game `game`'s and was in Sim-QVFR's core (its reports then go to Sim-QVFR, even for a
// game a community mod adds).
bool last_crash_in_core(const std::wstring& runtimeIni, const std::wstring& game);

}  // namespace simqvfr::launcher
