// What other files use from msaa_resolve.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::mutex scratchLock;
extern std::map<DXGI_FORMAT, ComPtr<ID3D12Resource>> scratchUavs;
void composite_not_said(const ListState& s, const char* why, const PassTally& t, ID3D12Resource* const* roomRead,
                        const DXGI_FORMAT* roomFormat, uint32_t nRoomRead, const void* const* atlasOther,
                        uint32_t nAtlasOther);
void comp_view_text(const ViewRec& rec, const Room& room, uint32_t binding, std::string& out);
void comp_refuse_pass(const ListState& s, const char* why, const char* detail = nullptr);
// The guard: a pass made again over a focus texture only if every binding whose view we replace (a room's focus
// texture, the scene copy) is either sampled at TEXCOORD as interpolated, or loaded at the target's own pixel
// (SV_Position's x and y, converted, nothing else) from a texture of the target's size (`tw` x `th`); SV_Position used
// for nothing else, and no same-pixel load of a texture we don't replace (laid out for the atlas). Null: proven; else
// why not (static text).
struct CompReplaced {
    uint32_t binding = 0, w = 0, h = 0;  // space << 16 | register, the size of the texture we bind there
    bool mip0 = false;  // the game's view covers lower mips: right only if every read is a same-pixel load of mip 0
};
const char* comp_guard_why(const ListState& s, const std::vector<CompReplaced>& replaced, uint32_t tw, uint32_t th);
void aa_trace_pass(const ListState& s, const RootShape& shape, const UINT64* tables, bool dispatch,
                   const UINT (&groups)[3], const Geometry& g, const char* why);

}  // namespace impl
}  // namespace simqvfr::mv12
