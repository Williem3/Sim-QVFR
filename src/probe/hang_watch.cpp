#include "probe/hang_watch.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>

#include "log.h"
#include "probe/cpu_placement.h"
#include "probe/hang_dump.h"
#include "xr.h"

#include <psapi.h>

namespace simqvfr {
namespace {

constexpr wchar_t kHelperName[] = L"sim-qvfr-launcher.exe";
constexpr DWORD kHelperWaitMs = 120000;

std::atomic<bool> armed{false}, started{false}, framed{false};
std::atomic<bool> stoodDown{false};       // hang_watch_stand_down's, until a session begins
std::atomic<uint64_t> frames{0};          // every xrEndFrame: whether one came since the watch fired
std::atomic<unsigned> arms{0};            // every arm: whether a session began since the watch fired
std::atomic<const char*> stage{nullptr};  // hang_watch_stage's
std::atomic<void (*)()> onFire{nullptr};  // hang_watch_on_fire's
std::atomic<unsigned> limit{0};          // seconds without a frame
std::atomic<uint64_t> lastFrame{0};      // GetTickCount64 at xrCreateSession, xrBeginSession or the last xrEndFrame
// Resolved at the first arm, before the watch thread starts: finding them takes the loader lock
// (GetModuleHandleExW, GetModuleFileNameW), which a stuck game may hold.
std::wstring helper, helperOverride, logFile;
HANDLE hangEvent = nullptr;  // the helper's signal (hang_dump_event)

bool is_file(const std::filesystem::path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

// The launcher: next to this module (a development build), or one folder up (the package keeps the layer
// in layer\ and the launcher at its root).
std::wstring find_helper() {
    if (!helperOverride.empty())
        return is_file(helperOverride) ? helperOverride : std::wstring();
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&find_helper), &self);
    wchar_t module[MAX_PATH] = {};
    GetModuleFileNameW(self, module, MAX_PATH);
    const std::filesystem::path dir = std::filesystem::path(module).parent_path();
    for (const auto& candidate : {dir / kHelperName, dir.parent_path() / kHelperName})
        if (is_file(candidate))
            return candidate.wstring();
    return {};
}

// The helper stands by from the watch's start: started when the watch fires, CreateProcessW would wait for a
// thread that holds the loader lock (a DLL load in progress, or the hang itself). Null: no helper.
HANDLE start_helper() {
    if (helper.empty())
        return nullptr;
    wchar_t eventName[64];
    hang_dump_event(GetCurrentProcessId(), eventName);
    if (hangEvent)
        ResetEvent(hangEvent);  // the last helper's signal
    else
        hangEvent = CreateEventW(nullptr, TRUE, FALSE, eventName);
    if (!hangEvent) {
        logf("hang watch: cannot create %ls (error %lu); no minidump", eventName, GetLastError());
        return nullptr;
    }
    std::wstring command =
        L"\"" + helper + L"\" --hang-dump " + std::to_wstring(GetCurrentProcessId()) + L" \"" + logFile + L"\"";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                        &si, &pi)) {
        logf("hang watch: cannot start %ls (error %lu); no minidump", helper.c_str(), GetLastError());
        return nullptr;
    }
    CloseHandle(pi.hThread);
    logf("hang watch: dump helper standing by (pid %lu)", pi.dwProcessId);
    return pi.hProcess;
}

// The helper writes the modules and the dump from its own process; this thread only signals and waits. False: the helper
// is still at it (its signal is in use, so no other can stand by).
bool dump(HANDLE process) {
    if (!process) {
        logf("hang watch: no dump helper; modules from here, no minidump");
        log_modules();
        return true;
    }
    const ULONGLONG start = GetTickCount64();
    SetEvent(hangEvent);
    if (WaitForSingleObject(process, kHelperWaitMs) != WAIT_OBJECT_0) {
        logf("hang watch: the dump helper is still running after %lu s; not waiting for it", kHelperWaitMs / 1000);
        return false;
    }
    DWORD code = 0;
    GetExitCodeProcess(process, &code);
    logf("hang watch: minidump %s (helper exit %lu, %.1f s)", hang_dump_result_text(code), code,
         (GetTickCount64() - start) / 1000.0);
    return true;
}

// Where the game's window is, for the log line after a dump: a pause is often a minimized game. Read as the CPU
// placement line reads it; nothing is sent to the window, so a stuck one can't hold this thread.
const char* window_text() {
    switch (game_window_state()) {
        case 0:
            return "behind another";
        case 1:
            return "in front";
        case 2:
            return "minimized";
        default:
            return "gone or hidden";
    }
}

// After a hang was logged: waits until a frame comes (the game wasn't stuck) or another session begins.
void wait_recovery(uint64_t framesThen, uint64_t lastThen, unsigned armsThen) {
    for (;;) {
        if (arms.load() != armsThen) return;  // the session that stalled is over
        if (frames.load() != framesThen) {
            logf("hang watch: frames again after %.1f s; not a hang", (lastFrame.load() - lastThen) / 1000.0);
            return;
        }
        Sleep(50);
    }
}

DWORD WINAPI watch(void*) {
    HANDLE process = start_helper();
    int dumps = 0;
    for (;;) {
        Sleep(200);
        const unsigned seconds = limit.load();
        const unsigned armsNow = arms.load();
        const uint64_t framesNow = frames.load(), last = lastFrame.load();
        const uint64_t now = GetTickCount64();
        if (!armed || now < last || now - last < seconds * 1000ull) continue;
        if (const char* at = stage.load(std::memory_order_relaxed))
            logf("hang watch: the frame thread's last runtime call of ours: %s", at);
        if (framed)
            logf("hang watch: no xrEndFrame for %u s mid-session; the game looks stuck", seconds);
        else
            logf("hang watch: no xrEndFrame %u s after xrCreateSession; the game looks stuck", seconds);
        if (dumps < kHangDumpsMax) {
            ++dumps;
            if (!dump(process)) dumps = kHangDumpsMax;
        } else {
            logf("hang watch: no more dumps this launch");
        }
        if (process)
            CloseHandle(process);
        process = nullptr;
        // After the dump: if either waits on something stuck, the dump is already written.
        logf("hang watch: the game's window: %s", window_text());
        if (void (*fn)() = onFire.load()) fn();
        wait_recovery(framesNow, last, armsNow);
        if (dumps < kHangDumpsMax)
            process = start_helper();  // now, while the game runs: not at the next hang (start_helper's comment)
    }
}

}  // namespace

void log_modules() {
    // psapi's Ex functions read the loader list through ReadProcessMemory, as for another process; plain
    // GetModuleFileNameW takes the loader lock and would wait out a DLL load in progress.
    const HANDLE self = GetCurrentProcess();
    HMODULE modules[1024];
    DWORD bytes = 0;
    if (!EnumProcessModulesEx(self, modules, sizeof(modules), &bytes, LIST_MODULES_ALL))
        return;
    const DWORD count = std::min<DWORD>(bytes / sizeof(HMODULE), 1024);
    logf("modules: %lu loaded", count);
    for (DWORD i = 0; i < count; ++i) {
        MODULEINFO info{};
        wchar_t path[MAX_PATH] = {};
        GetModuleInformation(self, modules[i], &info, sizeof(info));
        GetModuleFileNameExW(self, modules[i], path, MAX_PATH);
        logf("  module %016llx size %08lx %ls", reinterpret_cast<unsigned long long>(info.lpBaseOfDll),
             info.SizeOfImage, path);
    }
}

void hang_watch_set_helper(const wchar_t* path) { helperOverride = path ? path : L""; }

void hang_watch_arm(unsigned seconds) {
    if (!seconds)
        return;
    limit = seconds;
    framed = false;
    stoodDown = false;
    lastFrame = GetTickCount64();
    ++arms;
    armed = true;
    if (!started.exchange(true)) {
        helper = find_helper();
        logFile = log_file();
        if (helper.empty())
            logf("hang watch: %u s; no %ls found, so a hang is logged without a minidump", seconds, kHelperName);
        else
            logf("hang watch: %u s; a hang is dumped by %ls", seconds, helper.c_str());
        if (HANDLE thread = CreateThread(nullptr, 0, watch, nullptr, 0, nullptr))
            CloseHandle(thread);
    }
}

void hang_watch_stage(const char* s) { stage.store(s, std::memory_order_relaxed); }

void hang_watch_frame() {
    lastFrame = GetTickCount64();
    framed = true;
    ++frames;  // after lastFrame: the watch reads them the other way round
}

void hang_watch_stand_down(const char* why) {
    if (!armed.exchange(false)) return;
    stoodDown = true;
    logf("hang watch: stands down: the session is ending (%s), %.1f s after the last frame", why,
         (GetTickCount64() - lastFrame.load()) / 1000.0);
}

void hang_watch_begin() {
    if (!stoodDown.exchange(false)) return;
    framed = false;
    lastFrame = GetTickCount64();
    ++arms;
    armed = true;
}

void hang_watch_disarm() {
    armed = false;
    stoodDown = false;
}

void hang_watch_on_fire(void (*fn)()) { onFire = fn; }

}  // namespace simqvfr
