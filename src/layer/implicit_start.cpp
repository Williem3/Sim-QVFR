#include "implicit_start.h"

#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "../log.h"
#include "../log_prefix.h"
#include "../log_prune.h"
#include "../module_path.h"
#include "../profile/profiles.h"

namespace simqvfr::layer::implicit {
namespace fs = std::filesystem;

namespace {

std::atomic<bool> started{false};

// This process's parent: its exe name and id (empty, 0: unknown).
void parent_process(std::wstring& name, DWORD& pid) {
    name.clear();
    pid = 0;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    const DWORD self = GetCurrentProcessId();
    PROCESSENTRY32W e{sizeof(e)};
    for (BOOL ok = Process32FirstW(snap, &e); ok && !pid; ok = Process32NextW(snap, &e))
        if (e.th32ProcessID == self)
            pid = e.th32ParentProcessID;
    e = {sizeof(e)};
    for (BOOL ok = Process32FirstW(snap, &e); ok && pid && name.empty(); ok = Process32NextW(snap, &e))
        if (e.th32ProcessID == pid)
            name = e.szExeFile;
    CloseHandle(snap);
}

// 1 elevated, 0 not, -1 unknown. An elevated game's OpenXR loader doesn't read HKCU's implicit layers, so a start seen
// elevated came through another registration.
int elevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return -1;
    TOKEN_ELEVATION e{};
    DWORD size = 0;
    const BOOL ok = GetTokenInformation(token, TokenElevation, &e, sizeof(e), &size);
    CloseHandle(token);
    return ok ? (e.TokenIsElevated ? 1 : 0) : -1;
}

bool write_text(const std::wstring& path, const std::wstring& text) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(static_cast<size_t>(bytes > 0 ? bytes : 0), '\0');
    if (bytes > 0)
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), utf8.data(), bytes, nullptr, nullptr);
    DWORD written = 0;
    const bool ok = WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr) && written == utf8.size();
    CloseHandle(file);
    return ok;
}

// The ini's section names, or one section's "key=value" lines (GetPrivateProfileSection's double-NUL lists).
std::vector<std::wstring> ini_list(const std::wstring& ini, const wchar_t* section) {
    std::vector<wchar_t> buffer(32 * 1024);
    for (;;) {
        const DWORD size = static_cast<DWORD>(buffer.size());
        const DWORD n = section ? GetPrivateProfileSectionW(section, buffer.data(), size, ini.c_str())
                                : GetPrivateProfileSectionNamesW(buffer.data(), size, ini.c_str());
        if (n + 2 < size || buffer.size() >= 1024 * 1024)
            break;
        buffer.resize(buffer.size() * 4);
    }
    std::vector<std::wstring> out;
    for (const wchar_t* p = buffer.data(); *p; p += wcslen(p) + 1)
        out.emplace_back(p);
    return out;
}

// The whole start, any failure before the variables are set leaving nothing set.
bool start(const games::GameInfo& game) {
    const std::wstring layerDir = module_folder(reinterpret_cast<const void*>(&run));
    if (layerDir.empty())
        return false;
    SYSTEMTIME now;
    GetLocalTime(&now);
    const std::wstring stamp = file_stamp(now);
    const std::wstring id = games::wide_id(game);
    const Paths p = paths_for(layerDir, id, stamp);
    std::error_code ec;
    // Only a folder the launcher has set up (its ini there): a stray copy of the DLL makes nothing.
    if (!fs::is_regular_file(p.settings, ec))
        return false;
    // The game's logs folder kept as a launch from the launcher keeps it, before this start adds its own (so never this
    // run's): no launch of the launcher's ever prunes it for a game another program starts.
    const PruneResult pruned = prune_logs(fs::path(p.runFolder).parent_path().wstring());
    fs::create_directories(p.runFolder, ec);
    if (ec)
        return false;
    if (!copy_settings(p.settings, id, p.ini)) {
        fs::remove_all(p.runFolder, ec);
        return false;
    }
    std::wstring parent;
    DWORD parentPid = 0;
    parent_process(parent, parentPid);
    const int admin = elevated();
    // The Diagnostics pane's Detailed logs ([launcher] debug_logs, launches left), as a launch reads it. The launcher
    // counts those launches down; an implicit start leaves the launcher's ini alone, so it stays on until switched off.
    const bool debug = GetPrivateProfileIntW(L"launcher", L"debug_logs", 0, p.settings.c_str()) > 0;
    const std::wstring text = L"Sim-QVFR implicit start (" + std::wstring(game.name) + L")\r\n" +
                              L"  started by: " + (parent.empty() ? L"unknown" : parent) + L" (pid " +
                              std::to_wstring(parentPid) + L")\r\n" + L"  game:       " + game.exeName + L" (pid " +
                              std::to_wstring(GetCurrentProcessId()) + L")\r\n" + L"  rights:     " +
                              (admin == 1 ? L"ADMINISTRATOR" : admin == 0 ? L"normal" : L"unknown") + L"\r\n" +
                              L"  stamp:      " + stamp + L"\r\n" + L"  layer:      " + layerDir + L"\r\n" +
                              L"  settings:   " + p.settings + L", copied into the run folder\r\n" +
                              L"  layer log:  " + p.log + (debug ? L" (detailed: [launcher] debug_logs)" : L"") + L"\r\n";
    write_text(p.launchText, text);  // (the report's, not needed to run)
    const std::pair<const wchar_t*, std::wstring> variables[] = {
        {L"SIM_QVFR_INI", p.ini}, {L"SIM_QVFR_LOG", p.log}, {L"SIM_QVFR_RUNTIME_INFO", p.runtimeInfo},
        {L"SIM_QVFR_SETTINGS", p.settings}, {L"SIM_QVFR_LOG_LEVEL", debug ? L"debug" : L""}};
    for (const auto& [name, value] : variables)
        if (!value.empty() && !SetEnvironmentVariableW(name, value.c_str())) {
            for (const auto& [set, unused] : variables)
                SetEnvironmentVariableW(set, nullptr);
            return false;
        }
    games::mark_implicit_start();
    try {  // (set up already: a failed line changes nothing)
        logf("implicit start: %ls started by %ls (pid %lu), %s; run folder %ls", game.name,
             parent.empty() ? L"an unknown process" : parent.c_str(), parentPid,
             admin == 1 ? "as administrator" : admin == 0 ? "normal rights" : "rights unknown", p.runFolder.c_str());
        logf("implicit start: logs folder kept to the newest %d sessions (as the launcher's launches keep it): %d "
             "removed, %.1f MB%s%s",
             kKeepSessions, pruned.removed, pruned.bytes / (1024.0 * 1024.0),
             pruned.cut ? "; more at the next start (at most " : "",
             pruned.cut ? (std::to_string(kImplicitPruneMax) + " a start)").c_str() : "");
        if (debug)
            log_line("implicit start: detailed logs ([launcher] debug_logs): every start logs in detail while it is set "
                     "(no launch of the launcher's counts it down for this game)");
    } catch (...) {
    }
    return true;
}

}  // namespace

PruneResult prune_logs(const std::wstring& logsFolder) { return prune_logs_folder(logsFolder, kImplicitPruneMax); }

std::wstring package_root(const std::wstring& layerDir) {
    const fs::path here = fs::path(layerDir).lexically_normal();
    const fs::path folder = here.has_filename() ? here : here.parent_path();  // (a trailing separator)
    return (_wcsicmp(folder.filename().c_str(), L"layer") == 0 ? folder.parent_path() : folder).wstring();
}

Paths paths_for(const std::wstring& layerDir, const std::wstring& gameId, const std::wstring& stamp) {
    Paths p;
    p.root = package_root(layerDir);
    const fs::path root = p.root;
    p.settings = (root / L"sim-qvfr.ini").wstring();
    const fs::path logs = game_logs_folder(p.settings, gameId);
    p.runFolder = (logs / (L"run-" + stamp)).wstring();
    p.ini = (fs::path(p.runFolder) / L"sim-qvfr.ini").wstring();
    p.launchText = (fs::path(p.runFolder) / L"launch.txt").wstring();
    p.log = (logs / (L"session-" + stamp + L".log")).wstring();
    p.runtimeInfo = (root / L"runtime.ini").wstring();
    return p;
}

const games::GameInfo* start_game(const wchar_t* exeName, bool launcherVariables) {
    return launcherVariables ? nullptr : games::external_start_game(exeName);
}

bool copy_settings(const std::wstring& settings, const std::wstring& gameId, const std::wstring& into) {
    if (!CopyFileW(settings.c_str(), into.c_str(), FALSE))
        return false;
    const std::wstring own = game_settings_target(settings, gameId);
    if (_wcsicmp(own.c_str(), settings.c_str()) == 0)  // the launcher shows this game: its ini holds its settings
        return true;
    if (GetFileAttributesW(own.c_str()) != INVALID_FILE_ATTRIBUTES)
        for (const std::wstring& section : ini_list(own, nullptr))
            for (const std::wstring& line : ini_list(own, section.c_str()))
                if (const size_t eq = line.find(L'='); eq != std::wstring::npos && eq > 0)
                    WritePrivateProfileStringW(section.c_str(), line.substr(0, eq).c_str(), line.substr(eq + 1).c_str(),
                                               into.c_str());
    // A game whose DLSS and frame generation switches are its own (Assetto Corsa): one its copy lacks is off, never the
    // shown game's.
    own_switches_off_where_missing(gameId, own, into);
    WritePrivateProfileStringW(L"launcher", L"game", gameId.c_str(), into.c_str());
    return true;
}

bool run() {
    static std::once_flag once;
    try {  // nothing of it may reach the loader or the game: pass-through
        std::call_once(once, [] {
            wchar_t path[MAX_PATH] = {};
            const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
            if (n == 0 || n >= MAX_PATH)
                return;
            const wchar_t* name = wcsrchr(path, L'\\');
            if (const games::GameInfo* game = start_game(name ? name + 1 : path, games::launcher_variables_set()))
                started = start(*game);
        });
    } catch (...) {
    }
    return started.load();
}

}  // namespace simqvfr::layer::implicit
