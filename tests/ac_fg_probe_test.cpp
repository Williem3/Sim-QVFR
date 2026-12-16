// Assetto Corsa's mod 0.9.5, the frame generation probe's pure parts (src/games/ac/mod_fg_probe_logic.h): the previous
// camera judged against the same eye's view x projection of the frame before in both orders of the product (a stored
// transpose finds the other order), not against the other eye's or its own current one; the draw keys' stability and
// motion over frames; the UI target's test.
#include <cstring>
#include <string>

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

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    prev_camera();
    keys();
    ui_target();
    return test_result();
}
