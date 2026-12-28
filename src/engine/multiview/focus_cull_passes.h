// What other files use from focus_cull_passes.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/draws.h"

namespace simqvfr::mv12 {
namespace impl {

void restore_compute(List* l, const ListState& s);

bool signature_layout(ID3D12CommandSignature* sig, IndirectLayout& out);  // (below)
void cull_read(bool all);
void cull_second();
extern std::atomic<ID3D12Resource*> debugSource;
extern SRWLOCK tallyLock;
extern std::unordered_map<ID3D12Resource*, uint64_t> tallies;
extern std::unordered_map<ID3D12Resource*, uint64_t> talliesLast;
extern SliceDrawn slice1Drawn;
extern std::atomic<uint64_t> debugSkipped[4];
enum { kSkipNotSource, kSkipMsaa, kSkipGeometry, kSkipOff };

// A pass ends (its targets rebound, or its list closed): when it drew focus passes into the debug source, slice 1's focus
// views are copied from the state the pass left it in (tracked: bound as a render target, then the game's barriers on
// it). Independent of where or how the game moves the texture next.
bool post_fallback();
void scene_copy(List* l, ListState& s, ID3D12Resource* target);
void role_copies(List* l, ListState& s);  // (focus_aa's depth and vectors copies, below)
void ghost_pass_end(List* l, ListState& s);  // (the spray ghost's probe, below)
void finish_pass(List* l, ListState& s);

}  // namespace impl
}  // namespace simqvfr::mv12
