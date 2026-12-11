// ACC's API route: the focus views' tone mapping, paste and compose gate (steps 5b and 6).
// What the rest of the route (src/games/acc/api_focus/) uses from tone.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <string>
#include <unordered_map>

#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

extern ComPtr<ID3D11Texture2D> focusFinal;
extern ComPtr<ID3D11RenderTargetView> focusFinalRtv;
extern DXGI_FORMAT focusFinalFormat;
extern std::unordered_map<ID3D11Buffer*, ComPtr<ID3D11Buffer>> postCbs;

struct ToneGate {
    bool pending = false;
    ComPtr<ID3D11Texture2D> eyeFinal;
    float x = 0, w = 0, h = 0;
};
extern ToneGate toneGate[2];
extern int toneRectangleLogged;
extern int toneRectangleNow;
void focus_to_eye_uv(int e, double& sx, double& sy, double& bx, double& by);
extern ComPtr<ID3D11VertexShader> pasteVs;
extern ComPtr<ID3D11PixelShader> pastePs;
extern ComPtr<ID3D11Buffer> pasteParams;
extern ComPtr<ID3D11BlendState> pasteBlend;
extern ComPtr<ID3D11RasterizerState> pasteRaster;
extern ComPtr<ID3D11ShaderResourceView> focusFinalSrv;
int output_pass_eye(const D3D11_VIEWPORT& vp, ID3D11RenderTargetView* rtv, D3D11_TEXTURE2D_DESC& target);
extern ComPtr<ID3D11Texture2D> eyeSizeFinal;
void eye_size_tone_made(int e, ID3D11RenderTargetView* twin);
extern ComPtr<ID3D11Texture2D> virtualColour;
extern ComPtr<ID3D11ShaderResourceView> virtualColourSrv;

bool reissue_tone(ID3D11DeviceContext* context, const hooks::DrawCall& call, int e, const D3D11_VIEWPORT& gvp,
                  ID3D11RenderTargetView* gameRtv);

void light_gate_if_due(ID3D11View* output);
void new_frame_if_needed();
std::string gpu_label(const char* fmt, ...);
ID3D11Texture2D* texture_of(ID3D11View* v, ComPtr<ID3D11Resource>& hold);
void release_all(ID3D11View* const* v, int n);

}  // namespace api_focus_impl

}  // namespace acc
