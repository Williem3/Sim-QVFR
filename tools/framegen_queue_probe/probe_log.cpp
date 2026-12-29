// The queue probe's log and clock (probe_log.h).
#include "probe_log.h"

#include <windows.h>

#include <share.h>

namespace simqvfr::queue_probe {
namespace {

std::mutex g_lock;
FILE* g_file = nullptr;
std::wstring g_folder;

int64_t qpc_now() {
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

const int64_t g_start = qpc_now();

}  // namespace

int64_t qpc_frequency() {
    static const int64_t frequency = [] {
        LARGE_INTEGER value;
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    return frequency;
}

int64_t clock_origin_qpc() {
    return g_start;
}

double qpc_to_ms(int64_t qpc) {
    return static_cast<double>(qpc - g_start) * 1000.0 / static_cast<double>(qpc_frequency());
}

double now_ms() {
    return qpc_to_ms(qpc_now());
}

bool log_open(const std::wstring& folder) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_folder = folder;
    const std::wstring path = folder + L"\\probe.log";
    // Readable by others while the probe runs.
    g_file = _wfsopen(path.c_str(), L"wb", _SH_DENYWR);
    if (!g_file) {
        std::fwprintf(stderr, L"framegen_queue_probe: can't write %ls\n", path.c_str());
        return false;
    }
    return true;
}

void log_close() {
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_file) std::fclose(g_file);
    g_file = nullptr;
}

const std::wstring& log_folder() {
    return g_folder;
}

void logf(const char* format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    std::lock_guard<std::mutex> hold(g_lock);
    const double ms = now_ms() / 1000.0;
    std::printf("[%8.3f] %s\n", ms, text);
    std::fflush(stdout);
    if (g_file) {
        std::fprintf(g_file, "[%8.3f] %s\r\n", ms, text);
        std::fflush(g_file);
    }
}

Csv::~Csv() {
    close();
}

bool Csv::open(const char* name, const char* header) {
    close();
    std::wstring path = g_folder + L"\\";
    for (const char* c = name; *c; ++c) path += static_cast<wchar_t>(*c);
    file_ = _wfsopen(path.c_str(), L"wb", _SH_DENYWR);
    if (!file_) {
        logf("can't write %s", name);
        return false;
    }
    std::fprintf(file_, "%s\r\n", header);
    return true;
}

void Csv::row(const char* format, ...) {
    if (!file_) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(file_, format, args);
    va_end(args);
    std::fputs("\r\n", file_);
}

void Csv::line(const std::string& text) {
    if (file_) std::fprintf(file_, "%s\r\n", text.c_str());
}

void Csv::close() {
    if (file_) std::fclose(file_);
    file_ = nullptr;
}

}  // namespace simqvfr::queue_probe
