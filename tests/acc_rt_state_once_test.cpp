// Offline check of acccpu3 change A's pure part (games/acc/rt_cpu.h StateMirror, [experiment] acc_rt_state_once): a
// model context, a game binding into it and the cut drawing through the mirror. After every cut draw the context must
// hold exactly what the old way binds for that draw (the cut's copy where it has one, the game's own elsewhere); after
// every put-back exactly the game's own. Scripted cases first (the game re-binding the very buffer it had in a slot
// holding the cut's, mid-run; ClearState; a draw reusing the state left), then a long random run of binds, draws and
// put-backs.
#include <cstdint>
#include <cstdio>
#include <string>

#include "games/acc/rt_cpu.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

constexpr int N = 8;
using Mirror = acc::rt::StateMirror<N>;

// Buffers are numbers: the game's 1..999; a "View" (one the cut copies) is a multiple of 3, its cut copy n + 1000.
const void* buf(uintptr_t n) { return reinterpret_cast<const void*>(n); }
uintptr_t num(const void* p) { return reinterpret_cast<uintptr_t>(p); }
const void* cut_of(const void* game) {
    const uintptr_t n = num(game);
    return n && n % 3 == 0 ? buf(n + 1000) : game;
}

struct Model {
    const void* ctx[2][N] = {};   // what the context holds
    const void* game[2][N] = {};  // the game's own (as bound: gb)
    const void* ctxView[32] = {};
    const void* gameView[32] = {};
    Mirror m;
    uint64_t sets = 0, oldSets = 0;
    void bind(int st, unsigned start, unsigned count, const void* const* items) {
        m.game_binds(st, start, count);  // (the bind hook: before the call goes on)
        for (unsigned k = 0; k < count && start + k < N; ++k)
            ctx[st][start + k] = game[st][start + k] = items[k];
    }
    void bind_views(unsigned start, unsigned count, const void* const* items) {
        m.game_binds_views(start, count);
        for (unsigned k = 0; k < count && start + k < 32; ++k)
            ctxView[start + k] = gameView[start + k] = items[k];
    }
    void clear_state() {
        m.cleared();
        for (auto& s : ctx)
            for (auto& p : s)
                p = nullptr;
        for (auto& s : game)
            for (auto& p : s)
                p = nullptr;
        for (int i = 0; i < 32; ++i)
            ctxView[i] = gameView[i] = nullptr;
    }
    // A cut draw: true when the context then holds the old way's binding in every slot and view
    bool draw() {
        bool same = true;
        for (int st = 0; st < 2; ++st) {
            const void* want[N];
            bool oldWay = false;
            for (int i = 0; i < N; ++i) {
                want[i] = cut_of(game[st][i]);
                oldWay = oldWay || want[i] != game[st][i];
            }
            oldSets += oldWay ? 2 : 0;
            const auto r = m.want_slots(st, want, game[st]);
            if (!r.empty()) {
                ++sets;
                for (int i = r.lo; i < r.hi; ++i)
                    ctx[st][i] = want[i];
            }
            for (int i = 0; i < N; ++i)
                same = same && ctx[st][i] == want[i];
        }
        for (int i = 0; i < 32; ++i) {  // views: the "fog" ones (multiples of 5) get the cut's
            const void* g = gameView[i];
            const void* want = g && num(g) % 5 == 0 ? buf(num(g) + 2000) : g;
            if (m.want_view(i, want, g)) {
                ++sets;
                ctxView[i] = want;
            }
            same = same && ctxView[i] == want;
        }
        return same;
    }
    // Something else reads the context: the game's own back; true when the context then holds only the game's
    bool put_back() {
        for (int st = 0; st < 2; ++st) {
            const auto r = m.put_back(st);
            for (int i = r.lo; i < r.hi; ++i)
                ctx[st][i] = game[st][i];
        }
        const uint32_t v = m.put_back_views();
        for (int i = 0; i < 32; ++i)
            if (v & (1u << i))
                ctxView[i] = gameView[i];
        bool same = !m.any();
        for (int st = 0; st < 2; ++st)
            for (int i = 0; i < N; ++i)
                same = same && ctx[st][i] == game[st][i];
        for (int i = 0; i < 32; ++i)
            same = same && ctxView[i] == gameView[i];
        return same;
    }
};

uint32_t rng = 12345;
uint32_t next(uint32_t n) {
    rng = rng * 1664525u + 1013904223u;
    return (rng >> 8) % n;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    {  // the span of a bind
        check(Mirror::span(1, 2, N) == 0x6u && Mirror::span(6, 5, N) == 0xC0u && Mirror::span(9, 1, N) == 0 &&
                  Mirror::span(0, 32, 32) == 0xFFFFFFFFu && Mirror::span(3, 0, N) == 0,
              "a bind's slots as a mask (clipped to the slots tracked)");
    }
    {  // scripted: the state left reused, the game re-binding the very buffer it had in a slot holding ours
        Model md;
        const void* vs[3] = {buf(3), buf(7), buf(9)};  // slots 0-2: two Views (3, 9: the cut's copies), one not
        md.bind(0, 0, 3, vs);
        const void* views[1] = {buf(10)};  // a fog view in t4
        md.bind_views(4, 1, views);
        check(md.draw(), "first draw: the context holds the old way's bindings");
        check(md.sets == 2, "first draw: one set for the constant buffers, one for the fog view");
        check(md.ctx[0][0] == buf(1003) && md.ctx[0][1] == buf(7) && md.ctx[0][2] == buf(1009),
              "the cut's copies in slots 0 and 2, the game's in 1");
        const uint64_t s1 = md.sets;
        check(md.draw() && md.sets == s1, "second draw, nothing bound between: nothing set (the state left reused)");
        const void* same[1] = {buf(9)};
        md.bind(0, 2, 1, same);  // the game re-binds the very buffer it had in slot 2 (ours there until now)
        check(md.ctx[0][2] == buf(9), "the game's re-bind put its own buffer in slot 2");
        check(md.draw(), "draw after the re-bind: the cut's copy is back in slot 2");
        check(md.sets == s1 + 1, "that took one set");
        const void* other[1] = {buf(7)};
        md.bind(0, 1, 1, other);  // a bind over a slot of the game's own (not ours): nothing to set again
        check(md.draw() && md.sets == s1 + 1, "a re-bind of a slot holding the game's own: nothing set");
        const void* newView[1] = {buf(11)};
        md.bind_views(4, 1, newView);  // the fog view replaced by a plain one: the game's own wanted there
        check(md.draw() && md.ctxView[4] == buf(11) && md.sets == s1 + 1,
              "a plain view bound over the fog view left: the game's there, nothing to set");
        check(md.put_back(), "put back: only the game's own in the context");
        check(md.draw(), "a draw after the put-back: the old way's bindings again");
        md.clear_state();
        check(!md.m.any() && md.put_back(), "ClearState: nothing of ours left, nothing to put back");
        check(md.draw(), "a draw after ClearState: the old way's (all unbound)");
    }
    {  // a long random run: binds (a third of them re-binding what's there), draws, put-backs, ClearState
        Model md;
        int drawWrong = 0, putWrong = 0;
        uint64_t draws = 0;
        for (int step = 0; step < 200000; ++step) {
            const uint32_t e = next(100);
            if (e < 40) {
                const int st = static_cast<int>(next(2));
                const unsigned start = next(N), count = 1 + next(3);
                const void* items[3];
                for (unsigned k = 0; k < 3; ++k) {
                    const unsigned i = start + k < N ? start + k : N - 1;
                    items[k] = next(3) == 0 ? md.game[st][i] : buf(next(12));  // (0: unbound)
                }
                md.bind(st, start, count, items);
            } else if (e < 48) {
                const unsigned start = next(32), count = 1 + next(4);
                const void* items[4];
                for (unsigned k = 0; k < 4; ++k)
                    items[k] = buf(next(16));
                md.bind_views(start, count, items);
            } else if (e < 90) {
                ++draws;
                drawWrong += md.draw() ? 0 : 1;
            } else if (e < 99) {
                putWrong += md.put_back() ? 0 : 1;
            } else {
                md.clear_state();
            }
        }
        check(drawWrong == 0, ("random run: every draw's context the old way's (" + std::to_string(draws) + " draws, " +
                               std::to_string(drawWrong) + " wrong)").c_str());
        check(putWrong == 0, "random run: every put-back left the game's own only");
        char t[160];
        std::snprintf(t, sizeof(t), "random run: fewer set calls than the old way's sets and put-backs (%llu against %llu)",
                      static_cast<unsigned long long>(md.sets), static_cast<unsigned long long>(md.oldSets));
        check(md.sets < md.oldSets, t);
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
