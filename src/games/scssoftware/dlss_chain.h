// Sim-QVFR's own DLSS on the SCS games (corner_dlss.cpp): the pure parts, for tests/scs_dlss_test.cpp.
//   - the game's anti-aliasing chain per eye after both eyes are drawn, by its pixel shaders' fingerprints (the DXBC
//     checksum's first two words, as the shader probe tags them): copy the scene S into C, SMAA's edges and weights, SMAA's
//     blend C -> S', the TAA (S' + history + the closest-depth targets -> T), T copied back into S'. DLSS takes the place of
//     SMAA and TAA: C copied into S' instead of the blend, DLSS in place on S' at the TAA's draw (its constants then
//     bound: the reprojection the vectors need), the TAA and the copy back skipped;
//   - the game's own jitter (its TAA keeps jittering its projection while DLSS runs: it needs TAA on for its matrix): a
//     sequence of 16 frames, measured on each eye's scene camera a few frames late, predicted from 16 frames before;
//   - the vectors: the TAA's reprojection (a view-space point from the scene's depth and the view ray, into the frame
//     before's clip by the TAA's rows 0, 1, 3) for the world, the head's motion alone (the located poses) in the cab's
//     box; the focus view's pixels through its clip remap, this frame's and the frame before's.
#pragma once

#include <cmath>
#include <cstdint>

namespace scs::dlss_chain {

enum class Role { none, copyIn, smaaEdges, smaaWeights, smaaBlend, taa, copyBack, closestDepth };
const char* role_name(Role r);
// A pixel shader's role by its id (the shader probe's simqvfr::mvs::kPixelIdGuid). ATS 1.62 and ETS2 1.62 (one engine).
Role role_of(uint64_t pixelShaderId);

// The game's jitter, per eye: what each frame's scene camera was moved by (NDC, x right, y up), measured a few frames
// late; the sequence repeats every kPeriod frames. predict(n): the value of frame n - kPeriod. A measurement is checked
// against what was predicted for its frame: locked after kLockRun good ones in a row (within kTolerancePx of the eye's
// pixel), unlocked after kMisses bad ones in a row.
class JitterTrack {
public:
    static constexpr int kPeriod = 16, kRing = 64, kLockRun = 16, kMisses = 3;
    static constexpr double kTolerancePx = 0.03;

    // Frame n's measurement (ndc x, y), `width`, `height` the eye's pixels (for the tolerance).
    void measured(uint64_t frame, double x, double y, unsigned width, unsigned height);
    // Frame n's jitter as predicted (false: nothing 16 frames before).
    bool predict(uint64_t frame, double& x, double& y) const;
    // What was handed out for frame n (to check it when its measurement comes).
    void handed(uint64_t frame, double x, double y);
    bool locked() const { return locked_; }
    // The jitter's size over the ring (ndc, the largest |x|, |y| less their means): 0 when the game doesn't jitter.
    double spread_x() const;
    double spread_y() const;
    uint64_t checks() const { return checks_; }
    uint64_t misses() const { return missesTotal_; }
    double worst_px() const { return worstPx_; }  // since the last reset_stats
    void reset_stats() { worstPx_ = 0; }
    void clear() { *this = JitterTrack{}; }

private:
    struct Entry {
        uint64_t frame = ~0ull;
        double x = 0, y = 0;
        bool handed = false;
        double hx = 0, hy = 0;
    };
    Entry ring_[kRing];
    bool locked_ = false;
    int good_ = 0, bad_ = 0;
    uint64_t checks_ = 0, missesTotal_ = 0;
    double worstPx_ = 0;
};

// The world's vector of one pixel, as the shader computes it (corner_dlss.cpp kVectorsShader): `uv` the pixel centre in
// the eye's viewport (0..1, y down), `depth` the view distance (metres; the G-buffer's -z), `taa` the TAA's rows 0..13
// (float4 each: rows 0, 1, 3 the reprojection, 8.xy its offset, 13 the view ray), `keepOffset` the row 8 term added as the
// TAA adds it. Out: the frame before's uv. False: behind the camera before.
bool world_before(const float (&taa)[14][4], double u, double v, double depth, bool keepOffset, double& bu, double& bv);

// The game's copy in and copy back around its TAA (a7d091c89f069c86, 62e1d8175f0f9afd): the scene exposed by `e`
// and compressed into [0, 1), c e / (1 + c e), what the TAA (and DLSS in its place) works on; clamped below 0.999 and
// undone, x / (e (1 - x)), into the image the tonemapping reads. Reading the compressed image as the scene (the copy
// back skipped) leaves everything but the brightest near black.
double game_compress(double c, double e);
double game_decompress(double x, double e);

// The focus view's pixel `uvFocus` (0..1 in its region) as the eye's uv through its remap (x' = a x + b, y' = c y + d in
// NDC), and back.
void focus_to_eye(const double (&remap)[4], double fu, double fv, double& eu, double& ev);
void eye_to_focus(const double (&remap)[4], double eu, double ev, double& fu, double& fv);

// Super resolution on the focus view (DlssRun::focusScale, live): from each eye pass's start to its chain's DLSS, the
// focus region is drawn at `scale` of its full size each way from the same corner (cornerPx, 0); DLSS upscales it in place
// to the full size before the copy back, and everything after reads the full region. Its side in pixels: the full side
// (box x density of the eye's targets, whole texels) through dlss::render_size, at least 1.
unsigned focus_side_px(double share, unsigned eyePx, double scale);
// The game's jitter (`ndc` of the eye's projection, x right y up) as the focus view carries it, in pixels of the focus
// view as drawn (x right, y down): through its clip remap's scale (a or c), over its drawn size.
double focus_jitter_px(double ndc, double remapScale, unsigned drawnPx, bool yAxis);

}  // namespace scs::dlss_chain
