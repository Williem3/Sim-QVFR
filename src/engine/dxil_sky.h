// A sky that reads a shared grid of view rays at each eye's own screen UV, found in DXIL by what the code does
// (dxil_sky.cpp): the compute shader that writes the grid, the vertex shader output that is the eye's screen UV (and
// the rows each eye projects with), and a pixel shader's samples at exactly that UV. Pure text analysis of DXC's
// disassembly, never keyed by a game's hashes or rows; dxil_rewrite's focus twin remaps the samples per eye and the
// multiview core reads the grid's and the eyes' rows to make the remap. (recon: ace/four-views-sky-eye)
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace simqvfr::dxil {

// A compute shader whose per-thread ray is origin + float(thread id x) dx + float(thread id y) dy, three float3 rows
// of one constant buffer, normalized (a dot of the ray with itself, then a reciprocal square root).
struct RayGridShape {
    bool found = false;
    std::string why;
    uint32_t cbSpace = 0, cbReg = 0;
    int originRow = -1, dxRow = -1, dyRow = -1;
    // The ray taken on one arm of a branch on a constant against 0 (another projection on the other: a paraboloid
    // map by the same shader): the constant's row and component, and whether the ray is the arm where it is 0.
    bool switched = false;
    int switchRow = -1, switchComp = -1;
    bool rayWhenZero = true;
};
RayGridShape ray_grid_shape(const std::string& csIr);

// A stereo vertex shader output that is its eye's screen UV: x = clip.x / clip.w x 0.5 + 0.5 and
// y = 0.5 - clip.y / clip.w x 0.5 of the very values it stores to SV_Position, and how each eye makes that clip from
// a direction: view values v_k = the rows' x, y, z times the input position (its w taken as 0), clip x, y, w = a
// projection row's components k times v_k. Both eyes' rows in one constant buffer; eye = SV_InstanceID & 1.
struct EyeUvShape {
    bool found = false;
    std::string why;
    std::string name;  // the output's semantic name, its register row and first column, the x and y components
    int row = -1, col = -1, compX = -1, compY = -1;
    uint32_t cbSpace = 0, cbReg = 0;
    int view[2][4] = {{-1, -1, -1, -1}, {-1, -1, -1, -1}};  // [eye][k]: the row of view value k (-1: none)
    int proj[2][3] = {{-1, -1, -1}, {-1, -1, -1}};          // [eye][x, y, w]: the projection's rows
    std::string eyeOrder;                                   // how the rows were given their eye
};
EyeUvShape eye_uv_shape(const std::string& vsIr);

// A pixel shader's samples of a 2D texture at exactly the input element `inputId`'s components compX and compY (no
// arithmetic between): the lines (of those given) and how many other uses those components have.
struct EyeUvSamples {
    std::vector<size_t> lines;
    int otherUses = 0;
};
EyeUvSamples eye_uv_samples(const std::vector<std::string>& lines, size_t begin, size_t end, int inputId, int compX,
                            int compY);
// The same over a whole pixel shader's disassembly, its input matched to `uv` by semantic name, register row and
// first column (as the linked stages place it): the samples found (empty when the input isn't there).
EyeUvSamples eye_uv_reads(const std::string& psIr, const EyeUvShape& uv);

}  // namespace simqvfr::dxil
