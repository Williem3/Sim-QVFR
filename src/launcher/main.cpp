// sim-qvfr-launcher: starts the chosen game (src/games) in VR with the Sim-QVFR layer for this launch
// only, nearest the game and above every implicit layer it can move (launch_plan.h). Settings come
// from sim-qvfr.ini next to the launcher; [launcher] holds the launcher's own:
//   game=       the game to launch: ace (default) or acc (games/<id>/game.h)
//   game_dir_<id>= that game's folder in Steam's libraries (default: found through Steam; ACE also reads the older
//               game_dir)
//   off_layers= comma-separated OpenXR layer names to turn off for ACE (e.g. XR_APILAYER_MBUCCHIA_toolkit)
//   on_layers=  layers switched off in Windows to load for ACE all the same
//   layer_order= the layers' order below the Sim-QVFR layer (the OpenXR layers pane; layer_order.h)
//   elevated_registration= 0: running as administrator, don't register the launch's layers in HKLM (explicit_layers.h)
// Usage: sim-qvfr-launcher               the settings window (window.cpp)
//        sim-qvfr-launcher --launch      launch now, report on the console it was started from
//        sim-qvfr-launcher --dry-run     write the run folder and the plan, start nothing
//        sim-qvfr-launcher -lmu          launch that game now with its own settings (-<id>: ace, acc, xplane, lmu, ats,
//                                        ets2), for this run only (not saved); --dry-run -lmu plans it, starts nothing
//        sim-qvfr-launcher --apply-system-layers <request> <sha256>   (elevated, from the window) writes
//                                            HKLM's part of Windows' layer list (layer_order.h), if the
//                                            request file still has that hash
//        sim-qvfr-launcher --hang-dump <pid> <log>   (from the layer's hang watch) stands by while the game
//                                            runs; if it hangs, logs its modules and writes its minidump
//                                            (probe/hang_dump.h)
//        sim-qvfr-launcher --unregister-after <handle> <ledger>   (from an elevated launch) waits for the game,
//                                            then takes out the layers registered for it (explicit_layers.h)
//        sim-qvfr-launcher --register-implicit | --unregister-implicit | --implicit-status   the layer's implicit
//                                            registration for this user, for a game another program starts (Assetto
//                                            Corsa from Content Manager; implicit_layer.h), and its status;
//                                            as administrator --register-implicit-machine | --unregister-implicit-machine
//                                            | --move-implicit-machine the same machine-wide (HKLM)
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include "../engine/nvapi_gpus.h"
#include "../games/ace/vr_settings.h"
#include "../games/game.h"
#include "../engine/dxc_files.h"
#include "../ini.h"
#include "../lang.h"
#include "../mod_api/mod_trust.h"
#include "../log_prefix.h"
#include "../profile/profiles.h"
#include "../probe/hang_dump.h"
#include "../quad/qvfr_settings.h"
#include "explicit_layers.h"
#include "game_settings_snapshot.h"
#include "implicit_layer.h"
#include "scs_game_config.h"
#include "launch_plan.h"
#include "launcher.h"
#include "launcher_version.h"
#include "leftovers.h"
#include "log_retention.h"
#include "mod_catalog.h"
#include "../version_compare.h"
#include "preflight.h"
#include "report.h"
#include "safe_mode.h"
#include "settings.h"
#include "settings_upgrade.h"
#include "signature_check.h"

using namespace simqvfr::launcher;
namespace fs = std::filesystem;
namespace games = simqvfr::games;

namespace {

std::wstring report;           // everything said, also saved as launch.txt in the run folder
HANDLE cliOut = nullptr;       // command-line use: the console or pipe it was started from

void say(const std::wstring& line) {
    report += line + L"\n";
    if (!cliOut)
        return;
    const std::wstring text = line + L"\r\n";
    DWORD written = 0;
    if (GetFileType(cliOut) == FILE_TYPE_CHAR) {
        WriteConsoleW(cliOut, text.c_str(), static_cast<DWORD>(text.size()), &written, nullptr);
    } else {
        const std::string utf8 = narrow(text);
        WriteFile(cliOut, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
}

std::wstring exe_folder() { return fs::path(module_path()).parent_path().wstring(); }

std::wstring ini_string(const std::wstring& ini, const wchar_t* section, const wchar_t* key) {
    return simqvfr::ini_get(ini.c_str(), section, key);
}

std::vector<Registration> implicit_registrations() {
    std::vector<Registration> out;
    for (const HKEY hive : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(hive, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ | KEY_WOW64_64KEY,
                          &key) != ERROR_SUCCESS)
            continue;
        for (DWORD i = 0;; ++i) {
            wchar_t name[2048];
            DWORD nameLength = static_cast<DWORD>(std::size(name)), type = 0, value = 1, size = sizeof(value);
            const LSTATUS s = RegEnumValueW(key, i, name, &nameLength, nullptr, &type, reinterpret_cast<BYTE*>(&value), &size);
            if (s == ERROR_NO_MORE_ITEMS)
                break;
            if (s == ERROR_SUCCESS || s == ERROR_MORE_DATA)
                out.push_back({name, s == ERROR_SUCCESS && type == REG_DWORD && value == 0});
        }
        RegCloseKey(key);
    }
    return out;
}

// The id of a running `exe`, 0 if none.
DWORD process_id(const wchar_t* exe) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return 0;
    PROCESSENTRY32W entry{sizeof(entry)};
    DWORD pid = 0;
    for (BOOL more = Process32FirstW(snapshot, &entry); more && !pid; more = Process32NextW(snapshot, &entry))
        if (_wcsicmp(entry.szExeFile, exe) == 0)
            pid = entry.th32ProcessID;
    CloseHandle(snapshot);
    return pid;
}

bool process_running(const wchar_t* exe) { return process_id(exe) != 0; }  // pid 0 is only the idle process

// The game the anti-cheat's bootstrapper (`bootstrapper`, started) goes on to start: waited for up to `seconds`, while
// the bootstrapper shows its splash. The game wasn't running before the launch (run checks), so the first one is it.
// Its handle may be refused (the anti-cheat guards it); then only its id.
PROCESS_INFORMATION started_by_bootstrapper(HANDLE bootstrapper, const wchar_t* exe, int seconds) {
    PROCESS_INFORMATION game{};
    for (int i = 0; i < seconds * 4; ++i) {
        if ((game.dwProcessId = process_id(exe)) != 0)
            break;
        DWORD code = STILL_ACTIVE;
        if (GetExitCodeProcess(bootstrapper, &code) && code != STILL_ACTIVE && code != 0)
            return {};  // the bootstrapper failed (EAC not installed, a launch it refused)
        Sleep(250);
    }
    if (game.dwProcessId)
        game.hProcess = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, game.dwProcessId);
    return game;
}

// A REG_SZ value, empty if missing: RegGetValueW terminates it, at the size a first query gives (a value can be
// longer than MAX_PATH, or stored without its terminator).
std::wstring registry_text(HKEY root, const wchar_t* subkey, const wchar_t* name) {
    for (int attempt = 0; attempt < 3; ++attempt) {  // again if it grew between the two queries
        DWORD bytes = 0;
        if (RegGetValueW(root, subkey, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS || bytes == 0)
            return {};
        std::wstring text(bytes / sizeof(wchar_t) + 1, L'\0');
        bytes = static_cast<DWORD>(text.size() * sizeof(wchar_t));
        const LSTATUS s = RegGetValueW(root, subkey, name, RRF_RT_REG_SZ, nullptr, text.data(), &bytes);
        if (s == ERROR_MORE_DATA)
            continue;
        if (s != ERROR_SUCCESS)
            return {};
        text.resize(wcsnlen(text.c_str(), text.size()));
        return text;
    }
    return {};
}

// `game`'s folder in Steam's libraries; empty if Steam doesn't have it.
std::wstring find_game_folder(const games::GameInfo& game) {
    const std::wstring steam = registry_text(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    if (steam.empty())
        return {};
    std::string vdf;
    const bool haveVdf = read_file((fs::path(steam) / L"steamapps" / L"libraryfolders.vdf").wstring(), vdf);
    // Steam records where it installed each game. Checking only those libraries keeps the launcher off unavailable
    // drives (an empty card reader can make an existence check block for seconds); a game Steam doesn't list is looked
    // for in Steam's own library only, and game_dir_<id> in sim-qvfr.ini still names any other folder.
    const std::vector<std::wstring> libraries =
        game_search_libraries(steam, haveVdf ? &vdf : nullptr, game.steamAppId ? game.steamAppId : L"");
    for (const std::wstring& library : libraries) {
        const fs::path folder = fs::path(library) / L"steamapps" / L"common" / game.steamFolder;
        std::error_code ec;
        if (fs::exists(folder / game.exeFolder / game.exeName, ec))
            return folder.wstring();
    }
    return {};
}

// A game's folder: [launcher] game_dir_<id> (ACE: also game_dir), else its folder in Steam's libraries.
std::wstring game_folder(const std::wstring& ini, const games::GameInfo& game = games::launcher_game()) {
    std::wstring set = ini_string(ini, L"launcher", (L"game_dir_" + games::wide_id(game)).c_str());
    if (set.empty() && game.id == std::string_view("ace"))
        set = ini_string(ini, L"launcher", L"game_dir");
    return set.empty() ? find_game_folder(game) : set;
}

// A game's exe under `folder` (the chosen game's by default).
fs::path game_exe(const std::wstring& folder, const games::GameInfo& game = games::launcher_game()) {
    return fs::path(folder) / game.exeFolder / game.exeName;
}

// A mod's game through OpenVR (its mod.json "openvr" block, games::ModGame::openvrDll; openvr_dll.h): its
// openvr_api.dll (empty while the game's folder isn't known), the mod's own file that goes there (`expected`; empty:
// OpenComposite, which the player downloads and puts there: Sim-QVFR ships and copies none), and what the launch
// check's Fix copies in: the mod's file, when its folder has it. `accept`: files the mod accepts there instead.
struct OpenVrPlan {
    bool on = false;
    std::wstring path, expected, source;
    std::vector<std::string> accept;
};
OpenVrPlan openvr_plan(const std::wstring& ini, const games::GameInfo& game) {
    OpenVrPlan p;
    const games::ModGame* m = games::mod_game(&game);
    if (!m || m->openvrDll.empty())
        return p;
    p.on = true;
    if (const std::wstring folder = game_folder(ini, game); !folder.empty())
        p.path = (fs::path(folder) / m->openvrDll).wstring();
    p.expected = m->openvrProvide;
    p.accept = m->openvrAccept;
    std::error_code ec;
    if (!p.expected.empty() && fs::is_regular_file(p.expected, ec))
        p.source = p.expected;
    return p;
}

std::vector<std::wstring> current_environment() {
    std::vector<std::wstring> out;
    wchar_t* block = GetEnvironmentStringsW();
    for (const wchar_t* p = block; p && *p; p += wcslen(p) + 1)
        out.emplace_back(p);
    FreeEnvironmentStringsW(block);
    return out;
}

std::vector<std::wstring> variable_names(const std::vector<std::wstring>& environment) {
    std::vector<std::wstring> names;
    for (const std::wstring& e : environment)
        if (const size_t eq = e.find(L'=', 1); eq != std::wstring::npos)
            names.push_back(e.substr(0, eq));
    return names;
}

// The launch's layer options from the ini: the launcher's profile and what the method locks.
Options ini_layer_options(const std::wstring& ini, const std::vector<std::wstring>& environment) {
    const games::GameInfo& game = games::launcher_game();
    // Through the game's anti-cheat (Run with anti-cheat, [launcher] anticheat_<id>): Cheeky's layer off (games/game.h antiCheatStart).
    const bool antiCheat = game.antiCheatStart && games::anticheat_chosen(ini.c_str(), game);
    return launch_options(read_launcher_layers(ini), variable_names(environment), antiCheat);
}

std::wstring stamp_now() {
    SYSTEMTIME now;
    GetLocalTime(&now);
    return simqvfr::file_stamp(now);
}

// An elevated launch's registrations (explicit_layers.h): one ledger per launch in logs\openxr-registrations, and
// every value added or taken out, with its time, in logs\openxr-registrations.log.
fs::path registrations_folder() { return fs::path(exe_folder()) / L"logs" / L"openxr-registrations"; }

void log_registrations(const std::vector<std::wstring>& notes) {
    if (notes.empty())
        return;
    const fs::path path = fs::path(exe_folder()) / L"logs" / L"openxr-registrations.log";
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    std::string text;
    for (const std::wstring& note : notes)
        text += narrow(stamp_now() + L"  " + note) + "\r\n";
    DWORD written = 0;
    WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
}

// Starts a copy of this launcher that waits for `game` to exit, then takes out what `ledger` lists
// (--unregister-after): the launcher's window may close first, and --launch returns at once.
bool start_unregister_helper(HANDLE game, const std::wstring& ledger) {
    HANDLE inherited = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), game, GetCurrentProcess(), &inherited, SYNCHRONIZE, TRUE, 0))
        return false;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> attributes(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    bool ok = false;
    if (InitializeProcThreadAttributeList(list, 1, 0, &size)) {
        // The game's handle is the only one it inherits.
        if (UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &inherited, sizeof(inherited), nullptr, nullptr)) {
            const std::wstring exe = module_path();
            std::wstring command = L"\"" + exe + L"\" --unregister-after " +
                                   std::to_wstring(reinterpret_cast<uintptr_t>(inherited)) + L" \"" + ledger + L"\"";
            STARTUPINFOEXW startup{};
            startup.StartupInfo.cb = sizeof(startup);
            startup.lpAttributeList = list;
            PROCESS_INFORMATION pi{};
            ok = !exe.empty() && CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
                                nullptr, nullptr, &startup.StartupInfo, &pi) != FALSE;
            if (ok) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }
        DeleteProcThreadAttributeList(list);
    }
    CloseHandle(inherited);
    return ok;
}

// --unregister-after <handle> <ledger>: waits for the game (its handle inherited), then takes out its registrations.
// Only a ledger in this launcher's own logs\openxr-registrations; a failed wait leaves them for the next start's sweep.
int unregister_after(const wchar_t* handle, const std::wstring& ledger) {
    const HANDLE game = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(handle, nullptr, 10)));
    const fs::path folder = fs::path(ledger).parent_path().lexically_normal();
    if (_wcsicmp(folder.c_str(), registrations_folder().lexically_normal().c_str()) != 0)
        return 2;
    const DWORD waited = WaitForSingleObject(game, INFINITE);
    CloseHandle(game);
    if (waited != WAIT_OBJECT_0)
        return 3;
    std::vector<std::wstring> notes;
    const bool ok = unregister_layers(HKEY_LOCAL_MACHINE, kExplicitLayersKey, ledger, notes);
    log_registrations(notes);
    return ok ? 0 : 1;
}

// Writes one hive of `want`, backed up into logs first.
bool write_hive(bool machine, const std::vector<SystemLayer>& want, std::wstring& error) {
    const fs::path logs = fs::path(exe_folder()) / L"logs";
    std::error_code ec;
    fs::create_directories(logs, ec);
    const std::wstring backup =
        (logs / (L"openxr-layers-" + std::wstring(machine ? L"machine-" : L"user-") + stamp_now() + L".reg")).wstring();
    return write_system_hive(machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER, kImplicitLayersKey, machine, want, backup,
                             error);
}

// --apply-system-layers <request> <sha256>: the elevated copy writes HKLM's part of the request (the window writes
// HKCU's once this succeeded). The request file is in the user-writable logs folder: it is read once, and acted on
// only if those bytes have the hash the window put on this command line (the UAC prompt the user approved).
int apply_request(const std::wstring& path, const std::wstring& hash) {
    std::string text;
    std::vector<SystemLayer> want;
    if (hash.size() != 64 || !read_file(path, text) || system_request_hash(text) != narrow(hash) ||
        !parse_system_request(text, want))
        return 2;
    std::wstring error;
    if (write_hive(true, want, error))
        return 0;
    // CREATE_NEW: as administrator, never write through a file (or link) someone else put at that name.
    const HANDLE file = CreateFileW((path + L".error").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        const std::string why = narrow(error);
        DWORD written = 0;
        WriteFile(file, why.data(), static_cast<DWORD>(why.size()), &written, nullptr);
        CloseHandle(file);
    }
    return 1;
}

// The game's stdout and stderr, into one file: the only handles it inherits (a handle list), so nothing else of
// the launcher's leaks into the game. Without the file the game starts as before, with no standard handles.
struct LoaderOutput {
    STARTUPINFOEXW startup{};
    HANDLE file = INVALID_HANDLE_VALUE;
    std::vector<char> attributes;

    explicit LoaderOutput(const std::wstring& path) {
        startup.StartupInfo.cb = sizeof(startup);
        // [launcher] capture_game_output=0: start as before, with no inherited standard handles. This keeps a game's own
        // verbose stdout/stderr (RF2's Jetty DEBUG output, for example) out of the run folder.
        if (path.empty())
            return;
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return;
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attributes.resize(size);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
        if (!InitializeProcThreadAttributeList(list, 1, 0, &size) ||
            !UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &file, sizeof(file), nullptr, nullptr)) {
            CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
            attributes.clear();
            return;
        }
        startup.lpAttributeList = list;
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = nullptr;
        startup.StartupInfo.hStdOutput = file;
        startup.StartupInfo.hStdError = file;
    }
    BOOL inherits() const { return file != INVALID_HANDLE_VALUE; }
    ~LoaderOutput() {
        if (startup.lpAttributeList)
            DeleteProcThreadAttributeList(startup.lpAttributeList);
        if (file != INVALID_HANDLE_VALUE)
            CloseHandle(file);
    }
    LoaderOutput(const LoaderOutput&) = delete;
    LoaderOutput& operator=(const LoaderOutput&) = delete;
};

// -<game id> on the command line (wWinMain): the game this launch starts with its own settings; empty otherwise.
std::wstring cliGameId;

int fail(const std::wstring& why) {
    say(L"ERROR: " + why);
    return 1;
}

// `value` put in front of the semicolon list `name` already holds in `environment` (or alone): the player's own
// Vulkan layers and layer folders stay.
std::wstring list_first(const std::vector<std::wstring>& environment, const std::wstring& name, const std::wstring& value) {
    for (const std::wstring& entry : environment)
        if (entry.size() > name.size() && entry[name.size()] == L'=' && _wcsnicmp(entry.c_str(), name.c_str(), name.size()) == 0)
            return entry.size() > name.size() + 1 ? value + L";" + entry.substr(name.size() + 1) : value;
    return value;
}

// Why Windows didn't start the game (CreateProcessW's error), with what to do for the two a player can fix: the game's exe
// set to run as administrator (740: CreateProcessW can't elevate) and an antivirus refusing it (5). The number stays in
// the text, for the report.
std::wstring start_error_text(DWORD error, const wchar_t* game, const std::wstring& exeName) {
    const std::wstring code = std::to_wstring(error);
    if (error == ERROR_ELEVATION_REQUIRED)
        return simqvfr::lang::trf(L"Windows says {game} must run as administrator (error {code}), and the launcher can't start it "
                         L"that way. Untick \"Run this program as an administrator\" on the Compatibility tab of {exe}'s "
                         L"Properties, or start the launcher as administrator.",
                         {{L"game", game}, {L"exe", exeName}, {L"code", code}});
    if (error == ERROR_ACCESS_DENIED)
        return simqvfr::lang::trf(L"Windows refused to start {game} (error {code}, access denied). An antivirus may be blocking "
                         L"it: allow {exe} and the Sim-QVFR folder in it, then launch again.",
                         {{L"game", game}, {L"exe", exeName}, {L"code", code}});
    return simqvfr::lang::trf(L"starting {game} failed (error {code})", {{L"game", game}, {L"code", code}});
}

// ACE 0.10's Single pass stereo (Saved Games\ACE\vr.videosettings, games/ace/vr_settings.h), which Sim-QVFR's own
// route needs: turned on before a QVFR launch when it is off, the file as it was kept beside it once
// (vr.videosettings.sqvfr-backup). A line for the launch's report either way it changes something; none when it is on
// already, the file isn't there yet (ACE not started in VR) or isn't one this version reads.
// `nativeQuadViews`: a future mode that runs ACE's own quad views keeps them (and its settings) as they are: nothing done.
void ace_turn_on_single_pass_stereo(bool dryRun, std::vector<std::wstring>& lines, bool nativeQuadViews = false) {
    if (nativeQuadViews)
        return;
    PWSTR saved = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_SavedGames, 0, nullptr, &saved)) || !saved) {
        CoTaskMemFree(saved);
        return;
    }
    const fs::path path = fs::path(saved) / L"ACE" / L"vr.videosettings";
    CoTaskMemFree(saved);
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size == 0 || size > (1u << 20))
        return;
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
            return;
        bytes.resize(fread(bytes.data(), 1, bytes.size(), f));
        fclose(f);
    }
    const simqvfr::ace_vr::VrSettings vr = simqvfr::ace_vr::parse(bytes.data(), bytes.size());
    if (!vr.parsed || (vr.singlePassStereo == 1 && vr.quadViews != 1))
        return;  // (set already for Sim-QVFR's route)
    // What changes, for the report: "Single pass stereo on", "Quad views off" or both.
    std::wstring what;
    if (vr.singlePassStereo != 1)
        what = L"Single pass stereo on";
    if (vr.quadViews == 1)
        what += std::wstring(what.empty() ? L"" : L" and ") + L"Quad views off";
    std::vector<uint8_t> on;
    if (!simqvfr::ace_vr::with_single_pass_stereo(bytes.data(), bytes.size(), on)) {
        lines.push_back(L"ace: ACE's VR video settings need " + what + L", and the file isn't one this version can change: "
                        L"set them in the game");
        return;
    }
    if (dryRun) {
        lines.push_back(L"ace: ACE's VR video settings need " + what + L" (a real launch would set them)");
        return;
    }
    const fs::path backup = fs::path(path).concat(L".sqvfr-backup"), temp = fs::path(path).concat(L".sqvfr-new");
    // The file as it was first: no backup, no change (the report would name a backup that isn't there).
    if (!fs::exists(backup, ec)) {
        if (ec || !fs::copy_file(path, backup, ec) || ec) {
            lines.push_back(L"ace: ACE's VR video settings need " + what + L"; the file as it was couldn't be kept (" +
                            backup.wstring() + L"), so it was left alone: set them in the game");
            return;
        }
    }
    bool written = false;
    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, temp.c_str(), L"wb") == 0 && f) {
            written = fwrite(on.data(), 1, on.size(), f) == on.size();
            written &= fclose(f) == 0;
        }
    }
    // (checked as the layer will read it, then put in place in one step)
    const simqvfr::ace_vr::VrSettings check = simqvfr::ace_vr::parse(on.data(), on.size());
    if (written && check.parsed && check.singlePassStereo == 1 && check.quadViews != 1 &&
        check.majorVersion == vr.majorVersion &&
        MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        lines.push_back(L"ace: set ACE's " + what + L" in its VR video settings (" + path.wstring() +
                        L"; the file as it was: " + backup.filename().wstring() + L")");
        return;
    }
    DeleteFileW(temp.c_str());
    lines.push_back(L"ace: ACE's VR video settings need " + what + L" and couldn't be changed (" + path.wstring() +
                    L"): set them in the game");
}

// `launched`: the started game, its process handle kept open for the caller (the window follows it).
int run(bool dryRun, LaunchedGame* launched = nullptr) {
    // A game another program starts (Content Manager): the implicit registration loads the layer there, not a launch.
    if (const std::wstring refusal = external_start_refusal(games::launcher_game()); !refusal.empty())
        return fail(refusal);
    const fs::path here = exe_folder();
    const fs::path layerFolder = layer_folder();
    std::error_code ec;
    const fs::path library = layerFolder / L"sim-qvfr.dll", manifest = layerFolder / L"XR_APILAYER_SIM_qvfr.json";
    if (!fs::exists(library, ec) || !fs::exists(manifest, ec))
        return fail(L"sim-qvfr.dll and XR_APILAYER_SIM_qvfr.json not found next to the launcher or in its layer folder");
    const fs::path ini = here / L"sim-qvfr.ini";
    if (!fs::exists(ini, ec))
        return fail(L"sim-qvfr.ini not found next to the launcher (" + ini.wstring() + L")");
    // A mod's settings import (mod.json "importIni"; mod_catalog.h import_mod_ini): once, before the first launch of a
    // game the mod covers, the player's values from the standalone mod's own ini into [mod_<id>] (that file only read).
    // Before the launch's settings are made, so this launch has them. A dry run only says it is due.
    std::vector<std::wstring> importLines;
    // Settings from an older Sim-QVFR (settings_upgrade.h): once, before anything reads them, here too (a launch from a
    // shortcut or Steam, -<game id>, never opens the window). The window shows what moved when it next opens.
    if (dryRun) {
        if (settings_version(ini.wstring()) < kSettingsVersion)
            importLines.push_back(L"settings upgrade: due (an ini from before 2.0; a real launch would upgrade it)");
    } else {
        for (const std::wstring& line : upgrade_lines(upgrade_settings(ini.wstring())))
            importLines.push_back(line);
    }
    // Assetto Corsa's DLSS and frame generation off once (settings.h reset_new_switches), here too: a launch from a
    // shortcut never opens the window. Its lines, and those of a reset the window made, said in launch.txt.
    if (dryRun) {
        if (new_switches_due(ini.wstring()))
            importLines.push_back(
                L"settings upgrade: Assetto Corsa's DLSS and frame generation reset due (a real launch "
                L"would turn both off once)");
    } else {
        reset_new_switches(ini.wstring());
        for (const std::wstring& line : take_new_switches_lines()) importLines.push_back(line);
    }
    {
        const games::GameInfo& game = games::launcher_game();
        const std::wstring gameId = games::wide_id(game);
        const fs::path mods = _wcsicmp(layerFolder.filename().c_str(), L"layer") == 0 ? layerFolder.parent_path() / L"mods"
                                                                                      : layerFolder / L"mods";
        std::vector<ModEntry> entries = scan_mods(mods.wstring());
        for (ModEntry& m : scan_mods(simqvfr::mod_api::developer_folder(ini.wstring())))
            entries.push_back(std::move(m));
        const std::wstring folder = game_folder(ini.wstring(), game);
        for (const ModEntry& m : entries) {
            if (!m.error.empty() || !mod_import_due(ini.wstring(), m) ||
                std::none_of(m.games.begin(), m.games.end(), [&](const std::wstring& g) { return _wcsicmp(g.c_str(), gameId.c_str()) == 0; }))
                continue;
            if (dryRun) {
                importLines.push_back(L"import: " + m.id + L": its settings from " + m.importPath + L" (a real launch would import them)");
                continue;
            }
            for (const std::wstring& line : import_mod_ini(ini.wstring(), m, folder))
                importLines.push_back(line);
        }
    }
    // -<game id> (wWinMain): that game's own settings for this launch, the ini left as it is (settings.h
    // launch_game_settings). `settings` is what this launch reads; `ini` stays the launcher's (its own keys written back,
    // and the layer's SIM_QVFR_SETTINGS, where the headset menu files the game's settings).
    struct LaunchSettings {
        fs::path path;
        ~LaunchSettings() {
            if (!path.empty())
                DeleteFileW(path.c_str());
        }
    } launchSettings;
    fs::path settings = ini;
    if (!cliGameId.empty()) {
        launchSettings.path = fs::temp_directory_path(ec) / (L"sim-qvfr-launch-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
        if (ec || !launch_game_settings(ini.wstring(), cliGameId, launchSettings.path.wstring()))
            return fail(L"cannot make the settings of " + cliGameId + L" for this launch (" + launchSettings.path.wstring() + L")");
        settings = launchSettings.path;
    }

    const std::wstring game = game_folder(settings.wstring());
    const games::GameInfo& info = games::launcher_game();
    const fs::path exe = game_exe(game);
    if (game.empty() || !fs::exists(exe, ec))
        return fail(std::wstring(info.name) + L" not found through Steam; set game_dir_" + games::wide_id(info) +
                    L" in [launcher] of sim-qvfr.ini");
    // Run with anti-cheat ([launcher] anticheat_<id>), for a game with an anti-cheat bootstrapper: the game starts protected,
    // through the bootstrapper, and the layer runs in it as usual (games/game.h antiCheatStart). The user's risk.
    const bool viaAntiCheat = info.antiCheatStart && games::anticheat_chosen(settings.c_str(), info);
    const fs::path bootstrapper = viaAntiCheat ? exe.parent_path() / info.antiCheatStart : fs::path();
    if (viaAntiCheat && !fs::exists(bootstrapper, ec))
        return fail(std::wstring(info.antiCheatStart) + L" not found next to " + exe.wstring() +
                    L" (Run with anti-cheat is on): verify the game's files in Steam");
    // A game whose own start is another program beside its exe (GameInfo::launchExe, a mod's mod.json): that program
    // is started, and the exe it starts is followed. Through the anti-cheat, the bootstrapper stays the start.
    // It may sit above the exe's folder (ACC: ..\..\..\acc.exe): normalized, so logs and errors name the real file.
    const fs::path launchProgram =
        info.launchExe && !viaAntiCheat ? (exe.parent_path() / info.launchExe).lexically_normal() : fs::path();
    if (!launchProgram.empty() && !fs::exists(launchProgram, ec))
        return fail(launchProgram.wstring() + L" not found (it starts " + exe.wstring() +
                    L"): verify the game's files in Steam");

    const std::wstring mode = ini_string(settings.wstring(), L"experiment", L"mode");
    // ACE: its Single pass stereo on for a QVFR launch (the route needs it; ACE reads the file when it starts)
    if (std::strcmp(info.id, "ace") == 0 && _wcsicmp(mode.c_str(), L"off") != 0)
        ace_turn_on_single_pass_stereo(dryRun, importLines);
    const std::vector<std::wstring> environment = current_environment();
    const LayerPlan plan = plan_layers(implicit_registrations(), ini_layer_options(settings.wstring(), environment));
    // Nothing of Cheeky's runs in a game its anti-cheat protects: its layer is off (ini_layer_options), so the launch
    // refuses where it can't be kept out (a registration without a disable variable, its loader in the game folder).
    if (viaAntiCheat) {
        if (std::find(plan.above.begin(), plan.above.end(), std::string(kCheekyLayer)) != plan.above.end())
            return fail(L"Cheeky's OpenXR layer is on in Windows and can't be turned off for one launch, and Run with "
                        L"anti-cheat is on: turn Cheeky's layer off in the OpenXR layers pane (Without the launcher)");
        const std::vector<std::wstring> loaders = cheeky_loaders(exe.parent_path().wstring());
        if (!loaders.empty())
            return fail(L"Cheeky's loader " + loaders.front() + L" is in the game folder, and Run with anti-cheat is on: "
                        L"move it out of the game folder");
    }
    // The anti-cheat refuses a layer DLL Windows doesn't trust, and the game starts without Sim-QVFR: the chain is
    // built here first, which also gets Windows to add a missing root certificate (signature_check.h). A dry run says.
    SignatureCheck signature;
    if (viaAntiCheat) {
        signature = check_signature(library.wstring());
        if (!dryRun && signature.state != SignatureState::Trusted)
            return fail(anticheat_signature_error(signature, library.wstring()));
    }

    const std::wstring stamp = stamp_now();
    // Each game's launches log into its own folder, games\<id>\logs (profile/profiles.h game_logs_folder); the
    // launcher's own logs (the OpenXR registrations, the registry backups) stay in <launcher>\logs.
    const fs::path sharedLogs = here / L"logs";
    const fs::path logs = simqvfr::game_logs_folder(ini.wstring(), games::wide_id(info)),
                   runFolder = logs / (std::wstring(L"run-") + stamp);
#ifndef SIM_QVFR_LOCAL_ANALYSIS
    // Copies of the game's program an older Sim-QVFR left in its log folders, and nothing else (leftovers.h); a dry run
    // removes nothing.
    const Leftovers leftovers =
        dryRun ? Leftovers{} : remove_leftovers({sharedLogs.wstring(), (here / L"layer" / L"logs").wstring()});
#else
    const Leftovers leftovers;  // the developer's build keeps them (local analysis tools)
#endif
    // The logs folders keep the newest of each kind (log_retention.h), before this launch adds its own: the game's,
    // and the shared one an older Sim-QVFR logged every game's launches to. A dry run removes nothing.
    PruneResult pruned = dryRun ? PruneResult{} : prune_logs(logs.wstring());
    if (!dryRun) {
        const PruneResult older = prune_logs(sharedLogs.wstring());
        pruned.removed += older.removed;
        pruned.bytes += older.bytes;
    }
    // The Diagnostics pane's Detailed logs ([launcher] debug_logs, launches left): the layer logs at debug level.
    const int debugLogs = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"launcher", L"debug_logs", 0, settings.c_str())), 0,
                                     kDebugLogLaunches);
    const fs::path log = logs / (std::wstring(L"session-") + stamp + L".log"), iniCopy = runFolder / L"sim-qvfr.ini";
    std::wstring error;
    // Quad views offered to a game that renders them itself (GameFeatures::quadViewsOffer: ACE since 0.10), with
    // [experiment] quad_views_offer=1 (off by default: Sim-QVFR's own QVFR runs; the game's quad views are the
    // optional native route): listed in the layer's manifest for this launch (layer/offered_quad.cpp).
    const bool offerQuadViews =
        info.features.quadViewsOffer &&
        GetPrivateProfileIntW(L"experiment", L"quad_views_offer", 0, settings.c_str()) != 0;
    if (!write_run_folder(runFolder.wstring(), manifest.wstring(), library.wstring(), plan, error, offerQuadViews))
        return fail(error);
    if (!CopyFileW(settings.c_str(), iniCopy.c_str(), FALSE))
        return fail(L"cannot copy sim-qvfr.ini into " + runFolder.wstring());
    // The game's own graphics settings as this launch starts (game_settings_snapshot.h), for the report: read only.
    const std::string gameSettings = game_settings_text(info.id, exe.wstring());
    const bool gameSettingsSaved =
        !gameSettings.empty() && write_file((runFolder / kGameSettingsName).wstring(), gameSettings);
    // Multi-view rendering on any GPU: NVIDIA's on an RTX 20 series or newer (engine/nvapi_gpus.h), Sim-QVFR's own
    // (instancing) on others (the layer checks the game's device).
    const bool multiViewGpu = simqvfr::nvapi::two_views_gpu() != nullptr;
    // The Diagnostics pane's "Next launch without QVFR" ([launcher] baseline_next): baseline=1 in this launch's
    // copy only (ACE's own two views, measured); turned off once ACE has started, so the next launch has QVFR.
    const bool baseline = ini_string(settings.wstring(), L"launcher", L"baseline_next") == L"1";
    if (baseline)
        WritePrivateProfileStringW(L"experiment", L"baseline", L"1", iniCopy.c_str());
    auto variables =
        launch_variables(plan, runFolder.wstring(), iniCopy.wstring(), log.wstring(), runtime_info_path(), ini.wstring(),
                         info.openComposite != nullptr);  // OpenComposite's loader mangles a list of layers
    // How the launcher starts it: through the anti-cheat's bootstrapper, or the exe itself, with this process's id
    // (games/game.h kLaunchVariable). The core takes a mod's game as protected unless it sees "direct:" with its own
    // parent's id.
    variables.emplace_back(games::kLaunchVariable,
                           games::launch_mark_value(viaAntiCheat, static_cast<unsigned long>(GetCurrentProcessId())));
    // The OpenXR loader prints why it refuses a runtime or a layer (errors on stderr, XR_LOADER_DEBUG's levels on
    // stdout), before any layer runs: a game it fails starts flat with no layer log at all. The game's stdout and stderr
    // go to the run folder (loader_output) for the report, unless the game writes tens of MB there itself
    // (GameInfo::quietGameOutput: rF2). [launcher] capture_game_output=0 or 1 decides for any game.
    const std::wstring captureSetting = ini_string(ini.wstring(), L"launcher", L"capture_game_output");
    const bool captureGameOutput = captureSetting.empty() ? !info.quietGameOutput : captureSetting != L"0";
    // XR_LOADER_DEBUG writes to stdout. Do not enable it when stdout/stderr capture is disabled; a user's own value is kept.
    if (captureGameOutput &&
        std::none_of(environment.begin(), environment.end(),
                     [](const std::wstring& e) { return _wcsnicmp(e.c_str(), L"XR_LOADER_DEBUG=", 16) == 0; }))
        variables.emplace_back(L"XR_LOADER_DEBUG", L"warn");
    if (debugLogs > 0)
        variables.emplace_back(L"SIM_QVFR_LOG_LEVEL", L"debug");
    // Safe mode (safe_mode.h): the one launch without the community mod the player chose after two crashes in a row.
    // The layer leaves it out (mod_trust.h safe_mode_names: never a first-party mod).
    const SafeMode safeMode = read_safe_mode(ini.wstring(), widen(info.id));
    if (safeMode.next && !safeMode.modId.empty())
        variables.emplace_back(simqvfr::mod_api::kSafeModeEnv, safeMode.modId);
    // An elevated game's OpenXR loader ignores XR_API_LAYER_PATH and reads explicit layers from HKLM alone, so the
    // manifests XR_ENABLE_API_LAYERS names are registered there for this launch (explicit_layers.h), unless
    // [launcher] elevated_registration=0.
    const bool elevated = launcher_elevated();
    const bool registerLayers = elevated && ini_string(settings.wstring(), L"launcher", L"elevated_registration") != L"0";
    std::vector<std::wstring> named;
    for (const auto& [name, value] : variables)
        if (name == L"XR_ENABLE_API_LAYERS")
            for (const std::string& layer : split_layer_names(value))
                named.push_back((runFolder / (widen(layer) + L".json")).wstring());

    say(L"Sim-QVFR launcher " + widen(SIM_QVFR_VERSION) + std::wstring(dryRun ? L" (dry run)" : L""));
    say(L"  game:      " + exe.wstring());
    if (!launchProgram.empty())
        say(L"  start:     " + launchProgram.wstring() + L" (it starts " + std::wstring(info.exeName) + L")");
    say(L"  args:      " + std::wstring(info.launchArgs));
    if (viaAntiCheat)
        say(L"  anti-cheat: ON, started through " + bootstrapper.filename().wstring() +
            L" ([launcher] anticheat=1): Sim-QVFR runs with the anti-cheat, at the user's risk");
    for (const std::wstring& line : importLines)
        say(L"  " + line);
    say(L"  layer:     " + library.wstring());
    if (offerQuadViews)
        say(L"  quad:      XR_VARJO_quad_views offered to the game ([experiment] quad_views_offer=1: the game's own quad views)");
    if (viaAntiCheat)
        say(L"  signature: " + signature_line(signature) +
            (dryRun && signature.state != SignatureState::Trusted ? L" (a real launch would refuse)" : L""));
    const std::wstring parent = parent_process_name();
    say(std::wstring(L"  rights:    ") +
        (!elevated        ? L"normal"
         : registerLayers ? L"ADMINISTRATOR: the game inherits it, so its OpenXR loader reads layers from HKLM alone; "
                            L"this launch's are registered there until the game exits"
                          : L"ADMINISTRATOR: the game inherits it and OpenXR won't find the layers (elevated_registration=0)") +
        L" (started by " + (parent.empty() ? L"unknown" : parent) + L")");
    say(L"  settings:  " + ini.wstring() + L" (mode=" + (mode.empty() ? L"off" : mode) + L"), snapshot in the run folder");
    if (!gameSettings.empty())
        say(L"  game settings: " + game_settings_summary(gameSettings) +
            (gameSettingsSaved ? L" (" + std::wstring(kGameSettingsName) + L" in the run folder)" : L" (NOT saved)"));
    if (baseline)
        say(L"  baseline:  this launch without QVFR, measuring (the Diagnostics pane's Next launch without QVFR)");
    if (info.features.multiView || info.features.layerMultiView)
        say(std::wstring(L"  multi-view: ") +
            (multiViewGpu && ini_string(iniCopy.wstring(), L"experiment", L"multi_view_software") != L"1"
                 ? L"NVIDIA's multi-view rendering"
                 : L"Sim-QVFR's own (instancing)") +
            L" (the game's device decides at launch)");
    say(L"  run:       " + runFolder.wstring());
    say(L"  layer log: " + log.wstring() +
        (debugLogs > 1   ? L" (detailed: this launch and " + std::to_wstring(debugLogs - 1) + L" more)"
         : debugLogs == 1 ? L" (detailed: this launch, the last)"
                          : L""));
    if (leftovers.removed > 0)
        say(L"  logs:      removed " + std::to_wstring(leftovers.removed) + L" cop" + (leftovers.removed == 1 ? L"y" : L"ies") +
            L" of the game's program left by an older Sim-QVFR (" + std::to_wstring((leftovers.bytes + (1 << 20) - 1) >> 20) +
            L" MB)");
    for (const std::wstring& file : leftovers.files)
        say(L"             " + file);
    if (pruned.removed > 0)
        say(L"  logs:      " + std::to_wstring(pruned.removed) + L" old files removed (" + size_text(pruned.bytes) +
            L"), the newest " + std::to_wstring(kKeepSessions) + L" sessions kept");
    std::wstring order = std::wstring(info.shortName) + L" -> " + widen(kLayerName);
    for (const MovedLayer& m : plan.below)
        order += L" -> " + widen(m.name);
    say(L"  OpenXR:    " + order + L" -> runtime" +
        (info.openComposite && !plan.below.empty() ? L" (the layers below Sim-QVFR chained by it: SIM_QVFR_CHAIN)" : L""));
    for (const PlannedLayer& p : plan.layers)
        if (!p.on)
            say(L"  off:       " + widen(p.name) +
                (!p.lock.empty() ? L" (" + widen(p.lock) + L")" : p.systemOn ? L" (off_layers)" : L" (off in Windows)"));
        else if (!p.lock.empty() || !p.systemOn)
            say(L"  on:        " + widen(p.name) + L" (" + (p.lock.empty() ? L"on_layers" : widen(p.lock)) + L")");
    for (const std::string& note : plan.notes)
        say(L"  note:      " + widen(note));
    for (const auto& [name, value] : variables)
        say(L"  set " + name + L"=" + value);

    const bool gameRunning = process_running(info.exeName), steamRunning = process_running(L"steam.exe");
    // The SCS games' own DLSS or AMD FSR runs inside their TAA chain: with QVFR and [dlss] on (either upscaler), the
    // game's anti-aliasing set to TAA in its config.cfg before the start (scs_game_config.h: one line, a backup first; a
    // dry run only says).
    const bool scsTaa = games::dlss_in_game_chain(info.features) && !baseline && !mode.empty() && mode != L"off" &&
                        simqvfr::read_dlss_settings(iniCopy.c_str()).on;
    if (scsTaa && (dryRun || gameRunning))
        say(L"  " + scs_taa_line(scs_set_taa(scs_documents_folder(info.id), false)));
    if (dryRun) {
        if (gameRunning)
            say(L"  (" + std::wstring(info.shortName) + L" is running: a real launch would refuse)");
        if (!steamRunning)
            say(L"  (Steam is not running: a real launch would refuse)");
        if (registerLayers)
            for (const std::wstring& m : named)
                say(L"  (a real launch would register " + m + L" in HKLM\\" + kExplicitLayersKey + L" until the game exits)");
        write_file((runFolder / L"launch.txt").wstring(), narrow(report));
        return 0;
    }
    if (gameRunning)
        return fail(std::wstring(info.name) + L" is already running; close it first");
    if (!steamRunning)
        return fail(L"Steam is not running; start it first (" + std::wstring(info.shortName) + L" needs it)");
    if (scsTaa)
        say(L"  " + scs_taa_line(scs_set_taa(scs_documents_folder(info.id), true)));

    auto launchVariables = variables;
    const bool early = info.earlyLoad && !viaAntiCheat;  // the bootstrapper starts the game: nothing to load into early
    if (early) {
        // The Vulkan loader loads the DLL as a layer at the game's first vkCreateInstance, before it makes any shader
        // module, and the DLL sets the game up then (vk_early_layer.cpp, early_load.cpp). For this launch only: no
        // registry. A Vulkan loader older than 1.3.234 skips VK_ADD_LAYER_PATH, and the layer then loads at OpenXR
        // start as usual (the X-Plane adapter logs which).
        launchVariables.push_back({L"SIM_QVFR_EARLY", L"1"});
        launchVariables.push_back({L"VK_ADD_LAYER_PATH", list_first(environment, L"VK_ADD_LAYER_PATH", (layerFolder / L"vulkan").wstring())});
        launchVariables.push_back(
            {L"VK_INSTANCE_LAYERS", list_first(environment, L"VK_INSTANCE_LAYERS", L"VK_LAYER_SIM_qvfr_early")});
    }
    std::wstring block = environment_block(environment, launchVariables);
    // The game's OpenXR start; through the anti-cheat, the bootstrapper passes the arguments on.
    const fs::path startExe = viaAntiCheat ? bootstrapper : !launchProgram.empty() ? launchProgram : exe;
    std::wstring command = L"\"" + startExe.wstring() + L"\" " + info.launchArgs;
    PROCESS_INFORMATION pi{};
    const std::wstring workingFolder = exe.parent_path().wstring();
    LoaderOutput output(captureGameOutput ? (runFolder / kLoaderOutputName).wstring() : std::wstring{});
    // Registered just before the start; a failed start takes them out again.
    const std::wstring ledger = (registrations_folder() / (L"run-" + stamp + L".txt")).wstring();
    bool registered = false;
    if (registerLayers) {
        std::vector<std::wstring> notes;
        std::wstring registryError;
        registered = register_layers(HKEY_LOCAL_MACHINE, kExplicitLayersKey, true, named, ledger,
                                     (runFolder / L"openxr-explicit-before.reg").wstring(), notes, registryError);
        for (const std::wstring& note : notes)
            say(L"  registry:  " + note);
        if (!registered)
            say(L"  registry:  NOT registered (" + registryError + L"): the game will likely start flat");
        log_registrations(notes);
    }
    const DWORD flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
    if (!CreateProcessW(startExe.c_str(), command.data(), nullptr, nullptr, output.inherits(), flags, block.data(),
                        workingFolder.c_str(), &output.startup.StartupInfo, &pi)) {
        const DWORD startError = GetLastError();
        if (registered) {
            std::vector<std::wstring> notes;
            unregister_layers(HKEY_LOCAL_MACHINE, kExplicitLayersKey, ledger, notes);
            for (const std::wstring& note : notes)
                say(L"  registry:  " + note);
            log_registrations(notes);
        }
        return fail(start_error_text(startError, info.name, exe.filename().wstring()));
    }
    // The registrations go when the game's handle signals. Through the anti-cheat that is the game's, never the
    // bootstrapper's: it exits at once, and they would go before the game's loader reads them.
    bool followGame = true;
    if (viaAntiCheat) {
        // From here on the game itself, not the bootstrapper (which exits once the game runs).
        const PROCESS_INFORMATION protectedGame = started_by_bootstrapper(pi.hProcess, info.exeName, 90);
        if (!protectedGame.dwProcessId) {
            followGame = false;
            say(L"  anti-cheat: " + std::wstring(info.name) + L" did not start within 90 s (the bootstrapper's window says why)");
        } else {
            say(L"  anti-cheat: " + std::wstring(info.exeName) + L" started (pid " + std::to_wstring(protectedGame.dwProcessId) + L")" +
                (protectedGame.hProcess ? L"" : L"; its handle refused, so its exit won't be seen here"));
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            pi = {};
            pi.hProcess = protectedGame.hProcess;
            pi.dwProcessId = protectedGame.dwProcessId;
        }
    }
    if (!launchProgram.empty()) {
        // The program it started is the game: followed from here on, as through the bootstrapper above (the program
        // may exit once the game runs, and the registrations must outlive it).
        const PROCESS_INFORMATION started = started_by_bootstrapper(pi.hProcess, info.exeName, 90);
        if (!started.dwProcessId) {
            followGame = false;
            say(L"  start:     " + std::wstring(info.exeName) + L" did not start within 90 s of " +
                launchProgram.filename().wstring());
        } else {
            say(L"  start:     " + std::wstring(info.exeName) + L" started (pid " + std::to_wstring(started.dwProcessId) + L")" +
                (started.hProcess ? L"" : L"; its handle refused, so its exit won't be seen here"));
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            pi = {};
            pi.hProcess = started.hProcess;
            pi.dwProcessId = started.dwProcessId;
        }
    }
    if (registered && followGame && pi.hProcess) {
        ledger_game_started(ledger, process_stamp(pi.hProcess));
        say(start_unregister_helper(pi.hProcess, ledger)
                ? L"  registry:  taken out when the game exits (a copy of the launcher waits for it)"
                : L"  registry:  the copy that takes them out did not start; the next start as administrator does");
    } else if (registered) {
        // No game handle to wait on: left for the next elevated start's sweep (sweep_ledgers), once this launcher
        // has closed.
        const std::wstring why = !followGame ? (launchProgram.empty() ? std::wstring(L"the game was not seen starting through the anti-cheat")
                                                                      : L"the game was not seen starting from " +
                                                                            launchProgram.filename().wstring())
                                             : L"the game's handle was refused";
        const std::wstring note = L"left registered (" + why + L"): the next start as administrator takes them out (" +
                                  ledger + L")";
        say(L"  registry:  " + note);
        log_registrations({note});
    }
    if (early)
        say(L"  early load: the layer loads with " + std::wstring(info.shortName) + L"'s Vulkan start (VK_LAYER_SIM_qvfr_early)");
    say(L"Started " + std::wstring(info.name) + L" (pid " + std::to_wstring(pi.dwProcessId) + L").");
    if (baseline)  // one launch only
        WritePrivateProfileStringW(L"launcher", L"baseline_next", L"0", ini.c_str());
    if (safeMode.next) {  // one launch only
        SafeMode used = safeMode;
        used.next = false;
        write_safe_mode(ini.wstring(), widen(info.id), used);
        say(L"  safe mode: " + safeMode.modId + L" left out of this launch (two crashes in a row with it)");
    }
    if (debugLogs > 0)
        WritePrivateProfileStringW(L"launcher", L"debug_logs", std::to_wstring(debugLogs - 1).c_str(), ini.c_str());
    if (pi.hThread)
        CloseHandle(pi.hThread);
    if (launched)
        *launched = {pi.hProcess, pi.dwProcessId, runFolder.wstring(), log.wstring()};
    else if (pi.hProcess)
        CloseHandle(pi.hProcess);
    write_file((runFolder / L"launch.txt").wstring(), narrow(report));
    return 0;
}

// run(), and what became of it for the report (report.h kLaunchFailedName): a failed launch leaves what the launcher
// printed, its ERROR line last, in the game's logs folder; a launch that started the game removes it. Before a failure
// there may be no run folder at all (the game not found, Steam not running), so it lives beside them, not in one.
int run_and_record(bool dryRun, LaunchedGame* launched = nullptr) {
    const int result = run(dryRun, launched);
    if (dryRun)
        return result;
    const fs::path logs = simqvfr::game_logs_folder(settings_path(), games::wide_id(games::launcher_game()));
    const fs::path failed = logs / kLaunchFailedName;
    std::error_code ec;
    if (result == 0) {
        fs::remove(failed, ec);
    } else {
        fs::create_directories(logs, ec);
        write_file(failed.wstring(), narrow(report));
    }
    return result;
}

// Command line: report to the console (or pipe) the launcher was started from, if any.
void attach_cli_out() {
    cliOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!cliOut || cliOut == INVALID_HANDLE_VALUE) {
        cliOut = nullptr;
        if (AttachConsole(ATTACH_PARENT_PROCESS))
            cliOut = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (cliOut == INVALID_HANDLE_VALUE)
            cliOut = nullptr;
    }
}

// What changed the registry, kept in the ledger's folder (HKCU.log / HKLM.log), a stamped line a note.
void log_implicit(const ImplicitTarget& target, const std::vector<std::wstring>& notes) {
    if (notes.empty())
        return;
    const fs::path log = fs::path(target.ledger).parent_path() / (target.machine ? L"HKLM.log" : L"HKCU.log");
    std::error_code ec;
    fs::create_directories(log.parent_path(), ec);
    std::string text;
    read_file(log.wstring(), text, 0);
    for (const std::wstring& note : notes)
        text += narrow(stamp_now() + L"  " + note) + "\r\n";
    write_file(log.wstring(), text);
}

// --register-implicit, --unregister-implicit, --implicit-status (implicit_layer.h): what was done, then the status, on
// the console; --register-implicit-machine / --unregister-implicit-machine the same in HKLM, as administrator only
// (exit 3 otherwise: the window starts this copy elevated when the player asks). The status alone writes nothing.
int implicit_command(const std::wstring& verb) {
    attach_cli_out();
    const bool machine = verb.find(L"-machine") != std::wstring::npos;
    const ImplicitTarget target = machine ? implicit_machine_target(exe_folder(), layer_folder())
                                          : implicit_target(exe_folder(), layer_folder());
    std::vector<std::wstring> notes;
    bool ok = true;
    if (machine && !launcher_elevated()) {
        say(L"ERROR: " + verb + L" needs administrator rights (run it from an elevated prompt); nothing was changed");
        return 3;
    }
    if (_wcsicmp(verb.c_str(), L"--register-implicit") == 0 || _wcsicmp(verb.c_str(), L"--register-implicit-machine") == 0) {
        std::wstring error;
        ok = register_implicit(target, notes, error);
        if (!ok)
            notes.push_back(L"ERROR: " + error);
    } else if (_wcsicmp(verb.c_str(), L"--unregister-implicit") == 0 ||
               _wcsicmp(verb.c_str(), L"--unregister-implicit-machine") == 0) {
        ok = unregister_implicit(target, notes);
    } else if (_wcsicmp(verb.c_str(), L"--move-implicit-machine") == 0) {
        // Another Sim-QVFR folder's machine-wide registration moved here, by that folder's own ledger (the card's Use
        // This Folder Instead for programs run as administrator).
        std::wstring error;
        const ImplicitStatus::Other* other = nullptr;
        const ImplicitStatus s = implicit_status(target);
        other = implicit_other_machine_folder(s);
        ok = other && move_implicit(target, other->manifest, notes, error);
        if (!other)
            error = L"no other folder's machine-wide registration was found";
        if (!ok)
            notes.push_back(L"ERROR: " + error);
    }
    for (const std::wstring& note : notes)
        say(note);
    log_implicit(target, notes);
    for (const std::wstring& line : implicit_status_lines(target, implicit_status(target)))
        say(line);
    return ok ? 0 : 1;
}

}  // namespace

namespace simqvfr::launcher {

std::wstring settings_path() { return (fs::path(exe_folder()) / L"sim-qvfr.ini").wstring(); }

std::wstring runtime_info_path() { return (fs::path(exe_folder()) / L"runtime.ini").wstring(); }

std::wstring layer_folder() {
    // The layer: next to the launcher (development build) or in layer\ (release package).
    const fs::path here = exe_folder();
    std::error_code ec;
    return (fs::exists(here / L"sim-qvfr.dll", ec) ? here : here / L"layer").wstring();
}

LayerPlan launcher_layer_plan() {
    return plan_layers(implicit_registrations(), ini_layer_options(settings_path(), current_environment()));
}

std::wstring apply_system_layers(HWND owner, const std::vector<SystemLayer>& want) {
    const std::vector<SystemLayer> current = read_system_layers();
    std::wstring error;
    // HKLM first, through an elevated copy of this launcher (one UAC prompt); HKCU only once that succeeded (or
    // isn't needed), so a declined prompt or a failed HKLM write leaves both hives as they were.
    if (system_needs_admin(current, want)) {
        const fs::path logs = fs::path(exe_folder()) / L"logs";
        std::error_code ec;
        fs::create_directories(logs, ec);
        const std::wstring request = (logs / (L"openxr-layers-request-" + stamp_now() + L".txt")).wstring();
        const std::string text = system_request(want);
        const std::string hash = system_request_hash(text);
        const std::wstring exe = module_path();
        if (hash.empty() || exe.empty())
            return lang::tr(L"the machine-wide layers can't be requested; nothing was written");
        if (!write_file(request, text))
            return lang::trf(L"cannot write {file}; nothing was written", {{L"file", request}});
        // The hash travels on the command line, which nothing but this process sets: the elevated copy refuses a
        // request file changed after it was written here.
        const std::wstring parameters = L"--apply-system-layers \"" + request + L"\" " + widen(hash);
        SHELLEXECUTEINFOW info{sizeof(info)};
        info.fMask = SEE_MASK_NOCLOSEPROCESS;
        info.hwnd = owner;
        info.lpVerb = L"runas";
        info.lpFile = exe.c_str();
        info.lpParameters = parameters.c_str();
        info.nShow = SW_HIDE;
        if (!ShellExecuteExW(&info) || !info.hProcess) {
            const DWORD started = GetLastError();
            DeleteFileW(request.c_str());
            return started == ERROR_CANCELLED
                       ? lang::tr(L"administrator rights were declined; the layers are unchanged")
                       : lang::tr(L"the elevated launcher did not start; the layers are unchanged");
        }
        const DWORD waited = WaitForSingleObject(info.hProcess, 60000);
        DWORD code = 1;
        GetExitCodeProcess(info.hProcess, &code);
        CloseHandle(info.hProcess);
        std::string why;
        read_file(request + L".error", why);
        DeleteFileW(request.c_str());
        DeleteFileW((request + L".error").c_str());
        if (waited != WAIT_OBJECT_0)
            return lang::tr(L"the elevated launcher did not finish within a minute; your own layers are unchanged");
        if (code == 2)
            return lang::tr(L"the elevated launcher refused the request (changed after it was written?); the layers "
                            L"are unchanged");
        if (code != 0)
            return lang::trf(L"{error}; your own layers are unchanged",
                             {{L"error", why.empty() ? std::wstring(lang::tr(L"writing the machine-wide layers failed"))
                                                     : widen(why)}});
    }
    if (!write_hive(false, want, error))
        return system_needs_admin(current, want)
                   ? lang::trf(L"the machine-wide layers were written, but your own failed: {error}",
                               {{L"error", error}})
                   : error;
    return {};
}

namespace {

// HKLM through an elevated copy of this launcher (one UAC prompt, only now that the player asked): it registers, takes
// out or moves its own folder's manifest, from nothing this process hands it but the verb. Empty when done.
std::wstring machine_by_elevated_copy(HWND owner, const wchar_t* verb) {
    const std::wstring exe = module_path();
    const std::wstring parameters = verb;
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.hwnd = owner;
    info.lpVerb = L"runas";
    info.lpFile = exe.c_str();
    info.lpParameters = parameters.c_str();
    info.nShow = SW_HIDE;
    if (exe.empty() || !ShellExecuteExW(&info) || !info.hProcess)
        return GetLastError() == ERROR_CANCELLED ? lang::tr(L"administrator rights were declined; nothing was changed")
                                                 : lang::tr(L"the elevated launcher did not start; nothing was changed");
    const DWORD waited = WaitForSingleObject(info.hProcess, 60000);
    DWORD code = 1;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    if (waited != WAIT_OBJECT_0)
        return lang::tr(L"the elevated launcher did not finish within a minute");
    return code == 0 ? std::wstring()
                     : lang::tr(L"the change for programs run as administrator failed (logs\\openxr-implicit\\HKLM.log "
                                L"says why)");
}

}  // namespace

std::wstring change_implicit(HWND owner, ImplicitChange what) {
    std::vector<std::wstring> notes, machineNotes;
    std::wstring error;
    const ImplicitTarget target = implicit_target(exe_folder(), layer_folder());
    const ImplicitTarget machine = implicit_machine_target(exe_folder(), layer_folder());
    // Running as administrator (started elevated, or UAC off): HKLM is written here, in the same click, no UAC hop.
    const bool elevated = launcher_elevated();
    if (what == ImplicitChange::EnableMachine || what == ImplicitChange::DisableMachine ||
        what == ImplicitChange::MoveMachineHere) {
        if (!elevated)
            return machine_by_elevated_copy(owner, what == ImplicitChange::EnableMachine    ? L"--register-implicit-machine"
                                                   : what == ImplicitChange::DisableMachine ? L"--unregister-implicit-machine"
                                                                                            : L"--move-implicit-machine");
        bool ok = true;
        if (what == ImplicitChange::EnableMachine) {
            ok = register_implicit(machine, machineNotes, error);
        } else if (what == ImplicitChange::DisableMachine) {
            ok = unregister_implicit(machine, machineNotes);
            if (!ok)
                error = lang::tr(L"the change for programs run as administrator failed (logs\\openxr-implicit\\HKLM.log "
                                 L"says why)");
        } else {
            const ImplicitStatus s = implicit_status(machine);
            const ImplicitStatus::Other* other = implicit_other_machine_folder(s);
            ok = other && move_implicit(machine, other->manifest, machineNotes, error);
            if (!other)
                error = lang::tr(L"no other folder's registration was found");
        }
        if (!ok && !error.empty())
            machineNotes.push_back(L"ERROR: " + error);
        log_implicit(machine, machineNotes);
        return ok ? std::wstring() : error;
    }
    bool ok = true;
    bool machineNeedsAdmin = false;
    if (what == ImplicitChange::Enable) {
        // Both hives at once when elevated (enable_implicit); this user's alone otherwise.
        ok = enable_implicit(target, machine, elevated, notes, error);
    } else if (what == ImplicitChange::Disable) {
        // Both: this user's here; the machine-wide one this launcher added here when elevated, else by the elevated copy.
        ok = disable_implicit(target, machine, elevated, notes, machineNeedsAdmin);
        if (!ok)
            error = lang::tr(L"the registration couldn't be taken out (logs\\openxr-implicit\\HKCU.log says why)");
    } else if (what == ImplicitChange::MoveHere) {
        const ImplicitStatus s = implicit_status(target);
        const ImplicitStatus::Other* other = implicit_other_folder(s);
        ok = other && move_implicit(target, other->manifest, notes, error);
        if (!other)
            error = lang::tr(L"no other folder's registration was found");
        if (ok && elevated)  // as Enable: the machine-wide one too, in the same step
            ok = enable_implicit(target, machine, true, notes, error);
    }
    if (!ok && !error.empty())
        notes.push_back(L"ERROR: " + error);
    log_implicit(target, notes);
    if (elevated && !notes.empty())
        log_implicit(machine, notes);  // the same lines in HKLM.log: it may have changed too
    if (ok && machineNeedsAdmin) {
        const std::wstring machineError = machine_by_elevated_copy(owner, L"--unregister-implicit-machine");
        if (!machineError.empty())
            return lang::trf(L"your own registration was taken out, the one for programs run as administrator stays: "
                             L"{error}",
                             {{L"error", machineError}});
    }
    return ok ? std::wstring() : error;
}

std::wstring launcher_game_exe() {
    const std::wstring game = game_folder(settings_path());
    const fs::path exe = game_exe(game);
    std::error_code ec;
    return !game.empty() && fs::exists(exe, ec) ? exe.wstring() : std::wstring();
}

std::wstring fix_openvr_dll() {
    const OpenVrPlan vr = openvr_plan(settings_path(), games::launcher_game());
    if (!vr.on || vr.path.empty())
        return lang::tr(L"the game’s folder isn’t known");
    if (vr.source.empty())
        return lang::tr(L"the mod’s folder doesn’t have its openvr_api.dll");
    if (process_running(games::launcher_game().exeName))
        return lang::tr(L"close the game first: its openvr_api.dll is in use");
    return install_openvr_dll(vr.path, vr.source, vr.expected, vr.accept);
}

std::wstring restore_mod_openvr(const std::wstring& modFolder) {
    const std::wstring ini = settings_path();
    std::wstring notes;
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    for (std::size_t i = 0; i < count; ++i) {
        const games::ModGame* m = games::mod_game(all[i]);
        if (!m || m->openvrDll.empty() ||
            _wcsicmp(fs::path(m->folder).lexically_normal().c_str(), fs::path(modFolder).lexically_normal().c_str()) != 0)
            continue;
        const std::wstring folder = game_folder(ini, *all[i]);
        if (folder.empty())
            continue;
        bool restored = false;
        const std::wstring why = restore_openvr_dll((fs::path(folder) / m->openvrDll).wstring(), m->openvrProvide,
                                                    restored, m->openvrAccept);
        if (!why.empty())
            notes += (notes.empty() ? std::wstring() : std::wstring(L"\n")) + why;
    }
    return notes;
}

bool game_installed(const games::GameInfo& game) {
    const std::wstring folder = game_folder(settings_path(), game);
    std::error_code ec;
    return !folder.empty() && fs::exists(game_exe(folder, game), ec);
}

void choose_launcher_game() {
    if (const games::GameInfo* game = games::game_by_id(narrow(simqvfr::launcher_game_id(settings_path().c_str())).c_str()))
        games::set_launcher_game(*game);
}

// ACE 0.10's Single pass stereo and quad views from Saved Games\ACE\vr.videosettings (as the layer reads them,
// games/ace/stereo_flag.cpp); -1 each when the file isn't there or isn't read.
static void ace_vr_settings(int& singlePassStereo, int& quadViews) {
    singlePassStereo = quadViews = -1;
    PWSTR saved = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_SavedGames, 0, nullptr, &saved)) || !saved) {
        CoTaskMemFree(saved);
        return;
    }
    const fs::path path = fs::path(saved) / L"ACE" / L"vr.videosettings";
    CoTaskMemFree(saved);
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size == 0 || size > (1u << 20))
        return;
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
        return;
    const size_t got = fread(bytes.data(), 1, bytes.size(), f);
    fclose(f);
    const ace_vr::VrSettings vr = ace_vr::parse(bytes.data(), got);
    if (!vr.parsed)
        return;
    singlePassStereo = vr.singlePassStereo == 1 ? 1 : 0;  // (not in the file: the protobuf default, off)
    quadViews = vr.quadViews == 1 ? 1 : 0;
}

PreflightInput launcher_preflight(const std::wstring& exe, BuildState build) {
    const std::wstring ini = settings_path();
    PreflightInput in;
    in.gameExe = exe;
    in.build = build;
    if (const wchar_t* start = games::launcher_game().launchExe; start && !exe.empty()) {
        std::error_code ec;
        in.launchExeFound = fs::is_regular_file(fs::path(exe).parent_path() / start, ec);
    }
    const std::wstring mode = ini_string(ini, L"experiment", L"mode");
    const simqvfr::IniRenderMode iniMode = simqvfr::parse_render_mode(mode.c_str());
    // views4, the research modes, and the removed Two-Loop (the layer runs an ini still set to it as QVFR).
    in.mode = iniMode == simqvfr::IniRenderMode::Off ? LaunchMode::Off : LaunchMode::Qvfr;
    in.steamRunning = process_running(L"steam.exe");
    in.gameRunning = process_running(games::launcher_game().exeName);
    in.gameHasLayer = in.gameRunning && !running_live_ini(runtime_info_path()).empty();
    in.elevated = launcher_elevated();
    in.elevatedRegistration = ini_string(ini, L"launcher", L"elevated_registration") != L"0";
    if (in.elevated)
        in.parent = parent_process_name();
    if (const OpenVrPlan vr = openvr_plan(ini, games::launcher_game()); vr.on && !vr.path.empty()) {
        in.openvr.on = true;
        in.openvr.path = vr.path;
        in.openvr.found = classify_openvr_dll(vr.path, vr.expected, vr.accept);
        in.openvr.source = vr.source;
        in.openvr.modProvides = !vr.expected.empty();
    } else if (const wchar_t* openvr = games::launcher_game().openComposite) {
        const std::wstring folder = game_folder(ini);
        in.openComposite = folder.empty() ? OpenComposite::Unknown : open_composite((fs::path(folder) / openvr).wstring());
    }
    // Cheeky Foveated DLSS's loader left in any game's folder (Sim-QVFR no longer runs Cheeky).
    if (!exe.empty())
        in.cheekyLoaders = cheeky_loaders(fs::path(exe).parent_path().wstring());
    // Sim-QVFR's own DLSS: on for a QVFR launch of a game with it; its DLL where the layer will look.
    const simqvfr::DlssSettings own = simqvfr::read_dlss_settings(ini.c_str());
    // Without an NVIDIA RTX card the layer runs AMD FSR in DLSS's place: no nvngx_dlss.dll to check.
    in.ownDlss = games::launcher_game().features.sideLoadedDlss && own.on && in.mode == LaunchMode::Qvfr &&
                 simqvfr::nvapi::two_views_gpu() != nullptr;
    if (in.ownDlss) {
        in.ownDlssIncluded = own.folder.empty();
        in.ownDlssPath = dlss_dll_path(own.folder, layer_folder());
        in.ownDlssFound = !in.ownDlssPath.empty() && GetFileAttributesW(in.ownDlssPath.c_str()) != INVALID_FILE_ATTRIBUTES;
        if (in.ownDlssFound)
            in.ownDlssVersion = file_version(in.ownDlssPath);
    }
    {  // the game's own mod older than this Sim-QVFR runs (the layer would refuse it; mod_loader.cpp)
        const fs::path layerFolder = layer_folder();
        const fs::path mods = _wcsicmp(layerFolder.filename().c_str(), L"layer") == 0 ? layerFolder.parent_path() / L"mods"
                                                                                      : layerFolder / L"mods";
        const std::wstring gameId = games::wide_id(games::launcher_game());
        for (const ModEntry& m : scan_mods(mods.wstring()))
            if (m.error.empty() && _wcsicmp(m.id.c_str(), gameId.c_str()) == 0 &&
                simqvfr::mod_older_than_floor(m.id, m.version)) {
                in.modTooOldName = m.name.empty() ? m.id : m.name;
                in.modTooOldVersion = m.version;
                in.modFloor = simqvfr::first_party_mod_floor(m.id);
            }
    }
    {  // ACE's four views: the shader compiler's files beside Sim-QVFR (the core loads them from its own folder)
        const Settings settings = load_settings(ini);
        if (std::strcmp(games::launcher_game().id, "ace") == 0 && settings.aceFourViews &&
            in.mode == LaunchMode::Qvfr) {
            // (the core's places in its order; layer_folder() is the folder of sim-qvfr.dll: the core's own)
            const fs::path found = simqvfr::dxc::find_folder(layer_folder());
            in.dxcompilerPath = (found / L"dxcompiler.dll").wstring();
            in.dxilPath = (found / L"dxil.dll").wstring();
            in.dxcompilerState = static_cast<int>(simqvfr::dxc::file_state(in.dxcompilerPath));
            in.dxilState = static_cast<int>(simqvfr::dxc::file_state(in.dxilPath));
        }
    }
    in.layers = launcher_layer_plan();
    in.toolkitTurbo = exe.empty() ? -1 : toolkit_turbo(exe);
    if (std::strcmp(games::launcher_game().id, "ace") == 0)
        ace_vr_settings(in.aceSinglePassStereo, in.aceQuadViews);
    {
        const Settings settings = load_settings(ini);
        in.eyeTracked = settings.eyeTracking;
        in.turbo = settings.turbo;
    }
    const RuntimeInfo runtime = load_runtime_info(runtime_info_path());
    in.eyeTracker = runtime.eyeTracker;
    in.sessionFocus = runtime.sessionFocus;
    return in;
}

int launch_game(bool dryRun, std::wstring& out, LaunchedGame* launched) {
    report.clear();
    const int result = run_and_record(dryRun, launched);
    out = report;
    return result;
}

}  // namespace simqvfr::launcher

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int dumpResult = 0;  // the hang dump helper does nothing else (no settings, no window)
    if (argv && simqvfr::hang_dump_command(argc, argv, dumpResult)) {
        LocalFree(argv);
        return dumpResult;
    }
    if (argv && argc == 4 && _wcsicmp(argv[1], L"--unregister-after") == 0) {  // nothing else either
        const std::wstring handle = argv[2], ledger = argv[3];
        LocalFree(argv);
        return unregister_after(handle.c_str(), ledger);
    }
    if (argv && argc == 2 &&
        (_wcsicmp(argv[1], L"--register-implicit") == 0 || _wcsicmp(argv[1], L"--unregister-implicit") == 0 ||
         _wcsicmp(argv[1], L"--implicit-status") == 0 || _wcsicmp(argv[1], L"--register-implicit-machine") == 0 ||
         _wcsicmp(argv[1], L"--unregister-implicit-machine") == 0 ||
         _wcsicmp(argv[1], L"--move-implicit-machine") == 0)) {  // nothing else either: no settings, no window
        const std::wstring verb = argv[1];
        LocalFree(argv);
        return implicit_command(verb);
    }
    bool dryRun = false, launchNow = false;
    std::wstring gameArg;  // -lmu, -acc: the game for this run (its id, case ignored); not saved to the ini
    std::wstring request, requestHash;
    bool applyRequest = false;
    for (int i = 1; i < argc; ++i) {
        dryRun |= _wcsicmp(argv[i], L"--dry-run") == 0;
        launchNow |= _wcsicmp(argv[i], L"--launch") == 0;
        if (argv[i][0] == L'-' && argv[i][1] != L'-' && argv[i][1] != L'\0')  // -<game id>: the game, and launch it now
            gameArg = argv[i] + 1;
        if (_wcsicmp(argv[i], L"--apply-system-layers") == 0) {
            applyRequest = true;
            if (i + 1 < argc)
                request = argv[++i];
            if (i + 1 < argc)
                requestHash = argv[++i];
        }
    }
    LocalFree(argv);
    if (applyRequest)  // nothing else: a request without its hash is refused
        return apply_request(request, requestHash);
    // As administrator: an earlier elevated launch whose registrations were never taken out (the PC went off while
    // its game ran) is cleared from its ledger, and values of ours no ledger lists any more are taken out.
    if (launcher_elevated()) {
        std::vector<std::wstring> notes;
        sweep_ledgers(HKEY_LOCAL_MACHINE, kExplicitLayersKey, registrations_folder().wstring(), notes);
        // And what 2.0.0 left with no ledger (its run folders in games\<id>\logs weren't recognised as ours).
        recover_unlisted(HKEY_LOCAL_MACHINE, kExplicitLayersKey, registrations_folder().wstring(), notes);
        log_registrations(notes);
    }
    choose_launcher_game();
    bool unknownGame = false;
    if (!gameArg.empty()) {
        if (const games::GameInfo* chosen = games::game_by_id(narrow(gameArg).c_str())) {
            games::set_launcher_game(*chosen);
            cliGameId = games::wide_id(*chosen);  // run(): its settings, not those of the game the ini has
        } else {
            unknownGame = true;
        }
        launchNow = true;  // a game on the command line starts it (as --launch), with no window
    }
    if (!dryRun && !launchNow)
        return run_window(instance, show);
    attach_cli_out();
    if (unknownGame) {
        std::size_t count = 0;
        const games::GameInfo* const* all = games::all_games(count);
        std::wstring ids;
        for (std::size_t i = 0; i < count; ++i)
            ids += (i ? L", -" : L"-") + games::wide_id(*all[i]);
        return fail(L"unknown game: -" + gameArg + L" (one of " + ids + L")");
    }
    return run_and_record(dryRun);
}
