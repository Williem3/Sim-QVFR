// ACC's API route: NVIDIA's multi-view rendering setup (R2 step 3).
// What the rest of the route (src/games/acc/api_focus/) uses from mvr.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdint>

#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

extern bool mvrInstancing, mvrForceSoftware;
extern unsigned long long smvrDraws, smvrNoLayout, smvrLayoutTwins;
extern ComPtr<ID3D11Buffer> mvrRemapCb;
extern ComPtr<ID3D11Buffer> mvrVariantCb[4];
extern std::unordered_map<ID3D11VertexShader*, int> mvrVariant;
extern std::unordered_map<ID3D11VertexShader*, ComPtr<ID3D11VertexShader>> mvrTwins;
extern std::unordered_map<ID3D11VertexShader*, std::vector<uint8_t>> mvrTwinCode;

struct TwinInfo {
    uint32_t position = 0, right = 0, mask = 0, instance = 0, version = 0, outputs = 0;
    int writes = 0;
    bool clipDistance = false;
    int nvStatus = 0;
};

extern std::unordered_map<ID3D11VertexShader*, TwinInfo> mvrTwinInfo;
extern std::unordered_set<ID3D11VertexShader*> mvrShunned;
extern unsigned long long mvrDraws, mvrNoTwin, mvrNoCode, mvrRefused, mvrTessellated, mvrGeometry;
extern UINT drawCountNow;

struct NoTwinStat {
    uint64_t draws = 0, prepass = 0, base = 0;
    UINT minCount = ~0u, maxCount = 0;
    int layoutElems = -2;  // -2 not read yet, -1 a layout made before our hook (elements unknown), 0 none bound
};

extern std::unordered_map<void*, NoTwinStat> noTwinStats;
void note_no_twin(ID3D11DeviceContext* context, ID3D11VertexShader* vs);
void mvr_focus_scissors(int x0, D3D11_RECT* out);
bool mvr_ready();
ID3D11VertexShader* mvr_twin(ID3D11VertexShader* vs);
bool smvr_layout(ID3D11InputLayout* layout, ID3D11InputLayout** twin);
int mvr_room_x();
bool decide_boxes(ID3D11Buffer* const* cbs, int n);
extern unsigned long long mvrBoxesNotReady;
void mvr_remap_update();

}  // namespace api_focus_impl

}  // namespace acc
