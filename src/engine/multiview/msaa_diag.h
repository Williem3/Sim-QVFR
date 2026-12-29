// The four views under the game's MSAA: diagnostics only ([experiment] ace_multiview_resolve_census,
// ace_multiview_msaa_trace, both 0 by default) and slice-1 mode's MSAA off switch's flag. Nothing here records GPU work or
// barriers into the game's lists. (recon: ace/multiview-msaa)
#pragma once

#include <string>

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

struct ListState;
extern std::atomic<bool> resolveCensusOn, msaaTraceOn, liveSlice1MsaaOn;
// A game's ResolveSubresource (`rect` null) or ResolveSubresourceRegion: named once per distinct kind pair, size,
// sample count, format and region-or-whole, counted for the per-second line.
void resolve_census(List* l, ID3D12Resource* dst, UINT dstSub, ID3D12Resource* src, UINT srcSub, DXGI_FORMAT format,
                    bool region, const D3D12_RECT* rect, UINT dstX, UINT dstY);
// Each frame: the resolve census's per-second line (only while the key is on).
void msaa_diag_frame();
// The live census ([experiment] ace_multiview_live_census): a dispatch with no rule named once with each texture it
// reads and writes, their sizes and sample counts, and whether it reads a multisampled texture.
void census_samples_say(const ListState& s, const UINT (&groups)[3]);
// A refusal of the game's resolve made again for the focus views (msaa_again) or of the MSAA depth fill (the mask
// producers): what the list had bound, once per reason. `scene`: the multisampled scene colour when known.
void msaa_trace_again(List* l, const ListState& s, uint64_t shader, const char* why, ID3D12Resource* scene);
void msaa_trace_fill(List* l, const ListState& s, ID3D12Resource* read, ID3D12Resource* msDepth, const char* why);
// A room's slice 1 state as `l` knows it, and which list left it when `l` set none (appended to `out`).
void slice1_state_text(std::string& out, List* l, const ListState& s, ID3D12Resource* r, const Room& info);

}  // namespace impl
}  // namespace simqvfr::mv12
