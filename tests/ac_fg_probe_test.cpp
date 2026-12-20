// Assetto Corsa's mod 0.9.5, the frame generation probe's pure parts (src/games/ac/mod_fg_probe_logic.h): the previous
// camera judged against the same eye's view x projection of the frame before in both orders of the product (a stored
// transpose finds the other order), not against the other eye's or its own current one; the draw keys' stability and
// motion over frames; the UI target's test. 0.9.10: the HUD draw watched over a whole session (it appears, goes, comes
// back as another draw reading another target; the summaries, the change lines and their cap), the census frames it
// schedules (after the HUD goes, 600 scene frames later, none by scene frame 600, at most 4), and a census's lines.
#include <cstring>
#include <string>
#include <vector>

#include "games/ac/mod_fg_probe_logic.h"
#include "test_util.h"

using namespace acmod;

namespace {

void matrix(float (&m)[16], float seed) {
    for (int i = 0; i < 16; ++i)
        m[i] = std::sin(seed * (i + 1)) * (i % 5 == 0 ? 2.0f : 1.0f);
}

FgCamera camera(uint64_t frame, float seed, bool transposedOrder, const FgCamera* before) {
    FgCamera c;
    c.valid = true;
    c.frame = frame;
    matrix(c.view, seed);
    matrix(c.proj, seed + 0.37f);
    if (before) {
        if (transposedOrder)
            fg_mul(before->proj, before->view, c.prev);
        else
            fg_mul(before->view, before->proj, c.prev);
    }
    return c;
}

void prev_camera() {
    for (int order = 0; order < 2; ++order) {
        FgCameraStats s;
        FgCamera last[2];
        for (uint64_t f = 1; f <= 40; ++f) {
            FgCamera now[2];
            for (int e = 0; e < 2; ++e)
                now[e] = camera(f, 0.1f * f + e, order == 1, last[e].valid ? &last[e] : nullptr);
            for (int e = 0; e < 2; ++e)
                fg_camera_add(s, now[e], last[e], last[1 - e]);
            last[0] = now[0];
            last[1] = now[1];
        }
        const std::string l = fg_camera_text(s);
        const uint64_t matched = order ? s.samePV : s.sameVP, other = order ? s.sameVP : s.samePV;
        check(s.pairs == 78 && matched == 78 && other == 0 && s.otherEye == 0 && s.current == 0 && s.filled == 78 &&
                  l.find(order ? "order=projection_x_view" : "order=view_x_projection") != std::string::npos &&
                  l.find("same_eye_prev=100.0") != std::string::npos,
              l.c_str());
    }
    // A wrong pairing: the prev the other eye's matrix of the frame before; and a prev that is the current camera's.
    FgCameraStats s;
    FgCamera b0 = camera(1, 0.5f, false, nullptr), b1 = camera(1, 1.5f, false, nullptr);
    FgCamera n0 = camera(2, 0.9f, false, &b1);
    fg_camera_add(s, n0, b0, b1);
    FgCamera n1 = camera(2, 1.9f, false, nullptr);
    fg_mul(n1.view, n1.proj, n1.prev);
    fg_camera_add(s, n1, b1, b0);
    check(s.pairs == 2 && s.sameVP == 0 && s.otherEye == 1 && s.current == 1,
          "prev camera: the other eye's pairing and the current camera's are told apart");
    FgCamera z;
    z.valid = true;
    float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    check(!fg_filled(z.prev) && !fg_filled(id) && fg_filled(n0.prev), "prev camera: zero and identity aren't filled");
}

void keys() {
    FgKeys k;
    FgDrawKey a, b, c;
    a.vb = 1;
    a.count = 30;
    b.vb = 2;
    b.count = 60;
    c = a;
    c.eye = 1;
    const float w1[16] = {1}, w2[16] = {2};
    const uint64_t h1 = fg_world_hash(w1), h2 = fg_world_hash(w2);
    k.draw(a, h1);
    k.draw(b, h1);
    k.frame_end();  // frame 1: 2 keys, none before
    k.draw(a, h1);  // the same
    k.draw(b, h2);  // moved
    k.draw(c, h1);  // new (the other eye's)
    k.frame_end();  // frame 2: 3 keys, 2 stable, 1 moved
    check(k.frames == 2 && k.keys == 5 && k.stable == 2 && k.moved == 1 && h1 != h2,
          "draw keys: keys a frame, those seen the frame before, those whose world moved");
    FgObjects o;
    o.frames = 2;
    o.sceneDraws = 10;
    o.withObject = 8;
    o.readable = 6;
    o.slotCount[1] = 8;
    const std::string l = fg_objects_text(o, k);
    check(l.find("ac probe: framegen: objects: scene_draws=5.0 per_object=4.0 readable=3.0") != std::string::npos &&
              l.find("keys=2.5 stable=40.0 moved=50.0") != std::string::npos && l.find("slot=1 ") != std::string::npos,
          l.c_str());
}

void ui_target() {
    check(fg_ui_target(28, 1, true, 3840, 2160, 2016, 2208) && fg_ui_target(87, 1, true, 1920, 1080, 2016, 2208),
          "hud: the 3840x2160 R8G8B8A8 (and a B8G8R8A8) render target is the UI target");
    check(!fg_ui_target(28, 4, true, 3840, 2160, 2016, 2208) && !fg_ui_target(10, 1, true, 3840, 2160, 2016, 2208) &&
              !fg_ui_target(28, 1, false, 3840, 2160, 2016, 2208) && !fg_ui_target(28, 1, true, 2016, 2208, 2016, 2208) &&
              !fg_ui_target(28, 1, true, 512, 512, 2016, 2208),
          "hud: not multisampled, a float target, a plain texture, the eye's own size or a small one");
}

// A session as the mod plays it: at each frame's start a census armed if due; at its end the watch moved on, the
// census (if armed and eye 0 drew) taken. Returns the lines said; `censusAt` the scene frames censuses were taken at.
struct Played {
    std::vector<std::string> lines;
    std::vector<uint64_t> censusAt;
    uint32_t summaries = 0;
};
template <class F>
Played play(FgHudWatch& w, uint64_t frames, F&& seen) {
    Played p;
    for (uint64_t f = 0; f < frames; ++f) {
        const FgCensusPick pick = fg_census_pick(w);
        const FgHudSeen s = seen(f);
        const FgHudStep st = fg_hud_step(w, s, 3, 1000 + f);
        if (!st.line.empty()) p.lines.push_back(st.line);
        if (st.summary) {
            ++p.summaries;
            p.lines.push_back(fg_hud_summary(w, "ui_mask: test", 3, 1000 + f, "every 600 scene frames"));
        }
        if (pick.due && s.scene) {
            p.censusAt.push_back(w.sceneFrames - 1);
            p.lines.push_back("census: " + pick.why);
            fg_census_taken(w, pick);
        }
    }
    return p;
}

FgHudSeen hud(bool found, uint64_t ps, uint32_t w, uint32_t h, uint32_t format, uint64_t index) {
    FgHudSeen s;
    s.scene = true;
    s.found = found;
    s.draws = 951;
    if (found) {
        s.ps = ps;
        s.psHash = true;
        s.w = w;
        s.h = h;
        s.format = format;
        s.index = index;
        s.eye1 = true;
    }
    return s;
}

bool has(const std::vector<std::string>& lines, const std::string& part, size_t* count = nullptr) {
    size_t n = 0;
    for (const std::string& l : lines) n += l.find(part) != std::string::npos;
    if (count) *count = n;
    return n > 0;
}

void hud_watch() {
    // The HUD draw (ps A on the 3840x2160 UI target) for 703 scene frames, then gone; from scene frame 1500 another
    // draw (ps B) reading a 1920x1080 B8G8R8A8 target; 2000 scene frames, a frame without scene draws every 7th.
    FgHudWatch w;
    uint64_t scene = 0;
    const Played p = play(w, 2300, [&](uint64_t f) {
        if (f % 7 == 6) return FgHudSeen();  // (no scene draw of eye 0: not counted)
        const uint64_t at = scene++;
        return at < 703    ? hud(true, 0xA, 3840, 2160, 28, 950)
               : at < 1500 ? hud(false, 0, 0, 0, 0, 0)
                           : hud(true, 0xB, 1920, 1080, 87, 400);
    });
    for (const std::string& l : p.lines) std::printf("    %s\n", l.c_str());
    check(has(p.lines,
              "ac probe: framegen: hud draw appears (session 3, frame 1000, scene frame 0): ps=hash:000000000000000a "
              "reading a 3840x2160 format 28 UI target, scene draw 950 of 951, eye 1 too; before it none this "
              "session"),
          "the watch: the HUD draw's first appearance said, with its shader, target and place");
    check(has(p.lines, "hud draw gone (session 3, frame ") &&
              has(p.lines, "scene frame 703): no scene draw of eye 0 reads a UI-like target") &&
              has(p.lines, "after 703 scene frames with it (ps=hash:000000000000000a"),
          "the watch: its going said at scene frame 703, after 703 frames with it");
    check(has(p.lines,
              "scene frame 1500): ps=hash:000000000000000b reading a 1920x1080 format 87 UI target, scene draw 400 "
              "of 951, eye 1 too; before it none for 797 scene frames; before that ps=hash:000000000000000a"),
          "the watch: a second kind of UI draw reading another target: said as a new draw, the old one named");
    check(p.censusAt.size() == 3 && p.censusAt[0] == 704 && p.censusAt[1] == 1305 && p.censusAt[2] == 1500 &&
              has(p.lines, "census: the HUD draw gone since scene frame 703") &&
              has(p.lines, "census: 600 scene frames after the census of the HUD draw's going") &&
              has(p.lines, "census: fixed at scene frame 1500 of steady driving, the HUD draw gone"),
          "the censuses: the first scene frame after it went (704), 600 scene frames after that one (1305), and the "
          "fixed one of steady driving (1500)");
    size_t summaries = 0;
    check(has(p.lines, "ac probe: framegen: hud watch (session 3, ", &summaries) && summaries == 3 &&
              p.summaries == 3 &&
              has(p.lines,
                  "scene frame 600, every 600 scene frames): hud_frames=600/600 (last 600: 600) eye1_frames=600 "
                  "present=1 last: ps=hash:000000000000000a") &&
              has(p.lines, "scene frame 1200, every 600 scene frames): hud_frames=703/1200 (last 600: 103) ") &&
              has(p.lines, "ui_mask: test"),
          "the summaries: every 600 scene frames, the HUD frames of the session and of the last 600, the mask's text");
    const std::string end = fg_hud_summary(w, "ui_mask: test", 3, 9999, "at the session's end");
    check(end.find("scene frame 1972, at the session's end): hud_frames=1175/1972 ") != std::string::npos &&
              end.find("present=1 last: ps=hash:000000000000000b") != std::string::npos &&
              end.find("changes=3 censuses=3") != std::string::npos,
          ("the session's end summary: " + end).c_str());

    // No HUD draw all session: a census at scene frame 600, said why; and no line of a change.
    FgHudWatch none;
    const Played q = play(none, 1300, [&](uint64_t) { return hud(false, 0, 0, 0, 0, 0); });
    check(q.censusAt.size() == 1 && q.censusAt[0] == 600 &&
              has(q.lines, "census: no HUD draw seen in the session's first 600 scene frames") &&
              !has(q.lines, "hud draw appears") && !has(q.lines, "hud draw gone") &&
              has(q.lines, "never seen this session"),
          "a session without a HUD draw: one census at scene frame 600, no change line, 'never seen' in the summary");

    // A HUD draw that flickers (gone every other 50 frames): 2 event censuses (51, 151), the fixed ones (1500, 3000):
    // 4 at most; at most 16 change lines.
    FgHudWatch flick;
    const Played r = play(flick, 3100, [&](uint64_t f) { return hud((f / 50) % 2 == 0, 0xA, 3840, 2160, 28, 950); });
    size_t changeLines = 0;
    has(r.lines, "ac probe: framegen: hud draw ", &changeLines);
    check(r.censusAt.size() == kFgCensusMax && r.censusAt[0] == 51 && r.censusAt[1] == 151 && r.censusAt[2] == 1500 &&
              r.censusAt[3] == 3000 && flick.censuses == kFgCensusMax && changeLines == kFgChangeLinesMax &&
              has(r.lines, "(the last change line this session: more counted only)") && flick.changes == 62,
          "a flickering HUD draw: 2 event censuses, the 2 fixed ones kept, 16 change lines (the last says so), all 62 "
          "changes counted");
}

FgDrawRecord record(uint64_t index, bool uiLike) {
    FgDrawRecord r;
    r.index = index;
    r.eye = 0;
    r.phase = "scene";
    r.psBound = true;
    r.psHash = true;
    r.ps = 0x100 + index;
    r.rt = {true, true, true, 2016, 2208, 10, 4};
    r.blendSet = true;
    r.blendEnable = uiLike;
    r.src = 5;
    r.dst = 6;
    r.op = 1;
    r.srcA = 2;
    r.dstA = 2;
    r.opA = 5;
    r.writeMask = 15;
    r.depthSet = true;
    r.vp[2] = 2016;
    r.vp[3] = 2208;
    r.vpCount = 1;
    r.count = 6;
    r.instances = 1;
    r.srv[0] = {true, true, true, 1024, 1024, 71, 1};
    if (uiLike) r.srv[1] = {true, true, true, 1920, 1080, 87, 1};
    return r;
}

void census() {
    FgCensus c;
    c.uiLearned = true;
    c.uiW = 3840;
    c.uiH = 2160;
    c.uiFormat = 28;
    for (uint64_t i = 0; i < 30; ++i) {
        c.scene(record(i, i == 28));
        ++c.sceneDraws;
    }
    c.frameDraws = 6000;
    c.uiTargetDraws = 3;
    c.uiTargetInEyes = 0;
    for (uint64_t i = 0; i < 8; ++i) {
        FgDrawRecord a = record(5000 + i, true);
        a.phase = "post";
        a.depthEnable = false;
        c.after_scene(a, i < 2);
    }
    // The targets: the scene's (eye-size, multisampled), an app window's of its own size drawn before the eyes and read
    // by a post draw into the eye's final, a shadow map nobody samples later.
    const int scene = 1, app = 2, finalT = 3, never = 4;
    for (uint64_t i = 100; i < 130; ++i)
        c.targets.drawn(&scene, {true, true, true, 2016, 2208, 10, 4}, true, i, kFgPhaseScene, false);
    for (uint64_t i = 20; i < 31; ++i)
        c.targets.drawn(&app, {true, true, true, 1024, 256, 87, 1}, false, i, kFgPhaseNone, true);
    c.targets.read(&app, 15, {true, true, true, 512, 512, 28, 1}, false);  // (before it was drawn: not counted)
    c.targets.drawn(&never, {true, true, true, 512, 512, 28, 1}, false, 10, kFgPhaseNone, false);
    c.targets.drawn(&finalT, {true, true, true, 2016, 2208, 28, 1}, true, 5003, kFgPhasePost, true);
    c.targets.read(&app, 5003, {true, true, true, 2016, 2208, 28, 1}, true);
    const std::vector<std::string> lines =
        fg_census_lines(c, 1, "the HUD draw gone since scene frame 703", 3, 1707, 704, 2016, 2208);
    for (const std::string& l : lines) std::printf("    %s\n", l.c_str());
    check(lines.size() == 1 + kFgCensusLast + 8 + 4 &&
              lines[0].find(
                  "ac probe: framegen: census 1/4 (session 3, frame 1707, scene frame 704; the HUD draw gone "
                  "since scene frame 703): draws=6000, eye 0's scene draws=30 (its last 12 below); "
                  "ui_target_draws=3 (0 inside an eye's span; draws this frame into a 3840x2160 format 28 "
                  "target: the UI target's size and format); after_scene_blends=8 (blended draws after an eye's "
                  "scene up to the frame's end, any target; 2 into an eye-size target, 8 with depth off; the "
                  "first 8 below); targets=4 ") == 0,
          ("the census's header: the scene draws, the UI target still drawn to (outside the eyes), the blends after "
           "the scene: " +
           lines[0])
              .c_str());
    check(
        lines[1].find("ac probe: framegen: census 1 scene draw #18 eye 0 scene: ps=hash:0000000000000112 rt=2016x2208 "
                      "f10 x4 blend=set en=0 ") == 0 &&
            lines[12].find("census 1 scene draw #29 ") != std::string::npos,
        "the census's ring: the eye's last 12 scene draws (18..29), each with its shader, target and blend");
    check(lines[11].find("#28 ") != std::string::npos &&
              lines[11].find(" t1=1920x1080 f87 x1(ui)") != std::string::npos &&
              lines[11].find(" t0=1024x1024 f71 x1 ") != std::string::npos,
          ("the census: a draw reading another UI-like target marked (ui): " + lines[11]).c_str());
    check(lines[13].find("ac probe: framegen: census 1 after-scene draw #5000 eye 0 post: ") == 0 &&
              lines[20].find("#5007 ") != std::string::npos,
          "the census: every blended draw after the scene (8, all within the first 24)");
    check(
        lines[21].find("ac probe: framegen: census 1 target 0: 2016x2208 f10 x4 (eye-size) draws=30 blended=0 "
                       "first=#100 last=#129 phases=scene read_later=0 into_eye=0") == 0 &&
            lines[22].find("census 1 target 1: 1024x256 f87 x1 draws=11 blended=11 first=#20 last=#30 phases=none "
                           "read_later=1 into_eye=1 (first by #5003 into 2016x2208 f28 x1)") != std::string::npos &&
            lines[23].find("target 2: 512x512 f28 x1 draws=1 ") != std::string::npos &&
            lines[23].find("read_later=0 into_eye=0") != std::string::npos &&
            lines[24].find("target 3: 2016x2208 f28 x1 (eye-size) draws=1 blended=1 first=#5003 ") != std::string::npos,
        ("the census's targets: each with its draws, and the later draws reading it (an app window's target read into "
         "the eye's final): " +
         lines[22])
            .c_str());
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    prev_camera();
    keys();
    ui_target();
    hud_watch();
    census();
    return test_result();
}
