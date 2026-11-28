// The DLSS probe's pure parts (dlss_probe.h): what a 4x4 (or 3x4) block of shader constants is, read as a camera, and
// the bookkeeping the probe's log is built from. No D3D11 here: tests/scs_dlss_probe_test.cpp drives it with plain
// matrices.
//
// A shader dots each float4 row with the position (rows), or the matrix is stored the other way (columns): both are
// tried. Kinds, strongest first:
//   - projection: a camera's own (x = a.x + c.z, y = b.y + d.z, z = e.z + f, w = +-z): its tangents, its off-centre
//     terms and its depth planes;
//   - clip: anything that ends in such a projection (projection x view, or x view x world: a per-object MVP), as long as
//     the world part keeps angles (a turn, a move, one scale): the same tangents and off-centre terms, and the camera's
//     position in the matrix's input space (the world's for a view-projection: two eyes' are the IPD apart);
//   - rigid / similarity: a turn and a move (a view or a world matrix), with one scale for a similarity; 3x4 too.
#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace scs::probe_math {

enum class Kind { none, rigid, similarity, projection, clip };
const char* kind_name(Kind kind);

struct Shape {
    Kind kind = Kind::none;
    bool rows = true;   // read as rows (row r = the floats r*4..r*4+3); false: as columns
    int rowCount = 4;   // 4, or 3 for a 3x4 affine (rigid / similarity only)
    double scale = 1;   // rigid / similarity: the uniform scale; clip: the w row's length (the world part's scale)
    bool mirrored = false;  // rigid / similarity: a negative determinant
    // projection / clip: the tangents left, right, down, up along the matrix's own right and up axes, and the forward
    // axis's place in NDC (x, y): a centred camera's is 0, 0; an off-centre one's -(r + l) / (r - l); TAA's jitter
    // moves it frame to frame.
    double tan[4] = {};
    double centre[2] = {};
    // depth = depthA + depthB / w (w the forward distance); depth: found (its planes plausible).
    double depthA = 0, depthB = 0;
    bool depth = false;
    double nearM = 0, farM = 0;
    bool infinite = false;
    // The camera's position in the matrix's input space (rigid: a view's camera; clip: solved from its x, y, w rows).
    double camera[3] = {};
    bool haveCamera = false;
};

// 16 floats as the constants hold them (four float4 rows).
Shape classify(const float* m16);
// 12 floats: three float4 rows of a 3x4 affine (x, y, z rows with the translation in .w), rigid or a similarity.
Shape classify3x4(const float* m12);

// A shape's line for the log ("clip by rows: tan -1.163/0.991/-1.137/0.953, centre 0.0801,0.0897, depth 0.100..past
// 1e+06 m, camera 12.1,-3.0,8.8").
std::string describe(const Shape& s);

// The located field of view (tangents left, right, down, up) and a shape's: whether they agree within `tol` on each
// tangent, as is or with the shape's right axis the other way (mirrored).
struct FovMatch {
    bool match = false, mirrored = false;
    double worst = 0;  // the largest tangent difference of the better reading
};
FovMatch compare_fov(const double (&shape)[4], const float (&located)[4], double tol = 0.004);
// The forward axis's place in NDC that a camera with this located field of view has: x, y.
void located_centre(const float (&located)[4], double (&centre)[2]);

// One row block of constants scanned for matrices: every 4-row window from row 0 (16 bytes a row), a hit's rows
// skipped; 3x4 affines where no 4x4 is.
struct Hit {
    int row = 0;
    Shape shape;
};
std::vector<Hit> scan_rows(const float* data, size_t rows);

// The first clip or projection hit's off-centre terms in pixels against what the located FOV gives: (measured -
// expected) * size / 2 on each axis. False: no such hit.
bool centre_offset_px(const std::vector<Hit>& hits, const float (&located)[4], unsigned width, unsigned height,
                      double (&px)[2], const Shape** used = nullptr);

// Running mean / spread / extremes of one series (the jitter in pixels).
struct Series {
    uint64_t n = 0;
    double sum = 0, sum2 = 0, lo = 0, hi = 0;
    std::vector<double> distinct;  // up to 32 distinct values (to 0.001)
    void add(double v);
    double mean() const { return n ? sum / static_cast<double>(n) : 0; }
    double stddev() const;
    std::string line(const char* unit) const;  // "n 900 mean 0.012 sd 0.250 range -0.47..0.48 px, 8 distinct"
};

// The nudge test (dlss_probe.h): each sample is the off-centre term in pixels with the signs the locates of the last
// few frames had (lag 0: the newest locate before the eye pass). The mean of sign x value per lag: the lag the game
// renders with and how far its projection followed the nudge (expected -0.5 px per sign for a half-pixel shift right
// and up).
// The nudge's signs, frame by frame: +1 or -1 from a 16-bit LFSR (`state` non-zero), not plain alternation, whose lags
// 1 and 3 read the same as 0 and 2 negated (a game one frame late would look like one following the other way).
int nudge_sign(uint32_t& state);
struct NudgeStats {
    static constexpr int kLags = 4;
    double sum[kLags][2] = {};
    uint64_t n[kLags] = {};
    void add(const int (&signs)[kLags], const double (&px)[2]);
    // The lag whose x mean is furthest from 0; -1 without samples.
    int best_lag() const;
    double mean(int lag, int axis) const { return n[lag] ? sum[lag][axis] / static_cast<double>(n[lag]) : 0; }
};

// Who last wrote each texture (the post chain's full-screen draws): for "reads its own previous output" (a temporal
// history: TAA's).
struct Writer {
    uint64_t frame = 0, draw = 0, ps = 0;
    bool known = false;
};
class WriteLog {
public:
    void wrote(const void* texture, uint64_t frame, uint64_t draw, uint64_t ps);
    Writer last(const void* texture) const;
    // `texture` read by `ps` in `frame`: last written by the same shader in an earlier frame.
    bool history(const void* texture, uint64_t frame, uint64_t ps) const;
    void forget() { entries_.clear(); }
    size_t size() const { return entries_.size(); }

private:
    struct Entry {
        const void* texture;
        Writer w;
    };
    std::vector<Entry> entries_;  // small (the post chain's targets): a linear search, the oldest dropped past 256
};

// DXGI formats by name (the common ones; "format N" otherwise), and the ones a motion-vector target has: two channels
// of 16 or 32 bits.
const char* format_name(int dxgiFormat);
bool velocity_like(int dxgiFormat);

}  // namespace scs::probe_math
