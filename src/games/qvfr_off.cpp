#include "qvfr_off.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <mutex>

#include "../dev_build.h"
#include "../log.h"
#include "game.h"

namespace simqvfr::games {

namespace {

constexpr int kExtraReportsLogged = 8;  // reports after the first that still get a line

// 0: nothing reported; 1: the first report being copied; 2: reported.
std::atomic<int> state{0};
std::atomic<bool> noticeTaken{false};
std::atomic<int> extraReports{0};
QvfrOffNotice first;  // written by the first report before state is 2, read after

std::atomic<int> testValue{0};
std::atomic<int64_t> testStartMs{0};  // the clock of qvfr_off_test=N (0: not started)
std::atomic<bool> testFired{false};

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

const char* game_name_utf8(std::string& storage) {
    const GameInfo* g = current_game();
    if (!g || !g->name)
        return "the game";
    const int n = WideCharToMultiByte(CP_UTF8, 0, g->name, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1)
        return "the game";
    storage.resize(static_cast<size_t>(n));
    WideCharToMultiByte(CP_UTF8, 0, g->name, -1, storage.data(), n, nullptr, nullptr);
    storage.resize(static_cast<size_t>(n - 1));
    return storage.c_str();
}

}  // namespace

const char* qvfr_off_reason_name(QvfrOffReason reason) {
    switch (reason) {
    case QvfrOffReason::Rendering:
        return "rendering not recognised";
    case QvfrOffReason::GameSetting:
        return "a game setting it needs is off";
    case QvfrOffReason::GameBuild:
    default:
        return "game build not supported";
    }
}

QvfrOffReason qvfr_off_reason_from(int32_t value) {
    if (value == static_cast<int32_t>(QvfrOffReason::Rendering))
        return QvfrOffReason::Rendering;
    if (value == static_cast<int32_t>(QvfrOffReason::GameSetting))
        return QvfrOffReason::GameSetting;
    return QvfrOffReason::GameBuild;
}

bool qvfr_off(QvfrOffReason reason, const char* detail) {
    const char* d = detail && *detail ? detail : "no detail";
    const bool forced = testFired.load(std::memory_order_acquire) || testValue.load(std::memory_order_relaxed) == 1;
    int expected = 0;
    if (!state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        if (extraReports.fetch_add(1, std::memory_order_relaxed) < kExtraReportsLogged)
            logf("qvfr off: also %s (%s)", qvfr_off_reason_name(reason), d);
        return false;
    }
    first.reason = reason;
    first.detail = d;
    first.forced = forced;
    state.store(2, std::memory_order_release);
    std::string name;
    logf("qvfr off: %s: %s (%s)%s: the game renders as without Sim-QVFR for this launch; headset notice queued",
         game_name_utf8(name), qvfr_off_reason_name(reason), d, forced ? ", forced by [experiment] qvfr_off_test" : "");
    return true;
}

bool qvfr_off_reported() { return state.load(std::memory_order_acquire) != 0; }

bool qvfr_off_take_notice(QvfrOffNotice* out) {
    if (state.load(std::memory_order_acquire) != 2 || noticeTaken.load(std::memory_order_relaxed))
        return false;
    if (noticeTaken.exchange(true, std::memory_order_acq_rel))
        return false;
    if (out)
        *out = first;
    return true;
}

void qvfr_off_test_load(const wchar_t* ini) {
    if (!ini || !*ini)
        return;
    const int v = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"qvfr_off_test", 0, ini));
    if (!kDevBuild) {  // a release (nightly or stable): the switch is ignored, and the log says so once
        static std::atomic<bool> said{false};
        if (v > 0 && !said.exchange(true, std::memory_order_relaxed))
            logf("qvfr off test: [experiment] qvfr_off_test=%d ignored: only a core built from Sim-QVFR's source "
                 "(a development build) honours it",
                 v);
        return;
    }
    if (v <= 0 || v == testValue.load(std::memory_order_relaxed))  // (read again by load_experiment after an early load)
        return;
    testValue.store(v, std::memory_order_relaxed);
    if (v == 1)
        log_line("qvfr off test: [experiment] qvfr_off_test=1: the game's QVFR is refused at its start (development build)");
    else
        logf("qvfr off test: [experiment] qvfr_off_test=%d: the game's QVFR passes through %d s into the session's frames "
             "(development build)",
             v, v);
}

int qvfr_off_test_value() { return testValue.load(std::memory_order_relaxed); }

bool qvfr_off_test_start() { return testValue.load(std::memory_order_relaxed) == 1; }

bool qvfr_off_test_due() {
    if (testFired.load(std::memory_order_acquire))
        return true;
    const int v = testValue.load(std::memory_order_relaxed);
    if (v < 2)
        return false;
    const int64_t now = now_ms();
    int64_t start = testStartMs.load(std::memory_order_relaxed);
    if (start == 0) {
        int64_t zero = 0;
        if (testStartMs.compare_exchange_strong(zero, now, std::memory_order_relaxed))
            logf("qvfr off test: the clock started at the game's first gate; pass-through in %d s", v);
        return false;
    }
    if (now - start < static_cast<int64_t>(v) * 1000)
        return false;
    if (!testFired.exchange(true, std::memory_order_acq_rel))
        logf("qvfr off test: %d s passed: the game's QVFR passes through from now on", v);
    return true;
}

namespace {
std::mutex labelMutex;
std::wstring labelTitle, labelLine;
unsigned labelSeq = 0;

std::wstring wide(const char* utf8) {
    if (!utf8 || !*utf8)
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (n <= 1)
        return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w.data(), n);
    w.resize(static_cast<size_t>(n - 1));
    return w;
}
}  // namespace

void test_label_set(const char* title, const char* line) {
    std::wstring t = wide(title), l = wide(line);
    std::lock_guard guard(labelMutex);
    labelTitle = std::move(t);
    labelLine = std::move(l);
    ++labelSeq;
}

unsigned test_label_take(std::wstring& title, std::wstring& line) {
    std::lock_guard guard(labelMutex);
    title = labelTitle;
    line = labelLine;
    return labelSeq;
}

void qvfr_off_reset_for_tests() {
    state.store(0);
    noticeTaken.store(false);
    extraReports.store(0);
    first = {};
    testValue.store(0);
    testStartMs.store(0);
    testFired.store(false);
}

void qvfr_off_test_set_for_tests(int value, int64_t elapsedMs) {
    testValue.store(value);
    testFired.store(false);
    testStartMs.store(value >= 2 ? now_ms() - elapsedMs : 0);
    if (value >= 2 && elapsedMs == 0)
        testStartMs.store(0);  // the clock starts at the first gate, as in a launch
}

}  // namespace simqvfr::games
