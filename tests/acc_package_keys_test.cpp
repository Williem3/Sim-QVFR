// A test package's ACC keys as the game reads them. The launcher started with -acc makes this launch's settings from
// the package root's sim-qvfr.ini (launcher/settings.h launch_game_settings: the ini itself when its [launcher] game is
// acc, else that ini with ACC's per-game keys, its sizes, applied; [experiment] keys come from the root ini alone) and
// copies them into logs\run-*\sim-qvfr.ini, which the game's layer reads (api_focus_config). Why: an [experiment] key
// written only into games\acc\sim-qvfr-acc.ini (the per-game copy, which a launch never reads for [experiment]) once
// left a test run with the key off while the read-back said it was on. (recon: acc/settings-resilience)
//   - without arguments: a package made here, the key in the per-game copy only (must be found missing), then in the
//     root ini too (found as required);
//   - with a package folder (sim_qvfr_tests.exe acc_package_keys_test <folder>): that package's steps files' "require:"
//     lines checked against what its launch would hand the game.
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "launcher/settings.h"

namespace fs = std::filesystem;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}
std::string narrow(const std::wstring& w) {
    std::string s;
    for (const wchar_t c : w)
        s += c < 128 ? static_cast<char>(c) : '?';
    return s;
}
std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\t'))
        s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t'))
        ++a;
    return s.substr(a);
}

// The steps files' "require: key=value, ..." lines (as settings_trace parse_requires reads them).
std::vector<std::pair<std::string, std::string>> requires_of(const fs::path& folder) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const char* name : {"acc-settings-steps.txt", "acc-settings-steps-launch2.txt", "acc-settings-steps-launch3.txt"}) {
        std::ifstream in(folder / L"games" / L"acc" / name);
        std::string line;
        while (std::getline(in, line)) {
            line = trim(line);
            if (line.rfind("require:", 0) != 0)
                continue;
            std::stringstream ss(line.substr(8));
            std::string item;
            while (std::getline(ss, item, ',')) {
                const size_t eq = item.find('=');
                if (eq != std::string::npos)
                    out.emplace_back(trim(item.substr(0, eq)), trim(item.substr(eq + 1)));
            }
        }
    }
    return out;
}

// What a launch of the package's ACC hands the game: the launcher's launch settings, copied as the run folder's ini.
// Each required key read from that copy as the game reads it. Empty: all as required; else what isn't.
std::string launch_check(const fs::path& folder, std::string& read) {
    const fs::path root = folder / L"sim-qvfr.ini";
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const fs::path launch = fs::path(tmp) / (L"sqvfr-keys-launch-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
    const fs::path run = fs::path(tmp) / (L"sqvfr-keys-run-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
    if (!simqvfr::launcher::launch_game_settings(root.wstring(), L"acc", launch.wstring()))
        return "the launch settings could not be made from " + narrow(root.wstring());
    CopyFileW(launch.c_str(), run.c_str(), FALSE);  // (the launcher's copy into logs\run-*\sim-qvfr.ini)
    std::string bad;
    for (const auto& [key, want] : requires_of(folder)) {
        wchar_t v[64] = {};
        const std::wstring wk(key.begin(), key.end());
        GetPrivateProfileStringW(L"experiment", wk.c_str(), L"(not set)", v, 64, run.c_str());
        const std::string got = narrow(v);
        read += (read.empty() ? "" : ", ") + key + "=" + got;
        if (got != want)
            bad += (bad.empty() ? "" : "; ") + key + " is " + got + " (wanted " + want + ")";
    }
    DeleteFileW(launch.c_str());
    DeleteFileW(run.c_str());
    return bad;
}

void write(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 2 && std::string(argv[2]) == "defaults") {  // a normal package: the fixes ON by their defaults
        const fs::path folder = argv[1];
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path launch = fs::path(tmp) / (L"sqvfr-keys-defaults-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
        check(simqvfr::launcher::launch_game_settings((folder / L"sim-qvfr.ini").wstring(), L"acc", launch.wstring()),
              "the launch settings made from the package's sim-qvfr.ini");
        // each fix as api_focus_config / the adapter read it: the key's value, else its default (1)
        std::string line;
        bool allOn = true;
        for (const wchar_t* k : {L"acc_scene_colour_any_format", L"acc_tone_any_final_format", L"acc_tone_no_gap_target",
                                 L"acc_tone_single_claim", L"acc_room_no_dlss", L"acc_cut_uv_rewrite", L"acc_mirror_stale_view",
                                 L"acc_dlaa_output_format"}) {
            wchar_t v[32] = {};
            GetPrivateProfileStringW(L"experiment", k, L"(absent: default 1)", v, 32, launch.c_str());
            const int on = GetPrivateProfileIntW(L"experiment", k, 1, launch.c_str());
            allOn = allOn && on != 0;
            line += (line.empty() ? "" : ", ") + narrow(k) + "=" + narrow(v);
        }
        const int trace = GetPrivateProfileIntW(L"experiment", L"acc_settings_trace", 0, launch.c_str()),
                  steps = GetPrivateProfileIntW(L"experiment", L"acc_settings_steps", 0, launch.c_str()),
                  ab = GetPrivateProfileIntW(L"experiment", L"acc_settings_ab_seconds", 0, launch.c_str());
        DeleteFileW(launch.c_str());
        std::printf("     %s: %s; acc_settings_trace=%d acc_settings_steps=%d acc_settings_ab_seconds=%d\n", argv[1], line.c_str(), trace,
                    steps, ab);
        check(allOn, "every settings resilience fix resolves ON for the game");
        check(!trace && !steps && !ab, "the trace, the guided steps and the A/B off");
        std::printf("%s (%d failed)\n", failures ? "FAILED" : "passed", failures);
        return failures ? 1 : 0;
    }
    if (argc > 1) {  // a package
        const fs::path folder = argv[1];
        const auto req = requires_of(folder);
        std::string read;
        const std::string bad = launch_check(folder, read);
        std::printf("     %s: the steps files require %zu keys; the launch hands the game: %s\n", argv[1], req.size(), read.c_str());
        check(!req.empty(), "the package's steps files have require lines");
        check(bad.empty(), "every required key reaches the game" + (bad.empty() ? std::string() : ": " + bad));
        std::printf("%s (%d failed)\n", failures ? "FAILED" : "passed", failures);
        return failures ? 1 : 0;
    }
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const fs::path pkg = fs::path(tmp) / (L"sqvfr-keys-package-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(pkg, ec);
    write(pkg / L"games" / L"acc" / L"acc-settings-steps.txt",
          "require: acc_cut_uv_rewrite=1, acc_mirror_stale_view=1\r\nBaseline | Just drive | norestore | nochange\r\n");
    // a test run's package: the key in the per-game copy only
    write(pkg / L"sim-qvfr.ini", "[launcher]\r\ngame=acc\r\n[experiment]\r\nmode=views4\r\nacc_api_focus=1\r\n");
    write(pkg / L"games" / L"acc" / L"sim-qvfr-acc.ini",
          "[experiment]\r\nacc_api_focus=1\r\nacc_cut_uv_rewrite=1\r\nacc_mirror_stale_view=1\r\n");
    {
        std::string read;
        const std::string bad = launch_check(pkg, read);
        std::printf("     the keys in the per-game copy only: the launch hands the game %s\n", read.c_str());
        check(!bad.empty(), "accset5's mistake found: a key in games\\acc\\sim-qvfr-acc.ini only never reaches the game (" + bad + ")");
    }
    // the root ini (as the package step writes it now)
    write(pkg / L"sim-qvfr.ini", "[launcher]\r\ngame=acc\r\n[experiment]\r\nmode=views4\r\nacc_api_focus=1\r\nacc_cut_uv_rewrite=1\r\n"
                                 "acc_mirror_stale_view=1\r\n");
    {
        std::string read;
        const std::string bad = launch_check(pkg, read);
        check(bad.empty(), "the keys in the root sim-qvfr.ini reach the game (" + read + ")");
    }
    // a root ini whose last game was another: ACC's launch still reads the root's [experiment] keys
    write(pkg / L"sim-qvfr.ini", "[launcher]\r\ngame=lmu\r\n[experiment]\r\nmode=views4\r\nacc_api_focus=1\r\nacc_cut_uv_rewrite=1\r\n"
                                 "acc_mirror_stale_view=1\r\n");
    {
        std::string read;
        const std::string bad = launch_check(pkg, read);
        check(bad.empty(), "with another game last in the launcher, ACC's launch still has the root's keys (" + read + ")");
    }
    fs::remove_all(pkg, ec);
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
