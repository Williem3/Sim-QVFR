// ACC's API route: the per-eye passes drawn again for the focus views (trail groups, dispatches).
// What the rest of the route (src/games/acc/api_focus/) uses from eye_reissue.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>

#include <unordered_map>

#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

void trail_flush();

bool reissue_eye_draw(ID3D11DeviceContext* context, const hooks::DrawCall& call, ID3D11RenderTargetView* const* rtvs,
                      int rtTop, ID3D11DepthStencilView* dsv);

int hzb_eye(ID3D11Buffer* const (&cs)[kSlots], ID3D11ShaderResourceView* const* srvs, int nSrvs,
            ID3D11UnorderedAccessView* const* uavs, int nUavs);

void reissue_eye_dispatch(ID3D11DeviceContext* context, UINT x, UINT y, UINT z);
extern std::unordered_map<int, int> stageImages;

}  // namespace api_focus_impl

}  // namespace acc
