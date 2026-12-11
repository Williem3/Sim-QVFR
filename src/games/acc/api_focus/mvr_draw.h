// ACC's API route: MVR plans and draws.
// What the rest of the route (src/games/acc/api_focus/) uses from mvr_draw.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>

#include <cstdint>

#include "games/acc/rt_cpu.h"
#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

bool mvr_draw_r4(ID3D11DeviceContext* context, UINT instances, const D3D11_VIEWPORT* cv, rt::Laps& laps);
ID3D11Buffer* pair_slot_info(ID3D11Buffer* b, int st);
extern rt::RepeatRun stateRepeat[2];
extern uint64_t stateRepeatFrame, stateRepeatFrames;
void state_repeat_note(bool pair, int key);

void state_once_done(ID3D11DeviceContext* context, ID3D11Buffer* const (&out)[2][kSlots], const D3D11_VIEWPORT* cv,
                     const D3D11_RECT* sc, uint64_t sets);

}  // namespace api_focus_impl

}  // namespace acc
