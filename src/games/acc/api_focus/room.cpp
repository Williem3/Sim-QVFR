// ACC's API route: MVR stage 2, the room that feeds the focus views.

#include "games/acc/api_focus/room.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cmath>
#include <string>
#include <unordered_map>
#include <utility>
#include <cstdint>

#include "engine/d3d11_copy_guard.h"
#include "engine/d3d11_state_guard.h"
#include "engine/gpu_marks.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_params.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr.h"

namespace acc {

namespace api_focus_impl {

// ---- MVR stage 2: the room feeds the focus views ----
PhaseSet roomSet;

unsigned long long roomRedraws = 0, roomCopies = 0, roomInputCopies = 0, roomDepthCopies = 0;

ComPtr<ID3D11VertexShader> roomCopyVs;

ComPtr<ID3D11PixelShader> roomDepthPs, roomStencilPs;

ComPtr<ID3D11Buffer> roomCopyCb;

ComPtr<ID3D11DepthStencilState> roomDepthState, roomStencilState[8];

ComPtr<ID3D11RasterizerState> roomRaster;

ComPtr<ID3D11BlendState> roomNoColour;

void enter_room() {
    roomSet.w = focusW;
    roomSet.h = focusH;
    swap_set(roomSet, false);
    focusW = roomSet.w;  // (the same sizes: the room's own caches only)
    focusH = roomSet.h;
    roomPhase = true;
}

void leave_room() {
    if (!roomPhase)
        return;
    const int w = focusW, h = focusH;
    swap_set(roomSet, false);
    focusW = w;
    focusH = h;
    roomPhase = false;
}

D3D11_RECT room_rect() {
    return {mvr_room_x(), 0, mvr_room_x() + pair_width(), focusH};
}

// The room of a target cleared once a frame (what MVR draws there is all it holds).
// The room exists only while ACC's targets are enlarged for it (ACC's DLSS asked for the larger render size). DLSS
// turned off in the game (2026-11-26) reallocated them at the eyes' size, 4152x1668, and the room's work went on at
// x 4176..6416: copies and clears outside the textures, then the device removed. Every piece of the room's work checks.
bool room_fits_in(ID3D11Resource* r) {
    ComPtr<ID3D11Texture2D> t;
    if (!r || FAILED(r->QueryInterface(IID_PPV_ARGS(&t))))
        return false;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    return cut_runs() && mvr_room_x() + pair_width() <= static_cast<int>(d.Width) && focusH <= static_cast<int>(d.Height);
}

bool room_fits() {
    // ... and only while the cut draws the eyes in their corner, which it does only while ACC's DLSS runs (cut_now). ACC
    // without DLSS at Resolution scale 175% (2026-11-26 capture 2355): targets big enough, but the eyes drawn whole
    // (3633 wide), so the room at x 4176 lay inside the right eye: its periphery showed the focus views, and the focus
    // views took the eye's pixels.
    const bool fits = cut_runs() && mvr_room_x() + pair_width() <= static_cast<int>(eyeBuffer[0]) &&
                      focusH <= static_cast<int>(eyeBuffer[1]);
    // The room there but the pair too big for it (the estimate before the cut's sizes were known was off): the largest
    // focus view it holds noted, the focus views made again within it (2026-11-28 run: 2046 wide drawn into room for
    // 1538, the room refused and the views drawn without multi-view rendering).
    if (!fits && cut_runs() && cutW > 16 && focusW && eyeBuffer[0] > 0 && roomScale > 1.001) {
        const int maxW = 4 * ((static_cast<int>(eyeBuffer[0]) - mvr_room_x() - kGap) / 2 / 4) - 2;
        const int maxH = static_cast<int>(eyeBuffer[1]);
        if (maxW >= 16 && (maxW != roomMaxFocus[0] || maxH != roomMaxFocus[1]) && (focusW > maxW || focusH > maxH)) {
            roomMaxFocus[0] = maxW;
            roomMaxFocus[1] = maxH;
            simqvfr::logf("acc api focus: the room holds focus views up to %dx%d (the pair %dx%d at x %d in %gx%g): made again "
                          "within it", maxW, maxH, 2 * focusW + kGap, focusH, mvr_room_x(), eyeBuffer[0], eyeBuffer[1]);
            outputSizeChanged = true;
        }
    }
    static int logged = -1;
    // (round 5, A.3: not while the focus views are being made again, focusW 0: acccpu1's "fits ... 2x0" right after the
    // room refused the full-size pair was that remake's empty pair, not a room that fitted)
    if (logged != static_cast<int>(fits) && (focusW > 0 || !fits)) {
        logged = static_cast<int>(fits);
        simqvfr::gpu_marks::arm(600);  // MVR and the room on or off: the frames after are watched
        simqvfr::logf("acc api focus: the room %s (ACC's targets %gx%g, the room at x %d, %dx%d)",
                      fits ? "fits: MVR and the room's work on"
                           : "doesn't fit or the eyes aren't cut (ACC's DLSS off?): MVR and the room's work off",
                      eyeBuffer[0], eyeBuffer[1], mvr_room_x(), pair_width(), focusH);
        // Why (2026-12-02: with DLSS changed live the room stayed off; what ACC asked for and what it was offered):
        if (!fits)
            simqvfr::logf("acc api focus: the room refused: %s; ACC's targets %gx%g (each eye %gx%g, the cut %dx%d), the room "
                          "asked at %.0f%% of the output (%s), the focus pair %dx%d needs x %d..%d of %g",
                          !cut_runs() ? "the cut isn't running (ACC's DLSS not evaluated, no room offered by the layer)"
                                      : "the focus pair doesn't fit beside the eyes",
                          eyeBuffer[0], eyeBuffer[1], eyes[0].eyeSize[0], eyes[0].eyeSize[1], cutW, cutH, roomScale * 100,
                          roomNoDlss ? "offered by the layer without ACC's DLSS" : "through ACC's DLSS render size",
                          pair_width(), focusH, mvr_room_x(), mvr_room_x() + pair_width(), eyeBuffer[0]);
        roomLostMs = fits ? -1 : roomEverFit ? qpc_ms() : -1;
        roomEverFit = roomEverFit || fits;
    }
    return fits;
}

void room_clear(ID3D11RenderTargetView* rtv) {
    if (!rtv)
        return;
    {
        ComPtr<ID3D11Resource> res;
        rtv->GetResource(&res);
        if (!room_fits_in(res.Get()))
            return;
    }
    for (const auto& c : roomCleared)
        if (c.Get() == rtv)
            return;
    roomCleared.emplace_back(rtv);
    if (dumpNow) {
        ComPtr<ID3D11Resource> res;
        rtv->GetResource(&res);
        simqvfr::logf("acc api focus: MVR pass probe: room cleared: rtv %p of %p at game draw %llu (MVR draws so far %llu)",
                      static_cast<void*>(rtv), static_cast<void*>(res.Get()), static_cast<unsigned long long>(gameDrawsNow),
                      mvrDraws);
    }
    const FLOAT zero[4] = {};
    const D3D11_RECT r = room_rect();
    context1->ClearView(rtv, zero, &r, 1);
}

void room_note_target(ID3D11View* v) {
    if (!v)
        return;
    for (const auto& t : roomTargets)
        if (t.Get() == v)
            return;
    roomTargets.emplace_back(v);
}

bool depth_format(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R32G8X24_TYPELESS || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || f == DXGI_FORMAT_R24G8_TYPELESS ||
           f == DXGI_FORMAT_D24_UNORM_S8_UINT || f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_D32_FLOAT ||
           f == DXGI_FORMAT_R16_TYPELESS || f == DXGI_FORMAT_D16_UNORM;
}

// The pass's inputs that have twins (screen-space, the per-eye passes' products: UE's DBuffer) copied into the room,
// once a frame: the base pass reads them at its pixel, which for view 1 lies in the room.
void room_inputs(ID3D11ShaderResourceView* const* srvs, int n) {
    for (int i = 0; i < n; ++i) {
        if (!srvs[i])
            continue;
        // acc_rt_room_inputs_once: a view looked at before this frame had its resource done then (the same answer)
        if (rtRoomInputsOnce) {
            if (i < 32 && roomInputLast[i] == srvs[i]) {
                ++roomInputsSkipped;
                continue;
            }
            if (i < 32)
                roomInputLast[i] = srvs[i];
            if (!roomInputViewSeen.insert(srvs[i]).second) {
                ++roomInputsSkipped;
                continue;
            }
            roomInputViewHeld.emplace_back(srvs[i]);
        }
        ++roomInputsLooked;
        ComPtr<ID3D11Resource> r;
        srvs[i]->GetResource(&r);
        bool done = false;
        for (const auto& c : roomInputs)
            done = done || c.Get() == r.Get();
        if (done)
            continue;
        roomInputs.push_back(r);
        const auto it = twinTextures.find(r.Get());
        if (it == twinTextures.end() || !it->second.texture || mipTwinEye.count(r.Get()))
            continue;
        D3D11_TEXTURE2D_DESC gd{};
        static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&gd);
        if (depth_format(gd.Format) || gd.SampleDesc.Count > 1 || std::fabs(gd.Width - eyeBuffer[0]) > 0.5f ||
            !room_fits_in(r.Get()))
            continue;
        const D3D11_BOX box = {0, 0, 0, static_cast<UINT>(pair_width()), static_cast<UINT>(focusH), 1};
        hooks::Bypass through;
        simqvfr::copy_region(context1, r.Get(), 0, static_cast<UINT>(mvr_room_x()), 0, 0, it->second.texture.Get(), 0, &box, "api_focus.cpp:10730");
        ++roomInputCopies;
    }
}

bool room_copy_shaders() {
    if (roomCopyVs)
        return true;
    static const char kVs[] = "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); "
                              "return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }";
    static const char kDepth[] = R"(
Texture2D<float> Depth : register(t0);
cbuffer P : register(b0) { int4 Offset; };
float main(float4 pos : SV_Position) : SV_Depth { return Depth.Load(int3((int2)pos.xy + Offset.xy, 0)); }
)";
    static const char kStencil[] = R"(
Texture2D<uint2> Stencil : register(t0);
cbuffer P : register(b0) { int4 Offset; };
void main(float4 pos : SV_Position) { if ((Stencil.Load(int3((int2)pos.xy + Offset.xy, 0)).y & (uint)Offset.z) == 0) discard; }
)";
    ComPtr<ID3DBlob> v, d, st, err;
    if (FAILED(D3DCompile(kVs, sizeof(kVs) - 1, "room_vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &v, &err)) ||
        FAILED(D3DCompile(kDepth, sizeof(kDepth) - 1, "room_depth", nullptr, nullptr, "main", "ps_5_0", 0, 0, &d, &err)) ||
        FAILED(D3DCompile(kStencil, sizeof(kStencil) - 1, "room_stencil", nullptr, nullptr, "main", "ps_5_0", 0, 0, &st, &err)) ||
        FAILED(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &roomCopyVs)) ||
        FAILED(device->CreatePixelShader(d->GetBufferPointer(), d->GetBufferSize(), nullptr, &roomDepthPs)) ||
        FAILED(device->CreatePixelShader(st->GetBufferPointer(), st->GetBufferSize(), nullptr, &roomStencilPs))) {
        roomCopyVs.Reset();
        return false;
    }
    const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    device->CreateBuffer(&bd, nullptr, &roomCopyCb);
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    device->CreateDepthStencilState(&dd, &roomDepthState);
    for (int b = 0; b < 8; ++b) {
        D3D11_DEPTH_STENCIL_DESC sd{};
        sd.DepthEnable = FALSE;
        sd.StencilEnable = TRUE;
        sd.StencilReadMask = 0xff;
        sd.StencilWriteMask = static_cast<UINT8>(1u << b);
        sd.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS};
        sd.BackFace = sd.FrontFace;
        device->CreateDepthStencilState(&sd, &roomStencilState[b]);
    }
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    device->CreateRasterizerState(&rd, &roomRaster);
    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].RenderTargetWriteMask = 0;
    device->CreateBlendState(&bl, &roomNoColour);
    return true;
}

// The room's depth and stencil into the depth twin (CopySubresourceRegion can't take a region of a depth texture).
void room_copy_depth(ID3D11Resource* game, ID3D11DepthStencilView* twinDsv) {
    if (!twinDsv || !room_fits_in(game) || !room_copy_shaders())
        return;
    D3D11_TEXTURE2D_DESC gd{};
    static_cast<ID3D11Texture2D*>(game)->GetDesc(&gd);
    DXGI_FORMAT depthView = DXGI_FORMAT_UNKNOWN, stencilView = DXGI_FORMAT_UNKNOWN;
    if (gd.Format == DXGI_FORMAT_R32G8X24_TYPELESS) {
        depthView = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        stencilView = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    } else if (gd.Format == DXGI_FORMAT_R24G8_TYPELESS) {
        depthView = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        stencilView = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    } else if (gd.Format == DXGI_FORMAT_R32_TYPELESS) {
        depthView = DXGI_FORMAT_R32_FLOAT;
    }
    if (depthView == DXGI_FORMAT_UNKNOWN || !(gd.BindFlags & D3D11_BIND_SHADER_RESOURCE))
        return;
    static std::unordered_map<ID3D11Resource*, std::pair<ComPtr<ID3D11ShaderResourceView>, ComPtr<ID3D11ShaderResourceView>>> views;
    auto& vv = views[game];
    if (!vv.first) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = depthView;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(game, &sd, &vv.first);
        if (stencilView != DXGI_FORMAT_UNKNOWN) {
            sd.Format = stencilView;
            device->CreateShaderResourceView(game, &sd, &vv.second);
        }
    }
    if (!vv.first)
        return;
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    ID3D11RenderTargetView* noRt[1] = {};
    ID3D11ShaderResourceView* none[1] = {};
    context1->PSSetShaderResources(0, 1, none);  // (the game's depth may be bound as an input: not as both)
    context1->OMSetRenderTargets(0, noRt, twinDsv);
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(pair_width()), static_cast<float>(focusH), 0, 1};
    context1->RSSetViewports(1, &vp);
    const D3D11_RECT sc = {0, 0, pair_width(), focusH};
    context1->RSSetScissorRects(1, &sc);
    context1->RSSetState(roomRaster.Get());
    context1->OMSetBlendState(roomNoColour.Get(), nullptr, 0xffffffff);
    context1->IASetInputLayout(nullptr);
    context1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context1->VSSetShader(roomCopyVs.Get(), nullptr, 0);
    context1->GSSetShader(nullptr, nullptr, 0);
    context1->HSSetShader(nullptr, nullptr, 0);
    context1->DSSetShader(nullptr, nullptr, 0);
    ID3D11Buffer* cb = roomCopyCb.Get();
    context1->PSSetConstantBuffers(0, 1, &cb);
    int prm[4] = {mvr_room_x(), 0, 0, 0};
    context1->UpdateSubresource(roomCopyCb.Get(), 0, nullptr, prm, 0, 0);
    ID3D11ShaderResourceView* dsrv = vv.first.Get();
    context1->PSSetShaderResources(0, 1, &dsrv);
    context1->PSSetShader(roomDepthPs.Get(), nullptr, 0);
    context1->OMSetDepthStencilState(roomDepthState.Get(), 0);
    context1->Draw(3, 0);
    if (vv.second) {
        context1->ClearDepthStencilView(twinDsv, D3D11_CLEAR_STENCIL, 0, 0);
        ID3D11ShaderResourceView* ssrv = vv.second.Get();
        context1->PSSetShaderResources(0, 1, &ssrv);
        context1->PSSetShader(roomStencilPs.Get(), nullptr, 0);
        for (int b = 0; b < 8; ++b) {
            prm[2] = 1 << b;
            context1->UpdateSubresource(roomCopyCb.Get(), 0, nullptr, prm, 0, 0);
            context1->OMSetDepthStencilState(roomStencilState[b].Get(), 0xff);
            context1->Draw(3, 0);
        }
    }
    context1->PSSetShaderResources(0, 1, none);
    ++roomDepthCopies;
}

// The isolate frame's room (or twins) dumped: the base pass's first target and the depth, game and twin.
void mvr_isolate_dump() {
        mvrDumped = true;
        const bool was = dumpNow;
        dumpNow = true;
        const std::string tag = "mvr-isolate" + std::to_string(mvrIsolate) + "-";
        for (int k = 0; k < 2; ++k) {
            ComPtr<ID3D11Resource> r;
            if (k == 0 && mvrBaseTarget) {
                r = mvrBaseTarget;
            } else if (k == 0 && frameColourTwin) {
                // the base pass's first target: scene colour (its twin is frameColourTwin)
                for (const auto& [game, tw] : twinTextures)
                    if (tw.texture.Get() == frameColourTwin.Get())
                        r = game;
            } else if (k == 1) {
                r = eyeDepth;
            }
            ComPtr<ID3D11Texture2D> t;
            if (r && SUCCEEDED(r.As(&t))) {
                dump_texture(t.Get(), tag + (k ? "depth-game" : "colour-game"));
                if (ID3D11Texture2D* tw = twin_texture(r.Get()))
                    dump_texture(tw, tag + (k ? "depth-twin" : "colour-twin"));
            }
        }
        dumpNow = was;
    }

// After MVR's passes, before anything of the focus views reads them: the room into the twins.
void room_to_twins() {
    if (!mvrRoomDirty)
        return;
    if (mvrIsolate && !mvrDumped && eyeDepth) {  // the room as the isolate frame drew it, before it goes into the twins
        flush_batch(4);
        mvr_isolate_dump();
    }
    mvrRoomDirty = false;
    flush_batch(4);  // the room's own redraws first
    const D3D11_BOX box = {static_cast<UINT>(mvr_room_x()), 0, 0, static_cast<UINT>(mvr_room_x() + pair_width()),
                           static_cast<UINT>(focusH), 1};
    for (const auto& v : roomTargets) {
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        if (!room_fits_in(r.Get()))
            continue;
        ComPtr<ID3D11DepthStencilView> dsv;
        if (SUCCEEDED(v.As(&dsv))) {  // its twin (made now if the focus views' redraws never needed it)
            room_copy_depth(r.Get(), twin_dsv(dsv.Get()));
            continue;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(v.As(&rtv)) || !twin_rtv(rtv.Get()))
            continue;
        const auto it = twinTextures.find(r.Get());
        if (it == twinTextures.end() || !it->second.texture)
            continue;
        hooks::Bypass through;
        simqvfr::copy_region(context1, it->second.texture.Get(), 0, 0, 0, 0, r.Get(), 0, &box, "api_focus.cpp:10921");
        ++roomCopies;
    }
}

std::unordered_map<rt::PlanKey, rt::Serialed<MvrPlan>, rt::PlanKeyHash> mvrPlans;

uint64_t boxesDecidedFrame = ~0ull;  // this frame's boxes decided (acc_rt_mvr_plan: decide_boxes once a frame)

}  // namespace api_focus_impl

}  // namespace acc
