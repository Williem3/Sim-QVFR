// ACC's API route: focus-size twins of UE's eye-size textures, with views made like the game's.
// What the rest of the route (src/games/acc/api_focus/) uses from twins.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <unordered_map>

#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/rt_cpu.h"

namespace acc {

namespace api_focus_impl {

int cut_buffer_dim(int axis);  // the game's eye targets (cutPhase: the pair's "buffer" is the game's own)

bool acc_output_eye_size();

struct TwinTexture {
    ComPtr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC game{};  // the game texture's description when the twin was made
};

extern std::unordered_map<ID3D11Resource*, TwinTexture> twinTextures;
extern PtrMap<ID3D11Resource*, int> mipTwinEye;
extern UINT hzbSize[2];
ID3D11Texture2D* twin_texture(ID3D11Resource* r);

template <typename V>
struct ViewTwin {
    ID3D11Resource* game = nullptr;  // compared only
    ID3D11Texture2D* twinOf = nullptr;
    ComPtr<V> twin;                  // null: the game view isn't one to swap
    bool outputPair = false;         // decided with ACC's output-pair targets twinned (acc_output_eye_size)
};

extern std::unordered_map<ID3D11RenderTargetView*, ViewTwin<ID3D11RenderTargetView>> rtvTwins;
extern std::unordered_map<ID3D11DepthStencilView*, ViewTwin<ID3D11DepthStencilView>> dsvTwins;
extern std::unordered_map<ID3D11ShaderResourceView*, ViewTwin<ID3D11ShaderResourceView>> srvTwins;
ID3D11RenderTargetView* twin_rtv(ID3D11RenderTargetView* v);
ID3D11DepthStencilView* twin_dsv(ID3D11DepthStencilView* v);
ID3D11ShaderResourceView* twin_srv(ID3D11ShaderResourceView* v);
extern std::unordered_map<ID3D11UnorderedAccessView*, ViewTwin<ID3D11UnorderedAccessView>> uavTwins;
ID3D11UnorderedAccessView* twin_uav(ID3D11UnorderedAccessView* v);
void note_fog_volume(ID3D11UnorderedAccessView* uav, int eye);
void on_clear_depth(ID3D11DeviceContext*, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil);
void on_clear_target(ID3D11DeviceContext*, ID3D11RenderTargetView* rtv, const FLOAT* color);

}  // namespace api_focus_impl

}  // namespace acc
