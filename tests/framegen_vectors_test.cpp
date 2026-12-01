// Offline check of frame generation's vectors (engine/dlss_views.h DlssRun::framegenVectors, dlss_framegen_vectors) on
// a WARP device, with Sim-QVFR's DLSS off: the module runs the eyes for these vectors alone ("vectors only": no
// upscaler, no NGX). A camera driving forward through a still world (every point 10 m away), each frame both eyes'
// passes as the game's side calls them. Checked: the eyes' slots are made once (an eye preset set, as a player's
// [dlss] eye_preset=K: the framegen3 run made them again every pass, lost their frame before and gave zero vectors);
// the vectors are the submitted frame's and not zero; they point the right way (the world streams outward from the
// centre as the car drives on: towards the frame before, a pixel right of centre was nearer the centre); the view
// centre stands still; the module never evaluates anything. Then the warp's shaders (layer/framegen_warp.h) on the
// GPU: a bar in frame N moved half a frame on, the right way, drawn at a smaller target size.
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include "engine/dlss_math.h"
#include "engine/dlss_views.h"
#include "layer/framegen_warp.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

float viewMatrix[16], projectionMatrix[16];
bool matrices(int, float (&v)[16], float (&p)[16]) {
    std::memcpy(v, viewMatrix, sizeof(v));
    std::memcpy(p, projectionMatrix, sizeof(p));
    return true;
}

// LMU's projection (the ordinary depth convention, +z ahead) for tangents left, right, up, down.
void projection_for(double l, double r, double u, double dn, float (&m)[16]) {
    const double n = 0.05, fz = 20000;
    for (float& x : m)
        x = 0;
    m[0] = static_cast<float>(2 / (r - l));
    m[5] = static_cast<float>(2 / (u - dn));
    m[8] = static_cast<float>(-(r + l) / (r - l));
    m[9] = static_cast<float>(-(u + dn) / (u - dn));
    m[10] = static_cast<float>(fz / (fz - n));
    m[11] = 1;
    m[14] = static_cast<float>(-n * fz / (fz - n));
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring log = temp_path(L"sim-qvfr-framegen-vectors-test.log");
    DeleteFileW(log.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", log.c_str());

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                                 &context))) {
        check(false, "a WARP device");
        return test_result();
    }
    constexpr unsigned W = 64, H = 32;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W, td.Height = H, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> resolved, depth;
    device->CreateTexture2D(&td, nullptr, &resolved);
    const double tan[4] = {-1.0, 1.0, 0.8, -0.8};  // left, right, up, down
    projection_for(tan[0], tan[1], tan[2], tan[3], projectionMatrix);
    // The world 10 m away; another car 5 m away over columns 41-56 (from an odd column: the half-size texel 20 holds a
    // world pixel and a car pixel, the nearer must win), rows 2-9, driving on with the camera.
    const simqvfr::dlss::M4 reversed = simqvfr::dlss::reversed_depth(simqvfr::dlss::from_floats(projectionMatrix));
    const float depth10 = static_cast<float>(reversed[10] + reversed[14] / 10.0);
    const float depth5 = static_cast<float>(reversed[10] + reversed[14] / 5.0);
    const auto in_car = [](unsigned c, unsigned r) { return c >= 41 && c < 57 && r >= 2 && r < 10; };
    std::vector<float> depthData(size_t(W) * H);
    std::vector<uint32_t> slotData(size_t(W) * H);
    for (unsigned r = 0; r < H; ++r)
        for (unsigned c = 0; c < W; ++c) {
            depthData[size_t(r) * W + c] = in_car(c, r) ? depth5 : depth10;
            slotData[size_t(r) * W + c] = in_car(c, r) ? 1u : 0u;  // its slot + 1
        }
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA depthInit{depthData.data(), W * 4, 0};
    device->CreateTexture2D(&td, &depthInit, &depth);
    // The car's slot (as the game side's slots target, scene-sized) and its motion: where its points were the frame
    // before, 0.5 m back along z (it drives with the camera: it stands still in the view).
    ComPtr<ID3D11Texture2D> slots;
    ComPtr<ID3D11ShaderResourceView> slotSrv, motionSrv;
    ComPtr<ID3D11Buffer> motionBuffer;
    {
        D3D11_TEXTURE2D_DESC sdesc = td;
        sdesc.Format = DXGI_FORMAT_R32_UINT;
        sdesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA slotInit{slotData.data(), W * 4, 0};
        device->CreateTexture2D(&sdesc, &slotInit, &slots);
        if (slots)
            device->CreateShaderResourceView(slots.Get(), nullptr, &slotSrv);
        const float motion[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, -0.5f};  // rows r0, r1, r2, r3 (float3 each)
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(motion), bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, bd.StructureByteStride = sizeof(motion);
        const D3D11_SUBRESOURCE_DATA motionInit{motion, 0, 0};
        device->CreateBuffer(&bd, &motionInit, &motionBuffer);
        if (motionBuffer)
            device->CreateShaderResourceView(motionBuffer.Get(), nullptr, &motionSrv);
    }
    check(depth && slotSrv && motionSrv, "the other car's depth, slot and motion");
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = DXGI_FORMAT_D32_FLOAT, dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11DepthStencilView> dsv;
    check(resolved && depth && SUCCEEDED(device->CreateDepthStencilView(depth.Get(), &dd, &dsv)), "the scene's stand-ins");
    if (!dsv)
        return test_result();


    simqvfr::DlssRun run;
    run.tag = "framegen vectors test";
    run.views = 0;              // Sim-QVFR's DLSS off
    run.framegenVectors = true;
    run.framegenHalf = true;    // [experiment] framegen_vectors_half=1: the half-size path (the default is full size)
    run.eyePreset = 11;         // a player's eye_preset=K (the framegen3 run's)
    run.car = false;            // no eye pose here: the vectors as made
    simqvfr::dlss_start(run);
    simqvfr::dlss_set_matrices(&matrices);
    check(simqvfr::dlss_wanted() && simqvfr::dlss_vectors_only(), "DLSS off with frame generation's vectors: vectors only");

    constexpr int kFrames = 6;
    for (int f = 0; f < kFrames; ++f) {
        // The camera drives 0.5 m a frame along +z (its world matrix inverted into the view).
        const simqvfr::dlss::M4 world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 1.2, 0.5 * f, 1};
        simqvfr::dlss::M4 v;
        simqvfr::dlss::invert(world, v);
        for (int i = 0; i < 16; ++i)
            viewMatrix[i] = static_cast<float>(v[i]);
        for (int eye = 0; eye < 2; ++eye) {
            simqvfr::DlssPass pass;
            pass.eye = eye;
            pass.eyeWidth = W, pass.eyeHeight = H;
            pass.objectSlots = slotSrv.Get();  // the other car (as mvr_pass_binds.h hands them over)
            pass.objectMotion = motionSrv.Get();
            pass.objectCount = 1;
            simqvfr::dlss_after_resolve(context.Get(), resolved.Get(), dsv.Get(), pass);
        }
        simqvfr::dlss_frame_end(static_cast<unsigned long long>(f + 1));
    }

    simqvfr::FramegenVectors fv;
    const bool have = simqvfr::dlss_framegen_vectors(0, fv);
    const unsigned TW = W / 2, TH = H / 2;  // vectors only: half the render each way
    check(have && fv.fresh && fv.viewWidth == W && fv.viewHeight == H && fv.width == TW && fv.height == TH && fv.motion &&
              fv.depth,
          "eye 0's vectors: the submitted frame's, at half the eye's size (its pixels the eye's)");
    check(simqvfr::dlss_evaluations_total() == 0, "nothing evaluated (no upscaler)");
    if (have && fv.motion) {
        ComPtr<ID3D11Resource> resource;
        fv.motion->GetResource(&resource);
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = TW, sd.Height = TH, sd.MipLevels = sd.ArraySize = 1, sd.SampleDesc.Count = 1;
        sd.Format = DXGI_FORMAT_R16G16_FLOAT, sd.Usage = D3D11_USAGE_STAGING, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        device->CreateTexture2D(&sd, nullptr, &staging);
        context->CopyResource(staging.Get(), resource.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        std::vector<float> x(size_t(TW) * TH), y(size_t(TW) * TH);
        if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            for (unsigned r = 0; r < TH; ++r) {
                const auto* row = reinterpret_cast<const DirectX::PackedVector::HALF*>(static_cast<const char*>(m.pData) +
                                                                                       size_t(r) * m.RowPitch);
                for (unsigned c = 0; c < TW; ++c) {
                    x[size_t(r) * TW + c] = DirectX::PackedVector::XMConvertHalfToFloat(row[2 * c]);
                    y[size_t(r) * TW + c] = DirectX::PackedVector::XMConvertHalfToFloat(row[2 * c + 1]);
                }
            }
            context->Unmap(staging.Get(), 0);
        }
        double longest = 0;
        for (size_t i = 0; i < x.size(); ++i)
            longest = (std::max)(longest, std::hypot(double(x[i]), double(y[i])));
        const size_t mid = size_t(TH / 2) * TW;
        const float rightEdge = x[mid + (TW - 2)], leftEdge = x[mid + 1];
        const float centre = std::hypot(x[mid + TW / 2], y[mid + TW / 2]);
        std::printf("     vectors: longest %.3f px; mid row x at the left %.3f, the right %.3f; at the centre %.3f px\n",
                    longest, leftEdge, rightEdge, centre);
        check(longest > 0.5, "the vectors aren't zero (the car drove on): its frame before was kept");
        check(rightEdge < -0.1 && leftEdge > 0.1, "towards the frame before: the world streams out from the centre");
        check(centre < 0.2, "the view's centre stands still");
        // The other car drives with the camera: still in the view, inside it and at its odd-column edge (texel 20: a
        // world pixel and a car pixel, the nearer's vector kept), while the world at the same columns below streams by.
        const auto at = [&](unsigned c, unsigned r) { return std::hypot(x[size_t(r) * TW + c], y[size_t(r) * TW + c]); };
        const float carInside = at(24, 2), carEdge = at(20, 2), worldBelow = at(24, 12);
        std::printf("     the other car: %.3f px inside, %.3f at its edge; the world below it %.3f px\n", carInside, carEdge,
                    worldBelow);
        check(carInside < 0.15 && worldBelow > 0.3, "the other car's own motion in the vectors (it keeps pace: still)");
        check(carEdge < 0.15, "at half size its edge keeps the car's vector (the nearer surface wins its block)");
    }
    // The warp's shaders on the GPU (layer/framegen_warp.h kWarpShader, as framegen.cpp draws them): a white bar over
    // black in frame N, the vectors (half size, in the view's pixels) saying everything moved 8 px right since the frame
    // before. The generated frame, drawn at half the output's size (the native eye's, smaller than the output), must
    // have the bar 4 output pixels further right (half a frame on): its middle at x 26, at half size 13.
    {
        constexpr unsigned OW = 64, OH = 32, VW = 32, VH = 16, DW = 32, DH = 16;
        std::vector<uint32_t> pixels(size_t(OW) * OH, 0xff000000u);
        for (unsigned r = 0; r < OH; ++r)
            for (unsigned c = 20; c < 24; ++c)
                pixels[size_t(r) * OW + c] = 0xffffffffu;
        std::vector<DirectX::PackedVector::HALF> vectors(size_t(VW) * VH * 2);
        for (size_t i = 0; i < vectors.size(); i += 2) {
            vectors[i] = DirectX::PackedVector::XMConvertFloatToHalf(-8.0f);  // towards the frame before: 8 px left
            vectors[i + 1] = DirectX::PackedVector::XMConvertFloatToHalf(0.0f);
        }
        std::vector<float> depths(size_t(VW) * VH, 0.005f);
        const auto texture = [&](unsigned w, unsigned h, DXGI_FORMAT f, const void* data, unsigned pitch, UINT bind) {
            D3D11_TEXTURE2D_DESC t{};
            t.Width = w, t.Height = h, t.MipLevels = t.ArraySize = 1, t.SampleDesc.Count = 1, t.Format = f;
            t.Usage = D3D11_USAGE_DEFAULT, t.BindFlags = bind;
            D3D11_SUBRESOURCE_DATA d{data, pitch, 0};
            ComPtr<ID3D11Texture2D> out;
            device->CreateTexture2D(&t, data ? &d : nullptr, &out);
            return out;
        };
        const UINT both = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> colour = texture(OW, OH, DXGI_FORMAT_R8G8B8A8_UNORM, pixels.data(), OW * 4, both);
        ComPtr<ID3D11Texture2D> motion = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, vectors.data(), VW * 4, both);
        ComPtr<ID3D11Texture2D> depthT = texture(VW, VH, DXGI_FORMAT_R32_FLOAT, depths.data(), VW * 4, both);
        ComPtr<ID3D11Texture2D> push = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, nullptr, 0, both);
        ComPtr<ID3D11Texture2D> target = texture(DW, DH, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0, both);
        ComPtr<ID3D11ShaderResourceView> colourSrv, motionSrv, depthSrv, pushSrv;
        ComPtr<ID3D11RenderTargetView> pushRtv, targetRtv;
        device->CreateShaderResourceView(colour.Get(), nullptr, &colourSrv);
        device->CreateShaderResourceView(motion.Get(), nullptr, &motionSrv);
        device->CreateShaderResourceView(depthT.Get(), nullptr, &depthSrv);
        device->CreateShaderResourceView(push.Get(), nullptr, &pushSrv);
        device->CreateRenderTargetView(push.Get(), nullptr, &pushRtv);
        device->CreateRenderTargetView(target.Get(), nullptr, &targetRtv);
        ComPtr<ID3DBlob> vsCode, psCode, pushCode;
        const auto compile = [](const char* entry, const char* profile, ComPtr<ID3DBlob>& code) {
            return SUCCEEDED(D3DCompile(simqvfr::layer::kWarpShader, sizeof(simqvfr::layer::kWarpShader) - 1, "warp", nullptr,
                                        nullptr, entry, profile, 0, 0, &code, nullptr));
        };
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps, pushPs;
        const bool made = compile("vs", "vs_5_0", vsCode) && compile("ps", "ps_5_0", psCode) &&
                          compile("push_ps", "ps_5_0", pushCode) &&
                          SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)) &&
                          SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)) &&
                          SUCCEEDED(device->CreatePixelShader(pushCode->GetBufferPointer(), pushCode->GetBufferSize(), nullptr,
                                                              &pushPs));
        // The constants as framegen.cpp's WarpConstants: the same FOV for the output and the outer view.
        struct {
            float outTan[4], outerTan[4], size[4], src[4], dst[4], thr[4], misc[4], misc2[4], dsz[4];
        } c{};
        const float tanBox[4] = {-1, 1, 0.5f, -0.5f};
        std::memcpy(c.outTan, tanBox, sizeof(tanBox));
        std::memcpy(c.outerTan, tanBox, sizeof(tanBox));
        c.size[0] = OW, c.size[1] = OH, c.size[2] = VW, c.size[3] = VH;
        c.src[2] = OW, c.src[3] = OH;
        c.dst[2] = OW * 0.1f, c.dst[3] = simqvfr::layer::kWarpFraction;
        const simqvfr::layer::WarpThresholds t = simqvfr::layer::warp_thresholds(90);
        c.thr[0] = t.residualPx, c.thr[1] = t.motionPx, c.thr[2] = t.depthRatio, c.thr[3] = 1;
        c.misc[0] = 1, c.misc[1] = 1;  // the vectors in the view's pixels, the output the view's size: scale 1
        c.misc2[0] = 0.05f, c.misc2[1] = simqvfr::layer::kWarpStill;
        c.dsz[0] = DW, c.dsz[1] = DH;
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(c), cbd.Usage = D3D11_USAGE_DEFAULT, cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA cbData{&c, 0, 0};
        ComPtr<ID3D11Buffer> cb, counts;
        device->CreateBuffer(&cbd, &cbData, &cb);
        D3D11_BUFFER_DESC cd{};
        cd.ByteWidth = 16, cd.Usage = D3D11_USAGE_DEFAULT, cd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        cd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        device->CreateBuffer(&cd, nullptr, &counts);
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS, ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = 4, ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        ComPtr<ID3D11UnorderedAccessView> countsUav;
        device->CreateUnorderedAccessView(counts.Get(), &ud, &countsUav);
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ComPtr<ID3D11SamplerState> sampler;
        device->CreateSamplerState(&sd, &sampler);
        check(made && cb && countsUav && sampler, "the warp's shaders and inputs made");
        if (made) {
            context->VSSetShader(vs.Get(), nullptr, 0);
            context->IASetInputLayout(nullptr);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
            context->PSSetSamplers(0, 1, sampler.GetAddressOf());
            const D3D11_VIEWPORT pv{0, 0, VW, VH, 0, 1};  // the push map
            context->RSSetViewports(1, &pv);
            context->OMSetRenderTargets(1, pushRtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* pin[3] = {nullptr, motionSrv.Get(), nullptr};
            context->PSSetShaderResources(0, 3, pin);
            context->PSSetShader(pushPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[3] = {};
            context->PSSetShaderResources(0, 3, none);
            const D3D11_VIEWPORT wv{0, 0, DW, DH, 0, 1};  // the warp at the target's (smaller) size
            context->RSSetViewports(1, &wv);
            ID3D11UnorderedAccessView* uavs[1] = {countsUav.Get()};
            context->OMSetRenderTargetsAndUnorderedAccessViews(1, targetRtv.GetAddressOf(), nullptr, 1, 1, uavs, nullptr);
            ID3D11ShaderResourceView* win[3] = {colourSrv.Get(), pushSrv.Get(), depthSrv.Get()};
            context->PSSetShaderResources(0, 3, win);
            context->PSSetShader(ps.Get(), nullptr, 0);
            context->Draw(3, 0);
            context->PSSetShaderResources(0, 3, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
            D3D11_TEXTURE2D_DESC rd{};
            rd.Width = DW, rd.Height = DH, rd.MipLevels = rd.ArraySize = 1, rd.SampleDesc.Count = 1;
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, rd.Usage = D3D11_USAGE_STAGING, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> readBack;
            device->CreateTexture2D(&rd, nullptr, &readBack);
            context->CopyResource(readBack.Get(), target.Get());
            D3D11_MAPPED_SUBRESOURCE m{};
            double weight = 0, sum = 0;
            if (SUCCEEDED(context->Map(readBack.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                const auto* row = reinterpret_cast<const uint32_t*>(static_cast<const char*>(m.pData) + size_t(DH / 2) * m.RowPitch);
                for (unsigned x = 0; x < DW; ++x) {
                    const double v = (row[x] & 0xff) / 255.0;
                    weight += v;
                    sum += v * (x + 0.5);
                }
                context->Unmap(readBack.Get(), 0);
            }
            const double centre = weight > 0 ? sum / weight : -1;
            std::printf("     warp on the GPU: the bar's middle at %.2f of %u (frame N's at %.2f, half a frame on 13.00)\n",
                        centre, DW, 22.0 / 2);
            check(std::fabs(centre - 13.0) < 0.6, "the warp moves the bar half a frame on, the right way, at the target's size");
        }
    }
    // The slots made once per eye: the module's log says so.
    simqvfr::dlss_shutdown();
    const std::string text = read_text(log);
    size_t made = 0;
    for (size_t at = text.find("vectors for frame generation alone"); at != std::string::npos;
         at = text.find("vectors for frame generation alone", at + 1))
        ++made;
    std::printf("     'vectors for frame generation alone' lines: %zu\n", made);
    check(made == 2, "each eye's slot made once (not again at every pass)");
    return test_result();
}
