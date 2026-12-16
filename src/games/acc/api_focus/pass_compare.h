// ACC's API route: the pass comparison of a dump frame (development builds only: Ctrl+Alt+D).
// What the rest of the route (src/games/acc/api_focus/) uses from pass_compare.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>

#include "engine/ngx_dlss.h"
#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

void dump_pass(int e, ID3D11View* game, ID3D11View* twin, const char* kind, UINT a, UINT b);
void light_gate();
bool past_scene(ID3D11View* v);

int scene_end_rule(ID3D11View* v);  // which rule past_scene answered by (pass_classify.h SceneEnd)

void log_vram(const char* when);
extern unsigned toneProbeLogs;
void copy_dlaa_into_outputs(ID3D11DeviceContext* context);
void run_focus_dlaa(ID3D11DeviceContext* context);
void output_texel(int e, double x, double y, double w, double h, int& ox, int& oy, bool shown);
void dlaa_gate(ID3D11DeviceContext* context, const D3D11_VIEWPORT& vp, ID3D11RenderTargetView* rtv);

}  // namespace api_focus_impl

}  // namespace acc
