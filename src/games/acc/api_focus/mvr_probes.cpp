// ACC's API route: the MVR probes (Ctrl+Alt+D with MVR on).

#include "games/acc/api_focus/mvr_probes.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <utility>
#include <cstdint>

#include "engine/d3d11_copy_guard.h"
#include "engine/d3d11_state_guard.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr.h"
#include "games/acc/api_focus/room.h"
#include "games/acc/api_focus/shader_diag.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

namespace api_focus_impl {

// ---- MVR probe (Ctrl+Alt+D with MVR on): each shader's second position read back ----
// An MVR draw drawn once more through its twin's plain code with stream output (no rasterizing): per vertex its
// SV_Position and NV_XYZW_RIGHT, against the remap the twin should apply ((A x + B w, C y + D w) of the instance's eye).
// The double image of run 20:33 (the whole eye's view in the focus views for some draws) is in one set of shaders.
std::unordered_map<ID3D11VertexShader*, bool> mvrProbed;

unsigned mvrProbeCount = 0;

void mvr_probe(ID3D11DeviceContext* context, const hooks::DrawCall& call) {
    if (mvrProbeCount >= 48 || !(call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced))
        return;
    ComPtr<ID3D11VertexShader> vs;
    context->VSGetShader(&vs, nullptr, nullptr);
    if (!vs || mvrProbed.count(vs.Get()))
        return;
    mvrProbed[vs.Get()] = true;
    const auto code = mvrTwinCode.find(vs.Get());
    if (code == mvrTwinCode.end() || code->second.empty())
        return;
    ++mvrProbeCount;
    const std::vector<uint8_t>& bc = code->second;
    const D3D11_SO_DECLARATION_ENTRY decl[] = {{0, "SV_POSITION", 0, 0, 4, 0}, {0, simqvfr::dxbc::kRightSemantic, 0, 0, 4, 0}};
    UINT stride = 32;
    ComPtr<ID3D11VertexShader> plain;
    ComPtr<ID3D11GeometryShader> so;
    if (FAILED(device->CreateVertexShader(bc.data(), bc.size(), nullptr, &plain)) ||
        FAILED(device->CreateGeometryShaderWithStreamOutput(bc.data(), bc.size(), decl, 2, &stride, 1,
                                                           D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so))) {
        simqvfr::logf("acc api focus: MVR probe: shader %p: the stream output not made", static_cast<void*>(vs.Get()));
        return;
    }
    const UINT per = std::min<UINT>(call.count, 24) / 3 * 3;
    if (!per)
        return;
    const UINT instances = std::min<UINT>(call.instances, 4);
    const UINT bytes = stride * per * instances;
    ComPtr<ID3D11Buffer> out, staging;
    const D3D11_BUFFER_DESC od = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
    const D3D11_BUFFER_DESC sd = {bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    if (FAILED(device->CreateBuffer(&od, nullptr, &out)) || FAILED(device->CreateBuffer(&sd, nullptr, &staging)))
        return;
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    ID3D11Buffer* rcb = mvrRemapCb.Get();
    context->VSSetShader(plain.Get(), nullptr, 0);
    context->VSSetConstantBuffers(13, 1, &rcb);
    context->GSSetShader(so.Get(), nullptr, 0);
    const UINT offset = 0;
    context->SOSetTargets(1, out.GetAddressOf(), &offset);
    if (call.entry == hooks::kDrawIndexedInstanced)
        context->DrawIndexedInstanced(per, instances, call.start, call.baseVertex, call.startInstance);
    else
        context->DrawInstanced(per, instances, call.start, call.startInstance);
    ID3D11Buffer* none = nullptr;
    context->SOSetTargets(1, &none, &offset);
    context->GSSetShader(nullptr, nullptr, 0);
    ID3D11Buffer* noCb = nullptr;
    context->VSSetConstantBuffers(13, 1, &noCb);
    context->CopyResource(staging.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    // the remap in the buffer (what the twins read)
    float r[8] = {};
    {
        const double p = 2.0 * cutW / (2.0 * cutW + kGap), pf = 2.0 * focusW / (2.0 * focusW + kGap);
        for (int e = 0; e < 2; ++e) {
            const simqvfr::ClipRemap& mm = eyes[e].now;
            const double sgn = e == 0 ? -1.0 : 1.0;
            r[4 * e + 0] = static_cast<float>(pf / p * mm.a);
            r[4 * e + 1] = static_cast<float>(0.5 * pf * mm.b + sgn * (1 - pf / 2) - pf / p * mm.a * sgn * (1 - p / 2));
            r[4 * e + 2] = static_cast<float>(mm.c);
            r[4 * e + 3] = static_cast<float>(mm.d);
        }
    }
    double worst = 0, worstOther = 0;
    std::string sample;
    const float* f = static_cast<const float*>(m.pData);
    for (UINT i = 0; i < instances; ++i)
        for (UINT v = 0; v < per; ++v) {
            const float* row = f + (i * per + v) * 8;
            const float* pos = row;
            const float* right = row + 4;
            const int e = static_cast<int>(i & 1);
            const float* k = r + 4 * e;
            const float* ko = r + 4 * (1 - e);
            const double ex = k[0] * pos[0] + k[1] * pos[3], ey = k[2] * pos[1] + k[3] * pos[3];
            const double ox = ko[0] * pos[0] + ko[1] * pos[3], oy = ko[2] * pos[1] + ko[3] * pos[3];
            const double scale = std::fabs(pos[3]) + 1e-6;
            worst = std::max({worst, std::fabs(right[0] - ex) / scale, std::fabs(right[1] - ey) / scale});
            worstOther = std::max({worstOther, std::fabs(right[0] - ox) / scale, std::fabs(right[1] - oy) / scale});
            if (v == 0 && i < 2) {
                char t[200];
                std::snprintf(t, sizeof(t), " [inst %u pos %.3f %.3f %.3f %.3f right %.3f %.3f %.3f %.3f]", i, pos[0], pos[1],
                              pos[2], pos[3], right[0], right[1], right[2], right[3]);
                sample += t;
            }
        }
    context->Unmap(staging.Get(), 0);
    simqvfr::logf("acc api focus: MVR probe %u: shader %p (%zu B twin), draw %u x %u: worst error against its eye's remap %.4f "
                  "(the other eye's %.4f)%s", mvrProbeCount, static_cast<void*>(vs.Get()), bc.size(), call.count,
                  call.instances, worst, worstOther, sample.c_str());
}

// ---- MVR raster probe (Ctrl+Alt+D with MVR on) ----
// Each MVR draw of the dump frame drawn once more through its NVAPI twin in two-view mode, with a pixel shader that
// only records the bounds of its pixels in viewport 0 (the cut eyes) and viewport 1 (the room): where NVAPI actually
// put view 1. A draw whose view 1 isn't zoomed (its room bounds as wide as its eye bounds squeezed, not ~5x) is named
// with its shader (run 20:53: the roll cage and the RaceLogic timer appeared in the focus views unzoomed while every
// twin's second position read back exact).
ComPtr<ID3D11PixelShader> bboxPs;

ComPtr<ID3D11Buffer> bboxBuf, bboxStaging;

ComPtr<ID3D11UnorderedAccessView> bboxUav;

ComPtr<ID3D11Buffer> bboxCb;

unsigned bboxDraws = 0, bboxUnzoomed = 0;

void mvr_raster_probe(ID3D11DeviceContext* context, const hooks::DrawCall& call, ID3D11VertexShader* gameVs) {
    if (bboxDraws >= 600 || !(call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced))
        return;
    ID3D11VertexShader* twin = mvr_twin(gameVs);
    if (!twin)
        return;
    if (!bboxPs) {
        static const char kPs[] = R"(
RWBuffer<uint> Bounds : register(u1);
cbuffer P : register(b0) { uint4 Split; };
void main(float4 pos : SV_Position) {
    uint x = (uint)pos.x, y = (uint)pos.y, o = x >= Split.x ? 4 : 0;
    InterlockedMin(Bounds[o + 0], x);
    InterlockedMin(Bounds[o + 1], y);
    InterlockedMin(Bounds[o + 2], 0xffffffffu - x);
    InterlockedMin(Bounds[o + 3], 0xffffffffu - y);
}
)";
        ComPtr<ID3DBlob> code, err;
        const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
        const D3D11_BUFFER_DESC sd = {32, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        const D3D11_BUFFER_DESC cd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_UINT;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = 8;
        if (FAILED(D3DCompile(kPs, sizeof(kPs) - 1, "mvr_bbox", nullptr, nullptr, "main", "ps_5_0", 0, 0, &code, &err)) ||
            FAILED(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &bboxPs)) ||
            FAILED(device->CreateBuffer(&bd, nullptr, &bboxBuf)) || FAILED(device->CreateBuffer(&sd, nullptr, &bboxStaging)) ||
            FAILED(device->CreateBuffer(&cd, nullptr, &bboxCb)) ||
            FAILED(device->CreateUnorderedAccessView(bboxBuf.Get(), &ud, &bboxUav))) {
            bboxPs.Reset();
            return;
        }
    }
    ++bboxDraws;
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    const UINT clear[4] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
    context1->ClearUnorderedAccessViewUint(bboxUav.Get(), clear);
    const UINT split[4] = {static_cast<UINT>(mvr_room_x()), 0, 0, 0};
    context1->UpdateSubresource(bboxCb.Get(), 0, nullptr, split, 0, 0);
    // the draw's own state, as MVR drew it: twin, remap, two views, viewports; our pixel shader, no targets
    mvr_remap_update();
    context->VSSetShader(twin, nullptr, 0);
    ID3D11Buffer* rcb = mvrRemapCb.Get();
    context->VSSetConstantBuffers(13, 1, &rcb);
    D3D11_VIEWPORT two[3] = {};
    two[0].Width = static_cast<float>(2 * cutW + cutGap);
    two[0].Height = static_cast<float>(cutH);
    two[0].MaxDepth = 1;
    two[1].TopLeftX = static_cast<float>(mvr_room_x());
    two[1].Width = static_cast<float>(pair_width());
    two[1].Height = static_cast<float>(focusH);
    two[1].MaxDepth = 1;
    two[2] = two[1];
    context->RSSetViewports(3, two);
    D3D11_RECT sc[3] = {{0, 0, static_cast<LONG>(two[0].Width), static_cast<LONG>(two[0].Height)}};
    mvr_focus_scissors(mvr_room_x(), sc + 1);
    context->RSSetScissorRects(3, sc);
    context->PSSetShader(bboxPs.Get(), nullptr, 0);
    ID3D11Buffer* pcb = bboxCb.Get();
    context->PSSetConstantBuffers(0, 1, &pcb);
    ID3D11UnorderedAccessView* uav = bboxUav.Get();
    context1->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 1, 1, &uav, nullptr);
    context->OMSetDepthStencilState(nullptr, 0);
    const UINT instN = std::min<UINT>(call.instances, 4);
    const int nvOn = simqvfr::nvapi::set_two_views(context, true);
    if (call.entry == hooks::kDrawIndexedInstanced)
        context->DrawIndexedInstanced(call.count, instN, call.start, call.baseVertex, call.startInstance);
    else
        context->DrawInstanced(call.count, instN, call.start, call.startInstance);
    simqvfr::nvapi::set_two_views(context, false);
    ID3D11Buffer* noCb = nullptr;
    context->VSSetConstantBuffers(13, 1, &noCb);
    context1->CopyResource(bboxStaging.Get(), bboxBuf.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(bboxStaging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    UINT b[8];
    std::memcpy(b, m.pData, sizeof(b));
    context1->Unmap(bboxStaging.Get(), 0);
    const bool has0 = b[0] != 0xffffffffu, has1 = b[4] != 0xffffffffu;
    const double w0 = has0 ? (0xffffffffu - b[2]) - b[0] + 1.0 : 0, h0 = has0 ? (0xffffffffu - b[3]) - b[1] + 1.0 : 0;
    const double w1 = has1 ? (0xffffffffu - b[6]) - b[4] + 1.0 : 0, h1 = has1 ? (0xffffffffu - b[7]) - b[5] + 1.0 : 0;
    (void)w0; (void)h0; (void)w1; (void)h1;
    // Where the twin's own outputs say the pixels should be (its plain code streamed out over the same draw): view 0's
    // in viewport 0, view 1's (NV_XYZW_RIGHT) in viewport 1, from the vertices inside the clip volume.
    double e0[4] = {1e9, 1e9, -1e9, -1e9}, e1[4] = {1e9, 1e9, -1e9, -1e9};
    bool soOk = false;
    const UINT verts = call.count * instN;
    if (verts && verts <= 400000) {
        const auto code = mvrTwinCode.find(gameVs);
        const D3D11_SO_DECLARATION_ENTRY decl[] = {{0, "SV_POSITION", 0, 0, 4, 0}, {0, simqvfr::dxbc::kRightSemantic, 0, 0, 4, 0}};
        UINT stride = 32;
        ComPtr<ID3D11VertexShader> plain;
        ComPtr<ID3D11GeometryShader> so;
        ComPtr<ID3D11Buffer> out, stg;
        const D3D11_BUFFER_DESC od = {stride * verts, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
        const D3D11_BUFFER_DESC sd = {stride * verts, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (code != mvrTwinCode.end() && !code->second.empty() &&
            SUCCEEDED(device->CreateVertexShader(code->second.data(), code->second.size(), nullptr, &plain)) &&
            SUCCEEDED(device->CreateGeometryShaderWithStreamOutput(code->second.data(), code->second.size(), decl, 2, &stride, 1,
                                                                   D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so)) &&
            SUCCEEDED(device->CreateBuffer(&od, nullptr, &out)) && SUCCEEDED(device->CreateBuffer(&sd, nullptr, &stg))) {
            context->VSSetShader(plain.Get(), nullptr, 0);
            context->VSSetConstantBuffers(13, 1, &rcb);
            context->GSSetShader(so.Get(), nullptr, 0);
            const UINT zero = 0;
            context->SOSetTargets(1, out.GetAddressOf(), &zero);
            if (call.entry == hooks::kDrawIndexedInstanced)
                context->DrawIndexedInstanced(call.count, instN, call.start, call.baseVertex, call.startInstance);
            else
                context->DrawInstanced(call.count, instN, call.start, call.startInstance);
            ID3D11Buffer* noSo = nullptr;
            context->SOSetTargets(1, &noSo, &zero);
            context->GSSetShader(nullptr, nullptr, 0);
            context->VSSetConstantBuffers(13, 1, &noCb);
            context1->CopyResource(stg.Get(), out.Get());
            D3D11_MAPPED_SUBRESOURCE sm{};
            if (SUCCEEDED(context1->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &sm))) {
                const float* fv = static_cast<const float*>(sm.pData);
                const double W0 = two[0].Width, H0 = two[0].Height, W1 = two[1].Width, H1 = two[1].Height, X1 = two[1].TopLeftX;
                for (UINT v = 0; v < verts; ++v) {
                    const float* pp = fv + v * 8;
                    const float* rr = pp + 4;
                    if (pp[3] > 1e-6f && std::fabs(pp[0]) <= pp[3] && std::fabs(pp[1]) <= pp[3]) {
                        const double x = (pp[0] / pp[3] + 1) / 2 * W0, y = (1 - pp[1] / pp[3]) / 2 * H0;
                        e0[0] = std::min(e0[0], x), e0[1] = std::min(e0[1], y), e0[2] = std::max(e0[2], x), e0[3] = std::max(e0[3], y);
                    }
                    if (rr[3] > 1e-6f && std::fabs(rr[0]) <= rr[3] && std::fabs(rr[1]) <= rr[3]) {
                        const double x = X1 + (rr[0] / rr[3] + 1) / 2 * W1, y = (1 - rr[1] / rr[3]) / 2 * H1;
                        e1[0] = std::min(e1[0], x), e1[1] = std::min(e1[1], y), e1[2] = std::max(e1[2], x), e1[3] = std::max(e1[3], y);
                    }
                }
                context1->Unmap(stg.Get(), 0);
                soOk = true;
            }
        }
    }
    // misplaced: view 0 lands where expected (the method holds) and view 1 doesn't (40 px or more off at some edge),
    // judged only where both have vertices inside (a triangle's clipped part can't be judged from its vertices)
    const auto off = [](const double (&e)[4], UINT minx, UINT miny, UINT maxx, UINT maxy) {
        return std::max({std::fabs(e[0] - minx), std::fabs(e[1] - miny), std::fabs(e[2] - maxx), std::fabs(e[3] - maxy)});
    };
    const bool judged0 = soOk && has0 && e0[2] >= e0[0], judged1 = soOk && has1 && e1[2] >= e1[0];
    const double off0 = judged0 ? off(e0, b[0], b[1], 0xffffffffu - b[2], 0xffffffffu - b[3]) : -1;
    const double off1 = judged1 ? off(e1, b[4], b[5], 0xffffffffu - b[6], 0xffffffffu - b[7]) : -1;
    const bool unzoomed = judged0 && judged1 && off0 < 40 && off1 >= 40;
    bboxUnzoomed += unzoomed ? 1 : 0;
    if (unzoomed) {  // that shader's draws go to the room's redraws from now on (the capture's fix, checked in the same run)
        mvrTwins[gameVs].Reset();
        mvrShunned.insert(gameVs);
        mvr_plan_stale();
    }
    {
        static std::unordered_map<ID3D11VertexShader*, std::pair<unsigned, unsigned>> tally;  // zoomed, unzoomed
        auto& t = tally[gameVs];
        ++(unzoomed ? t.second : t.first);
    }
    {
        D3D11_PRIMITIVE_TOPOLOGY topo{};
        context->IAGetPrimitiveTopology(&topo);
        const TwinInfo ti = mvrTwinInfo.count(gameVs) ? mvrTwinInfo[gameVs] : TwinInfo{};
        ComPtr<ID3D11InputLayout> il;
        context->IAGetInputLayout(&il);
        simqvfr::logf("acc api focus: MVR raster probe %u%s: vs %p (twin: model %u.%u, %u outputs%s, position o%u in %d writes, "
                      "right o%u, mask o%u, instance v%u, NVAPI create %d, two views %d), draw %u x %u from %u (instance %u), "
                      "layout %p: eye pixels x %u..%u y %u..%u, room pixels %s%u..%u y %u..%u (topology %d); expected from "
                      "its outputs: eye x %.0f..%.0f y %.0f..%.0f (%.0f off), room x %.0f..%.0f y %.0f..%.0f (%.0f off)",
                      bboxDraws, unzoomed ? " MISPLACED" : "", static_cast<void*>(gameVs), (ti.version >> 4) & 0xf,
                      ti.version & 0xf, ti.outputs, ti.clipDistance ? " with clip distances" : "", ti.position, ti.writes,
                      ti.right, ti.mask, ti.instance, ti.nvStatus, nvOn, call.count, call.instances, call.start,
                      call.startInstance, static_cast<void*>(il.Get()), has0 ? b[0] : 0, has0 ? 0xffffffffu - b[2] : 0,
                      has0 ? b[1] : 0, has0 ? 0xffffffffu - b[3] : 0, has1 ? "x " : "none ", has1 ? b[4] : 0,
                      has1 ? 0xffffffffu - b[6] : 0, has1 ? b[5] : 0, has1 ? 0xffffffffu - b[7] : 0, static_cast<int>(topo),
                      e0[0], e0[2], e0[1], e0[3], off0, e1[0], e1[2], e1[1], e1[3], off1);
        static unsigned dumped = 0;
        if (unzoomed && dumped < 12) {  // the shader's code (local only), for the offline look
            ++dumped;
            std::vector<uint8_t> code;
            {
                std::lock_guard g2(shaderMutex);
                if (const auto k = shaderCode.find(gameVs); k != shaderCode.end())
                    code = k->second;
            }
            const std::wstring dir = std::wstring(simqvfr::log_directory()) + L"\\shaders";
            CreateDirectoryW(dir.c_str(), nullptr);
            wchar_t name[64];
            swprintf(name, 64, L"\\unzoomed-%u.dxbc", bboxDraws);
            if (FILE* f = open_write((dir + name).c_str(), L"wb")) {
                fwrite(code.data(), 1, code.size(), f);
                fclose(f);
            }
            if (const auto tc = mvrTwinCode.find(gameVs); tc != mvrTwinCode.end()) {
                swprintf(name, 64, L"\\unzoomed-%u-twin.dxbc", bboxDraws);
                if (FILE* f = open_write((dir + name).c_str(), L"wb")) {
                    fwrite(tc->second.data(), 1, tc->second.size(), f);
                    fclose(f);
                }
            }
        }
    }
}

// ---- MVR pixel probe (Ctrl+Alt+D with MVR on) ----
// Each MVR draw of the dump frame drawn into scratch images: its focus view through MVR (four remap variants) and through
// the focus Views' redraw (the room's redraw, known right): coverage compared per pixel on the GPU. A draw whose MVR
// focus view doesn't cover what the redraw does (run 21:10: near cockpit objects copied, shifted by about the eyes'
// parallax) gets its shader the variant that matches best, or MVR off if none does, from then on (checked in the run).
ComPtr<ID3D11Texture2D> pixTex[5];

ComPtr<ID3D11RenderTargetView> pixRtv[5];

ComPtr<ID3D11ShaderResourceView> pixSrv[5];

ComPtr<ID3D11PixelShader> pixOnePs;

ComPtr<ID3D11ComputeShader> pixCountCs;

ComPtr<ID3D11Buffer> pixCounts, pixCountsStg;

ComPtr<ID3D11UnorderedAccessView> pixCountsUav;

unsigned pixDraws = 0, pixBad = 0, pixFixed[4] = {};

std::unordered_map<ID3D11VertexShader*, std::array<double, 4>> pixBest;  // per shader: summed IoU per variant

std::unordered_map<ID3D11VertexShader*, unsigned> pixCount;               // and its draws judged (the redraw covering 50+ px)

bool pix_setup(UINT w, UINT h) {
    if (pixOnePs)
        return true;
    for (int k = 0; k < 5; ++k) {
        const D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (FAILED(device->CreateTexture2D(&td, nullptr, &pixTex[k])) ||
            FAILED(device->CreateRenderTargetView(pixTex[k].Get(), nullptr, &pixRtv[k])) ||
            FAILED(device->CreateShaderResourceView(pixTex[k].Get(), nullptr, &pixSrv[k])))
            return false;
    }
    static const char kPs[] = "float4 main(float4 p : SV_Position) : SV_Target { return 1; }";
    static const char kCs[] = R"(
Texture2D<float> R : register(t0);
Texture2D<float> V0 : register(t1);
Texture2D<float> V1 : register(t2);
Texture2D<float> V2 : register(t3);
Texture2D<float> V3 : register(t4);
RWBuffer<uint> Counts : register(u0);
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    R.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    bool r = R[id.xy] > 0.5;
    bool v[4] = {V0[id.xy] > 0.5, V1[id.xy] > 0.5, V2[id.xy] > 0.5, V3[id.xy] > 0.5};
    if (r) InterlockedAdd(Counts[0], 1);
    [unroll] for (int k = 0; k < 4; ++k) {
        if (v[k]) InterlockedAdd(Counts[1 + 2 * k], 1);
        if (v[k] && r) InterlockedAdd(Counts[2 + 2 * k], 1);
    }
}
)";
    ComPtr<ID3DBlob> a, b, err;
    const D3D11_BUFFER_DESC bd = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
    const D3D11_BUFFER_DESC sd = {64, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 16;
    if (FAILED(D3DCompile(kPs, sizeof(kPs) - 1, "pix_one", nullptr, nullptr, "main", "ps_5_0", 0, 0, &a, &err)) ||
        FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "pix_count", nullptr, nullptr, "main", "cs_5_0", 0, 0, &b, &err)) ||
        FAILED(device->CreatePixelShader(a->GetBufferPointer(), a->GetBufferSize(), nullptr, &pixOnePs)) ||
        FAILED(device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &pixCountCs)) ||
        FAILED(device->CreateBuffer(&bd, nullptr, &pixCounts)) || FAILED(device->CreateBuffer(&sd, nullptr, &pixCountsStg)) ||
        FAILED(device->CreateUnorderedAccessView(pixCounts.Get(), &ud, &pixCountsUav))) {
        pixOnePs.Reset();
        return false;
    }
    return true;
}

// A differing draw's vertices for the offline analysis (2026-11-26: the base pass's focus colour held misplaced
// geometry while the prepass depth matched the eye): its own shader's SV_Position streamed out with the cut's bindings
// (what MVR remaps), with the focus Views (the redraw, known right), and the twin's view 1, plus every bound vertex
// constant buffer both ways and the shader's code, in captures\mvrso-<frame>-<n>.bin. Read by the analysis script.
// ---- MVR pass probe (Ctrl+Alt+D with MVR on; capture only) ----
// 2026-11-26: with each focus view clipped to its own rectangle, MVR's base-pass draws left nothing in the focus views'
// colour and surface targets while their depth (the prepass, positions bit-identical to the base pass's) was complete;
// run 22:23 measured 0% of their view-1 samples passing the base pass's GREATER_EQUAL test (stencil ALWAYS). Per MVR
// draw of the dump frame (12 prepass, 12 base pass), after the draw: view 1 alone drawn again with our pixel shader
// writing its depth (SV_Position.z, what the test compares) into a scratch target, depth test off, and compared pixel by
// pixel with the room's depth in the game's depth target: equal, the room nearer (reversed Z: greater) or farther, by
// how much; the depth target, the remap, the states logged. Read back with blocking maps (no query loops: run 22:23's
// occlusion-query wait hung the game).

struct MvrPassKept {
    bool valid = false;
    bool base = false;
    ComPtr<ID3D11VertexShader> twin;
    ComPtr<ID3D11Buffer> rcb;
    D3D11_VIEWPORT vp[3] = {};
    D3D11_RECT sc[3] = {};
    ID3D11Buffer* cb[kSlots] = {};
    UINT first[kSlots] = {}, num[kSlots] = {};
} mvrPassKept;

unsigned mvrPassProbes[2] = {};

ComPtr<ID3D11Texture2D> passZ, passZStg, passDStg;

ComPtr<ID3D11RenderTargetView> passZRtv;

ComPtr<ID3D11PixelShader> passZPs;

ComPtr<ID3D11DepthStencilState> passNoDepth;

void mvr_pass_keep(ID3D11VertexShader* twin, ID3D11Buffer* rcb, const D3D11_VIEWPORT* vp, const D3D11_RECT* sc, bool base) {
    MvrPassKept& k = mvrPassKept;
    release_buffers(k.cb, kSlots);
    k.twin = twin;
    k.rcb = rcb;
    k.base = base;
    std::copy(vp, vp + 3, k.vp);
    std::copy(sc, sc + 3, k.sc);
    context1->VSGetConstantBuffers1(0, kSlots, k.cb, k.first, k.num);
    k.valid = true;
}

void mvr_pass_probe(ID3D11DeviceContext* context, const hooks::DrawCall& call) {
    MvrPassKept& k = mvrPassKept;
    if (!k.valid)
        return;
    k.valid = false;
    unsigned& count = mvrPassProbes[k.base ? 1 : 0];
    if (count >= 12 || !(call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced)) {
        release_buffers(k.cb, kSlots);
        return;
    }
    const unsigned n = count++;
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    ComPtr<ID3D11DepthStencilView> dsv;
    ID3D11RenderTargetView* rtNow[8] = {};
    context->OMGetRenderTargets(8, rtNow, &dsv);
    release_all(reinterpret_cast<ID3D11View* const*>(rtNow), 8);
    ComPtr<ID3D11Resource> dres;
    if (dsv)
        dsv->GetResource(&dres);
    ComPtr<ID3D11Texture2D> dtex;
    D3D11_TEXTURE2D_DESC dd{};
    if (!dres || FAILED(dres.As(&dtex))) {
        release_buffers(k.cb, kSlots);
        return;
    }
    dtex->GetDesc(&dd);
    ComPtr<ID3D11DepthStencilState> dss;
    UINT ref = 0;
    context->OMGetDepthStencilState(&dss, &ref);
    D3D11_DEPTH_STENCIL_DESC sd{};
    if (dss)
        dss->GetDesc(&sd);
    ComPtr<ID3D11RasterizerState> rs;
    context->RSGetState(&rs);
    D3D11_RASTERIZER_DESC rd{};
    if (rs)
        rs->GetDesc(&rd);
    const UINT W = dd.Width, H = dd.Height;
    if (!passZPs) {
        static const char kPs[] = "float main(float4 p : SV_Position) : SV_Target { return p.z; }";
        ComPtr<ID3DBlob> b, err;
        D3D11_DEPTH_STENCIL_DESC off{};
        off.DepthEnable = FALSE;
        off.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        off.DepthFunc = D3D11_COMPARISON_ALWAYS;
        if (FAILED(D3DCompile(kPs, sizeof(kPs) - 1, "pass_z", nullptr, nullptr, "main", "ps_5_0", 0, 0, &b, &err)) ||
            FAILED(device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &passZPs)) ||
            FAILED(device->CreateDepthStencilState(&off, &passNoDepth))) {
            passZPs.Reset();
            release_buffers(k.cb, kSlots);
            return;
        }
    }
    D3D11_TEXTURE2D_DESC zd{};
    if (passZ)
        passZ->GetDesc(&zd);
    if (!passZ || zd.Width != W || zd.Height != H) {
        passZ.Reset();
        passZRtv.Reset();
        passZStg.Reset();
        passDStg.Reset();
        const UINT rw = static_cast<UINT>(pair_width()), rh = static_cast<UINT>(focusH);
        const D3D11_TEXTURE2D_DESC td = {W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
        const D3D11_TEXTURE2D_DESC ts = {rw, rh, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        D3D11_TEXTURE2D_DESC tds = dd;  // (whole: D3D11 copies a depth-stencil resource only whole)
        tds.MipLevels = 1;
        tds.ArraySize = 1;
        tds.Usage = D3D11_USAGE_STAGING;
        tds.BindFlags = 0;
        tds.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        tds.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &passZ)) || FAILED(device->CreateRenderTargetView(passZ.Get(), nullptr, &passZRtv)) ||
            FAILED(device->CreateTexture2D(&ts, nullptr, &passZStg)) || FAILED(device->CreateTexture2D(&tds, nullptr, &passDStg))) {
            passZ.Reset();
            release_buffers(k.cb, kSlots);
            return;
        }
    }
    const D3D11_RECT room = room_rect();
    const FLOAT minus[4] = {-1, -1, -1, -1};
    context1->ClearView(passZRtv.Get(), minus, &room, 1);
    context->VSSetShader(k.twin.Get(), nullptr, 0);
    context1->VSSetConstantBuffers1(0, kSlots, k.cb, k.first, k.num);
    ID3D11Buffer* rcb = k.rcb.Get();
    context->VSSetConstantBuffers(13, 1, &rcb);
    context->RSSetViewports(3, k.vp);
    const D3D11_RECT sc[3] = {{0, 0, 0, 0}, k.sc[1], k.sc[2]};  // view 0 scissored away: view 1 alone
    context->RSSetScissorRects(3, sc);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetDepthStencilState(passNoDepth.Get(), 0);
    context->PSSetShader(passZPs.Get(), nullptr, 0);
    ID3D11RenderTargetView* zr = passZRtv.Get();
    context->OMSetRenderTargets(1, &zr, nullptr);
    simqvfr::nvapi::set_two_views(context, true);
    if (call.entry == hooks::kDrawIndexedInstanced)
        context->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
    else
        context->DrawInstanced(call.count, call.instances, call.start, call.startInstance);
    simqvfr::nvapi::set_two_views(context, false);
    ID3D11RenderTargetView* noRt = nullptr;
    context->OMSetRenderTargets(1, &noRt, nullptr);
    release_buffers(k.cb, kSlots);
    float remap[8] = {};
    {
        const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        ComPtr<ID3D11Buffer> s;
        D3D11_BUFFER_DESC rdsc{};
        if (rcb)
            rcb->GetDesc(&rdsc);
        if (rcb && rdsc.ByteWidth >= 32 && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &s))) {
            const D3D11_BOX b1 = {0, 0, 0, 32, 1, 1};
            simqvfr::copy_region(context1, s.Get(), 0, 0, 0, 0, rcb, 0, &b1, "api_focus.cpp:10250");
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(context1->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                std::memcpy(remap, m.pData, 32);
                context1->Unmap(s.Get(), 0);
            }
        }
    }
    const D3D11_BOX box = {static_cast<UINT>(room.left), 0, 0, static_cast<UINT>(room.right), static_cast<UINT>(room.bottom), 1};
    simqvfr::copy_region(context1, passZStg.Get(), 0, 0, 0, 0, passZ.Get(), 0, &box, "api_focus.cpp:10259");
    const UINT bpp = format_bytes(dd.Format);
    const bool d32 = dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS || dd.Format == DXGI_FORMAT_R32_TYPELESS ||
                     dd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || dd.Format == DXGI_FORMAT_D32_FLOAT;
    simqvfr::copy_region(context1, passDStg.Get(), 0, 0, 0, 0, dtex.Get(), 0, nullptr, "api_focus.cpp:10263");
    D3D11_MAPPED_SUBRESOURCE mz{}, md{};
    unsigned covered = 0, equal = 0, nearer = 0, farther = 0, inSky = 0;
    std::vector<double> nearBy, farBy;
    if (d32 && bpp && SUCCEEDED(context1->Map(passZStg.Get(), 0, D3D11_MAP_READ, 0, &mz))) {
        if (SUCCEEDED(context1->Map(passDStg.Get(), 0, D3D11_MAP_READ, 0, &md))) {
            const UINT rw = static_cast<UINT>(room.right - room.left), rh = static_cast<UINT>(room.bottom);
            for (UINT y = 0; y < rh; ++y) {
                const float* zr2 = reinterpret_cast<const float*>(static_cast<const uint8_t*>(mz.pData) + y * mz.RowPitch);
                const uint8_t* dr = static_cast<const uint8_t*>(md.pData) + y * md.RowPitch + static_cast<size_t>(room.left) * bpp;
                for (UINT x = 0; x < rw; ++x) {
                    const float z = zr2[x];
                    if (z < 0)
                        continue;
                    ++covered;
                    float r = 0;
                    std::memcpy(&r, dr + x * bpp, 4);
                    if (r == 0)
                        ++inSky;
                    if (r == z) {
                        ++equal;
                    } else if (r > z) {
                        ++nearer;
                        if (nearBy.size() < 200000)
                            nearBy.push_back(static_cast<double>(r) - z);
                    } else {
                        ++farther;
                        if (farBy.size() < 200000)
                            farBy.push_back(static_cast<double>(z) - r);
                    }
                }
            }
            context1->Unmap(passDStg.Get(), 0);
        }
        context1->Unmap(passZStg.Get(), 0);
    }
    const auto med = [](std::vector<double>& v) {
        if (v.empty())
            return 0.0;
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return v[v.size() / 2];
    };
    const double nearMed = med(nearBy), farMed = med(farBy);
    simqvfr::logf("acc api focus: MVR pass probe %s %u: draw %u x %u, depth target %p %ux%u (format %d): view 1 covers %u px "
                  "of the room; the room's depth there equal %u, nearer %u (median by %.3g), farther %u (median by %.3g), "
                  "0 (cleared) %u; the draw's test: depth %d func %d write %d, stencil %d func %d ref %u; raster bias %d "
                  "slope %.3g clip %d; remap %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f",
                  k.base ? "base" : "prepass", n, call.count, call.instances, static_cast<void*>(dtex.Get()), W, H,
                  static_cast<int>(dd.Format), covered, equal, nearer, nearMed, farther, farMed, inSky, sd.DepthEnable,
                  static_cast<int>(sd.DepthFunc), static_cast<int>(sd.DepthWriteMask), sd.StencilEnable,
                  static_cast<int>(sd.FrontFace.StencilFunc), ref, rd.DepthBias, rd.SlopeScaledDepthBias, rd.DepthClipEnable,
                  remap[0], remap[1], remap[2], remap[3], remap[4], remap[5], remap[6], remap[7]);
}

unsigned mvrSoDumps = 0;

void mvr_so_dump(ID3D11DeviceContext* context, const hooks::DrawCall& call, ID3D11VertexShader* gameVs, UINT instN,
                 const double* iou) {
    if (mvrSoDumps >= 48)
        return;
    std::vector<uint8_t> code, twinCode;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(gameVs); k != shaderCode.end())
            code = k->second;
    }
    if (const auto k = mvrTwinCode.find(gameVs); k != mvrTwinCode.end())
        twinCode = k->second;
    const UINT verts = call.count * instN;
    if (code.empty() || twinCode.empty() || !verts || verts > 300000)
        return;
    const UINT n = mvrSoDumps++;
    ID3D11Buffer* cut[kSlots] = {};
    UINT f[kSlots] = {}, num[kSlots] = {};
    context1->VSGetConstantBuffers1(0, kSlots, cut, f, num);
    ID3D11Buffer* tw[kSlots];
    enter_room();
    for (int i = 0; i < kSlots; ++i) {
        tw[i] = cut[i];
        if (cut[i])
            if (ID3D11Buffer* t = twin_view(cut[i]))
                tw[i] = t;
    }
    leave_room();
    // positions: 0 the game's with the cut's buffers, 1 the game's with the focus Views', 2 the twin's view 1 (remap)
    std::vector<float> pos[3];
    const auto stream = [&](const std::vector<uint8_t>& bytes, const char* semantic, ID3D11Buffer* const* cbs, std::vector<float>& out) {
        const D3D11_SO_DECLARATION_ENTRY decl[] = {{0, semantic, 0, 0, 4, 0}};
        UINT stride = 16;
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11GeometryShader> so;
        ComPtr<ID3D11Buffer> ob, stg;
        const D3D11_BUFFER_DESC od = {stride * verts, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
        const D3D11_BUFFER_DESC sd = {stride * verts, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (FAILED(device->CreateVertexShader(bytes.data(), bytes.size(), nullptr, &vs)) ||
            FAILED(device->CreateGeometryShaderWithStreamOutput(bytes.data(), bytes.size(), decl, 1, &stride, 1,
                                                                D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so)) ||
            FAILED(device->CreateBuffer(&od, nullptr, &ob)) || FAILED(device->CreateBuffer(&sd, nullptr, &stg)))
            return;
        context->VSSetShader(vs.Get(), nullptr, 0);
        context1->VSSetConstantBuffers1(0, kSlots, cbs, f, num);
        ID3D11Buffer* rcb = mvrRemapCb.Get();
        context->VSSetConstantBuffers(13, 1, &rcb);
        context->GSSetShader(so.Get(), nullptr, 0);
        const UINT zero = 0;
        context->SOSetTargets(1, ob.GetAddressOf(), &zero);
        if (call.entry == hooks::kDrawIndexedInstanced)
            context->DrawIndexedInstanced(call.count, instN, call.start, call.baseVertex, call.startInstance);
        else
            context->DrawInstanced(call.count, instN, call.start, call.startInstance);
        ID3D11Buffer* none = nullptr;
        context->SOSetTargets(1, &none, &zero);
        context->GSSetShader(nullptr, nullptr, 0);
        context1->CopyResource(stg.Get(), ob.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context1->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            out.assign(static_cast<const float*>(m.pData), static_cast<const float*>(m.pData) + 4 * verts);
            context1->Unmap(stg.Get(), 0);
        }
    };
    stream(code, "SV_POSITION", cut, pos[0]);
    stream(code, "SV_POSITION", tw, pos[1]);
    stream(twinCode, simqvfr::dxbc::kRightSemantic, cut, pos[2]);
    context1->VSSetConstantBuffers1(0, kSlots, cut, f, num);
    // the buffers' contents (cut, then the focus Views'), each as slot, first, count, bytes, data
    const auto read_cb = [&](ID3D11Buffer* b, std::vector<uint8_t>& out) {
        out.clear();
        if (!b)
            return;
        D3D11_BUFFER_DESC d{};
        b->GetDesc(&d);
        const D3D11_BUFFER_DESC sd = {d.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        ComPtr<ID3D11Buffer> s;
        if (FAILED(device->CreateBuffer(&sd, nullptr, &s)))
            return;
        context1->CopyResource(s.Get(), b);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context1->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            out.assign(static_cast<const uint8_t*>(m.pData), static_cast<const uint8_t*>(m.pData) + d.ByteWidth);
            context1->Unmap(s.Get(), 0);
        }
    };
    const std::wstring path = captures_path(L"mvrso-" + std::to_wstring(dumpFrame) + L"-" + std::to_wstring(n) + L".bin");
    FILE* file = nullptr;
    if (!_wfopen_s(&file, path.c_str(), L"wb") && file) {

        const uint32_t head[12] = {0x4f53564du, 1u, verts, call.count, instN, call.instances, static_cast<uint32_t>(call.entry),
                                   static_cast<uint32_t>(code.size()), static_cast<uint32_t>(twinCode.size()),
                                   static_cast<uint32_t>(kSlots), gbRtCount >= 3 ? 1u : 0u, 0u};
        std::fwrite(head, sizeof(head), 1, file);
        float iouf[4];
        for (int k = 0; k < 4; ++k)
            iouf[k] = static_cast<float>(iou[k]);
        std::fwrite(iouf, sizeof(iouf), 1, file);
        // the layout the remap was made for: cut eye, focus, room, the remaps (left, right)
        const float layout[8] = {static_cast<float>(cutW), static_cast<float>(cutH), static_cast<float>(cutGap),
                                 static_cast<float>(focusW), static_cast<float>(focusH), static_cast<float>(mvr_room_x()),
                                 static_cast<float>(pair_width()), 0.0f};
        std::fwrite(layout, sizeof(layout), 1, file);

        std::vector<uint8_t> remap;
        read_cb(mvrRemapCb.Get(), remap);
        remap.resize(32);
        std::fwrite(remap.data(), 1, 32, file);
        std::fwrite(code.data(), 1, code.size(), file);
        std::fwrite(twinCode.data(), 1, twinCode.size(), file);
        for (int k = 0; k < 3; ++k) {
            const uint32_t c = static_cast<uint32_t>(pos[k].size());
            std::fwrite(&c, 4, 1, file);
            std::fwrite(pos[k].data(), 4, pos[k].size(), file);
        }
        std::vector<uint8_t> data;
        for (int set = 0; set < 2; ++set)
            for (int i = 0; i < kSlots; ++i) {
                ID3D11Buffer* b = set ? tw[i] : cut[i];
                read_cb(b, data);
                const uint32_t rec[5] = {static_cast<uint32_t>(set), static_cast<uint32_t>(i), f[i], num[i],
                                         static_cast<uint32_t>(data.size())};
                std::fwrite(rec, sizeof(rec), 1, file);
                std::fwrite(data.data(), 1, data.size(), file);
            }
        std::fclose(file);
        simqvfr::logf("acc api focus: MVR vertex dump %u: %u vertices, positions %zu/%zu/%zu, in %ls", n, verts,
                      pos[0].size() / 4, pos[1].size() / 4, pos[2].size() / 4, path.c_str());
    }
    release_buffers(cut, kSlots);
}

void mvr_pixel_probe(ID3D11DeviceContext* context, const hooks::DrawCall& call, ID3D11VertexShader* gameVs) {
    if (pixDraws >= 400 || !(call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced))
        return;
    ID3D11VertexShader* twin = mvr_twin(gameVs);
    const UINT pw = static_cast<UINT>(pair_width()), ph = static_cast<UINT>(focusH);
    if (!twin || !pw || !ph || !pix_setup(pw, ph + 8))
        return;
    ++pixDraws;
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    mvr_remap_update();
    const UINT instN = std::min<UINT>(call.instances, 4);
    const auto draw = [&] {
        if (call.entry == hooks::kDrawIndexedInstanced)
            context->DrawIndexedInstanced(call.count, instN, call.start, call.baseVertex, call.startInstance);
        else
            context->DrawInstanced(call.count, instN, call.start, call.startInstance);
    };
    const FLOAT zero[4] = {};
    for (int k = 0; k < 5; ++k)
        context1->ClearRenderTargetView(pixRtv[k].Get(), zero);
    context->OMSetDepthStencilState(nullptr, 0);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->PSSetShader(pixOnePs.Get(), nullptr, 0);
    // the reference: the focus Views' redraw (the game's shader, its View buffers the focus views' in the room's phase)
    {
        ID3D11Buffer* vs[kSlots] = {};
        UINT f[kSlots] = {}, n[kSlots] = {};
        context1->VSGetConstantBuffers1(0, kSlots, vs, f, n);
        ID3D11Buffer* tw[kSlots];
        enter_room();
        for (int i = 0; i < kSlots; ++i) {
            tw[i] = vs[i];
            if (vs[i])
                if (ID3D11Buffer* t = twin_view(vs[i]))
                    tw[i] = t;
        }
        leave_room();
        context1->VSSetConstantBuffers1(0, kSlots, tw, f, n);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(pw), static_cast<float>(ph), 0, 1};
        const D3D11_RECT sc = {0, 0, static_cast<LONG>(pw), static_cast<LONG>(ph)};
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        ID3D11RenderTargetView* rt = pixRtv[0].Get();
        context->OMSetRenderTargets(1, &rt, nullptr);
        draw();
        context1->VSSetConstantBuffers1(0, kSlots, vs, f, n);
        release_buffers(vs, kSlots);
    }
    // MVR's, each variant: view 0 scissored away, view 1 into the scratch image
    context->VSSetShader(twin, nullptr, 0);
    for (int k = 0; k < 4; ++k) {
        ID3D11Buffer* rcb = mvrVariantCb[k] ? mvrVariantCb[k].Get() : mvrRemapCb.Get();
        context->VSSetConstantBuffers(13, 1, &rcb);
        const D3D11_VIEWPORT two[3] = {{0, 0, static_cast<float>(2 * cutW + cutGap), static_cast<float>(cutH), 0, 1},
                                       {0, 0, static_cast<float>(pw), static_cast<float>(ph), 0, 1},
                                       {0, 0, static_cast<float>(pw), static_cast<float>(ph), 0, 1}};
        D3D11_RECT sc[3] = {{0, 0, 0, 0}};
        mvr_focus_scissors(0, sc + 1);
        context->RSSetViewports(3, two);
        context->RSSetScissorRects(3, sc);
        ID3D11RenderTargetView* rt = pixRtv[1 + k].Get();
        context->OMSetRenderTargets(1, &rt, nullptr);
        simqvfr::nvapi::set_two_views(context, true);
        draw();
        simqvfr::nvapi::set_two_views(context, false);
    }
    ID3D11Buffer* noCb = nullptr;
    context->VSSetConstantBuffers(13, 1, &noCb);
    ID3D11RenderTargetView* noRt = nullptr;
    context->OMSetRenderTargets(1, &noRt, nullptr);
    // the coverage counted
    const UINT clear[4] = {};
    context1->ClearUnorderedAccessViewUint(pixCountsUav.Get(), clear);
    ID3D11ShaderResourceView* in[5] = {pixSrv[0].Get(), pixSrv[1].Get(), pixSrv[2].Get(), pixSrv[3].Get(), pixSrv[4].Get()};
    context1->CSSetShader(pixCountCs.Get(), nullptr, 0);
    context1->CSSetShaderResources(0, 5, in);
    ID3D11UnorderedAccessView* u = pixCountsUav.Get();
    context1->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
    context1->Dispatch((pw + 15) / 16, (ph + 8 + 15) / 16, 1);
    ID3D11ShaderResourceView* noSrv[5] = {};
    context1->CSSetShaderResources(0, 5, noSrv);
    ID3D11UnorderedAccessView* noU = nullptr;
    context1->CSSetUnorderedAccessViews(0, 1, &noU, nullptr);
    context1->CopyResource(pixCountsStg.Get(), pixCounts.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(pixCountsStg.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    UINT c[16];
    std::memcpy(c, m.pData, sizeof(c));
    context1->Unmap(pixCountsStg.Get(), 0);
    const double R = c[0];
    double iou[4];
    for (int k = 0; k < 4; ++k) {
        const double V = c[1 + 2 * k], I = c[2 + 2 * k];
        iou[k] = (R + V - I) > 0 ? I / (R + V - I) : 1.0;
    }
    if (R >= 50) {
        auto& best = pixBest[gameVs];
        for (int k = 0; k < 4; ++k)
            best[k] += iou[k];
        ++pixCount[gameVs];
    }
    const bool bad = R >= 50 && iou[0] < 0.85;
    if (bad || (R >= 50 && pixDraws % 16 == 0))  // the differing draws, and a few matching ones as the control
        mvr_so_dump(context, call, gameVs, instN, iou);
    if (bad) {
        ++pixBad;
        int k = 0;
        for (int j = 1; j < 4; ++j)
            if (iou[j] > iou[k])
                k = j;
        if (iou[k] >= 0.85)
            ++pixFixed[k];
    }
    if (bad || pixDraws <= 30) {
        simqvfr::logf("acc api focus: MVR pixel probe %u%s: vs %p, draw %u x %u: the redraw covers %u px; MVR as designed IoU "
                      "%.3f, eyes swapped %.3f, unsqueezed %.3f, both %.3f", pixDraws, bad ? " DIFFERS" : "",
                      static_cast<void*>(gameVs), call.count, call.instances, c[0], iou[0], iou[1], iou[2], iou[3]);
    }
}

// At the dump frame's end: each probed shader its best variant (or MVR off when none covers the redraw)
void mvr_pixel_verdicts() {
    if (pixBest.empty())
        return;
    unsigned changed[5] = {};
    for (const auto& [vs, sum] : pixBest) {
        int k = 0;
        for (int j = 1; j < 4; ++j)
            if (sum[j] > sum[k] + 1e-9)
                k = j;
        const double mean = sum[k] / std::max(1u, pixCount[vs]);
        if (mean < 0.85)  // (logged only: taking a shader off MVR mixes its passes' paths, 2026-11-26 run 21:19)
            ++changed[4];
        else if (k > 0)
            ++changed[k];
    }
    simqvfr::logf("acc api focus: MVR pixel probe: %u draws, %u differing from the redraw (%u fixed by eyes swapped, %u by "
                  "unsqueezed, %u by both); shaders given a variant: swapped %u, unsqueezed %u, both %u, MVR off %u (of %zu)",
                  pixDraws, pixBad, pixFixed[1], pixFixed[2], pixFixed[3], changed[1], changed[2], changed[3], changed[4],
                  pixBest.size());
    pixBest.clear();
    pixCount.clear();
}

}  // namespace api_focus_impl

}  // namespace acc
