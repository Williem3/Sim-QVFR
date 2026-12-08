// LMU's inputs to the engine's DLAA (dlss_inputs.h).
#include "dlss_inputs.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../engine/dlss_math.h"
#include "../../engine/dlss_views.h"
#include "../../log.h"
#include "mvr_pass.h"
#include "qvfr_frame.h"
#include "view_pair.h"

namespace lmu {
namespace {

namespace dlss = simqvfr::dlss;

bool logged = false;
bool drawnLogged = false;
int drawnMisses = 0;
int choiceSaid = 0;  // passes with more than one pair of the eye's FOV said (the first few)

// The camera watch (the race-start glitch lines, 2026-12-08): what DLSS's camera choice did, a line per second while
// anything is off and one per 15 s otherwise, and the pass's pairs in full for the first of each kind. What it counts:
//   the ring: pairs a full pass replaced with later ones (mvr_view_pair_watch: it keeps 16);
//   blind picks: several pairs with the eye's FOV and none with static-world draws (the first of them taken);
//   jumps: the eye's camera over 2 m and over 150 m/s from its last pass's (no car does 540 km/h);
//   the eyes apart: the two eyes' cameras of one frame not 4-9 cm from each other (one of them isn't this frame's);
//   held and missed passes (the camera of a frame before, none).
struct Pick {
    int n = 0, matching = 0, best = -1;
    unsigned bestWorld = 0;
    bool nearest = false;  // a blind pass's pair taken by its place (the nearest to the eye's last sure camera)
} pick;  // drawn_matrices's last choice that wasn't strict (DLSS's)
// DLSS's last sure camera per eye (a pick with static-world draws): where it was, and the pass (drawnPasses) it was
// found in. A blind pass takes the pair nearest to it (drawn_matrices).
double sureAt[2][3] = {};
unsigned long long surePass[2] = {}, passCount = 0;
bool haveSure[2] = {};
struct Watch {
    LARGE_INTEGER frequency{}, windowStart{}, lastLine{};
    unsigned passes = 0, blind = 0, fullRing = 0, jumps = 0, held = 0, missed = 0, apartOdd = 0, several = 0;
    unsigned nearest = 0;
    int matchingMost = 0;
    double jumpMost = 0, apartLeast = 1e9, apartMost = 0;
    double position[2][3] = {};
    LARGE_INTEGER positionAt[2] = {};
    bool havePosition[2] = {}, leftFresh = false;
    int said = 0, saidInWindow = 0;
    int marked = 0;  // passes left to say in full after Ctrl+Alt+Q (lmu_camera_watch_mark)
} watch;

// The pass's pairs in full, for the first few of the watch's findings (at most two a window, 40 a session).
void watch_say(int eye, const char* what) {
    if (watch.said >= 40 || watch.saidInWindow >= 2)
        return;
    ++watch.said;
    ++watch.saidInWindow;
    float pairs[16][32], expected[16] = {};
    unsigned world[16] = {};
    const int n = mvr_view_pairs(eye, pairs, world, 16);
    const bool haveEye = qvfr_frame_eye_projection(eye, expected);
    char text[2048];
    int len = std::snprintf(text, sizeof(text), "lmu dlss: camera watch: pass %d: %s; taken #%d of %d pairs (%d with the "
                            "eye's FOV):", eye, what, pick.best, n, pick.matching);
    for (int i = 0; i < n && len > 0 && len < static_cast<int>(sizeof(text)) - 110; ++i) {
        float v[16], vp[16], p[16];
        std::memcpy(v, pairs[i], sizeof(v));
        std::memcpy(vp, pairs[i] + 16, sizeof(vp));
        const bool shaped = projection_of_pair(v, vp, p);
        double at[3] = {};
        if (shaped)
            camera_position(v, at);
        len += std::snprintf(text + len, sizeof(text) - len, " [#%d %s, %u world draws, at %.1f %.1f %.1f]", i,
                             !shaped ? "no projection" : (haveEye && same_eye(p, expected) ? "the eye's FOV" : "another FOV"),
                             world[i], at[0], at[1], at[2]);
    }
    simqvfr::log_line(text);
}

// One DLSS pass's camera: `found` this pass's own (in `view`), `held` a frame before's, else none.
void watch_pass(int eye, bool found, bool held, const float (&view)[16]) {
    Watch& w = watch;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!w.frequency.QuadPart) {
        QueryPerformanceFrequency(&w.frequency);
        w.windowStart = w.lastLine = now;
    }
    const auto seconds = [&w](LARGE_INTEGER from, LARGE_INTEGER to) {
        return static_cast<double>(to.QuadPart - from.QuadPart) / static_cast<double>(w.frequency.QuadPart);
    };
    ++w.passes;
    if (held)
        ++w.held;
    else if (!found)
        ++w.missed;
    if (!found && (held || w.missed <= 2))
        watch_say(eye, held ? "none of its own, the camera of a frame before taken" : "no camera");
    if (w.marked > 0) {  // the mark's: said whatever the session's count
        --w.marked;
        w.said = (std::min)(w.said, 39);
        w.saidInWindow = (std::min)(w.saidInWindow, 1);
        watch_say(eye, "at the glitch mark (Ctrl+Alt+Q)");
    }
    if (found) {
        if (pick.matching > w.matchingMost)
            w.matchingMost = pick.matching;
        if (pick.matching > 1)
            ++w.several;
        if (pick.n >= 16)
            ++w.fullRing;
        bool said = false;
        if (pick.nearest) {
            ++w.nearest;
            watch_say(eye, "none with static-world draws: the one nearest to the eye's last sure camera taken");
            said = true;
        } else if (pick.matching > 1 && pick.bestWorld == 0) {
            ++w.blind;
            watch_say(eye, "a blind pick (several with the eye's FOV, none with static-world draws)");
            said = true;
        }
        double at[3];
        camera_position(view, at);
        const int e = eye & 1;
        if (w.havePosition[e]) {
            const double dt = seconds(w.positionAt[e], now);
            const double d[3] = {at[0] - w.position[e][0], at[1] - w.position[e][1], at[2] - w.position[e][2]};
            const double moved = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (dt < 0.25 && moved > 2.0 && moved > 150.0 * dt) {
                ++w.jumps;
                if (moved > w.jumpMost)
                    w.jumpMost = moved;
                if (!said) {
                    char what[160];
                    std::snprintf(what, sizeof(what), "the camera jumped %.1f m in %.1f ms (from %.1f %.1f %.1f)", moved,
                                  dt * 1e3, w.position[e][0], w.position[e][1], w.position[e][2]);
                    watch_say(eye, what);
                    said = true;
                }
            }
        }
        std::memcpy(w.position[e], at, sizeof(at));
        w.positionAt[e] = now;
        w.havePosition[e] = true;
        if (e == 0) {
            w.leftFresh = true;
        } else if (w.leftFresh) {  // the left eye's of this frame: the two a few centimetres apart
            w.leftFresh = false;
            const double d[3] = {at[0] - w.position[0][0], at[1] - w.position[0][1], at[2] - w.position[0][2]};
            const double apart = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            w.apartLeast = (std::min)(w.apartLeast, apart);
            w.apartMost = (std::max)(w.apartMost, apart);
            if (apart < 0.04 || apart > 0.09) {
                ++w.apartOdd;
                if (!said) {
                    char what[96];
                    std::snprintf(what, sizeof(what), "the eyes' cameras %.1f cm apart", apart * 100);
                    watch_say(eye, what);
                }
            }
        }
    } else if ((eye & 1) == 0) {
        w.leftFresh = false;
    }
    if (seconds(w.windowStart, now) < 1.0)
        return;
    unsigned long long replaced = 0, replacedWorld = 0;
    unsigned replacedWorldMost = 0, addedMost = 0;
    mvr_view_pair_watch(replaced, replacedWorld, replacedWorldMost, addedMost);
    // (Pairs replaced are the ring's ordinary work in a race: not a finding by themselves.)
    const bool off = w.blind || w.nearest || w.jumps || w.apartOdd || w.held || w.missed;
    if (off || seconds(w.lastLine, now) >= 15.0) {
        w.lastLine = now;
        simqvfr::logf("lmu dlss: camera watch: %s: %.1f s, %u passes; most pairs a pass kept %u of 16 (%llu replaced, %llu "
                      "of them with static-world draws, the most %u); %u passes with several of the eye's FOV (the most "
                      "%d), %u with a full ring, %u blind picks, %u taken by their place; %u jumps (the largest %.1f m); the eyes %.1f-%.1f cm "
                      "apart (%u odd); %u with the camera of a frame before, %u without one",
                      off ? "OFF" : "clean", seconds(w.windowStart, now), w.passes, addedMost, replaced, replacedWorld,
                      replacedWorldMost, w.several, w.matchingMost, w.fullRing, w.blind, w.nearest, w.jumps, w.jumpMost,
                      w.apartMost > 0 ? w.apartLeast * 100 : 0.0, w.apartMost * 100, w.apartOdd, w.held, w.missed);
    }
    w.windowStart = now;
    w.passes = w.blind = w.fullRing = w.jumps = w.held = w.missed = w.apartOdd = w.several = w.nearest = 0;
    w.matchingMost = 0;
    w.jumpMost = w.apartMost = 0;
    w.apartLeast = 1e9;
    w.saidInWindow = 0;
}

// The pass's view and projection from what its draws uploaded (view_pair.h): of this frame's pairs in the pass with the
// eye's FOV, the one most of the static world's draws (identity worldMatrix) used: the world's camera, not another
// space's drawn with the same FOV (the cockpit, the sky). Any build. `why` (when false): none drawn yet, or none of
// them the eye's.
bool drawn_matrices(int eye, float (&view)[16], float (&projection)[16], const char** why = nullptr, bool strict = false) {
    float pairs[16][32];
    unsigned world[16] = {};
    const int n = mvr_view_pairs(eye, pairs, world, 16);
    float expected[16];
    if (!n || !qvfr_frame_eye_projection(eye, expected)) {
        if (!strict)
            pick = {n, 0, -1, 0u};
        if (why)
            *why = n ? "no FOV located yet" : "no pair drawn in the pass yet";
        return false;
    }
    int best = -1, matching = 0;
    float bestP[16];
    // A blind pass (several with the eye's FOV, none with static-world draws: the cars' and the cockpit's own spaces)
    // of DLSS's: the pair nearest to the eye's last sure camera, when that was within 16 passes and one lies within
    // 5 m of it (a car covers under 1.5 m a frame). Else none is taken (the caller holds the camera of a frame
    // before), and past those 16 passes the first as before, rather than DLSS left without one for good.
    const int e = eye & 1;
    const bool recent = !strict && haveSure[e] && passCount - surePass[e] <= 16;
    int nearby = -1;
    double nearSquared = 25.0;
    float nearP[16];
    for (int i = 0; i < n; ++i) {
        float v[16], vp[16], p[16];
        std::memcpy(v, pairs[i], sizeof(v));
        std::memcpy(vp, pairs[i] + 16, sizeof(vp));
        if (!projection_of_pair(v, vp, p) || !same_eye(p, expected))
            continue;
        ++matching;
        if (best < 0 || world[i] > world[best]) {
            best = i;
            std::memcpy(bestP, p, sizeof(bestP));
        }
        if (recent) {
            double at[3];
            camera_position(v, at);
            const double d[3] = {at[0] - sureAt[e][0], at[1] - sureAt[e][1], at[2] - sureAt[e][2]};
            const double squared = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
            if (squared < nearSquared) {
                nearby = i;
                nearSquared = squared;
                std::memcpy(nearP, p, sizeof(nearP));
            }
        }
    }
    const bool blind = best >= 0 && matching > 1 && world[best] == 0;
    if (!strict) {
        pick = {n, matching, best, best >= 0 ? world[best] : 0u, false};
        if (blind && recent) {
            if (nearby < 0) {
                if (why)
                    *why = "several pairs with the eye's FOV, none with static-world draws or near the last sure camera";
                return false;
            }
            best = nearby;
            std::memcpy(bestP, nearP, sizeof(bestP));
            pick.best = nearby;
            pick.nearest = true;
        } else if (best >= 0 && !blind) {  // a sure camera: the world's (or the only one with the eye's FOV)
            float sure[16];
            std::memcpy(sure, pairs[best], sizeof(sure));
            camera_position(sure, sureAt[e]);
            surePass[e] = passCount;
            haveSure[e] = true;
        }
    }
    if (best < 0) {
        if (why)
            *why = "none of the pass's pairs is the eye's";
        return false;
    }
    if (strict && matching > 1 && world[best] == 0) {  // night car lighting's: several with the eye's FOV, none the
                                                       // world's: no telling which (DLSS keeps its own choice)
        if (why)
            *why = "several pairs with the eye's FOV, none with static-world draws";
        return false;
    }
    if (matching > 1 && !strict && choiceSaid < 3) {  // which spaces share the eye's FOV (the log: DLSS's calls only)
        ++choiceSaid;
        char text[768];
        int len = std::snprintf(text, sizeof(text), "lmu dlss: build-free camera: pass %d: %d cameras with the eye's FOV, "
                                "the one with the most static-world draws taken (#%d);", eye, matching, best);
        for (int i = 0; i < n && len > 0 && len < static_cast<int>(sizeof(text)) - 80; ++i)
            len += std::snprintf(text + len, sizeof(text) - len, " #%d %u world draws, translation %.2f %.2f %.2f;", i,
                                 world[i], pairs[i][12], pairs[i][13], pairs[i][14]);
        simqvfr::log_line(text);
    }
    std::memcpy(view, pairs[best], sizeof(view));
    std::memcpy(projection, bestP, sizeof(projection));
    return true;
}

// The last pass camera found per eye, and the frame (of mvr_view_pairs's count) it was found in: a pass without its own
// takes the eye's from a few frames before, rather than leaving DLSS without one.
float lastView[2][16], lastProjection[2][16];
unsigned long long lastFound[2] = {}, drawnPasses = 0, heldPasses = 0, missedPasses = 0;
bool haveLast[2] = {};
int missSaid = 0;

// A miss said (the first few): the pass's pairs' projections against the eye's.
void say_miss(int eye, const char* why) {
    if (missSaid >= 3)
        return;
    ++missSaid;
    float pairs[16][32], expected[16] = {};
    const int n = mvr_view_pairs(eye, pairs, nullptr, 16);
    const bool haveEye = qvfr_frame_eye_projection(eye, expected);
    char text[1024];
    int len = std::snprintf(text, sizeof(text), "lmu dlss: build-free camera: pass %d without its own (%s); the eye's m0 "
                            "%.5f m5 %.5f m8 %.5f m9 %.5f%s; %d pairs:",
                            eye, why, expected[0], expected[5], expected[8], expected[9], haveEye ? "" : " (none)", n);
    for (int i = 0; i < n && i < 6 && len > 0 && len < static_cast<int>(sizeof(text)) - 96; ++i) {
        float v[16], vp[16], p[16];
        std::memcpy(v, pairs[i], sizeof(v));
        std::memcpy(vp, pairs[i] + 16, sizeof(vp));
        const bool shaped = projection_of_pair(v, vp, p);
        len += std::snprintf(text + len, sizeof(text) - len, " [%s m0 %.5f m5 %.5f m8 %.5f m9 %.5f]",
                             shaped ? "shaped" : (dlss::rigid(dlss::from_floats(v)) ? "not a projection" : "view not rigid"),
                             shaped ? p[0] : 0.0f, shaped ? p[5] : 0.0f, shaped ? p[8] : 0.0f, shaped ? p[9] : 0.0f);
    }
    simqvfr::log_line(text);
}

void log_once(const float (&view)[16], const float (&projection)[16], bool rigid, bool shaped, const char* from) {
    if (logged)
        return;
    logged = true;
    const float* v = view;
    simqvfr::logf("lmu dlss: the %s view matrix %s (rows %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f "
                  "%.4f | %.3f %.3f %.3f %.4f); projection %s (m0 %.5f m5 %.5f m8 %.5f m9 %.5f m10 %.6f m14 %.6f)",
                  from, rigid ? "is rigid" : "ISN'T rigid", v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9],
                  v[10], v[11], v[12], v[13], v[14], v[15], shaped ? "has the shape" : "HASN'T the shape", projection[0],
                  projection[5], projection[8], projection[9], projection[10], projection[14]);
}

// `watched`: DLSS's own call (the camera watch counts it), not the fixation's.
bool pass_matrices_of(int eye, float (&view)[16], float (&projection)[16], bool watched) {
    // What the pass's draws uploaded, on every build.
    const int e = eye & 1;
    const char* why = "";
    ++drawnPasses;
    if (watched)
        ++passCount;  // DLSS's own passes (the last sure camera's age)
    if (drawn_matrices(eye, view, projection, &why)) {
        if (watched)
            watch_pass(eye, true, false, view);
        std::memcpy(lastView[e], view, sizeof(view));
        std::memcpy(lastProjection[e], projection, sizeof(projection));
        lastFound[e] = drawnPasses;
        haveLast[e] = true;
        drawnMisses = 0;
    } else {
        say_miss(eye, why);
        // The eye's camera from a few frames before (up to 8 passes back): a frame's vectors a little off, where
        // DLSS would otherwise leave the view as drawn.
        if (haveLast[e] && drawnPasses - lastFound[e] <= 8) {
            std::memcpy(view, lastView[e], sizeof(view));
            std::memcpy(projection, lastProjection[e], sizeof(projection));
            ++heldPasses;
            if (watched)
                watch_pass(eye, false, true, view);
        } else {
            ++missedPasses;
            if (watched)
                watch_pass(eye, false, false, view);
            if (!drawnLogged && ++drawnMisses == 90) {
                drawnLogged = true;
                simqvfr::log_line("lmu dlss: build-free camera: no pass camera found in the draws' constant buffers "
                                  "for 90 passes (DLSS leaves those views as drawn)");
            }
            return false;
        }
    }
    if (drawnPasses % 5400 == 0)
        simqvfr::logf("lmu dlss: build-free camera: %llu passes, %llu with the camera of a frame before, %llu without "
                      "one",
                      drawnPasses, heldPasses, missedPasses);
    const bool rigid = dlss::rigid(dlss::from_floats(view)), shaped = dlss::projection(dlss::from_floats(projection));
    log_once(view, projection, rigid, shaped, "drawn (the per-draw buffer's)");
    return rigid && shaped;
}

bool pass_matrices(int eye, float (&view)[16], float (&projection)[16]) {
    return pass_matrices_of(eye, view, projection, true);
}

}  // namespace

namespace {
// lmu_pass_camera's: the last camera found per eye and when (ms, GetTickCount64).
float camLastView[2][16], camLastViewProj[2][16];
unsigned long long camFoundAt[2] = {};
bool camHave[2] = {};
}  // namespace

bool lmu_pass_camera(int eye, float (&view)[16], float (&viewProj)[16]) {
    const int e = eye & 1;
    float projection[16];
    const unsigned long long now = GetTickCount64();
    if (drawn_matrices(eye, view, projection, nullptr, true)) {
        view_proj_of_pair(view, projection, viewProj);  // as the draws upload it: reversed depth (view_pair.h)
        std::memcpy(camLastView[e], view, sizeof(view));
        std::memcpy(camLastViewProj[e], viewProj, sizeof(viewProj));
        camFoundAt[e] = now;
        camHave[e] = true;
        return true;
    }
    // None this pass: the eye's last within 50 ms (~4 frames: a head turn in that time moves its lights a little; a
    // pause, the garage or a session change in between is longer, and an old pose isn't taken).
    if (camHave[e] && now - camFoundAt[e] <= 50) {
        std::memcpy(view, camLastView[e], sizeof(view));
        std::memcpy(viewProj, camLastViewProj[e], sizeof(viewProj));
        return true;
    }
    return false;
}

void lmu_camera_watch_mark() { watch.marked = 2; }

void dlss_use_lmu_inputs() {
    logged = drawnLogged = false;
    drawnMisses = 0;
    haveLast[0] = haveLast[1] = false;
    haveSure[0] = haveSure[1] = false;
    simqvfr::dlss_set_matrices(&pass_matrices);
}

bool lmu_pass_projection(int eye, float (&projection)[16]) {
    float view[16];
    return pass_matrices_of(eye, view, projection, false);
}

}  // namespace lmu
