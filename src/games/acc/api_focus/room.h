// ACC's API route: MVR stage 2, the room that feeds the focus views.
// What the rest of the route (src/games/acc/api_focus/) uses from room.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>

#include <unordered_map>
#include <vector>
#include <cstdint>

#include "games/acc/rt_cpu.h"
#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

extern unsigned long long roomRedraws, roomCopies, roomInputCopies, roomDepthCopies;
void enter_room();
void leave_room();
D3D11_RECT room_rect();
bool room_fits();
void room_clear(ID3D11RenderTargetView* rtv);
void room_note_target(ID3D11View* v);
bool depth_format(DXGI_FORMAT f);
void room_inputs(ID3D11ShaderResourceView* const* srvs, int n);
void mvr_isolate_dump();
void room_to_twins();

// The cut from the bindings the game made: true when this draw was cut (fastCut holds what to put back).
// [experiment] acc_rt_mvr_plan: an MVR draw's resolved twins by (vertex shader, pixel shader, input layout); all stale
// when mvrPlanSerial moves (a shader shunned, the variants' buffers made, the leaf-edge or position settings, a session)
struct MvrPlan {
    ID3D11VertexShader* twin = nullptr;  // mvr_twin(vs)
    bool layoutOk = true;                // SMVR: smvr_layout's answer, and its twin
    ID3D11InputLayout* layoutTwin = nullptr;
    ID3D11Buffer* variantCb = nullptr;   // mvrVariant's buffer, or null (mvrRemapCb)
    ID3D11PixelShader* leaf = nullptr;   // leaf_twin(ps), its bias slot and code
    UINT leafSlot = 13;
    const std::vector<uint8_t>* leafCode = nullptr;
    bool posDone[2] = {false, false};    // the position twin made from [0] the game's shader, [1] the leaf twin
    ID3D11PixelShader* pos[2] = {nullptr, nullptr};
    UINT posSlot[2] = {12, 12};
    bool late = false;                   // acc_mvr_late_twins: the vertex shader was made before the session
};

extern std::unordered_map<rt::PlanKey, rt::Serialed<MvrPlan>, rt::PlanKeyHash> mvrPlans;
extern uint64_t boxesDecidedFrame;

}  // namespace api_focus_impl

}  // namespace acc
