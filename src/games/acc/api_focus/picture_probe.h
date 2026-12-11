// ACC's API route: the picture probe and step pictures (settings resilience, phase 6).
// What the rest of the route (src/games/acc/api_focus/) uses from picture_probe.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include "probe/d3d11_capture.h"
#include "games/acc/api_focus_trace.h"
#include "games/acc/api_focus/common.h"

namespace acc {

struct PictureRect {
    UINT x = 0, y = 0, w = 0, h = 0;
};

bool picture_draw(ID3D11Device* dev, ID3D11DeviceContext* c, ID3D11Texture2D* src, const PictureRect* rects, int n,
                  ID3D11UnorderedAccessView* dst, const UINT* dx, const UINT* dy, const UINT* dw, const UINT* dh);

bool picture_target(ID3D11Device* dev, UINT w, UINT h, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11UnorderedAccessView>& uav,
                    ComPtr<ID3D11Texture2D>& staging);

constexpr UINT kProbeCell = 64;  // each view's 64 x 64 for the brightness probe

settings_trace::PictureSample picture_stats_of(const D3D11_MAPPED_SUBRESOURCE& m, const bool (&valid)[settings_trace::kPictureViews]);
void picture_rects(int cw, int ch, const XrRect2Di (&eyeRect)[2], PictureRect (&r)[settings_trace::kPictureViews]);
void picture_probe(ID3D11Texture2D* src, const PictureRect (&rects)[settings_trace::kPictureViews]);
void step_pictures(ID3D11Texture2D* src, const PictureRect (&rects)[settings_trace::kPictureViews]);
extern unsigned atlasCornerLogged, atlasUpscaledLogged;

}  // namespace acc
