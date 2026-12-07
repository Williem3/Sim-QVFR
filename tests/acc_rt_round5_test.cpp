// Offline check of round 5's pure parts (games/acc/rt_cpu.h, acccpu2): the A/B's three phases and which cuts each runs,
// the held cache (rt::HeldCache: an entry holds its object, so its address can't be handed to another object while the
// entry answers; let go by age, all at clear), the layout entry's four-words compare (rt::dirty_words against the
// word-by-word loop on random contents, timed), the load buckets (rt::LoadBuckets: buckets, the 95th percentile, the
// share over the pace) and the round 5 self-check (rt::round5_test_problems).
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "games/acc/rt_cpu.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

// A COM-like object counting its references (AddRef/Release as ID3D11ShaderResourceView's)
struct FakeView {
    long refs = 1;
    unsigned long AddRef() { return static_cast<unsigned long>(++refs); }
    unsigned long Release() { return static_cast<unsigned long>(--refs); }
};

// The word-by-word compare as scan_layout made it before acc_rt_layout_fast
int dirty_scalar(const uint32_t* a, const uint32_t* b, size_t n, size_t most, std::vector<uint32_t>& dirty) {
    dirty.clear();
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i]) {
            if (dirty.size() >= most)
                return -1;
            dirty.push_back(static_cast<uint32_t>(i));
        }
    return static_cast<int>(dirty.size());
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    using namespace acc::rt;
    // The phases (acccpu3): round 5 in all three; fog keep from phase 1; state once in phase 2
    for (int ph = 0; ph < 3; ++ph)
        check(round5_phase(ph).cuts && round5_phase(ph).round5, "every phase runs the cuts and round 5");
    check(!round5_phase(0).fogKeep && !round5_phase(0).stateOnce, "phase 0 \"Round 5 (cut)\": fog keep and state once off");
    check(round5_phase(1).fogKeep && !round5_phase(1).stateOnce, "phase 1 \"plus fog keep\": fog keep on, state once off");
    check(round5_phase(2).fogKeep && round5_phase(2).stateOnce, "phase 2 \"plus state once\": both on");
    check(std::string(round5_phase_name(0)) == "Round 5 (cut)" && std::string(round5_phase_name(1)) == "plus fog keep" &&
              std::string(round5_phase_name(2)) == "plus state once",
          "the phases' names");
    check(round5_fix_in_phase(0, 0) && round5_fix_in_phase(4, 1) && !round5_fix_in_phase(5, 0) && round5_fix_in_phase(5, 1) &&
              !round5_fix_in_phase(6, 1) && round5_fix_in_phase(6, 2),
          "each fix's phases");
    {  // the A/B's clock at 10 s a phase, three phases
        AbClock c;
        c.phases = kRound5Phases;
        c.phaseMs = kRound5PhaseMs;
        bool sw = false;
        const int p0 = c.at(1000, sw);
        const bool s0 = sw;
        const int p1 = c.at(1000 + 10001, sw);
        const int p2 = c.at(1000 + 20001, sw);
        const int p3 = c.at(1000 + 30001, sw);
        check(p0 == 0 && s0 && p1 == 1 && p2 == 2 && p3 == 0 && sw, "the clock: 0, 1, 2, then 0 again, 10 s each");
    }
    {  // the held cache
        FakeView a, b;
        HeldCache<FakeView, int> cache;
        cache.insert(&a, 7, 1);
        check(a.refs == 2, "an entry holds its object (AddRef once)");
        cache.insert(&a, 8, 2);
        check(a.refs == 2 && *cache.find(&a, 3) == 8, "made again: the same hold, the new answer");
        cache.insert(&b, 1, 3);
        check(cache.size() == 2 && b.refs == 2, "a second object held");
        // a used at 3 (find), b at 3: nothing older than 3 - 2
        check(cache.evict_older(5, 2) == 0 && a.refs == 2, "nothing let go while used within `keep` frames");
        cache.find(&a, 10);
        check(cache.evict_older(10, 2) == 1 && b.refs == 1 && a.refs == 2 && !cache.find(&b, 10),
              "an entry unused for longer let go (Release), the other kept");
        cache.clear();
        check(a.refs == 1 && cache.size() == 0, "clear lets every object go");
    }
    {  // dirty_words against the word-by-word loop
        std::mt19937 rng(5);
        bool same = true;
        unsigned cases = 0, gaveUp = 0;
        for (int t = 0; t < 4000; ++t) {
            const size_t n = 1 + rng() % 1500;
            std::vector<uint32_t> a(n), b(n);
            for (size_t i = 0; i < n; ++i)
                a[i] = b[i] = rng();
            const unsigned changes = rng() % (t % 3 == 0 ? n + 1 : 12);
            for (unsigned k = 0; k < changes; ++k)
                b[rng() % n] ^= 1u << (rng() % 32);
            const size_t most = t % 5 == 0 ? rng() % 8 : n / 4;
            std::vector<uint32_t> d1, d2;
            const int r1 = dirty_scalar(a.data(), b.data(), n, most, d1);
            const int r2 = dirty_words(a.data(), b.data(), n, most, d2);
            gaveUp += r1 < 0 ? 1 : 0;
            ++cases;
            if (r1 != r2 || (r1 >= 0 && d1 != d2))
                same = false;
        }
        char line[160];
        std::snprintf(line, sizeof(line), "dirty_words: the same answer and indices as the word-by-word loop (%u cases, %u "
                      "gave up)", cases, gaveUp);
        check(same && gaveUp > 0, line);
        // Timed (printed): a car's 2-4 KB parameter buffer, a few floats changed since the last scan
        for (const size_t n : {512u, 1024u, 4096u}) {
            std::vector<uint32_t> a(n), b(n), d;
            for (size_t i = 0; i < n; ++i)
                a[i] = b[i] = rng();
            for (int k = 0; k < 24; ++k)
                b[rng() % n] ^= 1;
            const int reps = 20000;
            volatile int sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            for (int r = 0; r < reps; ++r)
                sink = sink + dirty_scalar(a.data(), b.data(), n, n / 4, d);
            const auto t1 = std::chrono::steady_clock::now();
            for (int r = 0; r < reps; ++r)
                sink = sink + dirty_words(a.data(), b.data(), n, n / 4, d);
            const auto t2 = std::chrono::steady_clock::now();
            std::printf("timing: %zu floats, 24 changed: word by word %.3f us, dirty_words %.3f us a compare\n", n,
                        std::chrono::duration<double, std::micro>(t1 - t0).count() / reps,
                        std::chrono::duration<double, std::micro>(t2 - t1).count() / reps);
        }
    }
    {  // the load buckets
        LoadBuckets lb;
        check(LoadBuckets::bucket_of(0) == 0 && LoadBuckets::bucket_of(599) == 0 && LoadBuckets::bucket_of(600) == 1 &&
                  LoadBuckets::bucket_of(1199) == 2 && LoadBuckets::bucket_of(1500) == 4 && LoadBuckets::bucket_of(99999) == 4,
              "the buckets' edges: <600, 600-900, 900-1200, 1200-1500, 1500+");
        for (int i = 0; i < 100; ++i)  // 1000 draws: 95 frames at 20 ms, 5 at 30 ms
            lb.add(1000, i < 95 ? 20.0 : 30.0, 4.0);
        const LoadBuckets::Bucket& x = lb.b[2];
        check(x.frames == 100 && x.over == 5, "frames and those over 27.8 ms counted");
        check(LoadBuckets::p95(x) == 20.25, "the 95th percentile: the 95th frame's bin's upper edge (20.25 ms)");
        lb.add(1000, 30.0, 4.0);
        check(LoadBuckets::p95(lb.b[2]) == 30.25, "one more slow frame: the 95th percentile the slow frames' bin");
        const std::string t = lb.text();
        check(t.find("900-1200 draws: 101 frames") != std::string::npos && t.find("<600") == std::string::npos,
              ("the line: buckets without frames left out: " + t).c_str());
        lb.clear();
        check(lb.text() == "no frames", "cleared");
    }
    {  // the self-check
        Round5TestFacts f;
        f.abMode = 3;
        f.dlss = f.checkOn = true;
        for (int k = 0; k < Round5TestFacts::kFixes; ++k)
            f.keys[k] = k != 2;
        check(round5_test_problems(f).empty(), "static: valid with acc_rt_ab=3, DLSS, the check, the keys (upload_ring left out)");
        f.full = true;
        f.multiView = true;
        f.phasesDone = 7;
        f.checked = 10;
        for (int ph = 0; ph < 3; ++ph) {
            f.gates[ph] = 4;
            f.exact[ph] = 100;
        }
        for (int ph = 0; ph < 3; ++ph)
            for (int k = 0; k < Round5TestFacts::kFixes; ++k)
                f.uses[ph][k] = k != 2 && k != 5 && round5_fix_in_phase(k, ph) ? 50 : 0;
        check(round5_test_problems(f).empty(),
              "whole: valid with every phase's gates and exact compares, each fix in its phases (fog_twin_keep unused: valid)");
        Round5TestFacts g = f;
        g.exact[1] = 0;
        check(round5_test_problems(g).find("no exact compare in \"plus fog keep\"") != std::string::npos,
              "a phase without an exact compare: INVALID");
        g = f;
        g.gates[0] = 0;
        check(round5_test_problems(g).find("no light gate in \"Round 5 (cut)\"") != std::string::npos,
              "a phase without a light gate: INVALID");
        g = f;
        g.uses[1][4] = 0;
        check(round5_test_problems(g).find("acc_rt_layout_fast didn't run in \"plus fog keep\"") != std::string::npos,
              "a round 5 fix unused in one of its phases: INVALID");
        g = f;
        g.uses[1][6] = 3;
        check(round5_test_problems(g).find("acc_rt_state_once ran in \"plus fog keep\"") != std::string::npos,
              "state_once used outside \"plus state once\": INVALID");
        g = f;
        g.uses[2][6] = 0;
        check(round5_test_problems(g).find("acc_rt_state_once didn't run in \"plus state once\"") != std::string::npos,
              "state_once unused in its phase: INVALID");
        g = f;
        g.keys[6] = false;
        check(round5_test_problems(g).find("acc_rt_state_once=0") != std::string::npos, "state_once off: INVALID");
        g = f;
        g.uses[0][5] = 2;
        check(round5_test_problems(g).find("acc_rt_fog_twin_keep ran in \"Round 5 (cut)\"") != std::string::npos,
              "fog_twin_keep used in \"Round 5 (cut)\": INVALID");
        g = f;
        g.keys[5] = false;
        check(round5_test_problems(g).find("acc_rt_fog_twin_keep=0") != std::string::npos, "fog_twin_keep off: INVALID");
        g = f;
        g.abMode = 1;
        check(round5_test_problems(g).find("acc_rt_ab is not 3") != std::string::npos, "another A/B: INVALID");
        // acc_rt_ab=4 (steady): only "plus state once" ran, all session; the other phases' empty records aren't asked for
        Round5TestFacts s = f;
        s.steady = true;
        s.phasesDone = 4;
        for (int ph = 0; ph < 2; ++ph) {
            s.gates[ph] = s.exact[ph] = 0;
            for (int k = 0; k < Round5TestFacts::kFixes; ++k)
                s.uses[ph][k] = 0;
        }
        check(round5_test_problems(s).empty(), "steady: valid with only \"plus state once\" run, its gates and compares");
        g = s;
        g.gates[2] = 0;
        check(round5_test_problems(g).find("no light gate in \"plus state once\"") != std::string::npos,
              "steady without a light gate: INVALID");
        g = s;
        g.exact[2] = 0;
        check(round5_test_problems(g).find("no exact compare in \"plus state once\"") != std::string::npos,
              "steady without an exact compare: INVALID");
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
