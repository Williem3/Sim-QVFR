// ACC's API route: the Direct3D 11 observers (engine/context_hooks.h) that drive everything.
// What the rest of the route (src/games/acc/api_focus/) uses from observers.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>

#include "engine/ngx_dlss.h"
#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

void on_draw_call(ID3D11DeviceContext* context, const hooks::DrawCall& call);
void trace_watch(bool after, bool, void*, void*, void*, void*, void*, float, float, unsigned);

}  // namespace api_focus_impl

}  // namespace acc
