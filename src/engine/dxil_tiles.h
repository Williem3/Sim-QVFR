// Screen-tile lists in DXIL, found by what the code does (dxil_tiles.cpp): a pixel shader's lookup of a tile list by
// its pixel position / 16 with a row stride, and a compute shader that writes such a list by its group id. Pure text
// analysis of DXC's disassembly; dxil_rewrite's focus twin rewrites the lookups, the multiview core's live tile wipe
// uses the writer's shape. Never keyed by a game's hashes or rows. (recon: ace/four-views-live-periphery-passes)
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace simqvfr::dxil {

// A division of a pixel coordinate by the tile size on its way into a tile list's index: `line` (of the lines given),
// `operand` the eye-local pixel it divides (an integer pixel for an integer division, a float for fmul 1/16 or fdiv
// 16), its axis (0 x, 1 y) and its type.
struct TileDivision {
    size_t line = 0;
    std::string operand;
    int axis = 0;
    bool isFloat = false, isSigned = false;
};
// One lookup: the divisions (places in TileLookups::divisions) its tile(x) and tile(y) come from.
struct TileLookup {
    std::vector<int> divisions;
};
struct TileLookups {
    std::vector<TileDivision> divisions;  // the divisions of the lookups found, each once (lookups may share one)
    std::vector<TileLookup> lookups;      // the lookups each of whose tile values feeds nothing but tile indexes
    int left = 0;     // lookups left as the game's: a form not understood, or a tile value that feeds something else
    int stray = 0;    // pixel / 16 values that aren't a tile list's lookup (a 16-pixel block of something else)
    std::string why;  // ... why, the first few
};
// The lookups in the body lines [begin, end) of a pixel shader whose SV_Position input is signature element `posId`.
TileLookups tile_lookups(const std::vector<std::string>& lines, size_t begin, size_t end, int posId);

// A compute shader writing a screen-tile list by its group id: each store to a UAV buffer at
// ((stride x groupId.y + groupId.x) << shift) + a word below 2^shift, the stride a constant-buffer value. The UAVs
// written that way (space, register, a structured buffer of 4-byte words or a raw buffer).
struct TileWriterUav {
    uint32_t space = 0, reg = 0;
    bool raw = false;
};
struct TileWriter {
    bool found = false;
    std::string why;  // not found: why (the first reason met)
    uint32_t cbSpace = 0, cbReg = 0, row = 0, comp = 0;
    bool strideFloat = false;  // the stride read as a float and converted (fptoui)
    uint32_t shift = 0;        // 2^shift words a tile
    std::vector<TileWriterUav> uavs;
    uint32_t threads[3] = {};  // numthreads
};
TileWriter tile_writer(const std::string& ir);

}  // namespace simqvfr::dxil
