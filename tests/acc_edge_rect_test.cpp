// a test run's acc_rt_room_inputs_once (games/acc/edge_rect.h): the quick refusal before cut_edge_rect's eight tries must
// never change an answer. Every eye rectangle the full test takes (normalised and in pixels, levels 0-3, both eyes, the
// edges anywhere within the slack and just past it), random floats, NaN and infinities, odd frames: the same answer and
// the same output with and without it.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>

#include "games/acc/edge_rect.h"

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

struct Tally {
    long cases = 0, taken = 0, refused = 0, differ = 0;
};

void compare(const float* src, const acc::edge::Frame& f, Tally& t) {
    float a[4] = {}, b[4] = {};
    acc::edge::Quick how;
    const bool full = acc::edge::rect(src, 0, 4, f, false, a);
    const bool quick = acc::edge::rect(src, 0, 4, f, true, b, &how);
    ++t.cases;
    t.taken += full ? 1 : 0;
    t.refused += how == acc::edge::Quick::Refused ? 1 : 0;
    if (full != quick || (full && std::memcmp(a, b, sizeof(a)) != 0)) {
        if (t.differ++ < 5)
            std::printf("     differs: %g %g %g %g (buffer %gx%g, eye x %g %gx%g)\n", src[0], src[1], src[2], src[3], f.bufferW,
                        f.bufferH, f.eyeX, f.eyeW, f.eyeH);
    }
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    std::mt19937 rng(20261204);
    std::uniform_real_distribution<double> unit(0, 1);
    Tally near, random, odd;
    // Frames: eyes from tiny to huge in targets with and without room, either eye
    const double sizes[][2] = {{1038, 833}, {2076, 1667}, {3093, 2484}, {16, 16}, {40, 33}, {7, 9}};
    for (const auto& e : sizes)
        for (int eye = 0; eye < 2; ++eye)
            for (const double room : {1.0, 2.0}) {
                acc::edge::Frame f;
                f.eyeW = e[0];
                f.eyeH = e[1];
                f.eyeX = eye ? e[0] + 2 : 0;
                f.bufferW = (2 * e[0] + 2) * room;
                f.bufferH = e[1] * room;
                f.cutW = e[0] * 0.6;
                f.cutH = e[1] * 0.6;
                f.cutX = eye ? f.cutW + 2 : 0;
                // every rectangle near the eye's at every level and both units, edges -6..+6 px off
                for (const bool norm : {true, false})
                    for (int k = 0; k <= 3; ++k)
                        for (int s = 0; s < 400; ++s) {
                            const double bwk = f.bufferW / (1 << k), bhk = f.bufferH / (1 << k);
                            const double sx = norm ? bwk : 1, sy = norm ? bhk : 1;
                            const double x0 = acc::edge::halved(f.eyeX, k), w = acc::edge::halved(f.eyeW, k),
                                         h = acc::edge::halved(f.eyeH, k);
                            const auto off = [&] { return (unit(rng) - 0.5) * 12; };
                            const float src[4] = {static_cast<float>((x0 + off()) / sx), static_cast<float>(off() / sy),
                                                  static_cast<float>((x0 + w + off()) / sx), static_cast<float>((h + off()) / sy)};
                            compare(src, f, near);
                        }
                // random floats of every size and sign
                for (int s = 0; s < 20000; ++s) {
                    float src[4];
                    for (float& v : src)
                        v = static_cast<float>((unit(rng) - 0.5) * std::pow(10.0, unit(rng) * 8 - 4));
                    compare(src, f, random);
                }
                // NaN, infinities, zeros
                const float specials[] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                                          -std::numeric_limits<float>::infinity(), 0.0f, -0.0f, 1.0f};
                for (const float a : specials)
                    for (const float b : specials) {
                        const float src[4] = {a, b, static_cast<float>(f.eyeW), static_cast<float>(f.eyeH)};
                        compare(src, f, odd);
                        const float src2[4] = {0, 0, a, b};
                        compare(src2, f, odd);
                    }
            }
    std::printf("     near the eye: %ld cases, %ld taken, %ld refused at once; random: %ld cases, %ld refused at once; "
                "special values: %ld cases\n", near.cases, near.taken, near.refused, random.cases, random.refused, odd.cases);
    check(near.taken > 1000, "the rectangles near the eye's are taken (the test reaches the full maths)");
    check(near.differ == 0 && random.differ == 0 && odd.differ == 0,
          "the quick refusal never changes an answer or an output (near, random, special values)");
    check(random.refused > random.cases / 2, "most random floats are refused at once (what the key saves)");
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
