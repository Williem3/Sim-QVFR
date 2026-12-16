// ACC's API route: the settings resilience trace (api_focus_trace.h), compiled with the route's state.

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#include <utility>
#include <cstdint>

#include "games/acc/api_focus.h"
#include "engine/context_hooks.h"
#include "engine/d3d11_section_timer.h"
#include "engine/d3d11_state_guard.h"
#include "games/game_notice.h"
#include "log.h"
#include "quad/d3d11_view_resample.h"
#include "quad/offaxis_focus.h"
#include "games/acc/focus_dlaa.h"
#include "engine/ngx_dlss.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/focus_view.h"
#include "games/acc/edge_rect.h"
#include "games/acc/room_census.h"
#include "games/acc/rt_cpu.h"
#include "games/acc/api_focus_trace.h"
#include "games/acc/pass_classify.h"
#include "engine/gpu_marks.h"
#include "quad/d3d11_fixation.h"
#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/cut.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_census.h"
#include "games/acc/api_focus/eye_params.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/focus_box.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/gpu_cost.h"
#include "games/acc/api_focus/mvr_probes.h"
#include "games/acc/api_focus/rt_cpu.h"
#include "games/acc/api_focus/state.h"
#include "games/acc/api_focus/tone.h"
#include "games/acc/api_focus/twins.h"
#include "games/acc/api_focus/view_buffers.h"

namespace acc {

#include "games/acc/api_focus_trace.inl"

}  // namespace acc
