// Offline replay of recorded ACC frames (tests/fixtures/acc-passes/*.txt: pass records as [experiment]
// acc_settings_trace=1 writes them to logs\captures\acc-passes-<frame>.txt) through the recognisers of
// games/acc/pass_classify.h (tests/acc_replay_kit.h): per fixture, every step of the focus views' chain must be claimed;
// it prints which steps were claimed and missed, each near miss's refusal, and whether the roles the live code wrote
// agree with the replay's. A capture of a setting that breaks the focus area becomes a fixture here (missing steps
// fail until the recognisers take it). With an argument: that folder's records instead (a run's logs\captures).
#include <algorithm>
#include <cstdio>
#include <filesystem>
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

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    namespace fs = std::filesystem;
    const fs::path dir = argc > 1 ? fs::path(argv[1]) : fs::path(SIM_QVFR_ACC_PASS_FIXTURES);
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.is_regular_file(ec) && e.path().extension() == ".txt")
            files.push_back(e.path());
    std::sort(files.begin(), files.end());
    check(!files.empty(), "pass records found in " + dir.string() + " (" + std::to_string(files.size()) + ")");
    for (const fs::path& p : files) {
        acc_replay::Record rec;
        if (!acc_replay::read_record(p.string(), rec)) {
            check(false, p.filename().string() + ": read");
            continue;
        }
        const acc_replay::Result r = acc_replay::replay(rec);
        std::vector<std::string> claimed;
        for (const std::string& s : acc_replay::steps())
            if (r.claimed.count(s))
                claimed.push_back(s);
        const std::vector<std::string> missed = r.missed();
        std::printf("     %s: frame %llu, %zu passes, %zu settings\n", p.filename().string().c_str(),
                    static_cast<unsigned long long>(rec.frame), rec.passes.size(), rec.settings.size());
        std::printf("       claimed: %s\n", join(claimed, ", ").c_str());
        std::printf("       missed:  %s\n", join(missed, ", ").c_str());
        for (const std::string& x : r.refusals)
            std::printf("       near miss: %s\n", x.c_str());
        for (const std::string& x : r.disagreements)
            std::printf("       role: %s\n", x.c_str());
        check(missed.empty(), p.filename().string() + ": every chain step claimed (" + std::to_string(claimed.size()) + " of " +
                                  std::to_string(acc_replay::steps().size()) + ")");
        check(r.agree == r.compared, p.filename().string() + ": the recorded roles agree with the replay's (" +
                                         std::to_string(r.agree) + " of " + std::to_string(r.compared) + ")");
    }
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
