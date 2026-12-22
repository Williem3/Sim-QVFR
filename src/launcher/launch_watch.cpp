#include "launch_watch.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <filesystem>

#include "../games/game.h"
#include "../lang.h"
#include "launch_plan.h"
#include "report.h"
#include "safe_mode.h"
#include "settings.h"

namespace fs = std::filesystem;

namespace simqvfr::launcher {

namespace {

uint64_t ticks(const FILETIME& t) { return static_cast<uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime; }

uint64_t now_ticks() {
    FILETIME t{};
    GetSystemTimeAsFileTime(&t);
    return ticks(t);
}

double seconds_between(uint64_t from, uint64_t to) { return to > from ? (to - from) / 1e7 : 0; }

// A file or folder in `folder` matching `pattern` made since `since` (FILETIME units).
bool made_since(const std::wstring& folder, const wchar_t* pattern, bool folders, uint64_t since) {
    if (folder.empty())
        return false;
    WIN32_FIND_DATAW f{};
    HANDLE find = FindFirstFileExW((fs::path(folder) / pattern).c_str(), FindExInfoBasic, &f, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE)
        return false;
    bool found = false;
    do {
        const bool isFolder = (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (isFolder != folders || wcscmp(f.cFileName, L".") == 0 || wcscmp(f.cFileName, L"..") == 0)
            continue;
        found = ticks(f.ftCreationTime) >= since || ticks(f.ftLastWriteTime) >= since;
    } while (!found && FindNextFileW(find, &f));
    FindClose(find);
    return found;
}

std::wstring fps_text(double fps) {
    wchar_t text[32];
    swprintf_s(text, L"%.1f fps", fps);
    return text;
}

}  // namespace

std::wstring duration_text(double seconds) {
    const long long s = std::max(0LL, std::llround(seconds));
    if (s < 60)
        return std::to_wstring(s) + L" s";
    const long long minutes = s / 60;
    if (minutes < 60)
        return std::to_wstring(minutes) + L" min";
    wchar_t text[32];
    swprintf_s(text, L"%lld h %02lld min", minutes / 60, minutes % 60);
    return text;
}

bool crash_exit_code(uint32_t code) {
    constexpr uint32_t kControlC = 0xC000013A;  // STATUS_CONTROL_C_EXIT: its console closed, not a crash
    return (code & 0xC0000000u) == 0xC0000000u && code != kControlC;
}

std::wstring loader_error(const std::string& output) {
    size_t at = 0;
    while (at < output.size()) {
        size_t end = output.find('\n', at);
        if (end == std::string::npos)
            end = output.size();
        std::string line = output.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        // The loader's own: "Error [<type> | <command> | <message id>] : <message>".
        if (line.rfind("Error [", 0) != 0)
            continue;
        // Printed as an error, but harmless: an elevated game ignores XR_API_LAYER_PATH, and the launcher registers
        // the launch's layers machine-wide instead (it was shown as the reason when LMU crashed below the layer).
        if (line.find("is being ignored due to running from an elevated context") != std::string::npos)
            continue;
        const size_t close = line.find(']');
        if (close == std::string::npos || line.find(" | ") > close)
            continue;
        size_t from = close + 1;
        while (from < line.size() && (line[from] == ' ' || line[from] == ':'))
            ++from;
        std::string message = line.substr(from);
        while (!message.empty() && (message.back() == ' ' || message.back() == '\t'))
            message.pop_back();
        return widen(message.empty() ? line : message);
    }
    return {};
}

HangEnd hang_end(const std::string& log) {
    size_t at = log.rfind("] hang watch: no xrEndFrame");
    if (at == std::string::npos)
        at = log.rfind(" written from outside the game");  // the helper's own line: the layer's log was full
    if (at == std::string::npos) return HangEnd::None;
    const auto after = [&](const char* text) { return log.find(text, at) != std::string::npos; };
    if (after("] hang watch: frames again after ")) return HangEnd::Recovered;
    if (after("] hang watch: stands down: ") || after("] session state: STOPPING") ||
        after("] session state: EXITING") || after("] xrDestroySession\r\n") || after("] xrDestroySession\n"))
        return HangEnd::SessionEnded;
    return after("] process ending: ") ? HangEnd::Exited : HangEnd::None;
}

bool launch_hung(const LaunchSeen& seen) {
    return seen.exited && seen.hang && seen.hangEnd == HangEnd::None && seen.exitCode != 0;
}

bool launch_crashed(const LaunchSeen& seen) {
    return seen.exited && (launch_hung(seen) || seen.crashReport || crash_exit_code(seen.exitCode));
}

bool launch_clean(const LaunchSeen& seen) {
    const bool wentOn = !seen.hang || seen.hangEnd == HangEnd::Recovered || seen.hangEnd == HangEnd::SessionEnded;
    return seen.exited && seen.layerLoaded && wentOn && !launch_crashed(seen);
}

LaunchOutcome launch_outcome(const LaunchSeen& seen, const std::wstring& name) {
    using lang::tr;
    using lang::trf;
    const BlameMod& bm = seen.blame.mod;
    const std::wstring modName = bm.name.empty() ? bm.id : bm.name;
    const std::wstring author = bm.author.empty() ? std::wstring(tr(L"its author")) : bm.author;
    const std::wstring loadedName = seen.loadedMod.name.empty() ? seen.loadedMod.id : seen.loadedMod.name;
    // Two crashes in a row with this community mod: one launch without it is offered (safe_mode.h).
    const bool offerSafe = seen.thirdPartyLoaded() && seen.crashStreak >= kSafeModeCrashes;
    const std::wstring safe =
        offerSafe ? L". " + trf(L"Launch once without {mod}?", {{L"mod", loadedName}}) : std::wstring();
    const std::wstring openxr = seen.loaderError.empty() ? L"" : L". OpenXR: " + seen.loaderError;
    const std::wstring report = L". " + std::wstring(tr(L"Report an issue"));
    if (!seen.exited) {
        if (seen.layerLoaded)
            return {LaunchState::Running, 0, trf(L"{game} is running with Sim-QVFR", {{L"game", name}}),
                    LaunchLink::Diagnostics};
        if (!seen.loaderError.empty())
            return {LaunchState::NoLayer, 2, trf(L"{game} started without Sim-QVFR", {{L"game", name}}) + openxr,
                    LaunchLink::Report};
        if (seen.seconds >= kLayerLoadSeconds)
            return {LaunchState::NotLoaded, 1, trf(L"Sim-QVFR hasn’t loaded in {game} yet", {{L"game", name}}) + report,
                    LaunchLink::Report};
        return {LaunchState::Starting, 3, trf(L"Starting {game}…", {{L"game", name}}), LaunchLink::None};
    }
    const std::wstring ran = duration_text(seen.ranSeconds);
    const std::wstring crashedWord = tr(L"Crashed");
    if (launch_hung(seen))
        return {LaunchState::Crashed, 2,
                trf(L"{game} stopped responding after {time}", {{L"game", name}, {L"time", ran}}) +
                    (offerSafe ? safe : report),
                offerSafe ? LaunchLink::Mod : LaunchLink::Report, tr(L"Not responding"), true};
    if (seen.crashReport || crash_exit_code(seen.exitCode)) {
        // Whose it was (crash_blame.h): a community mod's goes to its author; ours, or a host entry's, stays ours.
        const bool crashRecord = seen.blame.fault.from == CrashFault::From::Dump ||
                                 seen.blame.fault.from == CrashFault::From::Windows;
        if (crashRecord && seen.blame.owner == CrashOwner::TheirMod)
            return {LaunchState::Crashed, 2,
                    trf(L"{game} crashed in the mod {mod} by {author}",
                        {{L"game", name}, {L"mod", modName}, {L"author", author}}) +
                        safe,
                    LaunchLink::Mod, crashedWord, true};
        if (crashRecord && (seen.blame.owner == CrashOwner::Core || seen.blame.owner == CrashOwner::OurMod))
            return {LaunchState::Crashed, 2,
                    trf(L"{game} crashed in Sim-QVFR ({module}) after {time}",
                        {{L"game", name}, {L"module", seen.blame.moduleName}, {L"time", ran}}) +
                        (offerSafe ? safe : report),
                    offerSafe ? LaunchLink::Mod : LaunchLink::Report, crashedWord, true};
        return {LaunchState::Crashed, 2,
                (seen.layerLoaded ? trf(L"{game} crashed after {time}", {{L"game", name}, {L"time", ran}})
                                  : trf(L"{game} crashed while starting", {{L"game", name}})) +
                    (offerSafe ? safe : report),
                offerSafe ? LaunchLink::Mod : LaunchLink::Report, crashedWord, true};
    }
    if (!seen.layerLoaded)
        return {LaunchState::ClosedNoLayer, 1,
                trf(L"{game} closed without loading Sim-QVFR", {{L"game", name}}) + (openxr.empty() ? report : openxr),
                LaunchLink::Report};
    // The core's guard stopped a fault in the mod and turned it off; the game ran on (mod_api/mod_guard.h).
    if (seen.modLog.guard.known()) {
        const std::wstring closed = trf(L"{game} closed after {time}", {{L"game", name}, {L"time", ran}});
        if (seen.blame.owner == CrashOwner::TheirMod)
            return {LaunchState::Closed, 1,
                    closed + L", " +
                        trf(L"the mod {mod} by {author} faulted and was turned off",
                            {{L"mod", modName}, {L"author", author}}),
                    LaunchLink::Mod, tr(L"Mod problem"), true};
        return {LaunchState::Closed, 1,
                closed + L". " +
                    trf(L"Sim-QVFR stopped a fault in {mod} and turned it off",
                        {{L"mod", modName.empty() ? widen(seen.modLog.guard.modId) : modName}}) +
                    report,
                LaunchLink::Report, tr(L"Mod problem"), true};
    }
    return {LaunchState::Closed, 0,
            trf(L"{game} closed after {time}", {{L"game", name}, {L"time", ran}}) +
                (seen.fps > 0 ? L", " + fps_text(seen.fps) : L""),
            LaunchLink::Diagnostics};
}

void LaunchWatch::start(const LaunchedGame& launched, const games::GameInfo& game, const std::wstring& runtimeIni,
                        const std::wstring& crashFolder, std::vector<BlameMod> mods, int streak) {
    stop();
    mods_ = std::move(mods);
    priorStreak_ = streak;
    logRead_ = false;
    exe_.clear();
    if (launched.process) {
        wchar_t image[MAX_PATH] = {};
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(launched.process, 0, image, &n))
            exe_ = fs::path(image).filename().wstring();
    }
    game_ = &game;
    process_ = launched.process;
    pid_ = launched.pid;
    runFolder_ = launched.runFolder;
    log_ = launched.log;
    runtimeIni_ = runtimeIni;
    crashFolder_ = crashFolder;
    started_ = now_ticks();
    exitedAt_ = 0;
    loaderRead_ = 0;
    loaderTail_.clear();
    seen_ = {};
}

void LaunchWatch::stop() {
    if (process_)
        CloseHandle(process_);
    process_ = nullptr;
    game_ = nullptr;
    pid_ = 0;
}

LaunchOutcome LaunchWatch::outcome() const { return launch_outcome(seen_, game_ ? game_->name : L""); }

bool LaunchWatch::settled() const {
    return game_ && seen_.exited && seconds_between(exitedAt_, now_ticks()) > kCrashReportSeconds;
}

namespace {

// A dump since `since` in the game's crash reports (its report folders) or Windows' LocalDumps of the process.
bool crash_dump_fault(const std::wstring& crashFolder, const std::wstring& exe, DWORD pid, uint64_t since,
                      CrashFault& fault) {
    std::error_code ec;
    if (!crashFolder.empty())
        for (fs::directory_iterator it(crashFolder, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e;
            if (!it->is_directory(e))
                continue;
            for (fs::directory_iterator f(it->path(), e), fend; !e && f != fend; f.increment(e)) {
                const fs::path& p = f->path();
                if (_wcsicmp(p.extension().c_str(), L".dmp") != 0)
                    continue;
                WIN32_FILE_ATTRIBUTE_DATA a{};
                if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a) && ticks(a.ftLastWriteTime) >= since &&
                    dump_fault(p.wstring(), fault))
                    return true;
            }
        }
    wchar_t local[MAX_PATH] = {};
    if (!exe.empty() && pid && GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
        const fs::path dump = fs::path(local) / L"CrashDumps" / (exe + L"." + std::to_wstring(pid) + L".dmp");
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (GetFileAttributesExW(dump.c_str(), GetFileExInfoStandard, &a) && ticks(a.ftLastWriteTime) >= since &&
            dump_fault(dump.wstring(), fault))
            return true;
    }
    return false;
}

std::string read_text(const std::wstring& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    std::string text;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (64ll << 20)) {
        text.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &read, nullptr))
            read = 0;
        text.resize(read);
    }
    CloseHandle(file);
    return text;
}

}  // namespace

bool LaunchWatch::poll() {
    if (!game_)
        return false;
    const LaunchSeen before = seen_;
    const uint64_t now = now_ticks();
    if (seen_.exited && seconds_between(exitedAt_, now) > kCrashReportSeconds)
        return false;  // settled: nothing more to learn about this launch
    seen_.seconds = seconds_between(started_, now);
    if (!seen_.exited && process_ && WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(process_, &code);
        seen_.exited = true;
        seen_.exitCode = code;
        FILETIME created{}, exited{}, kernel{}, user{};
        seen_.ranSeconds = GetProcessTimes(process_, &created, &exited, &kernel, &user) ? seconds_between(ticks(created), ticks(exited))
                                                                                        : seen_.seconds;
        exitedAt_ = now;
    }
    // The layer writes its process id at xrCreateInstance; it stays after the game exits, so a game that loaded
    // Sim-QVFR and died between two looks still counts.
    if (!seen_.layerLoaded && pid_ &&
        GetPrivateProfileIntW(L"runtime", L"live_pid", 0, runtimeIni_.c_str()) == static_cast<UINT>(pid_))
        seen_.layerLoaded = true;
    // The OpenXR loader's error, read as the game writes it (only what's new each time).
    if (!seen_.layerLoaded && seen_.loaderError.empty() && !runFolder_.empty()) {
        HANDLE file = CreateFileW((fs::path(runFolder_) / kLoaderOutputName).c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER size{};
            if (GetFileSizeEx(file, &size) && static_cast<uint64_t>(size.QuadPart) > loaderRead_) {
                const uint64_t want = std::min<uint64_t>(static_cast<uint64_t>(size.QuadPart) - loaderRead_, 1u << 20);
                std::string chunk(static_cast<size_t>(want), '\0');
                LARGE_INTEGER at{};
                at.QuadPart = static_cast<LONGLONG>(loaderRead_);
                DWORD read = 0;
                if (SetFilePointerEx(file, at, nullptr, FILE_BEGIN) &&
                    ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &read, nullptr)) {
                    loaderRead_ += read;
                    loaderTail_ += chunk.substr(0, read);
                    // Whole lines only, but the last line too once the game has exited.
                    const size_t lineEnd = seen_.exited ? loaderTail_.size() : loaderTail_.rfind('\n');
                    if (lineEnd != std::string::npos) {
                        seen_.loaderError = loader_error(loaderTail_.substr(0, lineEnd));
                        loaderTail_.erase(0, lineEnd);
                    }
                }
            }
            CloseHandle(file);
        }
    }
    // After the exit: the crash reporter's report, a hang dump from the layer's hang watch, and the session's
    // frame rate when the layer measured this launch.
    if (seen_.exited && seconds_between(exitedAt_, now) <= kCrashReportSeconds) {
        if (!seen_.crashReport)
            seen_.crashReport = made_since(crashFolder_, L"*", true, started_);
        if (!seen_.hang && !runFolder_.empty())
            seen_.hang = made_since(fs::path(runFolder_).parent_path().wstring(), L"hang-*.dmp", false, started_);
        if (seen_.layerLoaded && seen_.fps <= 0) {
            const SessionInfo session = load_runtime_info(runtimeIni_).session;
            if (!log_.empty() && _wcsicmp(session.log.c_str(), log_.c_str()) == 0 && session.fps > 0)
                seen_.fps = session.fps;
        }
        // The launch's log (complete once the game has exited): its mod, a fault the guard stopped, and what came after
        // a hang.
        if (!logRead_ && !log_.empty()) {
            logRead_ = true;
            const std::string log = read_text(log_);
            seen_.modLog = read_layer_mod_log(log);
            seen_.hangEnd = hang_end(log);
            if (const BlameMod* m = mod_at(seen_.modLog.modPath, mods_))
                seen_.loadedMod = *m;
            // the core's own word: a mod it took for "third-party" is a community mod, whatever the catalog says now
            if (!seen_.loadedMod.id.empty() && seen_.modLog.trust == "third-party")
                seen_.loadedMod.thirdParty = true;
        }
        // Whose a crash was: a dump, else Windows' record (written a moment after the exit), else the guard's.
        if (launch_crashed(seen_) && !launch_hung(seen_) && seen_.blame.fault.from != CrashFault::From::Dump &&
            seen_.blame.fault.from != CrashFault::From::Windows) {
            CrashFault fault;
            if (crash_dump_fault(crashFolder_, exe_, pid_, started_, fault) || windows_fault(pid_, started_, fault))
                seen_.blame = blame_fault(fault, mods_);
        }
        if (seen_.blame.fault.from == CrashFault::From::None && seen_.modLog.guard.known())
            seen_.blame = blame_fault(seen_.modLog.guard, mods_);
        const std::wstring community = seen_.thirdPartyLoaded() ? seen_.loadedMod.id : std::wstring();
        SafeMode prior;
        prior.streak = priorStreak_;
        prior.modId = community;
        seen_.crashStreak = after_launch(prior, launch_crashed(seen_), launch_clean(seen_), community).streak;
    }
    return launch_outcome(seen_, game_->name).text != launch_outcome(before, game_->name).text;
}

}  // namespace simqvfr::launcher
