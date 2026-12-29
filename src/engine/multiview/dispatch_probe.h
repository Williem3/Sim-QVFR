// What other files use from dispatch_probe.cpp (SqvfrD3D12MultiView::set_dispatch_probes).
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

struct ListState;

extern std::atomic<bool> dprobeArmed;  // a round is open: the dispatch hook looks (else nothing more than a load)
// Around the game's dispatch (dispatchHook): before it (the game's arguments still bound), after it (the groups as
// dispatched). Both on the recording thread; after only pairs a before of the same call.
void dprobe_before(List* l, ListState& s);
void dprobe_after(List* l, ListState& s, UINT x, UINT y, UINT z);
// Each frame: a round armed once a second, a round's shots handed over once back.
void dprobe_frame();

}  // namespace impl
}  // namespace simqvfr::mv12
