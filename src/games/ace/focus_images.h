// ACE's focus views at the D3D12 level, offered to the layer through its adapter (quad/focus_images.h).
#pragma once

#include "../../quad/focus_images.h"

struct SqvfrD3D12MultiView;

namespace ace {

simqvfr::FocusImages& focus_images();
// The core's multi-view table when it supplies frame generation's inputs this launch (ACE's start framegen=1 and a
// core with framegen_view and framegen_caps), else null (the replay's own copies, or none).
const SqvfrD3D12MultiView* multiview_framegen();

}  // namespace ace
