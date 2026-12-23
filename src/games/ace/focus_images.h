// ACE's focus views at the D3D12 level, offered to the layer through its adapter (quad/focus_images.h).
#pragma once

#include "../../quad/focus_images.h"

struct SqvfrD3D12MultiView;

namespace ace {

simqvfr::FocusImages& focus_images();
// The core's multi-view table when it supplies frame generation's inputs this launch (ACE's start framegen=1 and a
// core with framegen_view and framegen_caps), else null (the replay's own copies, or none).
const SqvfrD3D12MultiView* multiview_framegen();
// ACE's FSR is the focus views' upscaler now (handed at Native AA, no DLSS of ACE's evaluating): frame generation's
// eye inputs come from its dispatches, ACE's NGX evaluations are none of theirs.
bool fsr_upscales_now();

}  // namespace ace
