// Offline replay of recorded ACC frames (tests/fixtures/acc-passes/*.txt: pass records as [experiment]
// acc_settings_trace=1 writes them to logs\captures\acc-passes-<frame>.txt) through the recognisers of
// games/acc/pass_classify.h (tests/acc_replay_kit.h): per fixture, every step of the focus views' chain must be claimed;
// it prints which steps were claimed and missed, each near miss's refusal, and whether the roles the live code wrote
// agree with the replay's. A capture of a setting that breaks the focus area becomes a fixture here (missing steps
// fail until the recognisers take it). With an argument: that folder's records instead (a run's logs\captures).
//
// Each fixture is replayed twice (phase 4, 2026-12-02):
//   - "as recorded": the fixes as the capture had them (real-*: the accset2 run, before acc_tone_no_gap_target and
//     acc_tone_single_claim existed). The captures of the settings that broke the focus area must show that break here:
//     AA at TAA misses its tone passes (ACC's final image two eyes wide with no gap), FSR takes two tone passes per eye.
//   - "fixes on": every fix on, as the package runs it: every chain step claimed, one tone pass per eye.
// Steps a setting removes from ACC's frame (no pass of that shape drawn) are listed per fixture, with the reason.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "acc_replay_kit.h"

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

std::string join(const std::vector<std::string>& v, const char* sep) {
    std::string s;
    for (const std::string& x : v)
        s += (s.empty() ? "" : sep) + x;
    return s.empty() ? "none" : s;
}

// What each real capture shows (by its name's start).
struct Expect {
    const char* prefix;
    std::vector<std::string> absent;  // steps ACC didn't draw at this setting (not misses)
    const char* why;
    bool brokenAsRecorded;  // the capture shows the break (missed tone passes or a double claim) before the fixes
};
const std::vector<Expect>& expectations() {
    static const std::vector<Expect> e = {
        // Effects below Epic (scene colour R11G11B10): no velocity pass and no reflection pass of its own drawn (every
        // velocity candidate is a translucency draw; the reflections go straight into scene colour)
        {"real-step3-", {"velocity", "trace"}, "Effects at Mid: ACC draws no velocity pass and no reflection target", false},
        {"real-step4-", {"velocity", "trace"}, "Effects at Low: ACC draws no velocity pass and no reflection target", false},
        {"real-step5-mirrors-", {"velocity", "trace"}, "Effects still below Epic in this capture (scene colour R11G11B10)", false},
        {"real-step6-taa-", {}, "", true},
        {"real-step8-fsr-", {}, "", true},
        {"real-step9-fsr-", {}, "", true},
    };
    return e;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    namespace fs = std::filesystem;
    const bool folderGiven = argc > 1;
    const fs::path dir = folderGiven ? fs::path(argv[1]) : fs::path(SIM_QVFR_ACC_PASS_FIXTURES);
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.is_regular_file(ec) && e.path().extension() == ".txt")
            files.push_back(e.path());
    std::sort(files.begin(), files.end());
    check(!files.empty(), "pass records found in " + dir.string() + " (" + std::to_string(files.size()) + ")");
    for (const fs::path& p : files) {
        acc_replay::Record rec;
        const std::string name = p.filename().string();
        if (!acc_replay::read_record(p.string(), rec)) {
            check(false, name + ": read");
            continue;
        }
        const Expect* ex = nullptr;
        for (const Expect& e : expectations())
            if (name.compare(0, std::strlen(e.prefix), e.prefix) == 0)
                ex = &e;
        std::printf("     %s: frame %llu, %zu passes, %zu settings\n", name.c_str(), static_cast<unsigned long long>(rec.frame),
                    rec.passes.size(), rec.settings.size());
        for (const bool fixesOn : {false, true}) {
            const acc_replay::Result r = acc_replay::replay(rec, fixesOn);
            const char* mode = fixesOn ? "fixes on" : "as recorded";
            std::vector<std::string> claimed, missed, absent;
            for (const std::string& s : acc_replay::steps())
                if (r.claimed.count(s))
                    claimed.push_back(s);
            for (const std::string& s : r.missed()) {
                if (ex && std::find(ex->absent.begin(), ex->absent.end(), s) != ex->absent.end())
                    absent.push_back(s);
                else
                    missed.push_back(s);
            }
            std::printf("       [%s] claimed: %s\n", mode, join(claimed, ", ").c_str());
            std::printf("       [%s] missed:  %s%s\n", mode, join(missed, ", ").c_str(),
                        absent.empty() ? "" : (" (not drawn at this setting: " + join(absent, ", ") + ")").c_str());
            std::printf("       [%s] tone passes taken: left %d, right %d\n", mode, r.toneClaims[0], r.toneClaims[1]);
            if (!fixesOn) {
                for (const std::string& x : r.refusals)
                    std::printf("       near miss: %s\n", x.c_str());
                for (const std::string& x : r.disagreements)
                    std::printf("       role: %s\n", x.c_str());
            }
            const bool whole = missed.empty() && r.double_claims() == 0;
            if (fixesOn || folderGiven || !ex || !ex->brokenAsRecorded) {
                check(missed.empty(), name + " [" + mode + "]: every chain step claimed (" + std::to_string(claimed.size()) +
                                          " of " + std::to_string(acc_replay::steps().size()) +
                                          (absent.empty() ? "" : ", " + std::string(ex->why)) + ")");
                check(r.double_claims() == 0, name + " [" + mode + "]: one tone pass per eye (" + std::to_string(r.toneClaims[0]) +
                                                  ", " + std::to_string(r.toneClaims[1]) + ")");
            } else {
                check(!whole, name + " [as recorded]: the break the capture was taken for shows before the fixes (missed: " +
                                  join(missed, ", ") + "; tone passes " + std::to_string(r.toneClaims[0]) + ", " +
                                  std::to_string(r.toneClaims[1]) + ")");
            }
            if (!fixesOn)
                check(r.agree == r.compared, name + ": the recorded roles agree with the replay's (" + std::to_string(r.agree) +
                                                 " of " + std::to_string(r.compared) + ")");
        }
    }
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
