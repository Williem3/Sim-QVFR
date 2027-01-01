// Shared helpers of the tests (tests/*.cpp). Everything is in an anonymous namespace: every test is compiled into
// the one test program, sim_qvfr_tests.exe, and each test's file gets its own copy (its own failure count).
// No <windows.h> here: it defines `near` and `far` as nothing, and min/max as macros.
#pragma once

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

// kernel32's GetTempPathW, as fileapi.h declares it (without pulling in <windows.h>).
extern "C" __declspec(dllimport) unsigned long __stdcall GetTempPathW(unsigned long nBufferLength, wchar_t* lpBuffer);
extern "C" __declspec(dllimport) void __stdcall Sleep(unsigned long milliseconds);

// A test made of several files (SIM_QVFR_TEST_SHARED_COUNT, set for its target): one count for all of them, defined
// in the file with its main.
#ifdef SIM_QVFR_TEST_SHARED_COUNT
extern int sim_qvfr_test_failures;
#endif

namespace {

#ifdef SIM_QVFR_TEST_SHARED_COUNT
int& failures = sim_qvfr_test_failures;
#else
int failures = 0;
#endif

// One line per check ("ok   <what>" or "FAIL <what>"), counted in `failures`.
inline void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

// The footer ("RESULT: pass" or "RESULT: FAIL") and the test's exit code.
inline int test_result() {
    std::printf("RESULT: %s\n", failures ? "FAIL" : "pass");
    return failures ? 1 : 0;
}

// a within eps of b (eps included). Not `near`: <windows.h> defines that as nothing.
inline bool close_to(double a, double b, double eps) { return std::fabs(a - b) <= eps; }

// The writer appends. Read exactly the length seen on open. A short or inaccessible file must never
// become an empty string under a previously saved .substr(offset).
inline bool log_snapshot(const std::wstring& path, size_t minimum, std::string& bytes, unsigned retries) {
    for (unsigned i = 0;; ++i) {
        if (i) Sleep(10);
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        const std::streamoff end = in.tellg();
        if (end >= 0 && static_cast<size_t>(end) >= minimum && in.seekg(0)) {
            bytes.resize(static_cast<size_t>(end));
            if (in.read(bytes.data(), end)) return true;
        }
        if (i == retries) return false;
    }
}

// Ordinary files may be absent. A reserved test log must exist, even before the first line.
inline std::string read_text(const std::wstring& path) {
    const auto slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos && path.compare(slash + 1, 10, L"sqvfr-run-") == 0 && path.ends_with(L".log")) {
        static thread_local std::wstring last;
        static thread_local size_t minimum = 0;
        if (last != path) {
            last = path;
            minimum = 0;
        }
        std::string bytes;
        if (!log_snapshot(path, minimum, bytes, 200)) {
            std::fprintf(stderr, "test scratch: log missing or short after 200 retries (expected >= %zu bytes): %ls\n",
                         minimum, path.c_str());
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
        minimum = bytes.size();
        return bytes;
    }
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// The temp folder (GetTempPathW, ending in a backslash) followed by `name`.
inline std::wstring temp_path(const wchar_t* name) {
    wchar_t temp[260] = {};  // MAX_PATH
    GetTempPathW(260, temp);
    return std::wstring(temp) + name;
}

}  // namespace
