// What other files use from final_pass.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/post_chain.h"

namespace simqvfr::mv12 {
namespace impl {

extern SRWLOCK checkSayLock;
extern std::unordered_set<const char*> checkSaid;
inline void check_skip(const char* why) {
    AcquireSRWLockExclusive(&checkSayLock);
    const bool first = checkSaid.size() < 32 && checkSaid.insert(why).second;
    ReleaseSRWLockExclusive(&checkSayLock);
    if (first) logf("d3d12 multiview: check: not recorded: %s", why);
}
void check_on_image(List* l, ID3D12Resource* image, const Geometry& g, std::shared_ptr<Probe>& out);
void final_publish(List* l, const PostPlan& plan, ID3D12Resource* finalTarget, DXGI_FORMAT copyFormat, bool again);

}  // namespace impl
}  // namespace simqvfr::mv12
