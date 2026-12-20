// The SCS games' build check and fingerprint window (fingerprint.h): the exe hashed once on a thread of its own, the
// corner's first window of frames judged at its end, QVFR off for the rest of the process when a fingerprint fails on
// a build Sim-QVFR wasn't tested on.
#include "fingerprint.h"

#include <windows.h>
#include <winver.h>

#include <atomic>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "../../log.h"
#include "../../sha256_file.h"
#include "../game.h"
#include "../qvfr_off.h"

namespace scs {
namespace {

enum Build : int { kBuildPending = 0, kBuildTested = 1, kBuildUntested = 2 };

const simqvfr::games::GameInfo* game = nullptr;
std::atomic<int> build{kBuildPending};
std::atomic<bool> hashStarted{false};
std::atomic<bool> asUntested{false};                               // [experiment] scs_fingerprint_unverified=1
std::atomic<int> forced{static_cast<int>(fp::Fingerprint::none)};  // [experiment] scs_fingerprint_fail

// The render thread's (fingerprint_frame): one window per process.
bool started = false, done = false, waitSaid = false;
unsigned restarts = 0;
fp::Counts base;

// The exe's file version from its own resources ("1.62.3.2"; "unknown" without one): no version.dll needed.
std::string exe_version() {
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16));  // VS_VERSION_INFO, RT_VERSION
    HGLOBAL loaded = res ? LoadResource(nullptr, res) : nullptr;
    const auto* bytes = loaded ? static_cast<const uint8_t*>(LockResource(loaded)) : nullptr;
    const DWORD size = res ? SizeofResource(nullptr, res) : 0;
    for (DWORD at = 0; bytes && at + sizeof(VS_FIXEDFILEINFO) <= size; at += 4) {
        VS_FIXEDFILEINFO info;
        std::memcpy(&info, bytes + at, sizeof info);
        if (info.dwSignature != 0xFEEF04BD) continue;
        char text[48];
        std::snprintf(text, sizeof text, "%u.%u.%u.%u", HIWORD(info.dwFileVersionMS), LOWORD(info.dwFileVersionMS),
                      HIWORD(info.dwFileVersionLS), LOWORD(info.dwFileVersionLS));
        return text;
    }
    return "unknown";
}

void hash_exe() {
    const ULONGLONG t0 = GetTickCount64();
    std::vector<wchar_t> path(32768);
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    const std::string sha = n && n < path.size() ? simqvfr::sha256_file(path.data()) : std::string();
    const bool tested = !sha.empty() && game && simqvfr::games::supported_build(*game, sha);
    const bool judgedUntested = !tested || asUntested.load();
    const wchar_t* exe = n ? std::wcsrchr(path.data(), L'\\') : nullptr;
    simqvfr::logf("scs build: %ls sha256=%s version %s (%llu ms): %s", exe ? exe + 1 : L"(unknown exe)",
                  sha.empty() ? "(unreadable)" : sha.c_str(), exe_version().c_str(), GetTickCount64() - t0,
                  !tested ? "untested: QVFR runs while its fingerprints pass"
                  : !judgedUntested
                      ? "a build Sim-QVFR was tested on"
                      : "a build Sim-QVFR was tested on, judged as untested (scs_fingerprint_unverified=1)");
    build.store(judgedUntested ? kBuildUntested : kBuildTested, std::memory_order_release);
}

// The hash's own thread: it holds the module (the mod DLL) until it is done.
DWORD WINAPI hash_thread(void* module) {
    hash_exe();
    FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
}

std::string narrow(const wchar_t* text) {
    std::string out;
    for (const wchar_t* p = text; p && *p; ++p) out += *p < 128 ? static_cast<char>(*p) : '?';
    return out;
}

}  // namespace

void fingerprint_start(const simqvfr::games::GameInfo* info, const wchar_t* ini) {
    const bool untested = ini && GetPrivateProfileIntW(L"experiment", L"scs_fingerprint_unverified", 0, ini) != 0;
    wchar_t text[64] = L"";
    if (ini) GetPrivateProfileStringW(L"experiment", L"scs_fingerprint_fail", L"", text, 64, ini);
    const fp::Fingerprint f = fp::parse(narrow(text).c_str());
    asUntested.store(untested);
    forced.store(static_cast<int>(f));
    if (untested)
        simqvfr::log_line(
            "scs fingerprint: scs_fingerprint_unverified=1 (a test): a tested build is judged as an "
            "untested one (a failed fingerprint turns QVFR off)");
    if (text[0])
        simqvfr::logf("scs fingerprint: scs_fingerprint_fail=%ls (a test): %s", text,
                      f != fp::Fingerprint::none ? "that fingerprint fails at the window's end"
                                                 : "not a fingerprint's name, ignored (eye_pass, rules, eye_images)");
    if (hashStarted.exchange(true)) return;  // once per process
    game = info;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&hash_thread), &self);
    if (HANDLE t = self ? CreateThread(nullptr, 0, &hash_thread, self, 0, nullptr) : nullptr) {
        CloseHandle(t);
        return;
    }
    if (self) FreeLibrary(self);
    hash_exe();  // no thread: here (instance creation, not the render thread)
}

bool fingerprint_judging() {
    return !done;
}

bool fingerprint_frame(const fp::Counts& now, bool eligible) {
    if (done) return false;
    if (!eligible) {  // Stock, or the game's Scaling not 100%: QVFR is off for its own reason, nothing to judge
        if (started && restarts++ < 5)
            simqvfr::log_line(
                "scs fingerprint: the window starts again (QVFR off meanwhile: Stock, or the game's "
                "Scaling not 100%)");
        started = false;
        return false;
    }
    if (!started) {
        started = true;
        base = now;
        if (restarts == 0)
            simqvfr::logf(
                "scs fingerprint: judging the corner over its next %llu frames with the eyes in the corner (eye_pass, "
                "rules, eye_images; eye_pass gives up after %llu frames without them)",
                static_cast<unsigned long long>(fp::kWindowFrames),
                static_cast<unsigned long long>(fp::kEyePassGiveUpFrames));
        return false;
    }
    const fp::Counts w = fp::delta(now, base);
    if (!fp::window_done(w)) return false;
    const int b = build.load(std::memory_order_acquire);
    if (b == kBuildPending) {  // the exe's hash not in yet: the window runs on until it is
        if (!std::exchange(waitSaid, true))
            simqvfr::log_line("scs fingerprint: the window is over, the exe's hash not yet: judged once it is");
        return false;
    }
    done = true;
    const auto f = static_cast<fp::Fingerprint>(forced.load());
    const fp::Verdict v = fp::judge(w, f);
    const bool untested = b == kBuildUntested;
    const unsigned long long frames = w.frames;
    if (v.failed == fp::Fingerprint::none) {
        simqvfr::logf(
            "scs fingerprint: all passed over %llu frames with the eyes in the corner (%s) on %s build: "
            "QVFR stays on",
            static_cast<unsigned long long>(w.cornerFrames), v.detail.c_str(), untested ? "an untested" : "a tested");
        return false;
    }
    // A mismatch on a tested build is the expectation's mistake, not the game's (a forced failure still fails).
    if (!untested && v.failed != f) {
        simqvfr::logf(
            "scs fingerprint %s does NOT match on a tested build: %s (over %llu frames seen): the expectation is "
            "wrong, QVFR stays on. Please report this log.",
            fp::name(v.failed), v.detail.c_str(), frames);
        return false;
    }
    simqvfr::logf(
        "scs fingerprint %s FAILED: %s (over %llu frames seen): QVFR off for the rest of the session (the game's "
        "frames as it made them)",
        fp::name(v.failed), v.detail.c_str(), frames);
    const std::string shortName = narrow(game ? game->shortName : L"SCS");
    const std::string why = std::string("scs fingerprint ") + fp::name(v.failed) + " failed on " +
                            (untested ? "an untested " : "a tested ") + shortName +
                            " build (the log's 'scs fingerprint' line says why)";
    simqvfr::games::qvfr_off(simqvfr::games::QvfrOffReason::Rendering, why.c_str());
    return true;
}

}  // namespace scs
