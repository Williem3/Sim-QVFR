// ACC's API route (src/games/acc/api_focus/): the short names every part of it uses.
#pragma once

#include <wrl/client.h>

#include "engine/context_hooks.h"
#include "games/acc/focus_view.h"
#include "games/acc/pass_classify.h"
// Read before the route's globals are declared (every route header includes this file first), so their parameters
// named like those globals (frame, focusW, focusH, focusPreset) don't trip MSVC's C4459, as in the single file.
#include "games/acc/periphery_dlaa.h"
#include "games/acc/room_census.h"
#include "games/acc/room_plan.h"
#include "games/acc/rt_cpu.h"

namespace acc {
namespace api_focus_impl {

namespace hooks = simqvfr::context_hooks;
namespace fv = focus_view;
namespace pc = pass_classify;
using Microsoft::WRL::ComPtr;

}  // namespace api_focus_impl

// The route's parts were one file's anonymous namespace; the public entry points (namespace acc) use them as before.
using namespace api_focus_impl;

}  // namespace acc
