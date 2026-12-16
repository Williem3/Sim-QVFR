// ACC's API route: the atlas handed to the layer, and the atlas ring (development builds).
// What the rest of the route (src/games/acc/api_focus/) uses from atlas.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <string>

#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

DXGI_FORMAT typeless_of(DXGI_FORMAT f);
DXGI_FORMAT plain_view_of(DXGI_FORMAT typeless);
extern ComPtr<ID3D11VertexShader> atlasConvertVs;
extern ComPtr<ID3D11PixelShader> atlasConvertPs;
extern ComPtr<ID3D11Buffer> atlasConvertParams;
extern ComPtr<ID3D11RasterizerState> atlasConvertRaster;
extern ComPtr<ID3D11RenderTargetView> atlasRtv;

}  // namespace api_focus_impl

void ring_write();
extern bool rtMarkOn, rtPhasePicturesOn;
extern std::string rtPictureWanted;

}  // namespace acc
