// What other files use from live_specks.cpp (engine/d3d12_multiview_specks.h's keys).
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/live_eyes.h"

namespace simqvfr::mv12 {
namespace impl {

struct ListState;

extern std::atomic<bool> liveVeilFix, liveSpecksLog;
extern std::atomic<int> liveResolveClear;
inline bool live_veil_fix_on() {
    return liveVeilFix.load(std::memory_order_relaxed);
}
// A compute pipeline was ever recognised as a game's MSAA resolve (msaa_pipe_set): live_resolve_after's cheap gate.
extern std::atomic<bool> liveResolveKnown;
// A resource made at `resource`'s address (forget_address): a resolve output's clear counts it as a new one.
void live_specks_made(const void* resource);
// The veil resample's constants for `veil` (as the game's launch layout gives them, and as recorded): one line per
// region and veil, and the diagnostics' veil rows when its key is on.
void live_veil_said(ID3D12Resource* veil, const LiveEyes& le, bool mapped, const float (&launch)[20],
                    const float (&c)[20]);
// The veil's rows around the region's bottom read for the diagnostics (ace_multiview_live_specks_log), on `l` while
// it is readable by a compute shader (resample_veil, after its barriers); `heap` a tail with a free slot of ours.
void live_specks_veil(List* l, ListState& s, ID3D12Resource* veil, DXGI_FORMAT format, const LiveEyes& le);
// After a dispatch (dispatchHook): the game's MSAA resolve's output cleared outside the region (and read for the
// diagnostics) when this dispatch is that resolve and the eyes are live.
void live_resolve_after(List* l, ListState& s);
// Each frame: the diagnostics' readbacks come back (their lines).
void live_specks_frame();

}  // namespace impl
}  // namespace simqvfr::mv12
