// Offline check of a test run's own room measurements (games/acc/room_census.h): the census's counts (binds touching a
// target MVR wrote, write-then-read copy-backs, read-only depth, ACC's DLSS reads, the draws by kind) and the native room
// probe's (the eyes' viewports against the scene targets, top-left and the room beside them, grew or shrank over a launch).
#include <cstdio>
#include <string>

#include "games/acc/room_census.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

bool has(const std::string& s, const char* part) {
    const bool ok = s.find(part) != std::string::npos;
    if (!ok)
        std::printf("     missing \"%s\" in: %s\n", part, s.c_str());
    return ok;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    using namespace acc::room;
    {  // the census
        Census c;
        int depth = 0, gbuf = 0, colour = 0, other = 0;
        const TexInfo d{2080, 832, 19, 1}, g{2080, 832, 24, 1}, s{2080, 832, 26, 1};
        for (int frame = 0; frame < 2; ++frame) {
            c.frame_begin();
            c.bound(&depth, d, true, true);  // the prepass: MVR
            c.mvr_wrote(&depth, d, true);
            c.draw(true, false, false);
            c.bound(&gbuf, g, false, true);  // the base pass: MVR into the GBuffer, depth bound again
            c.bound(&depth, d, true, true);
            c.mvr_wrote(&gbuf, g, false);
            c.draw(true, false, false);
            c.read(&depth, false);  // a lighting pass reads depth (MVR's write: a copy back), depth read-only bound
            c.read(&gbuf, false);
            c.bound(&colour, s, false, true);
            c.bound(&depth, d, true, false);
            c.draw(false, true, false);
            c.read(&depth, false);  // read again, nothing written since: no copy back
            c.read(&colour, true);  // ACC's DLSS reads scene colour
            c.read(&other, false);  // never bound: not a target, not counted
            c.draw(false, false, false);
            c.draw(false, false, true);
        }
        const auto& t = c.targets();
        check(c.frames() == 2 && t.size() == 3, "two gate frames, three targets (a texture never bound isn't one)");
        const CensusTarget& td = t.at(&depth);
        check(td.binds == 6 && td.mvrSwitches == 4 && td.readOnlyBinds == 2,
              "depth: 3 binds a frame, 2 after MVR wrote it, 1 read-only");
        check(td.transitions == 2 && td.mvrTransitions == 2 && td.reads == 4,
              "depth: one write-then-read a frame (after MVR's write), the second read no copy");
        check(t.at(&colour).dlssReads == 2 && t.at(&gbuf).dlssReads == 0, "ACC's DLSS reads: scene colour only");
        const std::string line = c.line();
        check(has(line, "acc rt own room census: 2 gate frames; draws with the cut on 5.0 a frame: MVR 2.0, redrawn per eye "
                        "1.0, pair draws redrawn 1.0, neither 1.0; 3 targets (2 MVR wrote); write-then-read 3.0 a frame "
                        "(2.0 after an MVR write: own room's copy-backs)") &&
                  has(line, ": per target a frame: depth 2080x832 f19: binds 3.0 (touching MVR-written 2.0, read-only depth "
                            "1.0), clears 0.0, MVR draws 1.0, reads 2.0, write-then-read 1.0 (after MVR 1.0), ACC's DLSS reads no") &&
                  has(line, "2080x832 f26: binds 1.0") && has(line, "not seen: copies"),
              "the census line: draws by kind, the MVR-written targets first, per target a frame");
        c.window_reset();
        check(c.frames() == 0 && c.targets().empty(), "a new window starts empty");
    }
    {  // the native room probe: eyes 1000x800 side by side in 2048x1024 targets, then the targets made smaller
        NativeProbe p;
        int depth = 0, colour = 0, small = 0;
        const Viewport eyes[2] = {{0, 0, 1000, 800}, {1000, 0, 1000, 800}};
        const Viewport reflection[1] = {{0, 0, 2048, 512}};
        const auto frame = [&](const TexInfo& dt, const TexInfo& ct) {
            p.frame_begin();
            const ProbeTargetRef pass[2] = {{&colour, ct, false}, {&depth, dt, true}};
            for (int i = 0; i < 30; ++i)
                p.draw(pass, 2, eyes, 2, 2);
            p.draw(pass, 2, reflection, 1, 1);  // UE's planar reflection in the corner: all draws, not the eyes
            const ProbeTargetRef few[1] = {{&small, TexInfo{256, 256, 10, 1}, false}};
            for (int i = 0; i < 5; ++i)
                p.draw(few, 1, reflection, 1, 1);  // fewer than 20 draws: not a scene target
            p.frame_end();
        };
        frame({2048, 1024, 19, 1}, {2048, 1024, 26, 1});
        std::string line = p.line(300);
        check(has(line, "acc native room probe: frame 300, 1 sampled frames (one every 300); the eyes' viewports (two-eye "
                        "draws, the most common) [0,0 1000x800][1000,0 1000x800] in 30 of 30") &&
                  has(line, "depth 2048x1024 f19: 31 draws (30 two-eye), the eyes 0,0-2000,800, all draws 0,0-2048,800; "
                            "top-left yes, room right 48 px, below 224 px") &&
                  has(line, "2048x1024 f26: 31 draws") && line.find("256x256") == std::string::npos,
              "the probe line: the eyes' viewports, each scene target with the eyes' box, top-left and the room beside");
        frame({2048, 1024, 19, 1}, {2048, 1024, 26, 1});
        frame({1024, 512, 19, 1}, {1024, 512, 26, 1});  // made smaller (as a new launch at a smaller eye size would)
        frame({2048, 1024, 19, 1}, {2048, 1024, 26, 1});
        line = p.line(1200);
        check(has(line, "4 sampled frames") &&
                  has(line, "over the launch (each format's main scene target): depth f19 2048x1024, 1024x512 (grew 1, shrank 1); "
                            "f26 2048x1024, 1024x512 (grew 1, shrank 1)"),
              "over the launch: each format's sizes, grew and shrank counted");
        p.window_reset();
        check(has(p.line(1500), "in 0 of 0") && has(p.line(1500), "grew 1, shrank 1"),
              "a new window: the viewports counted afresh, the launch's sizes kept");
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
