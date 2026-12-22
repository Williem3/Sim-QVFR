// Frame generation's D3D11 interpolation warp self-test (layer/layer.h): the warp's pixels on WARP over driving
// scenarios, offline.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "log.h"
#include "layer/framegen_warp.h"
#include "layer/layer.h"

namespace simqvfr::layer {

bool framegen_d3d11_interp_warp_selftest() {
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, &fl,
                                 &context)))
        return false;

    ComPtr<ID3DBlob> vsBlob, pushBlob, distBlob, interpBlob, err;
    if (FAILED(D3DCompile(kWarpShader, sizeof(kWarpShader) - 1, "fg11-warp", nullptr, nullptr, "vs", "vs_5_0", 0, 0,
                          &vsBlob, &err)) ||
        FAILED(D3DCompile(kWarpShader, sizeof(kWarpShader) - 1, "fg11-warp", nullptr, nullptr, "push_ps", "ps_5_0", 0, 0,
                          &pushBlob, &err)) ||
        FAILED(D3DCompile(kInterpShader, sizeof(kInterpShader) - 1, "fg11-interp", nullptr, nullptr, "dist_ps", "ps_5_0",
                          0, 0, &distBlob, &err)) ||
        FAILED(D3DCompile(kInterpShader, sizeof(kInterpShader) - 1, "fg11-interp", nullptr, nullptr, "interp_ps",
                          "ps_5_0", 0, 0, &interpBlob, &err)))
        return false;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> pushPs, distPs, interpPs;
    ComPtr<ID3D11Buffer> cb, countsBuf;
    ComPtr<ID3D11UnorderedAccessView> countsUav;
    ComPtr<ID3D11SamplerState> sampler;
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(WarpConstants), cbd.Usage = D3D11_USAGE_DEFAULT, cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BUFFER_DESC cntd{};
    cntd.ByteWidth = kWarpCountsTotal * 4, cntd.Usage = D3D11_USAGE_DEFAULT, cntd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    cntd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
    uavd.Format = DXGI_FORMAT_R32_TYPELESS, uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavd.Buffer.NumElements = kWarpCountsTotal, uavd.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)) ||
        FAILED(device->CreatePixelShader(pushBlob->GetBufferPointer(), pushBlob->GetBufferSize(), nullptr, &pushPs)) ||
        FAILED(device->CreatePixelShader(distBlob->GetBufferPointer(), distBlob->GetBufferSize(), nullptr, &distPs)) ||
        FAILED(device->CreatePixelShader(interpBlob->GetBufferPointer(), interpBlob->GetBufferSize(), nullptr, &interpPs)) ||
        FAILED(device->CreateBuffer(&cbd, nullptr, &cb)) ||
        FAILED(device->CreateBuffer(&cntd, nullptr, &countsBuf)) ||
        FAILED(device->CreateUnorderedAccessView(countsBuf.Get(), &uavd, &countsUav)) ||
        FAILED(device->CreateSamplerState(&sd, &sampler)))
        return false;

    constexpr unsigned kW = 256, kH = 128, kDistW = kW / 4, kDistH = kH / 4;
    const auto make_tex = [&](unsigned w, unsigned h, DXGI_FORMAT fmt, UINT bind, D3D11_USAGE usage, UINT cpuAccess,
                              ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>* srv,
                              ComPtr<ID3D11RenderTargetView>* rtv) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w, td.Height = h, td.MipLevels = 1, td.ArraySize = 1, td.Format = fmt, td.SampleDesc.Count = 1;
        td.Usage = usage, td.BindFlags = bind, td.CPUAccessFlags = cpuAccess;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &tex)))
            return false;
        if (srv && FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, &(*srv))))
            return false;
        if (rtv && FAILED(device->CreateRenderTargetView(tex.Get(), nullptr, &(*rtv))))
            return false;
        return true;
    };

    ComPtr<ID3D11Texture2D> colorPrev, colorNow, depthPrev, depthNow, motionNow, uiTex, pushTex, prevDistTex, outTex,
        stagingOut;
    ComPtr<ID3D11ShaderResourceView> colorPrevSrv, colorNowSrv, depthPrevSrv, depthNowSrv, motionNowSrv, uiSrv, pushSrv,
        prevDistSrv;
    ComPtr<ID3D11RenderTargetView> pushRtv, prevDistRtv, outRtv;
    if (!make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, colorPrev,
                  &colorPrevSrv, nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, colorNow,
                  &colorNowSrv, nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, depthPrev,
                  &depthPrevSrv, nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, depthNow,
                  &depthNowSrv, nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32G32_FLOAT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, motionNow,
                  &motionNowSrv, nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, uiTex, &uiSrv,
                  nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                  D3D11_USAGE_DEFAULT, 0, pushTex, &pushSrv, &pushRtv) ||
        !make_tex(kDistW, kDistH, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                  D3D11_USAGE_DEFAULT, 0, prevDistTex, &prevDistSrv, &prevDistRtv) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, outTex, nullptr,
                  &outRtv) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, stagingOut,
                  nullptr, nullptr))
        return false;

    struct Scene {
        const char* name;
        int prevX0, prevY0, carW, carH;
        int dx, dy;
        int roadDx, roadDy;
        bool withHud;
    };
    const Scene scenes[] = {
        {"slow_4px", 80, 32, 60, 64, 4, 0, 0, 0, false},
        {"fast_60px_left_to_right", 40, 32, 60, 64, 60, 0, 0, 0, false},
        {"fast_60px_right_to_left", 150, 32, 60, 64, -60, 0, 0, 0, false},
        {"oversteer_left_slide", 60, 32, 60, 64, 30, 0, 36, 0, false},
        {"oversteer_right_slide", 136, 32, 60, 64, -30, 0, -36, 0, false},
        {"spin_opposing_car_lr", 130, 32, 60, 64, -24, 0, 48, 0, false},
        {"diag_pass_moving_road", 50, 20, 60, 56, 40, 16, -10, 4, false},
        {"ui_mask_hud_over_car", 60, 32, 60, 64, 40, 0, 0, 0, true},
        {"thin_splitter_4px", 70, 50, 60, 4, 16, 4, -4, 0, false},
        {"leading_bumper_lr", 80, 32, 60, 64, 12, 0, -6, 0, false},
        {"leading_bumper_rl", 110, 32, 60, 64, -12, 0, 6, 0, false},
    };

    std::vector<uint8_t> bufC(static_cast<size_t>(kW) * kH * 4), bufUi(static_cast<size_t>(kW) * kH);
    std::vector<float> bufD(static_cast<size_t>(kW) * kH), bufM(static_cast<size_t>(kW) * kH * 2);

    bool allPassed = true;
    for (const Scene& sc : scenes) {
        const int nowX0 = sc.prevX0 + sc.dx, nowY0 = sc.prevY0 + sc.dy;
        const int midX0 = sc.prevX0 + sc.dx / 2, midY0 = sc.prevY0 + sc.dy / 2;
        constexpr int kHudX0 = 90, kHudX1 = 150, kHudY0 = 44, kHudY1 = 64;
        const auto in_hud = [&](int x, int y) {
            return sc.withHud && x >= kHudX0 && x < kHudX1 && y >= kHudY0 && y < kHudY1;
        };

        const auto upload_frame = [&](ID3D11Texture2D* texC, ID3D11Texture2D* texD, ID3D11Texture2D* texM, int cx0,
                                      int cy0) {
            for (unsigned y = 0; y < kH; ++y) {
                for (unsigned x = 0; x < kW; ++x) {
                    const size_t idx = static_cast<size_t>(y) * kW + x;
                    const bool hud = in_hud(static_cast<int>(x), static_cast<int>(y));
                    const bool inCar = static_cast<int>(x) >= cx0 && static_cast<int>(x) < cx0 + sc.carW &&
                                       static_cast<int>(y) >= cy0 && static_cast<int>(y) < cy0 + sc.carH;
                    if (hud) {
                        bufC[idx * 4 + 0] = 40, bufC[idx * 4 + 1] = 230, bufC[idx * 4 + 2] = 40, bufC[idx * 4 + 3] = 255;
                    } else if (inCar) {
                        bufC[idx * 4 + 0] = 230, bufC[idx * 4 + 1] = 30, bufC[idx * 4 + 2] = 20, bufC[idx * 4 + 3] = 255;
                    } else {
                        bufC[idx * 4 + 0] = 20, bufC[idx * 4 + 1] = 40, bufC[idx * 4 + 2] = 200, bufC[idx * 4 + 3] = 255;
                    }
                    bufD[idx] = inCar ? (0.1f / 10.0f) : (0.1f / 100.0f);
                    if (texM) {
                        bufM[idx * 2 + 0] = inCar ? -static_cast<float>(sc.dx) : -static_cast<float>(sc.roadDx);
                        bufM[idx * 2 + 1] = inCar ? -static_cast<float>(sc.dy) : -static_cast<float>(sc.roadDy);
                    }
                    bufUi[idx] = hud ? 0 : 255;  // uiIn = 1 - coverage (0 where HUD is drawn)
                }
            }
            context->UpdateSubresource(texC, 0, nullptr, bufC.data(), kW * 4, 0);
            context->UpdateSubresource(texD, 0, nullptr, bufD.data(), kW * 4, 0);
            if (texM)
                context->UpdateSubresource(texM, 0, nullptr, bufM.data(), kW * 8, 0);
            if (sc.withHud)
                context->UpdateSubresource(uiTex.Get(), 0, nullptr, bufUi.data(), kW, 0);
        };

        upload_frame(colorPrev.Get(), depthPrev.Get(), nullptr, sc.prevX0, sc.prevY0);
        upload_frame(colorNow.Get(), depthNow.Get(), motionNow.Get(), nowX0, nowY0);

        const WarpThresholds thr = warp_thresholds(90);
        WarpConstants c{};
        c.outTan[0] = -1, c.outTan[1] = 1, c.outTan[2] = 1, c.outTan[3] = -1;
        c.outerTan[0] = -1, c.outerTan[1] = 1, c.outerTan[2] = 1, c.outerTan[3] = -1;
        c.size[0] = kW, c.size[1] = kH, c.size[2] = kW, c.size[3] = kH;
        c.src[0] = 0, c.src[1] = 0, c.src[2] = kW, c.src[3] = kH;
        c.dst[0] = 0, c.dst[1] = 0, c.dst[2] = kW * 0.4f, c.dst[3] = 0.5f;
        c.dsz[0] = kW, c.dsz[1] = kH;
        c.thr[0] = thr.residualPx, c.thr[1] = thr.motionPx, c.thr[2] = thr.depthRatio, c.thr[3] = 1.0f;
        c.misc[0] = 1.0f, c.misc[1] = 1.0f, c.misc[3] = 0.0f;
        c.misc2[0] = 0.1f, c.misc2[1] = kWarpStill, c.misc2[2] = 1.0f;
        c.hist[0] = 1.0f, c.hist[1] = static_cast<float>(kDistW), c.hist[2] = static_cast<float>(kDistH);
        c.hrot0[0] = 1.0f, c.hrot1[1] = 1.0f, c.hrot2[2] = 1.0f;
        if (sc.withHud) {
            c.ui[0] = 1.0f;
            c.uiOuter[0] = 0.0f, c.uiOuter[1] = 0.0f, c.uiOuter[2] = 1.0f, c.uiOuter[3] = 1.0f;
        }

        context->VSSetShader(vs.Get(), nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->PSSetSamplers(0, 1, sampler.GetAddressOf());
        context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        context->UpdateSubresource(cb.Get(), 0, nullptr, &c, 0, 0);

        // Pass 1: dist_ps on depthPrev -> prevDistTex
        {
            const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kDistW), static_cast<float>(kDistH), 0, 1};
            context->RSSetViewports(1, &vp);
            context->OMSetRenderTargets(1, prevDistRtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* srvs[5] = {nullptr, nullptr, depthPrevSrv.Get(), nullptr, nullptr};
            context->PSSetShaderResources(0, 5, srvs);
            context->PSSetShader(distPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[5] = {};
            context->PSSetShaderResources(0, 5, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }
        // Pass 2: push_ps on motionNow + depthNow -> pushTex
        {
            const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
            context->RSSetViewports(1, &vp);
            context->OMSetRenderTargets(1, pushRtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* srvs[3] = {nullptr, motionNowSrv.Get(), depthNowSrv.Get()};
            context->PSSetShaderResources(0, 3, srvs);
            context->PSSetShader(pushPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[3] = {};
            context->PSSetShaderResources(0, 3, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }
        // Pass 3: interp_ps -> outTex
        {
            const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
            context->RSSetViewports(1, &vp);
            ID3D11UnorderedAccessView* uavs[1] = {countsUav.Get()};
            context->OMSetRenderTargetsAndUnorderedAccessViews(1, outRtv.GetAddressOf(), nullptr, 1, 1, uavs, nullptr);
            ID3D11ShaderResourceView* srvs[15] = {};
            srvs[0] = colorNowSrv.Get();
            srvs[1] = pushSrv.Get();
            srvs[2] = depthNowSrv.Get();
            srvs[6] = sc.withHud ? uiSrv.Get() : nullptr;
            srvs[13] = colorPrevSrv.Get();
            srvs[14] = prevDistSrv.Get();
            context->PSSetShaderResources(0, 15, srvs);
            context->PSSetShader(interpPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[15] = {};
            context->PSSetShaderResources(0, 15, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }

        context->CopyResource(stagingOut.Get(), outTex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(stagingOut.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
            return false;

        int badCar = 0, totalCar = 0, badRoad = 0, totalRoad = 0, badHud = 0, totalHud = 0;
        const int margin = 2;
        const int marginY = sc.carH <= 6 ? 1 : margin;
        for (int y = 0; y < static_cast<int>(kH); ++y) {
            const uint8_t* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
            for (int x = 0; x < static_cast<int>(kW); ++x) {
                const int r = row[x * 4 + 0], g = row[x * 4 + 1], b = row[x * 4 + 2];
                const bool insideHud = sc.withHud && x >= kHudX0 + margin && x < kHudX1 - margin &&
                                       y >= kHudY0 + margin && y < kHudY1 - margin;
                const bool nearHud = sc.withHud && x >= kHudX0 - margin && x < kHudX1 + margin &&
                                     y >= kHudY0 - margin && y < kHudY1 + margin;
                const bool insideMidCar = x >= midX0 + margin && x < midX0 + sc.carW - margin &&
                                          y >= midY0 + marginY && y < midY0 + sc.carH - marginY;
                const bool outsideMidCar = x < midX0 - margin || x >= midX0 + sc.carW + margin ||
                                           y < midY0 - margin || y >= midY0 + sc.carH + margin;
                if (insideHud) {
                    ++totalHud;
                    if (g < 180 || r > 100 || b > 100)
                        ++badHud;
                } else if (!nearHud && insideMidCar) {
                    ++totalCar;
                    if (r < 180 || b > 80)
                        ++badCar;
                } else if (!nearHud && outsideMidCar) {
                    ++totalRoad;
                    if (b < 150 || r > 80)
                        ++badRoad;
                }
            }
        }
        context->Unmap(stagingOut.Get(), 0);
        const bool pass = badCar == 0 && badRoad == 0 && badHud == 0;
        std::printf("     d3d11 interp WARP [%s]: badCar=%d/%d badRoad=%d/%d badHud=%d/%d -> %s\n", sc.name, badCar,
                    totalCar, badRoad, totalRoad, badHud, totalHud, pass ? "PASS" : "FAIL");
        if (!pass)
            allPassed = false;
    }
    return allPassed;
}

}  // namespace simqvfr::layer
