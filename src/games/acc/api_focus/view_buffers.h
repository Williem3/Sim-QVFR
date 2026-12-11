// ACC's API route: CPU copies of UE's View buffers as written, and their focus twins.
// What the rest of the route (src/games/acc/api_focus/) uses from view_buffers.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <unordered_map>
#include <vector>
#include <cstdint>

#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/rt_cpu.h"

namespace acc {

namespace api_focus_impl {

// ---- The View buffers' CPU copies, as written ------------------------------------------------------------------------

struct Shadow {
    std::vector<float> floats;
    uint64_t generation = 0;
    // [experiment] acc_rt_buffer_info: looks_like_view's answer for `viewGen` (the contents it was made from), and a
    // two-eye draw's slot with nothing to do (rt::NoneVerdict)
    uint64_t viewGen = ~0ull;
    bool view = false;
    rt::NoneVerdict none;
};

extern PtrMap<ID3D11Buffer*, Shadow> shadows;
void on_map(ID3D11DeviceContext*, ID3D11Resource* r, UINT, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE& m);
void on_unmap(ID3D11DeviceContext*, ID3D11Resource* r, UINT);
void on_update(ID3D11DeviceContext*, ID3D11Resource* r, UINT, const D3D11_BOX* box, const void* data, UINT, UINT);

// ---- Focus twins of the View buffers -------------------------------------------------------------------------------

struct TwinView {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull, frame = ~0ull;
    std::vector<float> data;  // as last synthesized (the batched draws' copies are made from it)
    uint64_t version = 0;
};

// UE's volumetric fog (2026-11-15 census: per eye three compute passes into 433x348x128 RGBA16F volumes, one froxel
// per 8x8 pixels, 128 depth slices; read by the fog pass through the View: (SvPosition - ViewRectMin) x
// VolumetricFogSVPosToVolumeUV, and by translucency through WorldToClip). The froxels follow the eye's frustum, so
// the focus view's volume is a box of the eye's: a twin volume resampled from it each frame (not computed again),
// read through the focus View's own factors. The game volumes a per-eye compute pass wrote, with their eye.
struct FogVolume {
    int eye = 0;
    D3D11_TEXTURE3D_DESC game{};
    ComPtr<ID3D11ShaderResourceView> gameSrv;
    ComPtr<ID3D11Texture3D> twin;
    ComPtr<ID3D11ShaderResourceView> twinSrv;
    ComPtr<ID3D11UnorderedAccessView> twinUav;
    uint64_t resampled = ~0ull;  // the frame the twin was last filled in (~0: to be filled at its next use)
    // [experiment] acc_rt_fog_twin_keep: the twin at the other size it alternates with, kept (not made again), and the
    // frame each was last filled in (~0: never); the kept one is swapped back in and filled again (fog_twin)
    ComPtr<ID3D11Texture3D> alt;
    ComPtr<ID3D11ShaderResourceView> altSrv;
    ComPtr<ID3D11UnorderedAccessView> altUav;
    uint64_t twinFilled = ~0ull, altFilled = ~0ull;
    // The cut's (R2, 2026-11-26): the eye's fog computed at the cut's grid (ceil(cut / 8) froxels) in a volume of that
    // size, which ACC's fog passes write and its readers read while the cut runs. UE's fog grid follows the View's size
    // (455x365 for the room's 3633x2918 eyes: 2.9x the froxels of the 2076x1667 output), and a partial grid in ACC's own
    // volume can't work: its history is reprojected in 0-1 UV over the whole volume (the earlier black band).
    ComPtr<ID3D11Texture3D> cut;
    ComPtr<ID3D11ShaderResourceView> cutSrv;
    ComPtr<ID3D11UnorderedAccessView> cutUav;
    uint64_t cutWritten = ~0ull;  // the frame ACC's fog last wrote it
};

extern std::unordered_map<ID3D11Resource*, FogVolume> fogVolumes;
extern uint64_t fogVolumesSerial;
void fog_volumes_clear();
extern bool cutFogOn;
extern UINT fogGrid[2];
extern UINT cutFogGrid[2];
ID3D11Resource* view_resource(ID3D11View* v);
ID3D11ShaderResourceView* cut_fog_srv(ID3D11ShaderResourceView* v);
ID3D11UnorderedAccessView* cut_fog_uav(ID3D11UnorderedAccessView* v);
extern int fogFactorIndex;
extern bool fogFactorLogged;
extern std::unordered_map<ID3D11Buffer*, TwinView> twinViews;
extern std::unordered_map<ID3D11Buffer*, TwinView*> twinViewOf;
void clear_twin_views();
ID3D11Buffer* twin_view(ID3D11Buffer* b);
ID3D11Buffer* twin_view_of_shadow(ID3D11Buffer* b, Shadow* sh);

}  // namespace api_focus_impl

}  // namespace acc
