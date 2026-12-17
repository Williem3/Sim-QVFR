// Assetto Corsa's mod, 0.9.15: the upscaler's foreign-pixel measure (ac_upscale_ab=1 or ac_upscale_measure=1, developer
// keys, ini only, off by default). Built with the SDK alone. Header-only: tests/ac_dlss_test.cpp runs the CPU reference,
// tests/ac_cars_warp_test.cpp the GPU pass on WARP against it.
//
// What it counts, on eye 0's view and on eye 0's focus view separately, every frame it runs: the upscaled output against
// the input it was made from, in a tone-mapped space (t(c) = c / (level + Y(c)), Y the Rec. 709 luminance, `level` the
// scene's log-average luminance kept slowly: so the linear HDR peaks don't dominate and a colour keeps its hue), an output
// pixel's luma L = Y(t) and chroma t - L:
//  - FOREIGN: an output pixel whose luma (chroma) differs from EVERY input pixel of the 5x5 around its place in the input
//    by more than a threshold (strict, loose): a colour the input there doesn't have (a beige line where the input has
//    none is foreign_chroma, not foreign_luma);
//  - OVERSHOOT (k = 1.5, 3): output luminance above k x the largest input luminance of the 3x3, above a floor;
//  - FLASH: a strictly foreign pixel whose place in the frame before (through the view's vectors) wasn't;
//  - LINES: in tiles of 32x8 pixels, a run of 8 or more strictly foreign pixels along x (horizontal) or along y (vertical);
//    the longest of each with its row or column;
//  - per zone: the view's border (8 px); the eye: on the focus rectangle's edge (8 px either side), inside it, near it
//    outside (64 px), the rest; the focus view: inside the focus mask's hole (its input depth the mask's), near it (32
//    or 64 px off), the rest; and a 16x9 map.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX  // (a test may include this first: Windows' min and max macros left out)
#endif
#include <d3d11.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "mod_probe_logic.h"

namespace acmod {

inline constexpr float kUmLumaStrict = 0.12f, kUmLumaLoose = 0.06f;         // tone-mapped luma 0..1
inline constexpr float kUmChromaStrict = 0.08f, kUmChromaLoose = 0.04f;     // tone-mapped chroma distance
inline constexpr float kUmOver1 = 1.5f, kUmOver2 = 3.0f, kUmFloor = 0.25f;  // floor: x the level
inline constexpr int kUmBorder = 8, kUmEdge = 8, kUmNear = 64;
inline constexpr int kUmTileX = 32, kUmTileY = 8, kUmRunMin = 8;
inline constexpr int kUmMapX = 16, kUmMapY = 9;
// The zones and the counters (the GPU's layout: counter k of zone z at uint z x kUmCounters + k).
inline constexpr int kUmZBorder = 0, kUmZEdge = 1, kUmZNear = 2, kUmZInside = 3, kUmZRest = 4, kUmZones = 5;
inline constexpr int kUmFcS = 0;     // foreign chroma, strict
inline constexpr int kUmFcL = 1;     // ... loose
inline constexpr int kUmFlS = 2;     // foreign luma, strict
inline constexpr int kUmFlL = 3;     // ... loose
inline constexpr int kUmO1 = 4;      // overshoot 1.5
inline constexpr int kUmO2 = 5;      // overshoot 3
inline constexpr int kUmFlash = 6;   // strictly foreign, not at its place the frame before
inline constexpr int kUmHTiles = 7;  // tiles with a horizontal run of 8 or more
inline constexpr int kUmVTiles = 8;  // ... vertical
inline constexpr int kUmPixels = 9;  // pixels judged
inline constexpr int kUmCounters = 10;
inline const char* um_zone_name(int z) {
    switch (z) {
        case kUmZBorder:
            return "border";
        case kUmZEdge:
            return "focus_edge";
        case kUmZNear:
            return "near";
        case kUmZInside:
            return "inside";
        default:
            return "rest";
    }
}

// One frame's counts (the GPU's buffer layout, uints).
struct UmFrame {
    uint32_t c[kUmZones][kUmCounters] = {};
    float maxRatio = 0, inPeak = 0, level = 0;
    uint32_t map[kUmMapY][kUmMapX] = {};
    // the longest run of each orientation (packed: len << 24 | row-or-col << 12 | start), per zone
    uint32_t hRun[kUmZones] = {}, vRun[kUmZones] = {};
    // 0.9.15, flips (tiles of kUmFlipTile, at the frame before this one): [0] the input, [1] the output; the tiles
    // judged (still: their mean vector under kUmStillPx in all three frames); per kind the flipping tiles' sums of their
    // two states' tone-mapped luma and chroma (A the frames around, B the frame that flipped) and B's colour; a map.
    uint32_t flips[2] = {}, still = 0;
    double state[2][7] = {};  // LA, LB, CA, CB, R, G, B (sums over the flipping tiles)
    uint32_t flipMap[2][kUmMapY][kUmMapX] = {};
    uint32_t total(int counter) const {
        uint32_t n = 0;
        for (int z = 0; z < kUmZones; ++z) n += c[z][counter];
        return n;
    }
};
inline constexpr uint32_t kUmAccBytes = 4096;  // the GPU's counts (uints; flips from 256)
inline constexpr uint32_t kUmBufferUints = kUmZones * kUmCounters + 4 + kUmMapX * kUmMapY + 2 * kUmZones;
inline uint32_t um_pack_run(uint32_t len, uint32_t at, uint32_t start) {
    return ((std::min<uint32_t>)(len, 255) << 24) | ((std::min<uint32_t>)(at, 4095) << 12) |
           (std::min<uint32_t>)(start, 4095);
}
inline void um_unpack(const uint32_t* u, UmFrame& f) {
    std::memcpy(f.c, u, sizeof(f.c));
    size_t i = kUmZones * kUmCounters;
    std::memcpy(&f.maxRatio, &u[i], 4);
    std::memcpy(&f.inPeak, &u[i + 1], 4);
    std::memcpy(&f.level, &u[i + 2], 4);
    i += 4;
    std::memcpy(f.map, &u[i], sizeof(f.map));
    i += kUmMapX * kUmMapY;
    std::memcpy(f.hRun, &u[i], sizeof(f.hRun));
    std::memcpy(f.vRun, &u[i + kUmZones], sizeof(f.vRun));
}

// ---- 0.9.15: flips (a tile that went and came back: a see-through fence turning solid for a frame) ----
// Tiles of kUmFlipTile output pixels, their mean tone-mapped colour in the input (at its place) and the output, and their
// mean vector length (output pixels). A tile flips at frame t-1 when t-1 differs from t-2 and from t by more than
// kUmFlipDiffer while t-2 and t agree within kUmFlipBack; only still tiles are judged (mean vector under kUmStillPx in all
// three frames: plain motion doesn't count; not motion-compensated).
inline constexpr int kUmFlipTile = 16;
inline constexpr float kUmFlipDiffer = 0.05f, kUmFlipBack = 0.025f, kUmStillPx = 2.0f;
struct UmTile {
    float out[3] = {}, in[3] = {};
    float vec = 0;
};
inline float um_dist3(const float* a, const float* b) {
    return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}

// The view's geometry for the zones (output pixels): its size; the focus rectangle inside it (w 0: none); the input's
// size and its pixel per output pixel.
struct UmGeometry {
    int w = 0, h = 0, inW = 0, inH = 0;
    float scaleX = 1, scaleY = 1;  // input pixels per output pixel
    float focus[4] = {};           // the eye: the focus rectangle (x, y, w, h); the focus view: none
};
inline int um_zone(const UmGeometry& g, int x, int y, bool hole, bool nearHole) {
    if (x < kUmBorder || y < kUmBorder || x >= g.w - kUmBorder || y >= g.h - kUmBorder) return kUmZBorder;
    if (g.focus[2] > 0) {
        const float fx0 = g.focus[0], fy0 = g.focus[1], fx1 = fx0 + g.focus[2], fy1 = fy0 + g.focus[3];
        const float px = x + 0.5f, py = y + 0.5f;
        const bool in = px >= fx0 && px < fx1 && py >= fy0 && py < fy1;
        const float dx = (std::min)(std::fabs(px - fx0), std::fabs(px - fx1)),
                    dy = (std::min)(std::fabs(py - fy0), std::fabs(py - fy1));
        const bool withinY = py >= fy0 - kUmNear && py < fy1 + kUmNear,
                   withinX = px >= fx0 - kUmNear && px < fx1 + kUmNear;
        const float d = (std::min)(withinY ? dx : 1e9f, withinX ? dy : 1e9f);
        if (d <= kUmEdge) return kUmZEdge;
        if (in) return kUmZInside;
        return d <= kUmNear ? kUmZNear : kUmZRest;
    }
    if (hole) return kUmZInside;
    return nearHole ? kUmZNear : kUmZRest;
}

inline float um_y(const float* c) {
    return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
}
inline void um_tone(const float* c, float level, float& L, float (&ch)[3]) {
    const float y = (std::max)(0.0f, um_y(c));
    const float k = 1.0f / (level + y);
    float t[3];
    for (int i = 0; i < 3; ++i) t[i] = (std::max)(0.0f, c[i]) * k;
    L = um_y(t);
    for (int i = 0; i < 3; ++i) ch[i] = t[i] - L;
}

// The CPU reference: `out` w x h RGBA floats, `in` inW x inH RGBA floats, `mv` the vectors at the input's size (x, y
// pixels; may be null), `prev` the previous frame's strict mask at the output's size (may be null), `hole` the input's
// mask hole (may be null). Writes `mask` (the strict mask) when given.
inline UmFrame um_measure_ref(const std::vector<float>& out, const std::vector<float>& in, const UmGeometry& g,
                              float level, const std::vector<float>* mv, const std::vector<uint8_t>* prev,
                              const std::vector<uint8_t>* hole, std::vector<uint8_t>* mask) {
    UmFrame f;
    f.level = level;
    std::vector<uint8_t> strict(static_cast<size_t>(g.w) * g.h, 0);
    std::vector<int> zoneOf(strict.size(), kUmZRest);
    const auto inAt = [&](int x, int y) {
        x = std::clamp(x, 0, g.inW - 1);
        y = std::clamp(y, 0, g.inH - 1);
        return &in[(static_cast<size_t>(y) * g.inW + x) * 4];
    };
    const auto holeAt = [&](int x, int y) {
        if (!hole) return false;
        x = std::clamp(x, 0, g.inW - 1);
        y = std::clamp(y, 0, g.inH - 1);
        return (*hole)[static_cast<size_t>(y) * g.inW + x] != 0;
    };
    for (int y = 0; y < g.h; ++y)
        for (int x = 0; x < g.w; ++x) {
            const int ix = static_cast<int>((x + 0.5f) * g.scaleX), iy = static_cast<int>((y + 0.5f) * g.scaleY);
            const float* o = &out[(static_cast<size_t>(y) * g.w + x) * 4];
            float Lo, cho[3];
            um_tone(o, level, Lo, cho);
            float dl = 1e9f, dc = 1e9f, peak3 = 0;
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx) {
                    const float* p = inAt(ix + dx, iy + dy);
                    float Li, chi[3];
                    um_tone(p, level, Li, chi);
                    dl = (std::min)(dl, std::fabs(Lo - Li));
                    dc = (std::min)(dc, std::sqrt((cho[0] - chi[0]) * (cho[0] - chi[0]) +
                                                  (cho[1] - chi[1]) * (cho[1] - chi[1]) +
                                                  (cho[2] - chi[2]) * (cho[2] - chi[2])));
                    if (std::abs(dx) <= 1 && std::abs(dy) <= 1) peak3 = (std::max)(peak3, um_y(p));
                    f.inPeak = (std::max)(f.inPeak, um_y(p));
                }
            const bool hl = holeAt(ix, iy);
            bool nh = false;
            for (const int d : {32, 64})
                nh = nh || holeAt(ix + d, iy) || holeAt(ix - d, iy) || holeAt(ix, iy + d) || holeAt(ix, iy - d);
            const int z = um_zone(g, x, y, hl, nh);
            uint32_t* c = f.c[z];
            ++c[kUmPixels];
            const float yo = um_y(o);
            c[kUmFcS] += dc > kUmChromaStrict;
            c[kUmFcL] += dc > kUmChromaLoose;
            c[kUmFlS] += dl > kUmLumaStrict;
            c[kUmFlL] += dl > kUmLumaLoose;
            const bool aboveFloor = yo > kUmFloor * level;
            c[kUmO1] += aboveFloor && yo > kUmOver1 * peak3;
            c[kUmO2] += aboveFloor && yo > kUmOver2 * peak3;
            if (aboveFloor && peak3 > 0) f.maxRatio = (std::max)(f.maxRatio, yo / peak3);
            const bool s = dc > kUmChromaStrict || dl > kUmLumaStrict;
            const size_t i = static_cast<size_t>(y) * g.w + x;
            strict[i] = s ? 1 : 0;
            zoneOf[i] = z;
            if (s && prev && mv) {
                const float* v =
                    &(*mv)[(static_cast<size_t>(std::clamp(iy, 0, g.inH - 1)) * g.inW + std::clamp(ix, 0, g.inW - 1)) *
                           2];
                const int px = static_cast<int>(std::floor(x + 0.5f + v[0] / g.scaleX)),
                          py = static_cast<int>(std::floor(y + 0.5f + v[1] / g.scaleY));
                const bool was =
                    px >= 0 && py >= 0 && px < g.w && py < g.h && (*prev)[static_cast<size_t>(py) * g.w + px] != 0;
                c[kUmFlash] += was ? 0 : 1;
            }
            if (s) ++f.map[(std::min)(kUmMapY - 1, y * kUmMapY / g.h)][(std::min)(kUmMapX - 1, x * kUmMapX / g.w)];
        }
    // Lines in tiles: the longest run of each orientation, a tile with one of kUmRunMin counted in its first pixel's zone.
    for (int ty = 0; ty < g.h; ty += kUmTileY)
        for (int tx = 0; tx < g.w; tx += kUmTileX) {
            uint32_t bestH = 0, bestHRow = 0, bestHX = 0, bestV = 0, bestVCol = 0, bestVY = 0;
            for (int y = ty; y < (std::min)(g.h, ty + kUmTileY); ++y) {
                uint32_t run = 0, start = 0;
                for (int x = tx; x < (std::min)(g.w, tx + kUmTileX); ++x) {
                    if (strict[static_cast<size_t>(y) * g.w + x]) {
                        if (!run) start = static_cast<uint32_t>(x);
                        ++run;
                        if (run > bestH) bestH = run, bestHRow = static_cast<uint32_t>(y), bestHX = start;
                    } else {
                        run = 0;
                    }
                }
            }
            for (int x = tx; x < (std::min)(g.w, tx + kUmTileX); ++x) {
                uint32_t run = 0, start = 0;
                for (int y = ty; y < (std::min)(g.h, ty + kUmTileY); ++y) {
                    if (strict[static_cast<size_t>(y) * g.w + x]) {
                        if (!run) start = static_cast<uint32_t>(y);
                        ++run;
                        if (run > bestV) bestV = run, bestVCol = static_cast<uint32_t>(x), bestVY = start;
                    } else {
                        run = 0;
                    }
                }
            }
            if (bestH >= static_cast<uint32_t>(kUmRunMin)) {
                const int z = zoneOf[static_cast<size_t>(bestHRow) * g.w + bestHX];
                ++f.c[z][kUmHTiles];
                f.hRun[z] = (std::max)(f.hRun[z], um_pack_run(bestH, bestHRow, bestHX));
            }
            if (bestV >= static_cast<uint32_t>(kUmRunMin)) {
                const int z = zoneOf[static_cast<size_t>(bestVY) * g.w + bestVCol];
                ++f.c[z][kUmVTiles];
                f.vRun[z] = (std::max)(f.vRun[z], um_pack_run(bestV, bestVCol, bestVY));
            }
        }
    if (mask) *mask = strict;
    return f;
}

// The tiles' means of a frame (the CPU reference of the GPU's tile pass): `out`, `in` as um_measure_ref's, `mv` may be null.
inline std::vector<UmTile> um_tiles_ref(const std::vector<float>& out, const std::vector<float>& in,
                                        const UmGeometry& g, float level, const std::vector<float>* mv) {
    const int tx = (g.w + kUmFlipTile - 1) / kUmFlipTile, ty = (g.h + kUmFlipTile - 1) / kUmFlipTile;
    std::vector<UmTile> t(static_cast<size_t>(tx) * ty);
    std::vector<int> n(t.size(), 0);
    for (int y = 0; y < g.h; ++y)
        for (int x = 0; x < g.w; ++x) {
            const size_t k = static_cast<size_t>(y / kUmFlipTile) * tx + x / kUmFlipTile;
            const int ix = (std::min)(g.inW - 1, static_cast<int>((x + 0.5f) * g.scaleX)),
                      iy = (std::min)(g.inH - 1, static_cast<int>((y + 0.5f) * g.scaleY));
            const float* o = &out[(static_cast<size_t>(y) * g.w + x) * 4];
            const float* i = &in[(static_cast<size_t>(iy) * g.inW + ix) * 4];
            const float ko = 1.0f / (level + (std::max)(0.0f, um_y(o))),
                        ki = 1.0f / (level + (std::max)(0.0f, um_y(i)));
            for (int c = 0; c < 3; ++c) {
                t[k].out[c] += (std::max)(0.0f, o[c]) * ko;
                t[k].in[c] += (std::max)(0.0f, i[c]) * ki;
            }
            if (mv) {
                const float* v = &(*mv)[(static_cast<size_t>(iy) * g.inW + ix) * 2];
                t[k].vec += std::sqrt(v[0] * v[0] / (g.scaleX * g.scaleX) + v[1] * v[1] / (g.scaleY * g.scaleY));
            }
            ++n[k];
        }
    for (size_t k = 0; k < t.size(); ++k)
        if (n[k]) {
            for (int c = 0; c < 3; ++c) {
                t[k].out[c] /= n[k];
                t[k].in[c] /= n[k];
            }
            t[k].vec /= n[k];
        }
    return t;
}
// Flips at the middle frame of three (the CPU reference of the GPU's flip pass), into `f` (flips, still, states, map).
inline void um_flips_ref(const std::vector<UmTile>& a, const std::vector<UmTile>& b, const std::vector<UmTile>& c,
                         int tx, int ty, UmFrame& f) {
    for (size_t k = 0; k < b.size() && k < a.size() && k < c.size(); ++k) {
        if ((std::max)((std::max)(a[k].vec, b[k].vec), c[k].vec) >= kUmStillPx) continue;
        ++f.still;
        for (int kind = 0; kind < 2; ++kind) {
            const float* A = kind ? a[k].out : a[k].in;
            const float* B = kind ? b[k].out : b[k].in;
            const float* C = kind ? c[k].out : c[k].in;
            if (!(um_dist3(A, B) > kUmFlipDiffer && um_dist3(C, B) > kUmFlipDiffer && um_dist3(A, C) < kUmFlipBack))
                continue;
            ++f.flips[kind];
            const float la = um_y(A), lb = um_y(B);
            const float ca[3] = {A[0] - la, A[1] - la, A[2] - la}, cb[3] = {B[0] - lb, B[1] - lb, B[2] - lb};
            const float zero[3] = {0, 0, 0};
            const double add[7] = {la, lb, um_dist3(ca, zero), um_dist3(cb, zero), B[0], B[1], B[2]};
            for (int q = 0; q < 7; ++q) f.state[kind][q] += add[q];
            const int x = static_cast<int>(k % tx), y = static_cast<int>(k / tx);
            ++f.flipMap[kind][(std::min)(kUmMapY - 1, y * kUmMapY / ty)][(std::min)(kUmMapX - 1, x * kUmMapX / tx)];
        }
    }
}

// ---- A phase's tally (eye or focus view) and its gate line ----
struct UmTally {
    uint64_t frames = 0, withAny = 0;
    double sum[kUmZones][kUmCounters] = {};
    uint32_t maxFrame[kUmCounters] = {};
    uint64_t map[kUmMapY][kUmMapX] = {};
    float maxRatio = 0, inPeak = 0;
    double levelSum = 0;
    std::vector<uint32_t> topH,
        topV;  // the longest runs seen (packed), with their zone in the low bits' place kept apart
    std::vector<int> topHZone, topVZone;
    // 0.9.15, flips: sums a frame, frames with any in the output, by the jitter's phase (of the frame that flipped)
    double flipSum[2] = {}, stillSum = 0, stateSum[2][7] = {};
    uint64_t framesFlipOut = 0, byPhase[2][32] = {}, flipMap[2][kUmMapY][kUmMapX] = {};
    void add(const UmFrame& f, uint32_t jitterPhase = 0) {
        ++frames;
        for (int k = 0; k < 2; ++k) {
            flipSum[k] += f.flips[k];
            byPhase[k][jitterPhase % 32] += f.flips[k];
            for (int q = 0; q < 7; ++q) stateSum[k][q] += f.state[k][q];
            for (int y = 0; y < kUmMapY; ++y)
                for (int x = 0; x < kUmMapX; ++x) flipMap[k][y][x] += f.flipMap[k][y][x];
        }
        stillSum += f.still;
        framesFlipOut += f.flips[1] ? 1 : 0;
        bool any = false;
        for (int k = 0; k < kUmCounters; ++k) {
            const uint32_t t = f.total(k);
            maxFrame[k] = (std::max)(maxFrame[k], t);
            if (k != kUmPixels && k != kUmFcL && k != kUmFlL && t) any = true;
        }
        withAny += any ? 1 : 0;
        for (int z = 0; z < kUmZones; ++z)
            for (int k = 0; k < kUmCounters; ++k) sum[z][k] += f.c[z][k];
        for (int y = 0; y < kUmMapY; ++y)
            for (int x = 0; x < kUmMapX; ++x) map[y][x] += f.map[y][x];
        maxRatio = (std::max)(maxRatio, f.maxRatio);
        inPeak = (std::max)(inPeak, f.inPeak);
        levelSum += f.level;
        const auto keep = [](std::vector<uint32_t>& top, std::vector<int>& zones, uint32_t run, int zone) {
            if (!run) return;
            top.push_back(run);
            zones.push_back(zone);
            for (size_t i = top.size() - 1; i > 0 && top[i] > top[i - 1]; --i) {
                std::swap(top[i], top[i - 1]);
                std::swap(zones[i], zones[i - 1]);
            }
            if (top.size() > 3) {
                top.resize(3);
                zones.resize(3);
            }
        };
        for (int z = 0; z < kUmZones; ++z) {
            keep(topH, topHZone, f.hRun[z], z);
            keep(topV, topVZone, f.vRun[z], z);
        }
    }
    double mean(int k) const {
        double s = 0;
        for (int z = 0; z < kUmZones; ++z) s += sum[z][k];
        return frames ? s / static_cast<double>(frames) : 0.0;
    }
    double meanZone(int z, int k) const { return frames ? sum[z][k] / static_cast<double>(frames) : 0.0; }
};
inline std::string um_runs_text(const std::vector<uint32_t>& top, const std::vector<int>& zones, bool horizontal) {
    std::string s;
    for (size_t i = 0; i < top.size(); ++i)
        s += printf_string("%s%u px at %s %u from %u (%s)", s.empty() ? "" : ", ", top[i] >> 24,
                           horizontal ? "row" : "column", (top[i] >> 12) & 4095, top[i] & 4095, um_zone_name(zones[i]));
    return s.empty() ? "none" : s;
}
// A phase's flips line: PASS when the output's flips a frame stay under kUmPassFlips. The input's flips (the colour
// handed: the game's own picture as the jitter moves it) beside them tell the jitter's part from the upscaler's.
inline constexpr double kUmPassFlips = 0.5;
inline std::string um_flips_line(char phase, const char* view, const UmTally& t, bool& pass) {
    const double fr = t.frames ? static_cast<double>(t.frames) : 1.0;
    pass = t.frames > 0 && t.flipSum[1] / fr <= kUmPassFlips;
    const auto states = [&](int k) {
        const double n = t.flipSum[k] > 0 ? t.flipSum[k] : 1.0;
        return printf_string("around L %.3f C %.3f -> flipped L %.3f C %.3f colour %.3f %.3f %.3f",
                             t.stateSum[k][0] / n, t.stateSum[k][2] / n, t.stateSum[k][1] / n, t.stateSum[k][3] / n,
                             t.stateSum[k][4] / n, t.stateSum[k][5] / n, t.stateSum[k][6] / n);
    };
    const auto hist = [&](int k) {
        std::string h;
        for (int i = 0; i < 32; ++i)
            h += printf_string("%s%llu", i ? " " : "", static_cast<unsigned long long>(t.byPhase[k][i]));
        return h;
    };
    std::string map;
    for (int y = 0; y < kUmMapY; ++y) {
        map += y ? " | " : "";
        for (int x = 0; x < kUmMapX; ++x)
            map += printf_string("%s%llu", x ? " " : "", static_cast<unsigned long long>(t.flipMap[1][y][x]));
    }
    return printf_string(
        "ac gate dlss-flips: phase=%c view=%s flips_in=%.2f flips_out=%.2f (tiles of %d px a frame) still_tiles=%.0f "
        "(%.3f%% / %.3f%% of them flipping) frames_with_out_flips=%.1f%% frames=%llu; input states: %s; output states: "
        "%s; output flips by the jitter's phase (0-31): %s; input's: %s; output flips' map (16x9, the session's "
        "total): %s -> %s",
        phase, view, t.flipSum[0] / fr, t.flipSum[1] / fr, kUmFlipTile, t.stillSum / fr,
        t.stillSum > 0 ? 100.0 * t.flipSum[0] / t.stillSum : 0.0,
        t.stillSum > 0 ? 100.0 * t.flipSum[1] / t.stillSum : 0.0, 100.0 * static_cast<double>(t.framesFlipOut) / fr,
        static_cast<unsigned long long>(t.frames), states(0).c_str(), states(1).c_str(), hist(1).c_str(),
        hist(0).c_str(), map.c_str(),
        !t.frames ? "CHECK (no frame measured)"
        : pass    ? "PASS"
                  : "CHECK (the output's flips a frame above 0.5)");
}

// A phase's line: PASS when the strictly foreign pixels and line tiles a frame stay near nothing (`baseline`: phase G,
// whose output is its input: anything there means the measure is wrong).
inline constexpr double kUmPassForeign = 50.0;  // strictly foreign pixels a frame (mean), all zones
inline constexpr double kUmPassLines = 1.0;     // line tiles a frame (mean)
inline std::string um_gate_line(char phase, const char* view, const UmTally& t, bool baseline, bool& pass) {
    const double fc = t.mean(kUmFcS), fl = t.mean(kUmFlS), lines = t.mean(kUmHTiles) + t.mean(kUmVTiles);
    pass = t.frames > 0 && fc + fl <= kUmPassForeign && lines <= kUmPassLines;
    std::string zones;
    for (int z = 0; z < kUmZones; ++z)
        zones +=
            printf_string("%s%s %.1f/%.1f/%.2f/%.2f", zones.empty() ? "" : ", ", um_zone_name(z), t.meanZone(z, kUmFcS),
                          t.meanZone(z, kUmFlS), t.meanZone(z, kUmHTiles), t.meanZone(z, kUmVTiles));
    std::string map;
    for (int y = 0; y < kUmMapY; ++y) {
        map += y ? " | " : "";
        for (int x = 0; x < kUmMapX; ++x)
            map += printf_string("%s%llu", x ? " " : "",
                                 static_cast<unsigned long long>(t.frames ? t.map[y][x] / t.frames : 0));
    }
    const bool zeroBase = baseline && t.frames && fc + fl + lines > 0;
    return printf_string(
        "ac gate dlss-edges: phase=%c view=%s foreign_chroma=%.1f foreign_luma=%.1f (strict, a frame; loose %.1f/%.1f) "
        "overshoot15=%.2f overshoot3=%.2f flashes=%.2f lines_h=%.2f lines_v=%.2f (tiles a frame) frames=%llu "
        "with_any=%.1f%% max_a_frame fc=%u fl=%u lines_h=%u; zones fc/fl/lines_h/lines_v: %s; longest horizontal: %s; "
        "longest vertical: %s; max out/in %.2f, input peak %.1f, level %.2f (log-average); map (strict foreign a "
        "frame, "
        "16x9 rows top to bottom): %s -> %s",
        phase, view, fc, fl, t.mean(kUmFcL), t.mean(kUmFlL), t.mean(kUmO1), t.mean(kUmO2), t.mean(kUmFlash),
        t.mean(kUmHTiles), t.mean(kUmVTiles), static_cast<unsigned long long>(t.frames),
        t.frames ? 100.0 * static_cast<double>(t.withAny) / static_cast<double>(t.frames) : 0.0, t.maxFrame[kUmFcS],
        t.maxFrame[kUmFlS], t.maxFrame[kUmHTiles], zones.c_str(), um_runs_text(t.topH, t.topHZone, true).c_str(),
        um_runs_text(t.topV, t.topVZone, false).c_str(), t.maxRatio, t.inPeak,
        t.frames ? t.levelSum / static_cast<double>(t.frames) : 0.0, map.c_str(),
        !t.frames  ? "CHECK (no frame measured)"
        : zeroBase ? "CHECK (the baseline phase G isn't zero: its output is its input, the measure is wrong)"
        : pass     ? (baseline ? "PASS (the baseline: zero by construction)" : "PASS")
                   : "CHECK (foreign pixels or lines a frame above the pass)");
}

// ---- The GPU passes (one per device) ----
class UpMeasureDraw {
  public:
    UpMeasureDraw() = default;
    UpMeasureDraw(const UpMeasureDraw&) = delete;
    UpMeasureDraw& operator=(const UpMeasureDraw&) = delete;
    ~UpMeasureDraw() { release(); }

    bool tools(ID3D11Device* device) {
        if (measureCs_) return true;
        if (failed_ || !device || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
        static const char kCs[] = R"(
cbuffer K : register(b0) { int4 size; int4 org; float4 scale; float4 focus; float4 th; float4 k; int4 flags; };
// size: out w, h, in w, h; org: the input's origin in its texture, the hole's origin in the depth; scale: in px per out
// px; focus: the eye's focus rectangle (w 0 none); th: luma strict, loose, chroma strict, loose; k: overshoot 1, 2, floor
// x level, the level when none; flags: x the hole's depth bound, y the frame before's mask valid, z vectors bound
Texture2D<float4> outTex : register(t0);
Texture2D<float4> inTex : register(t1);
Texture2D<float2> mv : register(t2);
Texture2D<float> prevMask : register(t3);
Texture2D<float> holeMap : register(t4);  // 1 the mask's hole (the input's size)
StructuredBuffer<float> levelBuf : register(t5);
RWByteAddressBuffer acc : register(u0);
RWTexture2D<float> maskNow : register(u1);
groupshared uint g_s[8][32];
groupshared uint g_z[8][32];
groupshared uint g_c[50];
groupshared uint g_hBest[8], g_vBest[32];
float Y(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
void tone(float3 c, float level, out float L, out float3 ch) {
    float y = max(0, Y(c));
    float3 t = max(c, 0) / (level + y);
    L = Y(t);
    ch = t - L;
}
bool holeAt(int2 q) {
    if (!flags.x) return false;
    q = clamp(q, int2(0, 0), size.zw - 1);
    return holeMap.Load(int3(q, 0)) > 0.5;
}
int zoneOf(int2 p, bool hl, bool nh) {
    if (any(p < 8) || any(p >= size.xy - 8)) return 0;
    if (focus.z > 0) {
        float2 c = float2(p) + 0.5;
        float2 a = focus.xy, b = focus.xy + focus.zw;
        bool inside = all(c >= a) && all(c < b);
        float dx = min(abs(c.x - a.x), abs(c.x - b.x)), dy = min(abs(c.y - a.y), abs(c.y - b.y));
        bool wy = c.y >= a.y - 64 && c.y < b.y + 64, wx = c.x >= a.x - 64 && c.x < b.x + 64;
        float d = min(wy ? dx : 1e9, wx ? dy : 1e9);
        if (d <= 8) return 1;
        if (inside) return 3;
        return d <= 64 ? 2 : 4;
    }
    if (hl) return 3;
    return nh ? 2 : 4;
}
[numthreads(32, 8, 1)]
void CS(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    if (gi < 50) g_c[gi] = 0;
    if (gi < 8) g_hBest[gi] = 0;
    if (gi < 32) g_vBest[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    int2 p = int2(gid.xy) * int2(32, 8) + int2(tid.xy);
    bool valid = all(p < size.xy);
    float level = levelBuf[0] > 0 ? levelBuf[0] : k.w;
    uint strict = 0, zone = 4;
    if (valid) {
        int2 ip = org.xy + int2((float2(p) + 0.5) * scale.xy);
        int2 lo = org.xy, hi = org.xy + size.zw - 1;
        float3 o = outTex.Load(int3(p, 0)).rgb;
        float Lo; float3 cho;
        tone(o, level, Lo, cho);
        float dl = 1e9, dc = 1e9, peak3 = 0, peak = 0;
        for (int dy = -2; dy <= 2; ++dy)
            for (int dx = -2; dx <= 2; ++dx) {
                float3 c = inTex.Load(int3(clamp(ip + int2(dx, dy), lo, hi), 0)).rgb;
                float Li; float3 chi;
                tone(c, level, Li, chi);
                dl = min(dl, abs(Lo - Li));
                dc = min(dc, length(cho - chi));
                if (abs(dx) <= 1 && abs(dy) <= 1) peak3 = max(peak3, Y(c));
                peak = max(peak, Y(c));
            }
        int2 hp = ip - org.xy;
        bool hl = holeAt(hp);
        bool nh = holeAt(hp + int2(32, 0)) || holeAt(hp - int2(32, 0)) || holeAt(hp + int2(0, 32)) ||
                  holeAt(hp - int2(0, 32)) || holeAt(hp + int2(64, 0)) || holeAt(hp - int2(64, 0)) ||
                  holeAt(hp + int2(0, 64)) || holeAt(hp - int2(0, 64));
        zone = zoneOf(p, hl, nh);
        float yo = Y(o);
        bool above = yo > k.z * level;
        uint base = zone * 10;
        InterlockedAdd(g_c[base + 9], 1);
        if (dc > th.z) InterlockedAdd(g_c[base + 0], 1);
        if (dc > th.w) InterlockedAdd(g_c[base + 1], 1);
        if (dl > th.x) InterlockedAdd(g_c[base + 2], 1);
        if (dl > th.y) InterlockedAdd(g_c[base + 3], 1);
        if (above && yo > k.x * peak3) InterlockedAdd(g_c[base + 4], 1);
        if (above && yo > k.y * peak3) InterlockedAdd(g_c[base + 5], 1);
        if (above && peak3 > 0) acc.InterlockedMax(200, asuint(yo / peak3));
        acc.InterlockedMax(204, asuint(peak));
        strict = (dc > th.z || dl > th.x) ? 1 : 0;
        if (strict && flags.y && flags.z) {
            float2 v = mv.Load(int3(clamp(ip - org.xy, int2(0, 0), size.zw - 1), 0));
            int2 q = int2(floor(float2(p) + 0.5 + v / scale.xy));
            bool was = all(q >= 0) && all(q < size.xy) && prevMask.Load(int3(q, 0)) > 0.5;
            if (!was) InterlockedAdd(g_c[base + 6], 1);
        }
        maskNow[p] = strict;
        if (strict) acc.InterlockedAdd(224 + 4 * (min(8, p.y * 9 / size.y) * 16 + min(15, p.x * 16 / size.x)), 1);
    }
    g_s[tid.y][tid.x] = strict;
    g_z[tid.y][tid.x] = zone;
    GroupMemoryBarrierWithGroupSync();
    int2 t0 = int2(gid.xy) * int2(32, 8);
    if (tid.y == 0 && tid.x < 8) {  // a row each: its longest horizontal run
        uint run = 0, start = 0, best = 0, bestStart = 0;
        for (uint x = 0; x < 32; ++x) {
            if (g_s[tid.x][x]) { if (!run) start = x; ++run; if (run > best) { best = run; bestStart = start; } }
            else run = 0;
        }
        g_hBest[tid.x] = (best << 16) | bestStart;
    }
    if (tid.y == 1) {  // a column each: its longest vertical run
        uint run = 0, start = 0, best = 0, bestStart = 0;
        for (uint y = 0; y < 8; ++y) {
            if (g_s[y][tid.x]) { if (!run) start = y; ++run; if (run > best) { best = run; bestStart = start; } }
            else run = 0;
        }
        g_vBest[tid.x] = (best << 16) | bestStart;
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) {
        uint hb = 0, hr = 0, vb = 0, vc = 0;
        for (uint r = 0; r < 8; ++r) if ((g_hBest[r] >> 16) > (hb >> 16)) { hb = g_hBest[r]; hr = r; }
        for (uint c = 0; c < 32; ++c) if ((g_vBest[c] >> 16) > (vb >> 16)) { vb = g_vBest[c]; vc = c; }
        if ((hb >> 16) >= 8) {
            uint x0 = hb & 0xffff, z = g_z[hr][x0];
            InterlockedAdd(g_c[z * 10 + 7], 1);
            acc.InterlockedMax(800 + 4 * z, (min(hb >> 16, 255u) << 24) | (min(uint(t0.y + hr), 4095u) << 12) |
                                             min(uint(t0.x + x0), 4095u));
        }
        if ((vb >> 16) >= 8) {
            uint y0 = vb & 0xffff, z = g_z[y0][vc];
            InterlockedAdd(g_c[z * 10 + 8], 1);
            acc.InterlockedMax(820 + 4 * z, (min(vb >> 16, 255u) << 24) | (min(uint(t0.x + vc), 4095u) << 12) |
                                             min(uint(t0.y + y0), 4095u));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 50 && g_c[gi]) acc.InterlockedAdd(gi * 4, g_c[gi]);
})";
        // The scene's level: the log-average luminance of a 64x36 grid of the input, kept slowly (5% a frame).
        static const char kLevel[] = R"(
cbuffer K : register(b0) { int4 rect; };  // the input's x, y, w, h
Texture2D<float4> inTex : register(t0);
RWStructuredBuffer<float> level : register(u0);
groupshared float g_sum[144];
[numthreads(16, 9, 1)]
void CS(uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    float s = 0;
    for (uint j = 0; j < 4; ++j)
        for (uint i = 0; i < 4; ++i) {
            float2 uv = (float2(tid.x * 4 + i, tid.y * 4 + j) + 0.5) / float2(64, 36);
            int2 q = rect.xy + int2(uv * rect.zw);
            float3 c = inTex.Load(int3(q, 0)).rgb;
            s += log(max(dot(c, float3(0.2126, 0.7152, 0.0722)), 0) + 1e-4);
        }
    g_sum[gi] = s;
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) {
        float t = 0;
        for (uint k = 0; k < 144; ++k) t += g_sum[k];
        float now = exp(t / 2304);
        level[0] = level[1] > 0 ? lerp(level[0], now, 0.05) : now;
        level[1] = 1;
    }
})";
        // The clamp: the colour limited per channel to v x the level; the fill: the mask's hole (the focus view's
        // input depth the mask's, 0) given the eye's colour at its place.
        static const char kVs[] = R"(
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
})";
        static const char kClamp[] = R"(
cbuffer K : register(b0) { float4 v; };
Texture2D<float4> src : register(t0);
StructuredBuffer<float> level : register(t1);
float4 PS(float4 p : SV_Position) : SV_Target {
    float4 c = src.Load(int3(p.xy, 0));
    float lim = v.x * max(level[0], 1e-4);
    return float4(min(c.rgb, lim), c.a);
})";
        static const char kFill[] = R"(
cbuffer K : register(b0) { int4 org; float4 map; };  // map: eye uv = map.xy + p * map.zw
Texture2D<float4> src : register(t0);
Texture2D<float> hole : register(t1);  // 1: the mask's hole (made at the scene's end: hole())
Texture2D<float4> eye : register(t2);
SamplerState lin : register(s0);
float4 PS(float4 p : SV_Position) : SV_Target {
    int2 q = int2(p.xy);
    if (hole.Load(int3(q, 0)) < 0.5) return src.Load(int3(q, 0));
    return eye.SampleLevel(lin, map.xy + p.xy * map.zw, 0);
})";
        // 0.9.15, flips: the tiles' means of a frame (output and input, tone-mapped; the mean vector), then the flips at
        // the frame before (from three frames' tiles), into the counts' buffer from uint 256.
        static const char kTiles[] = R"(
cbuffer K : register(b0) { int4 size; int4 org; float4 scale; float4 focus; float4 th; float4 k; int4 flags; };
// flags.z vectors bound, flags.w the tiles across
Texture2D<float4> outTex : register(t0);
Texture2D<float4> inTex : register(t1);
Texture2D<float2> mv : register(t2);
StructuredBuffer<float> levelBuf : register(t5);
RWStructuredBuffer<float4> tileOut : register(u0);  // the output's mean, the mean vector length (output px)
RWStructuredBuffer<float4> tileIn : register(u1);   // the input's mean
groupshared float4 g_o[256], g_i[256];
float Y(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
float3 tone(float3 c, float level) { return max(c, 0) / (level + max(Y(c), 0)); }
[numthreads(16, 16, 1)]
void CS(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    int2 p = int2(gid.xy) * 16 + int2(tid.xy);
    float level = levelBuf[0] > 0 ? levelBuf[0] : k.w;
    float4 o = 0, i = 0;
    if (all(p < size.xy)) {
        int2 ip = min(int2((float2(p) + 0.5) * scale.xy), size.zw - 1);
        o = float4(tone(outTex.Load(int3(p, 0)).rgb, level), 1);
        i.rgb = tone(inTex.Load(int3(org.xy + ip, 0)).rgb, level);
        if (flags.z) i.a = length(mv.Load(int3(ip, 0)) / scale.xy);
    }
    g_o[gi] = o;
    g_i[gi] = i;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 128; s > 0; s >>= 1) {
        if (gi < s) {
            g_o[gi] += g_o[gi + s];
            g_i[gi] += g_i[gi + s];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) {
        float n = max(g_o[0].a, 1);
        uint t = gid.y * flags.w + gid.x;
        tileOut[t] = float4(g_o[0].rgb / n, g_i[0].a / n);
        tileIn[t] = float4(g_i[0].rgb / n, 0);
    }
})";
        static const char kFlips[] = R"(
cbuffer K : register(b0) { int4 tiles; float4 th; };  // tiles across, down; th: differ, back, still px
StructuredBuffer<float4> oA : register(t0);
StructuredBuffer<float4> oB : register(t1);
StructuredBuffer<float4> oC : register(t2);
StructuredBuffer<float4> iA : register(t3);
StructuredBuffer<float4> iB : register(t4);
StructuredBuffer<float4> iC : register(t5);
RWByteAddressBuffer acc : register(u0);
float Y(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
void judge(uint kind, float3 a, float3 b, float3 c, uint t) {
    if (!(length(a - b) > th.x && length(c - b) > th.x && length(a - c) < th.y)) return;
    acc.InterlockedAdd((256 + kind) * 4, 1);
    float la = Y(a), lb = Y(b);
    uint base = (259 + 7 * kind) * 4;
    acc.InterlockedAdd(base, uint(la * 1000));
    acc.InterlockedAdd(base + 4, uint(lb * 1000));
    acc.InterlockedAdd(base + 8, uint(length(a - la) * 1000));
    acc.InterlockedAdd(base + 12, uint(length(b - lb) * 1000));
    acc.InterlockedAdd(base + 16, uint(b.r * 1000));
    acc.InterlockedAdd(base + 20, uint(b.g * 1000));
    acc.InterlockedAdd(base + 24, uint(b.b * 1000));
    uint x = t % tiles.x, y = t / tiles.x;
    acc.InterlockedAdd((280 + 144 * kind + min(8u, y * 9 / tiles.y) * 16 + min(15u, x * 16 / tiles.x)) * 4, 1);
}
[numthreads(64, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID) {
    uint t = id.x;
    if (t >= uint(tiles.x * tiles.y)) return;
    float4 a = oA[t], b = oB[t], c = oC[t];
    if (max(max(a.w, b.w), c.w) >= th.z) return;
    acc.InterlockedAdd(258 * 4, 1);
    judge(0, iA[t].rgb, iB[t].rgb, iC[t].rgb, t);
    judge(1, a.rgb, b.rgb, c.rgb, t);
})";
        std::vector<uint8_t> cs, lv, vs, cl, fi, ti, fl;
        bool ok = compile(kCs, sizeof(kCs) - 1, "CS", "cs_5_0", cs) &&
                  compile(kLevel, sizeof(kLevel) - 1, "CS", "cs_5_0", lv) &&
                  compile(kVs, sizeof(kVs) - 1, "VS", "vs_5_0", vs) &&
                  compile(kClamp, sizeof(kClamp) - 1, "PS", "ps_5_0", cl) &&
                  compile(kFill, sizeof(kFill) - 1, "PS", "ps_5_0", fi) &&
                  compile(kTiles, sizeof(kTiles) - 1, "CS", "cs_5_0", ti) &&
                  compile(kFlips, sizeof(kFlips) - 1, "CS", "cs_5_0", fl);
        const D3D11_BUFFER_DESC cb = {112, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_BUFFER_DESC lb = {8,
                                D3D11_USAGE_DEFAULT,
                                D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                                0,
                                D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
                                4};
        D3D11_BUFFER_DESC ab = {kUmAccBytes,
                                D3D11_USAGE_DEFAULT,
                                D3D11_BIND_UNORDERED_ACCESS,
                                0,
                                D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS,
                                0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC ad = {};
        ad.Format = DXGI_FORMAT_R32_TYPELESS;
        ad.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ad.Buffer.NumElements = kUmAccBytes / 4;
        ad.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        D3D11_RASTERIZER_DESC rs = {};
        rs.FillMode = D3D11_FILL_SOLID;
        rs.CullMode = D3D11_CULL_NONE;
        rs.DepthClipEnable = TRUE;
        D3D11_DEPTH_STENCIL_DESC dsd = {};
        ok = ok && SUCCEEDED(device->CreateComputeShader(cs.data(), cs.size(), nullptr, &measureCs_)) &&
             SUCCEEDED(device->CreateComputeShader(lv.data(), lv.size(), nullptr, &levelCs_)) &&
             SUCCEEDED(device->CreateVertexShader(vs.data(), vs.size(), nullptr, &vs_)) &&
             SUCCEEDED(device->CreatePixelShader(cl.data(), cl.size(), nullptr, &clampPs_)) &&
             SUCCEEDED(device->CreatePixelShader(fi.data(), fi.size(), nullptr, &fillPs_)) &&
             SUCCEEDED(device->CreateComputeShader(ti.data(), ti.size(), nullptr, &tilesCs_)) &&
             SUCCEEDED(device->CreateComputeShader(fl.data(), fl.size(), nullptr, &flipsCs_)) &&
             SUCCEEDED(device->CreateBuffer(&cb, nullptr, &cb_)) &&
             SUCCEEDED(device->CreateBuffer(&lb, nullptr, &level_)) &&
             SUCCEEDED(device->CreateUnorderedAccessView(level_, nullptr, &levelUav_)) &&
             SUCCEEDED(device->CreateShaderResourceView(level_, nullptr, &levelSrv_)) &&
             SUCCEEDED(device->CreateBuffer(&ab, nullptr, &acc_)) &&
             SUCCEEDED(device->CreateUnorderedAccessView(acc_, &ad, &accUav_)) &&
             SUCCEEDED(device->CreateSamplerState(&sd, &sampler_)) &&
             SUCCEEDED(device->CreateRasterizerState(&rs, &raster_)) &&
             SUCCEEDED(device->CreateDepthStencilState(&dsd, &noDepth_));
        if (!ok) {
            release();
            failed_ = true;
            return false;
        }
        device_ = device;
        return true;
    }
    void release() {
        for (ID3D11DeviceChild** p :
             {reinterpret_cast<ID3D11DeviceChild**>(&measureCs_), reinterpret_cast<ID3D11DeviceChild**>(&levelCs_),
              reinterpret_cast<ID3D11DeviceChild**>(&vs_), reinterpret_cast<ID3D11DeviceChild**>(&clampPs_),
              reinterpret_cast<ID3D11DeviceChild**>(&fillPs_), reinterpret_cast<ID3D11DeviceChild**>(&cb_),
              reinterpret_cast<ID3D11DeviceChild**>(&level_), reinterpret_cast<ID3D11DeviceChild**>(&levelUav_),
              reinterpret_cast<ID3D11DeviceChild**>(&levelSrv_), reinterpret_cast<ID3D11DeviceChild**>(&acc_),
              reinterpret_cast<ID3D11DeviceChild**>(&accUav_), reinterpret_cast<ID3D11DeviceChild**>(&sampler_),
              reinterpret_cast<ID3D11DeviceChild**>(&raster_), reinterpret_cast<ID3D11DeviceChild**>(&noDepth_),
              reinterpret_cast<ID3D11DeviceChild**>(&tilesCs_), reinterpret_cast<ID3D11DeviceChild**>(&flipsCs_)})
            if (*p) {
                (*p)->Release();
                *p = nullptr;
            }
        for (auto& slot : masks_)
            for (Mask& m : slot) m.drop();
        for (Ring& r : rings_) r.drop();
        device_ = nullptr;
    }
    // A level the clamp and the measure read: the input's log-average luminance over `rect`, kept slowly.
    void level(ID3D11DeviceContext* c, ID3D11ShaderResourceView* in, const int32_t (&rect)[4]) {
        if (!levelCs_ || !in) return;
        const int32_t k[4] = {rect[0], rect[1], rect[2], rect[3]};
        c->UpdateSubresource(cb_, 0, nullptr, k, 0, 0);
        dispatch(c, levelCs_, {in}, {levelUav_}, 1, 1);
    }
    ID3D11ShaderResourceView* level_view() const { return levelSrv_; }
    // `src` limited to v x the level into `target` (`w` x `h`); the context's state put back.
    bool clamp(ID3D11DeviceContext* c, ID3D11ShaderResourceView* src, ID3D11RenderTargetView* target, uint32_t w,
               uint32_t h, float v) {
        if (!clampPs_ || !src || !target) return false;
        const float k[4] = {v, 0, 0, 0};
        c->UpdateSubresource(cb_, 0, nullptr, k, 0, 0);
        return draw(c, clampPs_, {src, levelSrv_}, target, w, h);
    }
    // The focus view's input with its mask hole given the eye's colour: `src` (w x h) into `target`; `holeMap` FgenDraw::hole_map's;
    // eye uv = map.xy + p * map.zw.
    bool fill(ID3D11DeviceContext* c, ID3D11ShaderResourceView* src, ID3D11ShaderResourceView* holeMap,
              ID3D11ShaderResourceView* eye, ID3D11RenderTargetView* target, uint32_t w, uint32_t h,
              const float (&map)[4]) {
        if (!fillPs_ || !src || !holeMap || !eye || !target) return false;
        struct {
            int32_t o[4];
            float m[4];
        } k = {{0, 0, 0, 0}, {map[0], map[1], map[2], map[3]}};
        c->UpdateSubresource(cb_, 0, nullptr, &k, 0, 0);
        return draw(c, fillPs_, {src, holeMap, eye}, target, w, h);
    }

    // One measure: `out` (w x h) against `in` (its origin and size), the vectors `mv` at the input's size (may be null),
    // the hole's map `holeDepth` (FgenDraw::hole_map's, the input's size; may be null; `holeOrigin` unused), `slot` (0 the eye, 1
    // its focus view: the frame before's mask kept per slot). Returns a staging buffer holding the counts (kUmBufferUints uints from byte 0: um_unpack), or
    // null.
    ID3D11Buffer* measure(ID3D11DeviceContext* c, int slot, ID3D11ShaderResourceView* out, ID3D11ShaderResourceView* in,
                          const UmGeometry& g, const int32_t (&inOrigin)[2], ID3D11ShaderResourceView* mv,
                          ID3D11ShaderResourceView* holeDepth, const int32_t (&holeOrigin)[2], float levelFallback) {
        if (!measureCs_ || !out || !in || g.w <= 0 || g.h <= 0 || slot < 0 || slot > 1) return nullptr;
        Mask& now = masks_[slot][cur_[slot]];
        Mask& prev = masks_[slot][cur_[slot] ^ 1];
        if (!now.make(device_, g.w, g.h)) return nullptr;
        const bool prevOk = prev.tex && prev.w == g.w && prev.h == g.h && prev.valid;
        struct {
            int32_t size[4], org[4];
            float scale[4], focus[4], th[4], k[4];
            int32_t flags[4];
        } k = {{g.w, g.h, g.inW, g.inH},
               {inOrigin[0], inOrigin[1], holeOrigin[0], holeOrigin[1]},
               {g.scaleX, g.scaleY, 0, 0},
               {g.focus[0], g.focus[1], g.focus[2], g.focus[3]},
               {kUmLumaStrict, kUmLumaLoose, kUmChromaStrict, kUmChromaLoose},
               {kUmOver1, kUmOver2, kUmFloor, levelFallback},
               {holeDepth ? 1 : 0, prevOk ? 1 : 0, mv ? 1 : 0, 0}};
        c->UpdateSubresource(cb_, 0, nullptr, &k, 0, 0);
        const UINT zero[4] = {0, 0, 0, 0};
        c->ClearUnorderedAccessViewUint(accUav_, zero);
        dispatch(c, measureCs_, {out, in, mv, prevOk ? prev.srv : nullptr, holeDepth, levelSrv_}, {accUav_, now.uav},
                 static_cast<UINT>((g.w + kUmTileX - 1) / kUmTileX),
                 static_cast<UINT>((g.h + kUmTileY - 1) / kUmTileY));
        now.valid = true;
        cur_[slot] ^= 1;
        // 0.9.15, flips: this frame's tiles, then (three frames kept) the flips at the frame before
        Ring& r = rings_[slot];
        const int tx = (g.w + kUmFlipTile - 1) / kUmFlipTile, ty = (g.h + kUmFlipTile - 1) / kUmFlipTile;
        if (tilesCs_ && flipsCs_ && r.make(device_, tx, ty)) {
            k.flags[3] = tx;
            c->UpdateSubresource(cb_, 0, nullptr, &k, 0, 0);
            const int at = r.next;
            dispatch(c, tilesCs_, {out, in, mv, nullptr, nullptr, levelSrv_}, {r.uav[1][at], r.uav[0][at]},
                     static_cast<UINT>(tx), static_cast<UINT>(ty));
            r.next = (r.next + 1) % 3;
            r.count = (std::min)(3, r.count + 1);
            if (r.count == 3) {
                const int a = r.next, b = (r.next + 1) % 3, cc = (r.next + 2) % 3;  // (oldest first: t-2, t-1, t)
                struct {
                    int32_t tiles[4];
                    float th[4];
                } kf = {{tx, ty, 0, 0}, {kUmFlipDiffer, kUmFlipBack, kUmStillPx, 0}};
                c->UpdateSubresource(cb_, 0, nullptr, &kf, 0, 0);
                dispatch(c, flipsCs_, {r.srv[1][a], r.srv[1][b], r.srv[1][cc], r.srv[0][a], r.srv[0][b], r.srv[0][cc]},
                         {accUav_}, static_cast<UINT>((tx * ty + 63) / 64), 1);
            }
        }
        const D3D11_BUFFER_DESC sd = {kUmAccBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        ID3D11Buffer* staging = nullptr;
        if (FAILED(device_->CreateBuffer(&sd, nullptr, &staging)) || !staging) return nullptr;
        c->CopyResource(staging, acc_);
        // the level the measure used, beside the counts (copied into the slot um_unpack reads)
        const D3D11_BOX box = {0, 0, 0, 4, 1, 1};
        c->CopySubresourceRegion(staging, 0, 208, 0, 0, level_, 0, &box);
        return staging;
    }
    // A staging buffer back (never waited for): true with `f` filled, false still drawing.
    static bool read(ID3D11DeviceContext* c, ID3D11Buffer* staging, UmFrame& f, bool wait = false) {
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = c->Map(staging, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr != S_OK || !m.pData) return false;
        const auto* u = static_cast<const uint32_t*>(m.pData);
        uint32_t buf[kUmBufferUints] = {};
        // the GPU's layout: counts at 0 (50 uints), max ratio 200, peak 204, level 208, map 224, runs 800 / 820
        std::memcpy(buf, u, 50 * 4);
        buf[50] = u[50];
        buf[51] = u[51];
        buf[52] = u[52];
        std::memcpy(&buf[54], &u[56], kUmMapX * kUmMapY * 4);
        std::memcpy(&buf[54 + kUmMapX * kUmMapY], &u[200], kUmZones * 4);
        std::memcpy(&buf[54 + kUmMapX * kUmMapY + kUmZones], &u[205], kUmZones * 4);
        um_unpack(buf, f);
        // 0.9.15, flips: from uint 256 (flips in, out, still tiles; 7 sums per kind x 1000; maps from 280 and 424)
        f.flips[0] = u[256];
        f.flips[1] = u[257];
        f.still = u[258];
        for (int kind = 0; kind < 2; ++kind) {
            for (int q = 0; q < 7; ++q) f.state[kind][q] = u[259 + 7 * kind + q] / 1000.0;
            std::memcpy(f.flipMap[kind], &u[280 + 144 * kind], sizeof(f.flipMap[kind]));
        }
        c->Unmap(staging, 0);
        return true;
    }
    // A new session of measures: the frames before forgotten (the flips need three in a row).
    void restart() {
        for (Ring& r : rings_) r.count = 0;
        for (auto& slot : masks_)
            for (Mask& m : slot) m.valid = false;
    }

  private:
    struct Ring {  // three frames' tiles, output [1] and input [0]
        ID3D11Buffer* buf[2][3] = {};
        ID3D11UnorderedAccessView* uav[2][3] = {};
        ID3D11ShaderResourceView* srv[2][3] = {};
        int tx = 0, ty = 0, next = 0, count = 0;
        bool make(ID3D11Device* d, int x, int y) {
            if (buf[0][0] && tx == x && ty == y) return true;
            drop();
            const D3D11_BUFFER_DESC bd = {static_cast<UINT>(x * y * 16),
                                          D3D11_USAGE_DEFAULT,
                                          D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                                          0,
                                          D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
                                          16};
            for (int k = 0; k < 2; ++k)
                for (int i = 0; i < 3; ++i)
                    if (FAILED(d->CreateBuffer(&bd, nullptr, &buf[k][i])) ||
                        FAILED(d->CreateUnorderedAccessView(buf[k][i], nullptr, &uav[k][i])) ||
                        FAILED(d->CreateShaderResourceView(buf[k][i], nullptr, &srv[k][i]))) {
                        drop();
                        return false;
                    }
            tx = x;
            ty = y;
            return true;
        }
        void drop() {
            for (int k = 0; k < 2; ++k)
                for (int i = 0; i < 3; ++i) {
                    if (srv[k][i]) srv[k][i]->Release();
                    if (uav[k][i]) uav[k][i]->Release();
                    if (buf[k][i]) buf[k][i]->Release();
                    srv[k][i] = nullptr;
                    uav[k][i] = nullptr;
                    buf[k][i] = nullptr;
                }
            tx = ty = next = count = 0;
        }
    };
    struct Mask {
        ID3D11Texture2D* tex = nullptr;
        ID3D11UnorderedAccessView* uav = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        int w = 0, h = 0;
        bool valid = false;
        bool make(ID3D11Device* d, int width, int height) {
            if (tex && w == width && h == height) return true;
            drop();
            const D3D11_TEXTURE2D_DESC td = {static_cast<UINT>(width),
                                             static_cast<UINT>(height),
                                             1,
                                             1,
                                             DXGI_FORMAT_R8_UNORM,
                                             {1, 0},
                                             D3D11_USAGE_DEFAULT,
                                             D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                                             0,
                                             0};
            if (FAILED(d->CreateTexture2D(&td, nullptr, &tex)) ||
                FAILED(d->CreateUnorderedAccessView(tex, nullptr, &uav)) ||
                FAILED(d->CreateShaderResourceView(tex, nullptr, &srv))) {
                drop();
                return false;
            }
            w = width;
            h = height;
            valid = false;
            return true;
        }
        void drop() {
            if (srv) srv->Release();
            if (uav) uav->Release();
            if (tex) tex->Release();
            srv = nullptr;
            uav = nullptr;
            tex = nullptr;
            w = h = 0;
            valid = false;
        }
    };
    static bool compile(const char* src, size_t n, const char* entry, const char* profile, std::vector<uint8_t>& out) {
        ID3DBlob *code = nullptr, *errors = nullptr;
        const HRESULT hr = D3DCompile(src, n, "ac_upscale_measure", nullptr, nullptr, entry, profile,
                                      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
        if (errors) errors->Release();
        if (FAILED(hr) || !code) return false;
        const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
        out.assign(b, b + code->GetBufferSize());
        code->Release();
        return true;
    }
    // A dispatch with the compute stage's state put back (shader, b0, t0-5, u0-1).
    void dispatch(ID3D11DeviceContext* c, ID3D11ComputeShader* cs,
                  std::initializer_list<ID3D11ShaderResourceView*> srvs,
                  std::initializer_list<ID3D11UnorderedAccessView*> uavs, UINT gx, UINT gy) {
        ID3D11ComputeShader* oldCs = nullptr;
        ID3D11ClassInstance* inst[16] = {};
        UINT nInst = 16;
        c->CSGetShader(&oldCs, inst, &nInst);
        ID3D11Buffer* oldCb = nullptr;
        c->CSGetConstantBuffers(0, 1, &oldCb);
        ID3D11ShaderResourceView* oldSrv[6] = {};
        c->CSGetShaderResources(0, 6, oldSrv);
        ID3D11UnorderedAccessView* oldUav[2] = {};
        c->CSGetUnorderedAccessViews(0, 2, oldUav);
        ID3D11ShaderResourceView* s[6] = {};
        size_t i = 0;
        for (ID3D11ShaderResourceView* v : srvs) s[i++] = v;
        ID3D11UnorderedAccessView* u[2] = {};
        i = 0;
        for (ID3D11UnorderedAccessView* v : uavs) u[i++] = v;
        c->CSSetShader(cs, nullptr, 0);
        c->CSSetConstantBuffers(0, 1, &cb_);
        c->CSSetShaderResources(0, 6, s);
        c->CSSetUnorderedAccessViews(0, 2, u, nullptr);
        c->Dispatch(gx, gy, 1);
        ID3D11ShaderResourceView* noS[6] = {};
        ID3D11UnorderedAccessView* noU[2] = {};
        c->CSSetShaderResources(0, 6, noS);
        c->CSSetUnorderedAccessViews(0, 2, noU, nullptr);
        c->CSSetShader(oldCs, inst, nInst);
        c->CSSetConstantBuffers(0, 1, &oldCb);
        c->CSSetShaderResources(0, 6, oldSrv);
        UINT keep[2] = {static_cast<UINT>(-1), static_cast<UINT>(-1)};
        c->CSSetUnorderedAccessViews(0, 2, oldUav, keep);
        if (oldCs) oldCs->Release();
        for (UINT n = 0; n < nInst; ++n)
            if (inst[n]) inst[n]->Release();
        if (oldCb) oldCb->Release();
        for (ID3D11ShaderResourceView* v : oldSrv)
            if (v) v->Release();
        for (ID3D11UnorderedAccessView* v : oldUav)
            if (v) v->Release();
    }
    // A full-screen triangle with `ps` over `target` (w x h), the state put back (the stages it sets).
    bool draw(ID3D11DeviceContext* c, ID3D11PixelShader* ps, std::initializer_list<ID3D11ShaderResourceView*> srvs,
              ID3D11RenderTargetView* target, uint32_t w, uint32_t h) {
        ID3D11RenderTargetView* oldRtv[8] = {};
        ID3D11DepthStencilView* oldDsv = nullptr;
        c->OMGetRenderTargets(8, oldRtv, &oldDsv);
        ID3D11BlendState* oldBlend = nullptr;
        float oldFactor[4];
        UINT oldMask = 0;
        c->OMGetBlendState(&oldBlend, oldFactor, &oldMask);
        ID3D11DepthStencilState* oldDs = nullptr;
        UINT oldRef = 0;
        c->OMGetDepthStencilState(&oldDs, &oldRef);
        ID3D11RasterizerState* oldRs = nullptr;
        c->RSGetState(&oldRs);
        D3D11_VIEWPORT oldVp[16];
        UINT nVp = 16;
        c->RSGetViewports(&nVp, oldVp);
        ID3D11InputLayout* oldIl = nullptr;
        c->IAGetInputLayout(&oldIl);
        D3D11_PRIMITIVE_TOPOLOGY oldTopo;
        c->IAGetPrimitiveTopology(&oldTopo);
        ID3D11VertexShader* oldVs = nullptr;
        c->VSGetShader(&oldVs, nullptr, nullptr);
        ID3D11GeometryShader* oldGs = nullptr;
        c->GSGetShader(&oldGs, nullptr, nullptr);
        ID3D11HullShader* oldHs = nullptr;
        c->HSGetShader(&oldHs, nullptr, nullptr);
        ID3D11DomainShader* oldDsh = nullptr;
        c->DSGetShader(&oldDsh, nullptr, nullptr);
        ID3D11PixelShader* oldPs = nullptr;
        c->PSGetShader(&oldPs, nullptr, nullptr);
        ID3D11Buffer* oldCb = nullptr;
        c->PSGetConstantBuffers(0, 1, &oldCb);
        ID3D11ShaderResourceView* oldSrv[3] = {};
        c->PSGetShaderResources(0, 3, oldSrv);
        ID3D11SamplerState* oldSmp = nullptr;
        c->PSGetSamplers(0, 1, &oldSmp);
        c->OMSetRenderTargets(1, &target, nullptr);
        ID3D11ShaderResourceView* s[3] = {};
        size_t i = 0;
        for (ID3D11ShaderResourceView* v : srvs) s[i++] = v;
        c->PSSetShaderResources(0, 3, s);
        c->PSSetConstantBuffers(0, 1, &cb_);
        c->PSSetSamplers(0, 1, &sampler_);
        c->IASetInputLayout(nullptr);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(vs_, nullptr, 0);
        c->GSSetShader(nullptr, nullptr, 0);
        c->HSSetShader(nullptr, nullptr, 0);
        c->DSSetShader(nullptr, nullptr, 0);
        c->PSSetShader(ps, nullptr, 0);
        c->RSSetState(raster_);
        c->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
        c->OMSetDepthStencilState(noDepth_, 0);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        c->RSSetViewports(1, &vp);
        c->Draw(3, 0);
        ID3D11ShaderResourceView* none[3] = {};
        c->PSSetShaderResources(0, 3, none);
        c->OMSetRenderTargets(8, oldRtv, oldDsv);
        c->OMSetBlendState(oldBlend, oldFactor, oldMask);
        c->OMSetDepthStencilState(oldDs, oldRef);
        c->RSSetState(oldRs);
        c->RSSetViewports(nVp, oldVp);
        c->IASetInputLayout(oldIl);
        c->IASetPrimitiveTopology(oldTopo);
        c->VSSetShader(oldVs, nullptr, 0);
        c->GSSetShader(oldGs, nullptr, 0);
        c->HSSetShader(oldHs, nullptr, 0);
        c->DSSetShader(oldDsh, nullptr, 0);
        c->PSSetShader(oldPs, nullptr, 0);
        c->PSSetConstantBuffers(0, 1, &oldCb);
        c->PSSetShaderResources(0, 3, oldSrv);
        c->PSSetSamplers(0, 1, &oldSmp);
        for (ID3D11RenderTargetView* v : oldRtv)
            if (v) v->Release();
        for (IUnknown* u :
             std::initializer_list<IUnknown*>{oldDsv, oldBlend, oldDs, oldRs, oldIl, oldVs, oldGs, oldHs, oldDsh, oldPs,
                                              oldCb, oldSrv[0], oldSrv[1], oldSrv[2], oldSmp})
            if (u) u->Release();
        return true;
    }

    ID3D11Device* device_ = nullptr;
    bool failed_ = false;
    ID3D11ComputeShader *measureCs_ = nullptr, *levelCs_ = nullptr;
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader *clampPs_ = nullptr, *fillPs_ = nullptr;
    ID3D11Buffer *cb_ = nullptr, *level_ = nullptr, *acc_ = nullptr;
    ID3D11UnorderedAccessView *levelUav_ = nullptr, *accUav_ = nullptr;
    ID3D11ShaderResourceView* levelSrv_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11RasterizerState* raster_ = nullptr;
    ID3D11DepthStencilState* noDepth_ = nullptr;
    Mask masks_[2][2];
    Ring rings_[2];
    ID3D11ComputeShader *tilesCs_ = nullptr, *flipsCs_ = nullptr;
    int cur_[2] = {};
};

}  // namespace acmod
