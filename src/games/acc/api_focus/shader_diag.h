// ACC's API route: shader diagnostics (disassembly) and the early device hook.
// What the rest of the route (src/games/acc/api_focus/) uses from shader_diag.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>

#include <string>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdint>

#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

// ---- Diagnostics: a pass's shaders as Direct3D disassembles them ---------------------------------------------------
// (acc_api_focus_shaders, default 1 in this development build's settings; local only: the game's shader code.)
// The game's device on a vtable copy, CreateVertexShader and CreatePixelShader kept by the shader they made, so a
// pass whose parameters can't be read from their values (the tone mapper's vignette) can be read as code. Shaders made
// before the session aren't seen.
using CreateShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, void**);
extern CreateShaderFn originalCreateVs, originalCreatePs, originalCreateCs;

// Input layouts with their elements and the signature they were made against: Sim-QVFR's own multi-view (SMVR) draws
// each instance twice, so a layout with per-instance data needs a twin with every per-instance step rate doubled.
using CreateInputLayoutFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*,
                                                        SIZE_T, ID3D11InputLayout**);

extern CreateInputLayoutFn originalCreateLayout;

struct KeptLayout {
    std::vector<D3D11_INPUT_ELEMENT_DESC> elements;
    std::vector<std::string> names;  // the semantic names the elements point at
    std::vector<uint8_t> signature;
    bool perInstance = false;
};

extern std::unordered_map<void*, KeptLayout> layoutsKept;
extern std::mutex shaderMutex;
extern std::unordered_map<void*, std::vector<uint8_t>> shaderCode;
extern bool lateTwinsOn;
extern std::unordered_set<void*> earlyShaders;
extern uint64_t earlyKept;
bool late_twin_gated(const void* shader);
bool is_early_shader(const void* shader);

void dump_dispatch(ID3D11DeviceContext* context, int e, UINT x, UINT y, ID3D11Buffer* const* game, ID3D11Buffer* const* focus,
                   ID3D11ShaderResourceView* const* srvs, ID3D11ShaderResourceView* const* srvTwin, int nSrv = 32,
                   bool pixel = false);  // (below)

void keep_shaders_of(ID3D11Device* dev);
void early_device_unhook();

}  // namespace api_focus_impl

}  // namespace acc
