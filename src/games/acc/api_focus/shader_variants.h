// ACC's API route: patched shader twins (glass trace, leaf edges, MVR pixel position).
// What the rest of the route (src/games/acc/api_focus/) uses from shader_variants.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <string>
#include <map>
#include <unordered_map>
#include <vector>
#include <utility>
#include <cstdint>

#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

// ---- The glass's own reflection trace over the eye's image (dxbc::add_eye_trace) ----
// 2026-11-27: inside the focus box the glass's screen-space reflections found nothing to hit (the trees and stands the
// pit building's glass reflects are outside the box) and fell back to the probes: "frosted" glass in the focus views,
// glossy in the periphery. The twin runs the trace block on the EYE's View, translucency parameters, HZB and last
// frame's image (as the eye's own draw had them, the cut's where the cut runs): the periphery's reflection, at the
// focus view's pixels.
struct GlassTwin {
    ComPtr<ID3D11PixelShader> ps;
    std::vector<std::pair<uint32_t, uint32_t>> cbs, resources;
};

extern std::map<std::string, unsigned> glassRefusals;
extern unsigned glassTwinsMade, glassLogged;
extern unsigned long long glassDraws;
extern bool glassTraceOn;
std::vector<float> buffer_floats(ID3D11Buffer* b);
void write_floats(const std::string& name, const std::vector<float>& v);
ID3D11Texture2D* view_texture(ID3D11View* v, ComPtr<ID3D11Resource>& hold);
extern unsigned glassDumpsThisFrame;
extern uint64_t glassDumpFrame;
const GlassTwin* glass_twin(ID3D11PixelShader* game, uint32_t paramsSlot);
ID3D11PixelShader* eye_march_ps(ID3D11PixelShader* ps);

// ---- The focus views' leaf edges at the eye's coarseness (alpha-tested foliage) ----
// 2026-11-26 dumps 5393/5761: the same tree meshes in both views, but the opacity mask's alpha test ran on mips
// log2(density) finer in the focus views (coverage 0.92 vs 0.97: thin, see-through canopies). The pixel shaders that
// discard get a twin whose samples feeding the discard are biased by `leafMipPercent` % of log2(the focus views'
// pixels per eye pixel) (dxbc::add_focus_mip_bias with discardOnly); colour and normals stay sharp. The twin's bias
// applies inside a rectangle (its cb13): the whole target for the redraws, the room for MVR's draws (view 1 there).
struct LeafTwin {
    ComPtr<ID3D11PixelShader> ps;
    std::vector<uint8_t> code;  // its bytecode (the position remap is made from it: pos_twin)
    UINT slot = 13;  // its bias's constant buffer slot: 13, else the highest one the shader leaves free
};

extern std::unordered_map<ID3D11PixelShader*, LeafTwin> leafTwins;
extern ComPtr<ID3D11Buffer> leafCbAll[2], leafCbRoom[2];
extern uint64_t leafBinds[2];
extern unsigned leafLogged, leafTwinsMade, leafTwinsRefused;
ID3D11PixelShader* leaf_twin(ID3D11PixelShader* ps, UINT* cbSlot = nullptr);
void leaf_update(int roomX, int pairW, int h);
bool leaf_bind(ID3D11PixelShader* game, int cls, UINT& slot, Microsoft::WRL::ComPtr<ID3D11Buffer>& gameCb);
extern unsigned posTwinsMade, posLogged;
extern bool posRemapOn;
extern ComPtr<ID3D11Buffer> posCb;
ID3D11PixelShader* pos_twin(ID3D11PixelShader* base, const std::vector<uint8_t>* baseCode, UINT* cbSlot);
bool pos_cb_update();
void mvr_census_draw(ID3D11DeviceContext* context, int kind);
void mvr_census_log();
void dump_bound_shaders(ID3D11DeviceContext* context, const wchar_t* name);
extern bool toneShadersDumped;

}  // namespace api_focus_impl

}  // namespace acc
