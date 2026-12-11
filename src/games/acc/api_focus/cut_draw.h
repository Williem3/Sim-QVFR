// ACC's API route: the cut's draws and dispatches, and putting ACC's state back.
// What the rest of the route (src/games/acc/api_focus/) uses from cut_draw.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>

#include "engine/ngx_dlss.h"
#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

bool on_draw_replace(ID3D11DeviceContext* context, hooks::Entry entry, const hooks::DrawCall& call);
void on_execute(ID3D11DeviceContext*, ID3D11CommandList*);
bool unobserved_draw(hooks::Entry e);
void on_draw_before(ID3D11DeviceContext* context, hooks::Entry entry, UINT count, UINT instances);
void on_draw_after_cut(ID3D11DeviceContext* context, hooks::Entry entry, UINT, UINT, UINT);
bool on_dispatch_cut(ID3D11DeviceContext* context, UINT x, UINT y, UINT z);
void on_dispatch_after_cut(ID3D11DeviceContext* context);

}  // namespace api_focus_impl

}  // namespace acc
