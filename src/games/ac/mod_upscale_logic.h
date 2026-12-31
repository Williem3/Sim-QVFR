// Assetto Corsa's mod, 0.9.11: its four views through the core's upscaler service (SqvfrHost::upscale_*), the pure parts
// (tests/ac_dlss_test.cpp runs them alone). Built with the SDK alone.
//
// 0.9.22: the player's [dlss] on at the launch hands the views to the service when the core offers it
// (mod_player_logic.h); [mod_ac] ac_upscale is a developer override (0 never, 1 the service started whatever [dlss]
// on says). Per frame:
//  - the eyes' jitter from upscale_jitter (views 0, 1 at the eye's size), put into the located FOV at xrLocateViews
//    (qvfr_jitter_views; the same for both of OpenComposite's locates of a frame): the game rebuilds its projection from
//    it each frame (the jitter probe's run), so cbCamera's projection carries it;
//  - each focus view is drawn through the twins' clip remap of its eye's (jittered) projection, so it inherits the eye's
//    clip shift times the remap's scale. The service gives the focus view its own jitter in its own render pixels: the
//    difference goes into the remap's offsets (b, d) for that frame (up_focus_remap), so the focus view's drawn offset is
//    exactly the one handed to the service;
//  - the vector helper (purpose UPSCALER) is handed cbCamera as drawn (jittered) and, as postProjection, the matrix that
//    takes the eye's jitter back out (up_unjitter; for a focus view, that times its unshifted remap): the cameras it
//    reconstructs are the unjittered ones, and its `jitter` field is the view's own;
//  - the eye's colour is the eye's resolved scene (single-sample FP16, linear HDR, before the post), evaluated in place
//    right after the game's resolve; a focus view's colour (0.9.12) is that resolve replayed over the focus view (or the
//    mod's box resolve of it), at the render size, upscaled at the eye's resolve every frame into an image at the focus
//    view's size that W4's replay and W3's transfer both read.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "mod_probe_logic.h"

namespace acmod {

// The cycle's phases (0.9.16: N added) and a phase's frames by default: about 8 s at 72 a second.
inline constexpr uint64_t kUpAbFrames = 600;
inline constexpr int kUpAbPhases = 14;  // A..N
struct UpscaleSettings {
    bool on = false;        // 0.9.22: the player's [dlss] on at the launch, or ac_upscale 1 (mod_player_logic.h)
    int key = -1;           // 0.9.22: [mod_ac] ac_upscale (a developer override): -1 unset, 0 never, 1 on
    bool player = false;    // 0.9.22: the launch's [dlss] on
    bool uncounted = false;  // 0.9.23: [dlss] on=1 not counted: the launch's settings not reset (mod_player_logic.h)
    bool selftest = false;  // [mod_ac] ac_upscale_selftest (ini only, default 0): the steady gate's control window
    // 0.9.15, developer keys (ini only) to tell a flicker's causes apart; every default is the behaviour before them
    // but ac_upscale_mask_inputs (a fix, on).
    bool jitter = true;         // ac_upscale_jitter: 0 the views not jittered (evaluated with jitter 0, 0)
    bool jitterAlways = false;  // ac_jitter_always: 1 the views jittered while nothing is evaluated
    double clamp = 0;           // ac_upscale_clamp: v > 0 the colour handed limited to v x the scene's level
    int depth = 0;  // ac_upscale_depth: 0 sample 0, 1 the nearest of the pixel's samples, 2 of a 3x3, 3 the farthest
    bool eyes = true;           // ac_upscale_eyes: 0 the eyes not evaluated (shown as drawn, not jittered)
    bool focus = true;          // ac_upscale_focus: 0 the focus views not evaluated (shown as drawn, not jittered)
    bool ab = false;            // ac_upscale_ab: 1 the variants in turn (kUpAbPhases), the measure on
    bool maskInputs = true;     // ac_upscale_mask_inputs: 0 the focus mask's hole handed as drawn (before 0.9.15)
    bool measure = false;       // ac_upscale_measure: 1 the foreign-pixel measure without the cycle
    // 0.9.16 (ini only): the cycle's phases in order (ac_upscale_ab_phases, letters A-N, default all), a phase's frames
    // (ac_upscale_ab_frames, default 600), the marker of the phase's place in the list in both eyes
    // (ac_upscale_ab_marker, default 0) and its place (ac_upscale_ab_marker_x / _y: percent in from the nasal side and
    // up from the bottom, default 35 / 35).
    std::vector<int> abList;  // phase indices; empty: all in order
    std::string abListText;   // as given ("" unset)
    bool abListBad = false;   // given but holding no phase letter: all taken
    uint64_t abFrames = kUpAbFrames;
    bool marker = false;
    double markerX = 35, markerY = 35;
    // 0.9.21 (ini only, default 0): the watch of eye 0's and its focus view's inputs, frame by frame
    // (ac_upscale_watch), and the tone-map trial (ac_upscale_tonemap: colour handed in 0..1, mod_upscale_watch_logic.h).
    bool watch = false;
    bool tonemap = false;
};
// 0.9.16: the cycle's keys: `phases` null unset; -1 unset for the numbers.
inline void upscale_ab_keys(UpscaleSettings& s, const std::string* phases, int64_t frames, int marker, int64_t x,
                            int64_t y) {
    s.abList.clear();
    s.abListText = phases ? *phases : std::string();
    if (phases)
        for (char c : *phases) {
            const char u = static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
            if (u >= 'A' && u < 'A' + kUpAbPhases) s.abList.push_back(u - 'A');
        }
    s.abListBad = phases && !phases->empty() && s.abList.empty();
    s.abFrames = frames >= 30 && frames <= 100000 ? static_cast<uint64_t>(frames) : kUpAbFrames;
    s.marker = marker == 1;
    s.markerX = x >= 0 && x <= 50 ? static_cast<double>(x) : 35.0;
    s.markerY = y >= 0 && y <= 100 ? static_cast<double>(y) : 35.0;
}
// The eyes' switch: the player's [dlss] periphery ("1", "0": the launcher's Periphery too) where the launch's settings
// have it, else the developer key ac_upscale_eyes (-1 unset).
inline int upscale_eyes_switch(const std::string& periphery, int developerKey) {
    return periphery == "0" ? 0 : periphery == "1" ? 1 : developerKey;
}
inline UpscaleSettings upscale_settings(int on, int selftest, int jitter = -1, int always = -1, int clamp = -1,
                                        int depth = -1, int eyes = -1, int focus = -1, int ab = -1, int maskInputs = -1,
                                        int measure = -1) {
    UpscaleSettings s;
    s.on = on == 1;
    s.selftest = selftest == 1;
    s.jitter = jitter != 0;
    s.jitterAlways = always == 1;
    s.clamp = clamp > 0 ? static_cast<double>(clamp) : 0.0;
    s.depth = depth >= 1 && depth <= 3 ? depth : 0;
    s.eyes = eyes != 0;
    s.focus = focus != 0;
    s.ab = ab == 1;
    s.maskInputs = maskInputs != 0;
    s.measure = measure == 1 || s.ab;
    return s;
}

// ---- 0.9.15: what the views get this frame (the keys, or the cycle's phase) ----
struct UpVariant {
    char letter = 'A';
    const char* what = "today's";
    double clamp = 0;
    int depth = 0;
    bool jitterEyes = true, jitterFocus = true;
    bool eyes = true, focus = true;  // evaluated
    bool off = false;                // nothing evaluated, nothing jittered
    bool maskDrawn = true;           // the mod's focus mask drawn into the focus views' depth
    bool maskInputs = false;         // the mask's hole repaired in the focus views' inputs
    float jitterScale = 1;           // the service's jitter scaled (drawn and handed alike)
    bool bypass = false;             // 0.9.16, N: the mod's upscale path not entered at all (as ac_upscale=0 draws)
};
inline UpVariant up_ab_variant(int phase) {
    UpVariant v;
    v.letter = static_cast<char>('A' + phase);
    switch (phase) {
        case 1:
            v.clamp = 16, v.what = "the colour clamped to 16 x the scene's level";
            break;
        case 2:
            v.clamp = 64, v.what = "the colour clamped to 64 x the scene's level";
            break;
        case 3:
            v.depth = 1, v.what = "depth the nearest of the pixel's samples";
            break;
        case 4:
            v.depth = 2, v.what = "depth the nearest of a 3x3 (dilated)";
            break;
        case 5:
            v.jitterEyes = v.jitterFocus = false, v.what = "no jitter";
            break;
        case 6:
            v.off = true, v.eyes = v.focus = false, v.jitterEyes = v.jitterFocus = false;
            v.what = "the upscaler off (the views as drawn, no jitter)";
            break;
        case 7:
            v.focus = false, v.jitterFocus = false, v.what = "the eyes only (the focus views as drawn)";
            break;
        case 8:
            v.eyes = false, v.jitterEyes = false, v.what = "the focus views only (the eyes as drawn)";
            break;
        case 9:
            v.maskDrawn = false, v.what = "the focus mask not drawn";
            break;
        case 10:
            v.maskInputs = true, v.what = "the mask's hole repaired in the focus views' inputs";
            break;
        case 11:
            v.depth = 3, v.what = "depth the farthest of the pixel's samples (the background through a fence)";
            break;
        case 12:
            v.jitterScale = 0.5f, v.what = "the jitter at half its amplitude (drawn and handed alike)";
            break;
        case 13:
            v.off = v.bypass = true, v.eyes = v.focus = false, v.jitterEyes = v.jitterFocus = false;
            v.maskInputs = false;
            v.what =
                "the mod's upscale path bypassed (as ac_upscale=0 draws: no copy, replay, depth variant or vectors)";
            break;
        default:
            v.what = "today's (the hole as drawn)";
            break;
    }
    return v;
}
// The keys' variant (no cycle).
inline UpVariant up_keys_variant(const UpscaleSettings& s) {
    UpVariant v;
    v.letter = '-';
    v.what = "the keys";
    v.clamp = s.clamp;
    v.depth = s.depth;
    v.jitterEyes = s.jitter && s.eyes;
    v.jitterFocus = s.jitter && s.focus;
    v.eyes = s.eyes;
    v.focus = s.focus;
    v.maskInputs = s.maskInputs;
    return v;
}
// The cycle's place in its list at session frame `f` (counted from 0; 0-based), its phase, and whether `f` starts one.
inline uint64_t up_ab_frames(const UpscaleSettings* s) {
    return s && s->abFrames ? s->abFrames : kUpAbFrames;
}
inline int up_ab_slot(uint64_t f, const UpscaleSettings* s = nullptr) {
    const size_t n = s && !s->abList.empty() ? s->abList.size() : static_cast<size_t>(kUpAbPhases);
    return static_cast<int>((f / up_ab_frames(s)) % n);
}
inline int up_ab_phase(uint64_t f, const UpscaleSettings* s = nullptr) {
    const int k = up_ab_slot(f, s);
    return s && !s->abList.empty() ? s->abList[static_cast<size_t>(k)] : k;
}
inline bool up_ab_starts(uint64_t f, const UpscaleSettings* s = nullptr) {
    return f % up_ab_frames(s) == 0;
}
inline std::string up_ab_list_text(const UpscaleSettings& s) {
    std::string t;
    const size_t n = s.abList.empty() ? static_cast<size_t>(kUpAbPhases) : s.abList.size();
    for (size_t i = 0; i < n; ++i) t += static_cast<char>('A' + (s.abList.empty() ? static_cast<int>(i) : s.abList[i]));
    return t;
}
inline UpVariant up_variant(const UpscaleSettings& s, uint64_t sessionFrame) {
    return s.ab ? up_ab_variant(up_ab_phase(sessionFrame, &s)) : up_keys_variant(s);
}
// The kind of input a variant hands (a change resets the upscaler's history).
inline bool up_variant_same_input(const UpVariant& a, const UpVariant& b) {
    return a.clamp == b.clamp && a.depth == b.depth && a.jitterEyes == b.jitterEyes && a.jitterFocus == b.jitterFocus &&
           a.eyes == b.eyes && a.focus == b.focus && a.off == b.off && a.maskDrawn == b.maskDrawn &&
           a.maskInputs == b.maskInputs && a.jitterScale == b.jitterScale && a.bypass == b.bypass;
}

// The rectangles a view hands the service (x, y, w, h each): its colour in its texture, its depth in the mod's copy (the
// origin handed, the colour's size), its vectors in the depth they were made from (the rectangle handed to the helper),
// its output. They describe the same pixels when the colour's, the depth's and the vectors' sizes are equal and the depth's
// origin is the vectors'.
struct UpRects {
    int32_t colour[4], depth[4], vectors[4], output[4];
    float drawnAt[2] = {
        -1, -1};  // where the colour was drawn in the depth's space (a focus view: its viewport; -1 as depth)
};
inline std::string up_rects_agree(const UpRects& r) {
    const bool sizes = r.colour[2] == r.depth[2] && r.colour[3] == r.depth[3] && r.colour[2] == r.vectors[2] &&
                       r.colour[3] == r.vectors[3];
    const bool origin = r.depth[0] == r.vectors[0] && r.depth[1] == r.vectors[1] &&
                        (r.drawnAt[0] < 0 || (r.drawnAt[0] == static_cast<float>(r.depth[0]) &&
                                              r.drawnAt[1] == static_cast<float>(r.depth[1])));
    if (sizes && origin)
        return printf_string(
            "the same pixels (colour, depth and vectors %dx%d; the depth's and the vectors' origin %d,%d)", r.colour[2],
            r.colour[3], r.depth[0], r.depth[1]);
    return printf_string("MISMATCH: colour %dx%d drawn at %.2f,%.2f, depth %dx%d at %d,%d, vectors %dx%d at %d,%d",
                         r.colour[2], r.colour[3], r.drawnAt[0], r.drawnAt[1], r.depth[2], r.depth[3], r.depth[0],
                         r.depth[1], r.vectors[2], r.vectors[3], r.vectors[0], r.vectors[1]);
}
// A focus view's rectangles from its viewport in the room (`fv`: x, y, w, h as W2 keeps them, floats) and its output
// size, as mod_upscale.cpp builds them: the colour at the drawn size (fv's w, h), the depth at fv's origin, the vectors
// made for fv's rectangle.
inline UpRects up_focus_rects(const float (&fv)[4], uint32_t fw, uint32_t fh) {
    const int32_t x = static_cast<int32_t>(fv[0]), y = static_cast<int32_t>(fv[1]);
    const int32_t w = static_cast<int32_t>(static_cast<uint32_t>(fv[2])),
                  h = static_cast<int32_t>(static_cast<uint32_t>(fv[3]));
    UpRects r{{0, 0, w, h},
              {x, y, w, h},
              {x, y, static_cast<int32_t>(fv[2]), static_cast<int32_t>(fv[3])},
              {0, 0, static_cast<int32_t>(fw), static_cast<int32_t>(fh)}};
    r.drawnAt[0] = fv[0];
    r.drawnAt[1] = fv[1];
    return r;
}

// ac_jitter_always: the mod's own sequence when the service answers none (Halton 2, 3 of 16 phases, less 0.5: pixels).
inline constexpr int kUpOwnPhases = 16;
inline void up_own_jitter(uint64_t frame, float& jx, float& jy) {
    const auto halton = [](int i, int b) {
        double f = 1, r = 0;
        for (; i > 0; i /= b) {
            f /= b;
            r += f * (i % b);
        }
        return r;
    };
    const int i = static_cast<int>(frame % kUpOwnPhases) + 1;
    jx = static_cast<float>(halton(i, 2) - 0.5);
    jy = static_cast<float>(halton(i, 3) - 0.5);
}

// A focus view's render size for its output size at `scale` (the core's rounding, sqvfr::upscale_render_size), then made
// even (up to the next even size where it fits, else down; at least 2, never above the output): the focus-layer rule that every size is even.
inline uint32_t up_render_size(uint32_t output, double scale) {
    if (!(scale > 0 && scale < 1)) return output;  // (DLAA: the view's own size, whatever it is)
    const double r = static_cast<double>(output) * scale + 0.5;
    uint32_t n = std::min(output, std::max<uint32_t>(1, static_cast<uint32_t>(r)));
    if (n & 1u)
        n = n + 1 <= output ? n + 1 : n - 1;  // (up to even where it fits: the service's own size is the nearer)
    return std::max<uint32_t>(std::min<uint32_t>(2, output), n);
}

// W3's scene compare while the views jitter (0.9.13): A the eye's scene drawn with the jitter `eyeJ` (eye pixels), B the
// room's focus view drawn with `focusJ` (its render pixels, `fvW` x `fvH`) over the focus rectangle `f` (x, y, w, h on
// the eye). An image drawn with a jitter j shows at pixel p what the unjittered one shows at p - j, so B is read at the
// unjittered place of A's pixel: B's uv moved by -eyeJ / f.wh + focusJ / fv.wh. Without it the two sides of the compare
// lie up to half a pixel of each view apart (unlike pictures at the edges).
inline void up_scene_compare_shift(const float (&eyeJ)[2], const float (&focusJ)[2], const float (&f)[4], float fvW,
                                   float fvH, float (&uv)[2]) {
    uv[0] = (f[2] > 0 ? -eyeJ[0] / f[2] : 0.0f) + (fvW > 0 ? focusJ[0] / fvW : 0.0f);
    uv[1] = (f[3] > 0 ? -eyeJ[1] / f[3] : 0.0f) + (fvH > 0 ? focusJ[1] / fvH : 0.0f);
}

// The service's convention: a jitter (render pixels, x right, y down) of a w x h view as its clip shift.
inline void up_clip_shift(float jx, float jy, uint32_t w, uint32_t h, double& cx, double& cy) {
    cx = w ? 2.0 * jx / w : 0;
    cy = h ? -2.0 * jy / h : 0;
}

// 4x4 row-major identity, and a * b (row vectors: clip x a x b).
inline void up_identity(double (&m)[16]) {
    for (int i = 0; i < 16; ++i) m[i] = (i % 5 == 0) ? 1.0 : 0.0;
}
inline void up_mul(const double (&a)[16], const double (&b)[16], double (&out)[16]) {
    double r[16];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            double s = 0;
            for (int k = 0; k < 4; ++k) s += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = s;
        }
    std::memcpy(out, r, sizeof(r));
}

// The matrix after a projection drawn with clip shift (cx, cy) (clip x += cx w, y += cy w) that takes it back out: x' =
// x - cx w, y' = y - cy w (row vectors: row 3, w's, holds -cx, -cy).
inline void up_unjitter(double cx, double cy, double (&m)[16]) {
    up_identity(m);
    m[12] = -cx;
    m[13] = -cy;
}

// The twins' remap (x' = a x + b w, y' = c y + d w) as a 4x4 after the projection (mod_fgen_logic.h's
// fgen_post_projection, repeated: this header stands alone).
inline void up_remap_matrix(const float (&abcd)[4], double (&m)[16]) {
    for (double& x : m) x = 0;
    m[0] = abcd[0];
    m[12] = abcd[1];
    m[5] = abcd[2];
    m[13] = abcd[3];
    m[10] = 1;
    m[15] = 1;
}

// A view's postProjection for the helper: the eye's clip shift (cx, cy) taken out; a focus view's unshifted remap after
// it (`remap0` null for an eye). With no shift and no remap: all zero (the helper reads that as identity, as before).
inline void up_post_projection(double cx, double cy, const float* remap0, double (&m)[16]) {
    if (cx == 0 && cy == 0) {
        if (!remap0) {
            for (double& x : m) x = 0;
            return;
        }
        float r[4];
        std::memcpy(r, remap0, sizeof(r));
        up_remap_matrix(r, m);
        return;
    }
    double u[16];
    up_unjitter(cx, cy, u);
    if (!remap0) {
        std::memcpy(m, u, sizeof(u));
        return;
    }
    float r[4];
    std::memcpy(r, remap0, sizeof(r));
    double rm[16];
    up_remap_matrix(r, rm);
    up_mul(u, rm, m);
}

// The focus view's remap for this frame: its eye drawn with clip shift (ecx, ecy), the focus view's own jitter (jfx, jfy)
// in its render pixels over rw x rh. The eye's shift reaches the focus view as (a ecx, c ecy) in its clip; the offsets
// get the difference to the clip shift the service's jitter means: the drawn shift is then exactly the service's.
inline void up_focus_remap(const float (&remap0)[4], double ecx, double ecy, float jfx, float jfy, uint32_t rw,
                           uint32_t rh, float (&out)[4]) {
    double fcx = 0, fcy = 0;
    up_clip_shift(jfx, jfy, rw, rh, fcx, fcy);
    out[0] = remap0[0];
    out[2] = remap0[2];
    out[1] = static_cast<float>(remap0[1] + (fcx - remap0[0] * ecx));
    out[3] = static_cast<float>(remap0[3] + (fcy - remap0[2] * ecy));
}

// The offset a focus view is drawn with (its render pixels, x right, y down), from the remap drawn, the unshifted one and
// its eye's clip shift: what the twins actually do to it.
inline void up_focus_drawn(const float (&drawn)[4], const float (&remap0)[4], double ecx, double ecy, uint32_t rw,
                           uint32_t rh, double& px, double& py) {
    const double sx = drawn[0] * ecx + (drawn[1] - remap0[1]);
    const double sy = drawn[2] * ecy + (drawn[3] - remap0[3]);
    px = sx * rw / 2.0;
    py = -sy * rh / 2.0;
}

// The reset rule: the history goes on a view's first evaluation, after a frame without one (a gap), and at a session's
// start (the counters cleared there).
inline bool up_reset(uint64_t lastEvaluated, uint64_t frame) {
    return lastEvaluated == UINT64_MAX || lastEvaluated + 1 != frame;
}

// ---- The jitter-follow check (the gate's dlss-inputs) ----
//
// The eye's projection read back from its cbCamera copy (its off-axis terms +72 x, +88 y as stored: the located FOV's
// (R+L)/(R-L), (U+D)/(U-D), sign +1 as the jitter probe settled) against the located FOV moved by the jitter handed to
// the service. The off-axis terms move by minus the clip shift. A focus view's drawn offset follows from the eye's
// measured shift and the remap uploaded.

// Tangents (left, right, up, down) moved so the picture shifts by (jx, jy) pixels of a w x h view.
inline void up_tangents(const float (&in)[4], double jx, double jy, uint32_t w, uint32_t h, double (&out)[4]) {
    const double dx = w ? -jx * (in[1] - in[0]) / w : 0, dy = h ? jy * (in[2] - in[3]) / h : 0;
    out[0] = in[0] + dx;
    out[1] = in[1] + dx;
    out[2] = in[2] + dy;
    out[3] = in[3] + dy;
}
inline void up_off_axis(const double (&t)[4], double& ox, double& oy) {
    ox = t[1] != t[0] ? (t[1] + t[0]) / (t[1] - t[0]) : 0;
    oy = t[2] != t[3] ? (t[2] + t[3]) / (t[2] - t[3]) : 0;
}

struct UpFollowSample {
    float eyeTan[4] = {};     // the eye's located FOV unjittered (tangents)
    float jitter[2] = {};     // the eye's jitter handed to the service (pixels)
    uint32_t w = 0, h = 0;    // the eye's render size
    double measured[2] = {};  // cbCamera +72, +88
    bool focus = false;       // its focus view's too:
    float remap0[4] = {}, remapDrawn[4] = {};
    float focusJitter[2] = {};
    uint32_t rw = 0, rh = 0;
};

struct UpFollowTally {
    uint64_t judged = 0, followed = 0;  // eye samples
    uint64_t focusJudged = 0, focusFollowed = 0;
    uint64_t controlJudged = 0, controlFollowed = 0;  // the sign flipped in the comparison
    double maxErrPx = 0;
};

inline constexpr double kUpFollowTolPx = 0.05;  // a twentieth of a pixel (the jitter probe's tolerance)

inline void up_follow_add(UpFollowTally& t, const UpFollowSample& s) {
    if (!s.w || !s.h) return;
    double un[2], jit[2], flip[2], t0[4], tj[4], tf[4];
    const double e[4] = {s.eyeTan[0], s.eyeTan[1], s.eyeTan[2], s.eyeTan[3]};
    std::memcpy(t0, e, sizeof(t0));
    up_off_axis(t0, un[0], un[1]);
    up_tangents(s.eyeTan, s.jitter[0], s.jitter[1], s.w, s.h, tj);
    up_off_axis(tj, jit[0], jit[1]);
    up_tangents(s.eyeTan, -s.jitter[0], -s.jitter[1], s.w, s.h, tf);
    up_off_axis(tf, flip[0], flip[1]);
    // The miss in pixels: off-axis units times W / 2 (x), H / 2 (y).
    const double ex = std::fabs(s.measured[0] - jit[0]) * s.w / 2, ey = std::fabs(s.measured[1] - jit[1]) * s.h / 2;
    ++t.judged;
    const bool ok = ex <= kUpFollowTolPx && ey <= kUpFollowTolPx;
    t.followed += ok;
    t.maxErrPx = std::max(t.maxErrPx, std::max(ex, ey));
    // The control: judged only where the jitter is large enough that flipping it moves more than twice the tolerance.
    if (std::fabs(s.jitter[0]) > kUpFollowTolPx || std::fabs(s.jitter[1]) > kUpFollowTolPx) {
        ++t.controlJudged;
        const double fx = std::fabs(s.measured[0] - flip[0]) * s.w / 2,
                     fy = std::fabs(s.measured[1] - flip[1]) * s.h / 2;
        t.controlFollowed += fx <= kUpFollowTolPx && fy <= kUpFollowTolPx;
    }
    if (!s.focus || !s.rw || !s.rh) return;
    // The eye's measured clip shift (the off-axis terms move by minus it), through the remap drawn.
    const double ecx = -(s.measured[0] - un[0]), ecy = -(s.measured[1] - un[1]);
    double px = 0, py = 0;
    up_focus_drawn(s.remapDrawn, s.remap0, ecx, ecy, s.rw, s.rh, px, py);
    ++t.focusJudged;
    t.focusFollowed +=
        std::fabs(px - s.focusJitter[0]) <= kUpFollowTolPx && std::fabs(py - s.focusJitter[1]) <= kUpFollowTolPx;
}

inline double up_pct(uint64_t part, uint64_t whole) {
    return whole ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
}

// ---- The gates (ac_checks 1, at the session's end) ----

inline constexpr double kUpFollowPass = 95.0;  // % of the judged samples within a twentieth of a pixel
inline constexpr double kUpControlMax = 20.0;  // the flipped sign may match at most this share
inline constexpr double kUpInputsPass = 95.0;  // % of frames with the colour and depth taken
inline constexpr uint64_t kUpFollowMin = 8;    // samples the verdict needs (each eye's and focus view's)

struct UpInputsGate {
    bool live = false;
    std::string off;
    UpFollowTally follow;
    std::string fit;  // the fg-vectors check's numbers (the strict fit by class), "" when it didn't run
    bool fitPass = false;
    uint64_t cameraMissing = 0;
    uint64_t frames = 0, colourOk = 0, depthOk = 0;
};

inline std::string up_gate_inputs(const UpInputsGate& g, bool& pass) {
    std::string failed;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    const UpFollowTally& t = g.follow;
    if (!g.live)
        fail("not live: " + g.off);
    else {
        if (t.judged < kUpFollowMin)
            fail(printf_string("%llu jitter samples read back, %llu needed", static_cast<unsigned long long>(t.judged),
                               static_cast<unsigned long long>(kUpFollowMin)));
        else if (up_pct(t.followed, t.judged) < kUpFollowPass)
            fail(printf_string("jitter_follow below %.0f", kUpFollowPass));
        if (t.focusJudged >= kUpFollowMin && up_pct(t.focusFollowed, t.focusJudged) < kUpFollowPass)
            fail(printf_string("focus_follow below %.0f", kUpFollowPass));
        if (g.fit.empty())
            fail("no vectors fit read back");
        else if (!g.fitPass)
            fail("vectors_fit CHECK");
        if (g.cameraMissing) fail("cbCamera missing on some frames");
        if (up_pct(g.colourOk, g.frames) < kUpInputsPass)
            fail(printf_string("colour taken in under %.0f%% of frames", kUpInputsPass));
        if (up_pct(g.depthOk, g.frames) < kUpInputsPass)
            fail(printf_string("depth taken in under %.0f%% of frames", kUpInputsPass));
    }
    pass = failed.empty();
    return printf_string(
        "ac gate dlss-inputs: jitter_follow=%.1f focus_follow=%.1f judged=%llu focus_judged=%llu max_err_px=%.4f "
        "vectors_fit=%s camera_missing=%llu colour=%llu/%llu depth=%llu/%llu -> %s",
        up_pct(t.followed, t.judged), up_pct(t.focusFollowed, t.focusJudged), static_cast<unsigned long long>(t.judged),
        static_cast<unsigned long long>(t.focusJudged), t.maxErrPx, g.fit.empty() ? "none" : g.fit.c_str(),
        static_cast<unsigned long long>(g.cameraMissing), static_cast<unsigned long long>(g.colourOk),
        static_cast<unsigned long long>(g.frames), static_cast<unsigned long long>(g.depthOk),
        static_cast<unsigned long long>(g.frames), pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}

// The control: the jitter's sign flipped in the comparison must not follow.
inline std::string up_gate_inputs_control(const UpInputsGate& g, bool& failedAsItMust) {
    const UpFollowTally& t = g.follow;
    const double flipped = up_pct(t.controlFollowed, t.controlJudged);
    failedAsItMust = g.live && t.controlJudged >= kUpFollowMin && flipped <= kUpControlMax;
    return printf_string(
        "ac gate dlss-inputs control: jitter_follow=%.1f (the jitter's sign flipped in the comparison; "
        "fails as it must at %.0f or below) judged=%llu -> %s",
        flipped, kUpControlMax, static_cast<unsigned long long>(t.controlJudged),
        failedAsItMust                   ? "FAIL as it must"
        : !g.live                        ? "CHECK (not live)"
        : t.controlJudged < kUpFollowMin ? printf_string("CHECK (%llu samples with a jitter over %.2f px, %llu needed)",
                                                         static_cast<unsigned long long>(t.controlJudged),
                                                         kUpFollowTolPx, static_cast<unsigned long long>(kUpFollowMin))
                                               .c_str()
                                         : "CHECK (the flipped jitter matches too: the read can't tell the sign)");
}

// Per view's evaluations. `failed`: the service answered false while the jitter was on (the view evaluated the frame
// before at these sizes and settings: no settling, no refusal expected); `refused`: false otherwise (settling, a new size,
// the format contract; the core's own line says which).
struct UpEvalTally {
    uint64_t evals = 0, failed = 0, refused = 0;
    uint64_t dlss = 0, fsr = 0, fsrFailed = 0;
    uint64_t asked = 0;  // frames the view was on (the service on for it)
};

inline constexpr double kUpDlaaMsMax = 4.0;  // GPU ms a frame for both eyes' evaluations (a sanity bound, not a target)

inline std::string up_gate_dlaa(const UpEvalTally (&v)[4], double ms, uint64_t msFrames, bool live,
                                const std::string& off, bool& pass) {
    const UpEvalTally e = {v[0].evals + v[1].evals, v[0].failed + v[1].failed, v[0].refused + v[1].refused};
    std::string failed;
    if (!live)
        failed = "not live: " + off;
    else if (!e.evals)
        failed = "no eye evaluated (is [dlss] on=1?)";
    else if (e.failed)
        failed = "evaluations failed";
    else if (msFrames && ms > kUpDlaaMsMax)
        failed = printf_string("over %.1f ms a frame", kUpDlaaMsMax);
    pass = failed.empty();
    return printf_string(
        "ac gate dlaa: evals=%llu failed=%llu refused=%llu ms=%s -> %s", static_cast<unsigned long long>(e.evals),
        static_cast<unsigned long long>(e.failed), static_cast<unsigned long long>(e.refused),
        msFrames ? printf_string("%.3f", ms).c_str() : "not timed", pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}

struct UpFocusModes {
    std::vector<std::pair<int, int>> seen;  // (upscaler, scale x 1000)
    double scaleMin = 1;
    void add(int upscaler, double scale) {
        const std::pair<int, int> k(upscaler, static_cast<int>(std::lround(scale * 1000)));
        if (std::find(seen.begin(), seen.end(), k) == seen.end() && seen.size() < 32) seen.push_back(k);
        scaleMin = std::min(scaleMin, scale);
    }
};

// 0.9.12: the focus views evaluated in this share of the frames their eyes were, at least (every frame since 0.9.12,
// whatever W4 replays; under it the focus view went between upscaled and not).
inline constexpr double kUpFocusEvalsPass = 95.0;

inline std::string up_gate_focus(const UpEvalTally (&v)[4], const UpFocusModes& m, bool live, const std::string& off,
                                 bool& pass) {
    const uint64_t evals = v[2].evals + v[3].evals, failed = v[2].failed + v[3].failed;
    const uint64_t eyeEvals = v[0].evals + v[1].evals;
    std::string why;
    if (!live)
        why = "not live: " + off;
    else if (!evals)
        why = "no focus view evaluated";
    else if (failed)
        why = "evaluations failed";
    else if (up_pct(evals, eyeEvals) < kUpFocusEvalsPass)
        why =
            printf_string("the focus views evaluated in under %.0f%% of the frames their eyes were", kUpFocusEvalsPass);
    pass = why.empty();
    return printf_string(
        "ac gate dlss-focus: modes=%zu evals=%llu failed=%llu refused=%llu scale_min=%.3f focus_evals=%llu/%llu -> %s",
        m.seen.size(), static_cast<unsigned long long>(evals), static_cast<unsigned long long>(failed),
        static_cast<unsigned long long>(v[2].refused + v[3].refused), m.seen.empty() ? 1.0 : m.scaleMin,
        static_cast<unsigned long long>(evals), static_cast<unsigned long long>(eyeEvals),
        pass ? "PASS" : ("CHECK (" + why + ")").c_str());
}

inline std::string up_gate_fsr(const UpEvalTally (&v)[4], bool live, bool& pass) {
    uint64_t evals = 0, failed = 0;
    for (const UpEvalTally& t : v) {
        evals += t.fsr;
        failed += t.fsrFailed;
    }
    std::string why;
    if (!live)
        why = "not live";
    else if (!evals && !failed)
        why = "FSR never chosen this session";
    else if (failed)
        why = "evaluations failed under FSR";
    pass = why.empty();
    return printf_string("ac gate fsr: evals=%llu failed=%llu -> %s", static_cast<unsigned long long>(evals),
                         static_cast<unsigned long long>(failed), pass ? "PASS" : ("CHECK (" + why + ")").c_str());
}

// A change of the service's answer for a view (on, upscaler, render scale) seen by the mod; failed: on afterwards, and no
// evaluation of that view within kUpSwitchFrames.
inline constexpr uint64_t kUpSwitchFrames = 240;  // frames (over 3 s at 72 Hz: the core settles a change in 500 ms)

struct UpSwitch {
    int on = -1, upscaler = -1;
    double scale = -1;
    uint64_t pendingSince = UINT64_MAX;  // a switch to on waiting for its first evaluation
};
struct UpSwitchTally {
    uint64_t switches = 0, failed = 0;
};
// The view's state this frame: true when it changed (a switch counted).
inline bool up_switch_step(UpSwitch& s, UpSwitchTally& t, int on, int upscaler, double scale, uint64_t frame) {
    if (s.pendingSince != UINT64_MAX && frame > s.pendingSince + kUpSwitchFrames) {
        ++t.failed;
        s.pendingSince = UINT64_MAX;
    }
    const bool first = s.on < 0;
    const bool changed = !first && (on != s.on || upscaler != s.upscaler || std::fabs(scale - s.scale) > 1e-6);
    s.on = on;
    s.upscaler = upscaler;
    s.scale = scale;
    if (changed) {
        ++t.switches;
        s.pendingSince = on ? frame : UINT64_MAX;
    }
    return changed;
}
inline void up_switch_evaluated(UpSwitch& s) {
    s.pendingSince = UINT64_MAX;
}

inline std::string up_gate_switch(const UpSwitchTally& t, bool live, bool& pass) {
    std::string why;
    if (!live)
        why = "not live";
    else if (!t.switches)
        why = "no switch this session (change the headset menu's DLSS page: on/off, DLSS/FSR, focus mode)";
    else if (t.failed)
        why = "a switch on never evaluated";
    pass = why.empty();
    return printf_string("ac gate upscaler-switch: switches=%llu failed=%llu -> %s",
                         static_cast<unsigned long long>(t.switches), static_cast<unsigned long long>(t.failed),
                         pass ? "PASS" : ("CHECK (" + why + ")").c_str());
}

// ---- dlss-steady: the upscaled eye steadier than its jittered input where nothing moves ----
//
// A grid of eye 0's texels read before the evaluation (the jittered input) and after it (the output), with the vectors
// there, on two consecutive frames; a texel counts where both frames' vectors are under kUpStillPx. The mean change of
// the output against the input's: DLAA takes the jitter out, so the output changes less. A wrong jitter sign or wrong
// vectors keep (or add) the shake.
inline constexpr float kUpStillPx = 0.1f;
inline constexpr uint64_t kUpSteadyMin = 200;  // texels the verdict needs

struct UpSteadyTexel {
    float inA = 0, outA = 0, vA = 0;  // frame N: input and output luminance, the vector's length
    float inB = 0, outB = 0, vB = 0;  // frame N + 1
};
struct UpSteadyTally {
    uint64_t pairs = 0, texels = 0;
    double inSum = 0, outSum = 0;
};
inline void up_steady_add(UpSteadyTally& t, const UpSteadyTexel& x) {
    if (!(x.vA < kUpStillPx) || !(x.vB < kUpStillPx) || !std::isfinite(x.inA) || !std::isfinite(x.inB) ||
        !std::isfinite(x.outA) || !std::isfinite(x.outB))
        return;
    ++t.texels;
    t.inSum += std::fabs(x.inB - x.inA);
    t.outSum += std::fabs(x.outB - x.outA);
}
inline bool up_steady_ok(const UpSteadyTally& t) {
    return t.texels >= kUpSteadyMin && t.outSum < t.inSum;
}
inline std::string up_gate_steady(const UpSteadyTally& t, bool live, bool& pass) {
    const double in = t.texels ? t.inSum / t.texels : 0, out = t.texels ? t.outSum / t.texels : 0;
    std::string why;
    if (!live)
        why = "not live";
    else if (t.texels < kUpSteadyMin)
        why = printf_string("%llu still texels, %llu needed (hold the head and the car still for a few seconds)",
                            static_cast<unsigned long long>(t.texels), static_cast<unsigned long long>(kUpSteadyMin));
    else if (!(out < in))
        why = "the output moves as much as the jittered input";
    pass = why.empty();
    return printf_string("ac gate dlss-steady: out_change=%.5f in_change=%.5f texels=%llu pairs=%llu -> %s", out, in,
                         static_cast<unsigned long long>(t.texels), static_cast<unsigned long long>(t.pairs),
                         pass ? "PASS" : ("CHECK (" + why + ")").c_str());
}
// The control window (ac_upscale_selftest=1; 0.9.12): kUpSelftestFrames frames handing the service the negated jitter,
// once a session, from the first steady pair read back after session frame kUpSelftestAfter with at least
// kUpSelftestStill still texels (the car and the head still: on the grid, in the pits), so the control has still texels
// to judge. A session without such a moment runs no window, and the control's line says so.
inline constexpr uint64_t kUpSelftestAfter = 300, kUpSelftestFrames = 60;
inline constexpr uint64_t kUpSelftestStill = kUpSteadyMin;  // still texels in one pair (of kUpGridX x kUpGridY)

struct UpSelftestWindow {
    uint64_t from = UINT64_MAX;  // the window's first session frame (UINT64_MAX: not started)
    uint64_t triggerPair = 0;    // the session frame of the pair that started it
    uint64_t triggerStill = 0;   // its still texels
    uint64_t bestStill = 0;      // the stillest pair seen after kUpSelftestAfter (when none started it)
    uint64_t bestPair = 0;
};
// A steady pair read back (its first frame `pairFrame`, a session frame; `still` its still texels; `now` the session
// frame it came back in): true when it starts the window, from the next session frame.
inline bool up_selftest_arm(UpSelftestWindow& w, bool selftest, uint64_t pairFrame, uint64_t still, uint64_t now) {
    if (!selftest || w.from != UINT64_MAX || pairFrame < kUpSelftestAfter) return false;
    if (still > w.bestStill) {
        w.bestStill = still;
        w.bestPair = pairFrame;
    }
    if (still < kUpSelftestStill) return false;
    w.from = now + 1;
    w.triggerPair = pairFrame;
    w.triggerStill = still;
    return true;
}
inline bool up_selftest_frame(const UpSelftestWindow& w, bool selftest, uint64_t sessionFrame) {
    return selftest && w.from != UINT64_MAX && sessionFrame >= w.from && sessionFrame < w.from + kUpSelftestFrames;
}
// The still texels of one pair (the steady rule's: both frames' vectors under kUpStillPx, finite values).
inline uint64_t up_steady_still(const std::vector<UpSteadyTexel>& texels) {
    UpSteadyTally t;
    for (const UpSteadyTexel& x : texels) up_steady_add(t, x);
    return t.texels;
}

// Its control (ac_upscale_selftest=1): the same measure over the frames the jitter was handed to the service negated.
inline std::string up_gate_steady_control(const UpSteadyTally& t, bool selftest, const UpSelftestWindow& w,
                                          bool& failedAsItMust) {
    const double in = t.texels ? t.inSum / t.texels : 0, out = t.texels ? t.outSum / t.texels : 0;
    failedAsItMust = selftest && t.texels >= kUpSteadyMin && !(out < in);
    const std::string window =
        w.from == UINT64_MAX ? std::string("no window")
                             : printf_string("window from session frame %llu", static_cast<unsigned long long>(w.from));
    return printf_string(
        "ac gate dlss-steady control: out_change=%.5f in_change=%.5f texels=%llu (the jitter handed to the "
        "service negated; %s) -> %s",
        out, in, static_cast<unsigned long long>(t.texels), window.c_str(),
        failedAsItMust ? "FAIL as it must"
        : !selftest    ? "CHECK (not run: ac_upscale_selftest=1 runs it)"
        : w.from == UINT64_MAX
            ? printf_string("CHECK (not run: the session offered no still moment after session frame %llu: the "
                            "stillest pair had %llu still texels (session frame %llu), %llu needed; hold the car "
                            "and the head still a few seconds, on the grid or in the pits)",
                            static_cast<unsigned long long>(kUpSelftestAfter),
                            static_cast<unsigned long long>(w.bestStill), static_cast<unsigned long long>(w.bestPair),
                            static_cast<unsigned long long>(kUpSelftestStill))
                  .c_str()
        : t.texels < kUpSteadyMin
            ? printf_string("CHECK (%llu still texels, %llu needed: the car or the head moved in the window)",
                            static_cast<unsigned long long>(t.texels), static_cast<unsigned long long>(kUpSteadyMin))
                  .c_str()
            : "CHECK (the negated jitter came out steady too: the measure can't see a wrong sign)");
}

// ---- 0.9.20: the focus views' motion (the box's move against the vectors handed) ----
//
// A focus view shows the part of its eye the box covers, and the box follows the gaze: with the head and the scene
// still, its picture moves by the box's move. The helper is handed the frame before's box (postProjectionBefore), so a
// point's vector in the focus view is its eye's vector scaled to the focus view plus the box's move: v_f = s v_e + d,
// s the focus pixels per eye pixel, d = (box now - box before) s (x right, y down, focus pixels). The residual is
// |v_f - (s v_e + d)| at one point a frame; the control the same without d (vectors that don't carry the box's move).
inline constexpr uint64_t kUpMotionWindow = 600;       // samples a line, per focus view
inline constexpr double kUpMotionResidualPass = 0.25;  // focus pixels (the residual's median)
inline constexpr double kUpMotionMoveMin = 0.25;       // the box's median move the control needs (focus pixels)
inline constexpr uint64_t kUpMotionMin = 100;          // samples the verdict needs
inline constexpr size_t kUpMotionKeep = 200000;        // samples kept for the session's verdict, per view

struct UpMotionSample {
    double move = 0, residual = 0, control = 0;  // focus pixels
};
// One point: the box (x, y, w, h on the eye, its pixels) now and the frame before, the focus view's render size, the
// eye's vector at the point and the focus view's there (each in its own pixels). False: the box's size changed, or a
// number isn't finite.
inline bool up_motion_sample(const float (&now)[4], const float (&before)[4], float rw, float rh,
                             const float (&vEye)[2], const float (&vFocus)[2], UpMotionSample& out) {
    if (!(now[2] > 0) || !(now[3] > 0) || !(rw > 0) || !(rh > 0)) return false;
    if (std::fabs(now[2] - before[2]) > 1e-4f * now[2] || std::fabs(now[3] - before[3]) > 1e-4f * now[3]) return false;
    const double sx = static_cast<double>(rw) / now[2], sy = static_cast<double>(rh) / now[3];
    const double dx = (static_cast<double>(now[0]) - before[0]) * sx,
                 dy = (static_cast<double>(now[1]) - before[1]) * sy;
    const double ex = sx * vEye[0], ey = sy * vEye[1];
    out.move = std::hypot(dx, dy);
    out.residual = std::hypot(vFocus[0] - (ex + dx), vFocus[1] - (ey + dy));
    out.control = std::hypot(vFocus[0] - ex, vFocus[1] - ey);
    return std::isfinite(out.move) && std::isfinite(out.residual) && std::isfinite(out.control);
}

struct UpMotionWindow {
    std::vector<double> moves, residuals, controls;
    uint64_t resets = 0;
    size_t size() const { return moves.size(); }
    void add(const UpMotionSample& s) {
        if (moves.size() >= kUpMotionKeep) return;
        moves.push_back(s.move);
        residuals.push_back(s.residual);
        controls.push_back(s.control);
    }
    void clear() { *this = UpMotionWindow(); }
};
inline double up_median(std::vector<double> v) {
    if (v.empty()) return 0;
    const size_t m = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(m), v.end());
    return v[m];
}
inline double up_largest(const std::vector<double>& v) {
    return v.empty() ? 0.0 : *std::max_element(v.begin(), v.end());
}
inline std::string up_motion_line(unsigned session, int view, const UpMotionWindow& w) {
    return printf_string(
        "ac upscale: focus motion (session %u, view %d): box moves median %.3f px, largest %.3f px; vectors' residual "
        "against the box's move median %.3f px (largest %.3f); without the box's move %.3f px; resets %llu; "
        "%zu samples (one point a frame, focus pixels)",
        session, view, up_median(w.moves), up_largest(w.moves), up_median(w.residuals), up_largest(w.residuals),
        up_median(w.controls), static_cast<unsigned long long>(w.resets), w.size());
}
// The session's verdict over both focus views' samples.
inline std::string up_gate_focus_motion(const UpMotionWindow& t, bool live, bool& pass) {
    const double r = up_median(t.residuals);
    std::string why;
    if (!live)
        why = "not live";
    else if (t.size() < kUpMotionMin)
        why = printf_string("%zu samples, %llu needed", t.size(), static_cast<unsigned long long>(kUpMotionMin));
    else if (!(r <= kUpMotionResidualPass))
        why = printf_string("the vectors miss the box's move by over %.2f px (median)", kUpMotionResidualPass);
    pass = why.empty();
    return printf_string(
        "ac gate dlss-focus-motion: samples=%zu box_move_median=%.3f box_move_max=%.3f residual_median=%.3f "
        "residual_max=%.3f resets=%llu -> %s",
        t.size(), up_median(t.moves), up_largest(t.moves), r, up_largest(t.residuals),
        static_cast<unsigned long long>(t.resets), pass ? "PASS" : ("CHECK (" + why + ")").c_str());
}
// Its control: the same samples judged without the box's move must miss, when the box moved enough to tell.
inline std::string up_gate_focus_motion_control(const UpMotionWindow& t, bool live, bool& failedAsItMust) {
    const double c = up_median(t.controls), m = up_median(t.moves);
    failedAsItMust = live && t.size() >= kUpMotionMin && m >= kUpMotionMoveMin && c > kUpMotionResidualPass;
    return printf_string(
        "ac gate dlss-focus-motion control: residual without the box's move median %.3f px (box move median %.3f px, "
        "%zu samples) -> %s",
        c, m, t.size(),
        failedAsItMust            ? "FAIL as it must"
        : !live                   ? "CHECK (not live)"
        : t.size() < kUpMotionMin ? "CHECK (too few samples)"
        : m < kUpMotionMoveMin    ? printf_string("CHECK (the box moved under %.2f px a frame (median): the gaze too "
                                                  "still to tell)",
                                                  kUpMotionMoveMin)
                                        .c_str()
                                  : "CHECK (the vectors without the box's move match too: the measure can't tell)");
}

// An IEEE half (the vectors' R16G16_FLOAT) as a float.
inline float up_half(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 0x1fu, man = h & 0x3ffu;
    float v;
    if (exp == 0)
        v = std::ldexp(static_cast<float>(man), -24);
    else if (exp == 31)
        v = man ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    else
        v = std::ldexp(static_cast<float>(man | 0x400u), static_cast<int>(exp) - 25);
    return sign ? -v : v;
}

}  // namespace acmod
