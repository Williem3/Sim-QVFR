#include "log.h"

#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "log_prefix.h"
#include "module_path.h"
#include "xr.h"

namespace simqvfr {
namespace {

std::mutex logMutex;
std::mutex fileMutex;  // WriteFile's: the writer thread's batches and the lines written at once
HANDLE logFile = INVALID_HANDLE_VALUE;
bool logOpened = false;
uint64_t logWritten = 0;  // this process's bytes (counted as they are queued or written)
bool logFull = false;

// log_async: while on, the lines go to `pending` (under logMutex) and a thread of ours writes them, so the thread that
// logged (the game's render thread, every 900 frames) doesn't wait on the disk. Off: each line written at once.
struct Writer {
    std::thread thread;
    std::condition_variable wake;
    std::string pending;
    bool on = false, stop = false;
    ~Writer();
};
Writer writer;

// A cap per kind of message (under logMutex): a kind is its first kKindChars characters with the numbers masked
// (digits, 0x... and runs of 8 or more hex digits), so one message repeated with other numbers is one kind; the masked
// text is compared, not its hash alone. Past kKindLimitBytes of a kind (and never within its first kKindMinLines), that
// kind writes at most kKindLinesPerMinute lines in each minute of the clock, bursts included: a line that comes once a
// second, or a few at once every few seconds (one a view), goes on for a whole session; a flood shrinks to that rate
// (900-byte lines: about 1.8 KB a second, 19 MB in 3 hours), its minute's lines written at its start, then a gap. Its
// first dropped line is said; the kinds' totals are said again at log_async(false) (a session's end, the process's exit).
// A normal log never comes near it.
constexpr int kKindChars = 48, kKinds = 4096, kKindProbes = 16;
constexpr uint64_t kKindLimitBytes = 2ull << 20;
constexpr uint64_t kKindMinLines = 1000;
constexpr uint32_t kKindLinesPerMinute = 120;  // (a minute, not a second: a burst of a few lines at once isn't cut)
struct Kind {
    uint32_t hash = 0;  // 0: free
    uint64_t lines = 0, bytes = 0, dropped = 0, droppedBytes = 0;
    uint64_t minute = 0;    // the clock's minute of its last line
    uint32_t inMinute = 0;  // its lines in that minute
    char masked[kKindChars + 1] = {};
    char start[kKindChars + 1] = {};
};
Kind kinds[kKinds];
bool kindsFull = false;                // a new kind found no room near its slot: such kinds go uncapped (said once)
bool kindCap = true;                   // (the tests' control: off)
uint64_t kindLimit = kKindLimitBytes;  // (the tests: smaller)
uint64_t (*kindClock)() = [] { return GetTickCount64() / 1000; };  // (the tests: a simulated second)

bool hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// The message's first characters with its numbers as '#'; its hash.
uint32_t mask(const char* message, char (&out)[kKindChars + 1]) {
    int n = 0;
    for (int i = 0; message[i] && n < kKindChars;) {
        const char c = message[i];
        int run = 0;
        if (c == '0' && (message[i + 1] == 'x' || message[i + 1] == 'X')) {
            run = 2;
            while (hex(message[i + run])) ++run;
        } else if (hex(c)) {
            while (hex(message[i + run]) && run < 8) ++run;
            if (run < 8 && !(c >= '0' && c <= '9')) run = 0;  // (a word with hex letters: as it is)
            if (run == 8)
                while (hex(message[i + run])) ++run;
            else if (c >= '0' && c <= '9') {
                run = 1;
                while (message[i + run] >= '0' && message[i + run] <= '9') ++run;
            }
        }
        if (run) {
            out[n++] = '#';
            i += run;
        } else {
            out[n++] = c;
            ++i;
        }
    }
    out[n] = 0;
    uint32_t h = 2166136261u;  // FNV-1a
    for (int i = 0; i < n; ++i) h = (h ^ static_cast<uint8_t>(out[i])) * 16777619u;
    return h ? h : 1;
}

// The message's kind, made if new (nullptr: no room near its hash; the caller writes it uncapped).
Kind* kind_of(const char* message, bool& fullNow) {
    char masked[kKindChars + 1];
    const uint32_t h = mask(message, masked);
    for (int probe = 0; probe < kKindProbes; ++probe) {
        Kind& k = kinds[(h + static_cast<uint32_t>(probe)) % kKinds];
        if (k.hash == h && std::strcmp(k.masked, masked) == 0) return &k;
        if (!k.hash) {
            k.hash = h;
            std::memcpy(k.masked, masked, sizeof(masked));
            std::snprintf(k.start, sizeof(k.start), "%s", message);
            // (cut at a UTF-8 character's boundary: no half character in the line that names it)
            const size_t len = std::strlen(k.start);
            size_t lead = len;
            while (lead > 0 && (static_cast<uint8_t>(k.start[lead - 1]) & 0xC0) == 0x80) --lead;
            if (lead > 0 && static_cast<uint8_t>(k.start[lead - 1]) >= 0xC0) {
                const uint8_t b = static_cast<uint8_t>(k.start[lead - 1]);
                const size_t need = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : 2;
                if (len - (lead - 1) < need) k.start[lead - 1] = 0;
            }
            return &k;
        }
    }
    fullNow = !std::exchange(kindsFull, true);
    return nullptr;
}

std::filesystem::path logPath() {
    wchar_t env[32768];
    DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_LOG", env, static_cast<DWORD>(std::size(env)));
    if (n > 0 && n < std::size(env)) {
        std::filesystem::path p(env);
        if (p.has_root_name() && p.has_root_directory())
            return p;
    }
    std::filesystem::path dir = module_folder(reinterpret_cast<const void*>(&log_line));
    // The package layout keeps the DLL in <package>/build and logs in <package>/logs.
    if (dir.filename() == L"build")
        dir = dir.parent_path();
    return dir / L"logs" / L"sim-qvfr.log";
}

bool debugLevel() {
    static const bool on = [] {
        wchar_t level[16] = {};
        const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_LOG_LEVEL", level, static_cast<DWORD>(std::size(level)));
        return n > 0 && n < std::size(level) && _wcsicmp(level, L"debug") == 0;
    }();
    return on;
}

uint64_t limit() { return debugLevel() ? kLogDebugLimitBytes : kLogLimitBytes; }

void write_now(const char* text, size_t n) {
    std::lock_guard file(fileMutex);
    DWORD written = 0;
    WriteFile(logFile, text, static_cast<DWORD>(n), &written, nullptr);
}

// A line (under logMutex): queued for the writer while it runs, else written at once.
void write(const char* text, int n) {
    logWritten += static_cast<uint64_t>(n);
    if (writer.on) {
        writer.pending.append(text, static_cast<size_t>(n));
        writer.wake.notify_one();
        return;
    }
    write_now(text, static_cast<size_t>(n));
}

void run_writer() {
    std::string batch;
    std::unique_lock lock(logMutex);
    for (;;) {
        writer.wake.wait(lock, [] { return writer.stop || !writer.pending.empty(); });
        if (writer.pending.empty())
            break;  // stopping, everything written
        batch.swap(writer.pending);
        lock.unlock();
        write_now(batch.data(), batch.size());
        batch.clear();
        lock.lock();
    }
}

// Lines keep going to the queue until the writer has written it all and ended (`on` cleared only after the join), so a
// line logged meanwhile is never written ahead of older queued ones.
void stop_writer() {
    std::thread thread;
    {
        std::lock_guard lock(logMutex);
        writer.stop = true;
        thread.swap(writer.thread);
    }
    writer.wake.notify_all();
    if (thread.joinable())
        thread.join();
    // What was queued after the writer's last look, written before the lock is given back: a line logged meanwhile
    // (written at once from now on) can't overtake it.
    std::lock_guard lock(logMutex);
    writer.on = false;
    writer.stop = false;
    if (!writer.pending.empty() && logFile != INVALID_HANDLE_VALUE)
        write_now(writer.pending.data(), writer.pending.size());
    writer.pending.clear();
}

std::atomic<bool> processEnding{false};  // log_process_ending
std::atomic<bool> moduleEnding{false};   // log_process_ending or log_module_unloading: the globals go next
// ntdll's RtlDllShutdownInProgress (Windows 10 on; documented, no SDK header): TRUE once ExitProcess has begun the
// modules' detach, from the first module's on, so also while modules loaded after ours detach before our DllMain.
// Resolved at this file's start, never during the shutdown (GetProcAddress can wait on a loader lock a killed thread
// held then: microsoft/wil issue 567). A plain pointer: valid after this file's destructors too.
using ShutdownFn = BOOLEAN(NTAPI*)();
const ShutdownFn rtlDllShutdownInProgress = reinterpret_cast<ShutdownFn>(
    reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress")));
std::atomic<bool> shutdownCheck{true};  // (the tests' control: false asks only our DllMain's flag, as before)

// At a process's end (DllMain's DLL_PROCESS_DETACH with the process ending, log_process_ending) the other threads are
// gone, perhaps holding a mutex: nothing waited for. The writer's thread detached, what it left written only if the
// mutexes are free.
Writer::~Writer() {
    if (!processEnding.load()) {
        stop_writer();
        return;
    }
    if (thread.joinable())
        thread.detach();
    on = false;
    std::unique_lock lock(logMutex, std::try_to_lock);
    std::unique_lock file(fileMutex, std::try_to_lock);
    if (lock.owns_lock() && file.owns_lock() && !pending.empty() && logFile != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(logFile, pending.data(), static_cast<DWORD>(pending.size()), &written, nullptr);
    }
}

void open() {
    logOpened = true;
    std::filesystem::path path = logPath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    // A log reused across launches (the default path) is moved aside once it is large: at most two of them.
    const uintmax_t size = std::filesystem::file_size(path, ec);
    if (!ec && size > kLogRotateBytes) {
        std::filesystem::path old = path;
        old.replace_extension(L".old" + path.extension().wstring());
        MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    // Detailed logs are written through to the disk: a system crash (a driver bugcheck) loses what sits in the file
    // cache, which was the last ~18 s before one in AC Evo (settings7 run the log ended 18 s before
    // the crash, the moment that mattered missing).
    logFile = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL | (debugLevel() ? FILE_FLAG_WRITE_THROUGH : 0), nullptr);
}

void line(const char* message) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    const DWORD tid = GetCurrentThreadId();
    char text[2048];
    int n = log_prefix(text, sizeof(text), t, tid);
    const int m = n > 0 ? std::snprintf(text + n, sizeof(text) - static_cast<size_t>(n), "%s\r\n", message) : -1;
    if (m < 0)
        return;
    n += m;
    if (n >= static_cast<int>(sizeof(text))) {  // cut: the line still ends (a long one glued the next onto it)
        n = static_cast<int>(sizeof(text)) - 1;
        std::memcpy(text + n - 8, " [cut]\r\n", 8);
    }
    std::lock_guard lock(logMutex);
    if (!logOpened) {
        open();
        if (logFile != INVALID_HANDLE_VALUE) {
            char head[192];
            const int p = log_prefix(head, sizeof(head), t, tid);
            const int h = p + std::snprintf(head + p, sizeof(head) - static_cast<size_t>(p), "log: %s level, at most %llu MB from this process%s\r\n",
                                            debugLevel() ? "debug" : "info", static_cast<unsigned long long>(limit() >> 20),
                                            debugLevel() ? "" : " (the launcher's Diagnostics pane: Detailed logs for more)");
            if (h > 0 && h < static_cast<int>(sizeof(head)))
                write(head, h);
        }
    }
    if (logFile == INVALID_HANDLE_VALUE || logFull)
        return;
    if (kindCap) {
        bool fullNow = false;
        Kind* k = kind_of(message, fullNow);
        if (fullNow) {
            char said[160];
            const int p = log_prefix(said, sizeof(said), t, tid);
            const int q = p + std::snprintf(said + p, sizeof(said) - static_cast<size_t>(p),
                                            "log: a new kind of message found no room near its slot in the cap's "
                                            "table: such kinds go uncapped\r\n");
            if (q > 0 && q < static_cast<int>(sizeof(said))) write(said, q);
        }
        if (k) {
            const uint64_t now = kindClock() / 60;
            if (now != k->minute) {
                k->minute = now;
                k->inMinute = 0;
            }
            ++k->inMinute;
            const bool past = k->lines >= kKindMinLines && k->bytes + static_cast<uint64_t>(n) > kindLimit;
            if (past && k->inMinute > kKindLinesPerMinute) {
                if (!k->dropped++) {
                    char said[256];
                    const int p = log_prefix(said, sizeof(said), t, tid);
                    const int q =
                        p + std::snprintf(said + p, sizeof(said) - static_cast<size_t>(p),
                                          "log: messages like '%s' cut to at most %u a minute after %llu lines "
                                          "(%llu KB); the others go on\r\n",
                                          k->start, kKindLinesPerMinute, static_cast<unsigned long long>(k->lines),
                                          static_cast<unsigned long long>(k->bytes >> 10));
                    if (q > 0 && q < static_cast<int>(sizeof(said))) write(said, q);
                }
                k->droppedBytes += static_cast<uint64_t>(n);
                return;
            }
            ++k->lines;
            k->bytes += static_cast<uint64_t>(n);
        }
    }
    if (logWritten + static_cast<uint64_t>(n) > limit()) {
        logFull = true;
        char last[160];
        const int p = log_prefix(last, sizeof(last), t, tid);
        const int k = p + std::snprintf(last + p, sizeof(last) - static_cast<size_t>(p), "log: %llu MB written; nothing more is logged from here on\r\n",
                                        static_cast<unsigned long long>(limit() >> 20));
        if (k > 0 && k < static_cast<int>(sizeof(last)))
            write(last, k);
        return;
    }
    write(text, n);
}

}  // namespace

void log_line(const char* message) { line(message); }

bool module_ending() {
    return moduleEnding.load(std::memory_order_relaxed) ||
           (rtlDllShutdownInProgress && shutdownCheck.load(std::memory_order_relaxed) && rtlDllShutdownInProgress());
}

void log_shutdown_check_for_tests(bool on) {
    shutdownCheck.store(on);
}

void log_hold_for_tests(void* held) {
    logMutex.lock();
    fileMutex.lock();
    if (held) SetEvent(static_cast<HANDLE>(held));
    for (;;) Sleep(INFINITE);
}

// Only plain values of this file's (the handle, the opened flag) are read: they stay as they were after its destructors.
void log_at_exit(const char* message) {
    if (!module_ending() || !logOpened || logFile == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char text[512];
    int n = log_prefix(text, sizeof(text), t, GetCurrentThreadId());
    const int m = n > 0 ? std::snprintf(text + n, sizeof(text) - static_cast<size_t>(n), "%s\r\n", message) : -1;
    if (m < 0) return;
    n += m;
    if (n >= static_cast<int>(sizeof(text))) {  // cut: the line still ends
        n = static_cast<int>(sizeof(text)) - 1;
        std::memcpy(text + n - 8, " [cut]\r\n", 8);
    }
    DWORD written = 0;
    WriteFile(logFile, text, static_cast<DWORD>(n), &written, nullptr);
}

void log_process_ending() {
    processEnding.store(true);
    moduleEnding.store(true);
    std::unique_lock lock(logMutex, std::try_to_lock);
    std::unique_lock file(fileMutex, std::try_to_lock);
    if (logFile == INVALID_HANDLE_VALUE) return;
    if (!lock.owns_lock() || !file.owns_lock()) {
        // A thread that ended held the log: the line still written (this is the only thread left), the queue lost.
        log_at_exit(
            "process ending: the game exited by itself (the log was held by a thread that ended: lines "
            "queued before are lost)");
        return;
    }
    // Past the size limit too: one short line, and the last.
    SYSTEMTIME t;
    GetLocalTime(&t);
    char text[96];
    const int p = log_prefix(text, sizeof(text), t, GetCurrentThreadId());
    std::snprintf(text + p, sizeof(text) - static_cast<size_t>(p), "process ending: the game exited by itself\r\n");
    writer.pending += text;
    DWORD written = 0;
    WriteFile(logFile, writer.pending.data(), static_cast<DWORD>(writer.pending.size()), &written, nullptr);
    writer.pending.clear();
}

void log_module_unloading() {
    moduleEnding.store(true);
    std::unique_lock lock(logMutex, std::try_to_lock);
    std::unique_lock file(fileMutex, std::try_to_lock);
    if (!lock.owns_lock() || !file.owns_lock() || logFile == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char text[192];
    const int p = log_prefix(text, sizeof(text), t, GetCurrentThreadId());
    std::snprintf(text + p, sizeof(text) - static_cast<size_t>(p),
                  "module unloading: the layer's DLL let go while the process lives (FreeLibrary): its globals go "
                  "next\r\n");
    writer.pending += text;
    DWORD written = 0;
    WriteFile(logFile, writer.pending.data(), static_cast<DWORD>(writer.pending.size()), &written, nullptr);
    writer.pending.clear();
}

// Under logMutex: each kind that was stopped, its lines dropped so far (said at a session's end and at the exit).
void say_dropped() {
    if (logFile == INVALID_HANDLE_VALUE || logFull) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    for (const Kind& k : kinds) {
        if (!k.dropped) continue;
        char said[256];
        const int p = log_prefix(said, sizeof(said), t, GetCurrentThreadId());
        const int q =
            p + std::snprintf(said + p, sizeof(said) - static_cast<size_t>(p),
                              "log: messages like '%s': %llu lines written, %llu dropped (%llu KB) so far\r\n", k.start,
                              static_cast<unsigned long long>(k.lines), static_cast<unsigned long long>(k.dropped),
                              static_cast<unsigned long long>(k.droppedBytes >> 10));
        if (q > 0 && q < static_cast<int>(sizeof(said))) write(said, q);
    }
}

void log_async(bool on) {
    if (!on) {
        {
            std::lock_guard lock(logMutex);
            say_dropped();
        }
        stop_writer();
        return;
    }
    std::lock_guard lock(logMutex);
    if (writer.on || writer.thread.joinable())
        return;
    try {
        writer.thread = std::thread(run_writer);
        writer.on = true;
    } catch (...) {
        writer.on = false;  // no thread: lines written at once, as before
    }
}

bool log_debug() { return debugLevel(); }

std::wstring log_directory() { return logPath().parent_path().wstring(); }

std::wstring captures_directory() {
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir.wstring();
}

std::wstring core_directory() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&core_directory), &self))
        return {};
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    if (n == 0 || n == MAX_PATH)
        return {};
    const std::wstring full(path, n);
    const size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : full.substr(0, slash);
}

std::wstring log_file() { return logPath().wstring(); }

void logf(const char* format, ...) {
    char message[1536];
    va_list args;
    va_start(args, format);
    std::vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    line(message);
}

void logd(const char* format, ...) {
    if (!debugLevel())
        return;
    char message[1536];
    va_list args;
    va_start(args, format);
    std::vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    line(message);
}

// The tests (tests/log_cap_test.cpp, declared there): the cap on or off, its limit; the cost of a kind's lookup.
void log_kind_cap_for_tests(bool on, uint64_t limitBytes) {
    std::lock_guard lock(logMutex);
    kindCap = on;
    kindLimit = limitBytes ? limitBytes : kKindLimitBytes;
}

uint32_t log_kind_lookups_for_tests(const char* message, int times) {
    std::lock_guard lock(logMutex);
    uint32_t sum = 0;
    bool fullNow = false;
    for (int i = 0; i < times; ++i) sum += kind_of(message, fullNow) ? 1u : 0u;
    return sum;
}

uint64_t simulatedSecond = 0;
void log_kind_second_for_tests(uint64_t second) {  // (0: the real clock again)
    std::lock_guard lock(logMutex);
    simulatedSecond = second;
    kindClock = second ? +[] { return simulatedSecond; } : +[] { return GetTickCount64() / 1000; };
}

}  // namespace simqvfr
