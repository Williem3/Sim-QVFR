// What other files use from ghost_audit.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/resource_guard.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::mutex ghostAuditLock;
extern std::unordered_map<const void*, uint64_t> ghostSlice0Of;
extern std::unordered_set<const void*> ghostTemporalTex;
extern std::atomic<uint64_t> ghostSlice0Ours, ghostSlice0Game;
void slice0_audit(int site, ID3D12Resource* r, UINT sub, bool viewHasDesc, bool array, UINT first, UINT n);
extern std::unordered_map<const void*, uint64_t> wholeClearedFrame;
void ghost_frame();
void ghost_second();

}  // namespace impl
}  // namespace simqvfr::mv12
