#include "adapter.h"

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>

#include "../log.h"
#include "../mod_api/host_services.h"
#include "../mod_api/mod_loader.h"
#include "../module_path.h"
#include "../mod_api/plugin_adapter.h"
#include "../probe/local_analysis.h"
#include "identity_adapter.h"
#include "qvfr_off.h"

#ifndef SIM_QVFR_ACE_AS_MOD
#include "ace/adapter.h"
#endif
#include "ace/game.h"
#include "acc/adapter.h"
#include "acc/game.h"
#ifndef SIM_QVFR_LMU_AS_MOD
#include "lmu/adapter.h"
#endif
#ifndef SIM_QVFR_SCS_AS_MOD
#include "scssoftware/adapter.h"
#endif
#include "scssoftware/ats/game.h"
#include "scssoftware/ets2/game.h"
#include "lmu/game.h"
#ifndef SIM_QVFR_RF2_AS_MOD
#include "rf2/adapter.h"
#endif
#include "rf2/game.h"
#ifndef SIM_QVFR_XPLANE_AS_MOD
#include "xplane/adapter.h"
#endif
#include "xplane/game.h"

namespace simqvfr::games {

void IdentityAdapter::instance_created(const wchar_t* ini, const wchar_t*) {
#ifdef SIM_QVFR_LOCAL_ANALYSIS
    if (analysis())
        local_analysis_instance_created(ini);
#else
    (void)ini;
#endif
}

namespace {

// `game`'s adapter from its mod's entry (mod_api/plugin_adapter.h), kept for the process; a mod the core refuses leaves
// the game known by its identity alone (the layer only logs there), saying why. Built in: the entry is in the core.
[[maybe_unused]] GameAdapter& through_mod(const GameInfo* game, SqvfrModEntry entry) {
    std::string why;
    if (std::unique_ptr<mod_api::PluginAdapter> mod = mod_api::PluginAdapter::load(game, entry, why, {}, true))
        return *mod.release();
    logf("game: %ls's mod refused (%s): Sim-QVFR only logs in this launch.", game->name, why.c_str());
    return *new IdentityAdapter(game);
}

// The launch's ini, where the user's mod approvals are ([mods]): the launcher's run copy (SIM_QVFR_INI), else the
// sim-qvfr.ini beside the core.
std::wstring approvals_ini() { return mod_api::mods_ini(); }

// A mod's game judged offline at load: its mod, checked again at the session's start (anticheat_session_check).
struct SessionCheck {
    const GameInfo* game = nullptr;
    mod_api::PluginAdapter* mod = nullptr;
    std::wstring path, id;  // the mod's DLL and id, for the trust check again (mod_loader.h recheck_online)
    bool firstParty = false;
};
SessionCheck sessionCheck;
// The core's QVFR dropped for the rest of the session (anticheat_drop_if_running): the layer reads it each frame.
std::atomic<bool> qvfrDropped{false};
// What through_mod_dll loaded last, for the session check.
std::wstring lastModPath;

// `game`'s adapter from the mod DLL <mods>\<folder>\<dll> (mod_api/mod_loader.h), kept for the process, once the trust
// check (mod_api/mod_trust.h) lets it load; `firstParty`: a mod the package ships. `online`: the game's anti-cheat
// protects this launch. `loaded`: set to the mod's adapter when it loads.
GameAdapter& through_mod_dll(const GameInfo* game, const wchar_t* folder, const wchar_t* dll, bool firstParty,
                             bool online, const std::wstring& fullFolder = {},
                             mod_api::PluginAdapter** loaded = nullptr) {
    // Safe mode (launcher/safe_mode.h): the launcher asked for one launch without this community mod after it crashed
    // the game twice in a row. A first-party mod is never left out this way.
    if (mod_api::safe_mode_skips(folder, firstParty)) {
        logf("game: %ls's mod %ls left out of this launch (safe mode, the launcher's one launch without it after two "
             "crashes in a row): Sim-QVFR only logs in this launch.", game->name, folder);
        return *new IdentityAdapter(game, 30, !online);
    }
    const std::wstring path = fullFolder.empty() ? mod_api::mod_dll_path(folder, dll)
                                                 : (std::filesystem::path(fullFolder) / dll).wstring();
    lastModPath = path;
    std::string why;
    mod_api::TrustVerdict verdict;
    if (std::unique_ptr<mod_api::PluginAdapter> mod =
            mod_api::load_checked_mod(path, folder, approvals_ini(), game, firstParty, online, verdict, why)) {
        logf("game: %ls's mod loaded from %ls: %s (%s), ABI %u, its table %u bytes", game->name, path.c_str(),
             mod_api::trust_label(verdict.trust), verdict.why.c_str(), mod->table().abi, mod->table().size);
        if (loaded)
            *loaded = mod.get();
        return *mod.release();
    }
    logf("game: %ls's mod not loaded (%s): Sim-QVFR only logs in this launch.", game->name, why.c_str());
    return *new IdentityAdapter(game, 30, !online);  // (no local analysis where an anti-cheat may watch)
}

// SIM_QVFR_INI as the launcher set it, or empty (not set, or too long to be a path we take).
std::wstring launch_ini_variable() {
    wchar_t ini[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_INI", ini, MAX_PATH);
    return n > 0 && n < MAX_PATH ? std::wstring(ini) : std::wstring();
}

// The launcher's mark on this launch (kLaunchVariable): "direct:<pid>", "anticheat", or empty (not started by it).
std::wstring launch_mark() {
    wchar_t mark[32] = {};
    const DWORD n = GetEnvironmentVariableW(kLaunchVariable, mark, 32);
    return n > 0 && n < 32 ? std::wstring(mark) : std::wstring();
}

std::atomic<bool> sessionWatching{false};

}  // namespace

bool qvfr_dropped() { return qvfrDropped.load(std::memory_order_acquire); }

bool anticheat_drop_if_running(const GameInfo& game, mod_api::PluginAdapter& mod, const std::wstring& path,
                               const std::wstring& id, bool firstParty) {
    const AntiCheatScan scan = anticheat_scan(game);
    if (!scan.own && !scan.elsewhere)  // (a process list that can't be read once is looked at again next time)
        return false;
    // A mod that passes the online rules (signed by its author, allowed online, no game-code patching, nothing else in
    // its folder) stays, as it would have at load.
    if (!path.empty()) {
        const mod_api::TrustVerdict v = mod_api::recheck_online(path, id, approvals_ini(), &game, firstParty);
        if (v.trust != mod_api::ModTrust::Refused) {
            logf("game: %ls: an anti-cheat is running now (%ls); its mod passes the online rules (%s): it stays",
                 game.name, scan.found.c_str(), v.why.c_str());
            return true;
        }
        logf("game: %ls: its mod fails the online rules (%s)", game.name, v.why.c_str());
    }
    logf("game: %ls: an anti-cheat is running now (%ls), though the launch was judged offline: its mod is off and "
         "Sim-QVFR's QVFR with it for the rest of this session (the game's frames go to the headset as it submits "
         "them). Hooks the mod set itself can't be undone: restart the game before playing online.",
         game.name, scan.found.c_str());
    mod.turn_off("an anti-cheat came up after the mod loaded");
    qvfrDropped.store(true, std::memory_order_release);
    qvfr_off(QvfrOffReason::Rendering, "an anti-cheat came up after the game's mod loaded offline");  // the notice
    return true;
}

void anticheat_session_check() {
    if (!sessionCheck.game || !sessionCheck.mod || sessionWatching.exchange(true))
        return;
    // Looked at now, then every few seconds for the rest of the process, off the game's threads (a process list takes a
    // few milliseconds): an anti-cheat may start with the first online connection, minutes in.
    const SessionCheck check = sessionCheck;
    const auto step = [check] {
        return anticheat_drop_if_running(*check.game, *check.mod, check.path, check.id, check.firstParty);
    };
    if (step())
        return;
    std::thread([step] {
        for (;;) {
            Sleep(3000);
            if (step())
                return;
        }
    }).detach();
}

GameAdapter& adapter_for(const GameInfo* game) {
    static IdentityAdapter none(nullptr);
    if (!game)  // the layer's globals, before it knows the game
        return none;
    // A launch the game's anti-cheat protects gets nothing of ours, whatever the game's adapter: the layer only logs
    // (GameInfo::antiCheat). One game per process, so this is decided once.
    static const bool modGame = mod_game(game) != nullptr;
    // A mod's game: what its own anti-cheat is (its mod.json's, or a known one that started it) apart from a known
    // anti-cheat that is merely on the PC, which makes its mod judged online but never switches Sim-QVFR off.
    static const AntiCheatScan scan = modGame ? anticheat_scan(*game) : AntiCheatScan{};
    static std::wstring antiCheat;
    static const bool protectedLaunch = modGame ? (antiCheat = scan.found, scan.own) : anticheat_running(*game, antiCheat);
    // The user's choice to run with the anti-cheat (Run with anti-cheat, [launcher] anticheat_<id>, in this launch's
    // ini copy): the launcher started the game through its bootstrapper, and Sim-QVFR runs as in any launch. A mod's
    // game reads the launch's ini as the mod services do (mods_ini: SIM_QVFR_INI, else the ini beside the core).
    static const bool chosen = modGame ? anticheat_chosen(mod_api::mods_ini().c_str(), *game) : [game] {
        const std::wstring ini = launch_ini_variable();
        return !ini.empty() && anticheat_chosen(ini.c_str(), *game);
    }();
    static const std::wstring mark = launch_mark();
    static const bool direct = modGame && direct_launch_mark(mark, scan.ancestors);
    static const AntiCheatGate gate = anticheat_gate(protectedLaunch, chosen, game->antiCheatStart != nullptr, modGame,
                                                     direct, scan.elsewhere || scan.unreadable);
    static const bool guarded = gate.guarded;
    if (modGame || protectedLaunch) {  // what decided, once
        static const bool logged =
            (logf("game: %ls's anti-cheat gate: its anti-cheat %s%ls%s, another known anti-cheat %ls, Run with anti-cheat "
                  "%s, bootstrapper %ls, launch %ls%s: %s, the mod judged %s",
                  game->name, protectedLaunch ? "running (" : "not running", protectedLaunch ? antiCheat.c_str() : L"",
                  protectedLaunch ? ")" : "",
                  scan.elsewhere || scan.unreadable ? scan.found.c_str() : L"none", chosen ? "on" : "off",
                  game->antiCheatStart ? game->antiCheatStart : L"none", mark.empty() ? L"not marked" : mark.c_str(),
                  modGame ? (direct ? " (the launcher's direct start)" : " (not the launcher's direct start)") : "",
                  guarded ? "Sim-QVFR only logs" : "Sim-QVFR runs",
                  gate.online ? "online (signed, allowed online, no game-code patching)" : "offline"),
             true);
        (void)logged;
    }
    if (protectedLaunch && !guarded) {
        static const bool logged = (logf("game: %ls's anti-cheat is running (%ls) and Run with anti-cheat is on: Sim-QVFR "
                                         "runs with it, as the user chose (the anti-cheat may kick or ban for it).",
                                         game->name, antiCheat.c_str()),
                                    true);
        (void)logged;
    }
    if (guarded) {
        static IdentityAdapter off(game, 30, false);
        static const bool logged = (logf("game: %ls's anti-cheat is running (%ls): Sim-QVFR stays off in this launch "
                                         "and only logs. Start the game from the Sim-QVFR launcher, offline.",
                                         game->name, antiCheat.c_str()),
                                    true);
        (void)logged;
        return off;
    }
    // A game a community mod adds (game.h mod_game): that mod's DLL, through the trust check like any mod. Launched
    // with its anti-cheat (Run with anti-cheat, its mod.json antiCheatStart), the check is the online one: only a mod
    // signed by its author, allowed online by the player, that patches no game code (mod_trust.h).
    if (const ModGame* m = mod_game(game)) {
        static mod_api::PluginAdapter* loaded = nullptr;
        static GameAdapter& modded = through_mod_dll(game, m->modId.c_str(), m->dll.c_str(),
                                                     mod_api::first_party_mod(m->modId), gate.online, m->folder, &loaded);
        static const bool checkLater = [&] {  // judged offline: looked at again when the session starts
            if (!gate.online && loaded)
                sessionCheck = {game, loaded, lastModPath, m->modId, mod_api::first_party_mod(m->modId)};
            return true;
        }();
        (void)checkLater;
        return modded;
    }
    // A new game adds its adapter here (src/games/README.md).
    // ACE: QVFR by the API path (its focus views replayed at the D3D12 level, quad/focus_images.h), through the
    // game-mod ABI (ace/mod_entry.cpp): built in, or with SIM_QVFR_ACE_AS_MOD its own DLL, mods\ace\sim-qvfr-ace.dll.
    if (game == &::ace::kGame) {
#ifdef SIM_QVFR_ACE_AS_MOD
        static GameAdapter& ace = through_mod_dll(game, L"ace", L"sim-qvfr-ace.dll", mod_api::first_party_mod(L"ace"),
                                                  protectedLaunch);
#else
        static GameAdapter& ace = through_mod(game, &::ace::mod_entry);
#endif
        return ace;
    }
    // ACC: QVFR at the D3D11 and OpenXR level (acc/api_focus.h), through the game-mod ABI (acc/mod_entry.cpp): built
    // in, or with SIM_QVFR_ACC_AS_MOD its own DLL, mods\acc\sim-qvfr-acc.dll.
    if (game == &::acc::kGame) {
#ifdef SIM_QVFR_ACC_AS_MOD
        static GameAdapter& acc = through_mod_dll(game, L"acc", L"sim-qvfr-acc.dll", mod_api::first_party_mod(L"acc"),
                                                  protectedLaunch);
#else
        static GameAdapter& acc = through_mod(game, &::acc::mod_entry);
#endif
        return acc;
    }
    // X-Plane: QVFR through the early load (docs/recon-xplane.md), through the game-mod ABI (xplane/mod_entry.cpp): built
    // in, or with SIM_QVFR_XPLANE_AS_MOD its own DLL, mods\xplane\sim-qvfr-xplane.dll.
    if (game == &::xplane::kGame) {
#ifdef SIM_QVFR_XPLANE_AS_MOD
        static GameAdapter& xp = through_mod_dll(game, L"xplane", L"sim-qvfr-xplane.dll", mod_api::first_party_mod(L"xplane"),
                                                 protectedLaunch);
#else
        static GameAdapter& xp = through_mod(game, &::xplane::mod_entry);
#endif
        return xp;
    }
    // LMU: QVFR at the D3D11 level by NVIDIA's multi-view rendering or instancing, through the game-mod ABI
    // (lmu/mod_entry.cpp): built in, or with SIM_QVFR_LMU_AS_MOD its own DLL, mods\lmu\sim-qvfr-lmu.dll.
    if (game == &::lmu::kGame) {
#ifdef SIM_QVFR_LMU_AS_MOD
        static GameAdapter& lmu = through_mod_dll(game, L"lmu", L"sim-qvfr-lmu.dll", mod_api::first_party_mod(L"lmu"),
                                                  protectedLaunch);
#else
        static GameAdapter& lmu = through_mod(game, &::lmu::mod_entry);
#endif
        return lmu;
    }
    // SCS Software's: QVFR at the D3D11 level, through the game-mod ABI (mod_api.h), one mod for both games
    // (scssoftware/mod_entry.cpp): built in, or with SIM_QVFR_SCS_AS_MOD its own DLL, mods\scs\sim-qvfr-scs.dll.
#ifdef SIM_QVFR_SCS_AS_MOD
    if (game == &::ats::kGame) {
        static GameAdapter& ats = through_mod_dll(game, L"scs", L"sim-qvfr-scs.dll", mod_api::first_party_mod(L"scs"), protectedLaunch);
        return ats;
    }
    if (game == &::ets2::kGame) {
        static GameAdapter& ets2 = through_mod_dll(game, L"scs", L"sim-qvfr-scs.dll", mod_api::first_party_mod(L"scs"), protectedLaunch);
        return ets2;
    }
#else
    if (game == &::ats::kGame) {
        static GameAdapter& ats = through_mod(game, &::scs::mod_entry);
        return ats;
    }
    if (game == &::ets2::kGame) {
        static GameAdapter& ets2 = through_mod(game, &::scs::mod_entry);
        return ets2;
    }
#endif
    // rFactor 2 (experimental): QVFR at the D3D11 level, both views in each eye's pass, composed at its resolve, through
    // the game-mod ABI (rf2/mod_entry.cpp): built in, or with SIM_QVFR_RF2_AS_MOD its own DLL, mods\rf2\sim-qvfr-rf2.dll.
    if (game == &::rf2::kGame) {
#ifdef SIM_QVFR_RF2_AS_MOD
        static GameAdapter& rf2 = through_mod_dll(game, L"rf2", L"sim-qvfr-rf2.dll", mod_api::first_party_mod(L"rf2"),
                                                  protectedLaunch);
#else
        static GameAdapter& rf2 = through_mod(game, &::rf2::mod_entry);
#endif
        return rf2;
    }
    return none;
}

void early_load() {
    const GameInfo* game = current_game();
    if (!game || !game->earlyLoad)
        return;
    wchar_t ini[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"SIM_QVFR_INI", ini, MAX_PATH))
        return;
    adapter_for(game).early_start(ini);
}

}  // namespace simqvfr::games
