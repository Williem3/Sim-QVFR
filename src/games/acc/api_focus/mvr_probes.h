// ACC's API route: the MVR probes (Ctrl+Alt+D with MVR on).
// What the rest of the route (src/games/acc/api_focus/) uses from mvr_probes.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include "engine/nvapi_stereo.h"
#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

void mvr_probe(ID3D11DeviceContext* context, const hooks::DrawCall& call);
extern unsigned bboxDraws, bboxUnzoomed;
extern ComPtr<ID3D11Texture2D> passZ, passZStg, passDStg;
void mvr_pixel_probe(ID3D11DeviceContext* context, const hooks::DrawCall& call, ID3D11VertexShader* gameVs);
void mvr_pixel_verdicts();

}  // namespace api_focus_impl

}  // namespace acc
