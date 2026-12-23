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
    // The warp's shaders on the GPU (layer/framegen_warp.h kWarpShader, as framegen/ draws them): push_ps per view,
    // then ps. (1) A white bar over black in frame N, the vectors (half the output's size, in the view's pixels) saying
    // everything moved 8 px right: drawn at half the output's size, the bar comes out half a frame on. (2) A still,
    // near cockpit beside a far world moving on: no dilation (the world's push its own up to the edge), the world beside
    // it moved in full, the cockpit's edge kept; read half a texel off, the edge pixel the two surfaces' (counted). (3) The focus box: the outer view's vectors still, the focus view's own (its own
    // map) moving: inside the box the bar moves, outside it doesn't.
    {
        constexpr unsigned OW = 64, OH = 32, VW = 32, VH = 16, DW = 32, DH = 16;
        struct Constants {
            float outTan[4], outerTan[4], size[4], src[4], dst[4], thr[4], misc[4], misc2[4], dsz[4];
            float focusTan[4], rot0[4], rot1[4], rot2[4], focus[4];
            float jit[4];
            float hist[4], hrot0[4], hrot1[4], hrot2[4];
            float ui[4], uiOuter[4], uiFocus[4];
            float hrel0[4], hrel1[4], hrel2[4], head[4];
            float snap[4];
        };
        const auto texture = [&](unsigned w, unsigned h, DXGI_FORMAT f, const void* data, unsigned pitch) {
            D3D11_TEXTURE2D_DESC t{};
            t.Width = w, t.Height = h, t.MipLevels = t.ArraySize = 1, t.SampleDesc.Count = 1, t.Format = f;
            t.Usage = D3D11_USAGE_DEFAULT, t.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            D3D11_SUBRESOURCE_DATA d{data, pitch, 0};
            ComPtr<ID3D11Texture2D> out;
            device->CreateTexture2D(&t, data ? &d : nullptr, &out);
            return out;
        };
        const auto srv_of = [&](ID3D11Texture2D* t) {
            ComPtr<ID3D11ShaderResourceView> v;
            if (t)
                device->CreateShaderResourceView(t, nullptr, &v);
            return v;
        };
        const auto rtv_of = [&](ID3D11Texture2D* t) {
            ComPtr<ID3D11RenderTargetView> v;
            if (t)
                device->CreateRenderTargetView(t, nullptr, &v);
            return v;
        };
        const auto halves = [](unsigned w, unsigned h, float vx) {
            std::vector<DirectX::PackedVector::HALF> v(size_t(w) * h * 2);
            for (size_t i = 0; i < v.size(); i += 2) {
                v[i] = DirectX::PackedVector::XMConvertFloatToHalf(vx);
                v[i + 1] = DirectX::PackedVector::XMConvertFloatToHalf(0.0f);
            }
            return v;
        };
        ComPtr<ID3DBlob> vsCode, psCode, pushCode, lumaCode, copyCode;
        const auto compile = [](const char* entry, const char* profile, ComPtr<ID3DBlob>& code) {
            return SUCCEEDED(D3DCompile(simqvfr::layer::kWarpShader, sizeof(simqvfr::layer::kWarpShader) - 1, "warp", nullptr,
                                        nullptr, entry, profile, 0, 0, &code, nullptr));
        };
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps, pushPs, lumaPs, copyPs;
        const bool made = compile("vs", "vs_5_0", vsCode) && compile("ps", "ps_5_0", psCode) &&
                          compile("push_ps", "ps_5_0", pushCode) && compile("luma_ps", "ps_5_0", lumaCode) &&
                          compile("copy_ps", "ps_5_0", copyCode) &&
                          SUCCEEDED(device->CreatePixelShader(copyCode->GetBufferPointer(), copyCode->GetBufferSize(), nullptr,
                                                              &copyPs)) &&
                          SUCCEEDED(device->CreatePixelShader(lumaCode->GetBufferPointer(), lumaCode->GetBufferSize(), nullptr,
                                                              &lumaPs)) &&
                          SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)) &&
                          SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)) &&
                          SUCCEEDED(device->CreatePixelShader(pushCode->GetBufferPointer(), pushCode->GetBufferSize(), nullptr,
                                                              &pushPs));
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(Constants), cbd.Usage = D3D11_USAGE_DEFAULT, cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> cb, counts;
        device->CreateBuffer(&cbd, nullptr, &cb);
        D3D11_BUFFER_DESC cd{};
        cd.ByteWidth = 32, cd.Usage = D3D11_USAGE_DEFAULT, cd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        cd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        device->CreateBuffer(&cd, nullptr, &counts);
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS, ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = 8, ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        ComPtr<ID3D11UnorderedAccessView> countsUav;
        device->CreateUnorderedAccessView(counts.Get(), &ud, &countsUav);
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ComPtr<ID3D11SamplerState> sampler;
        device->CreateSamplerState(&sd, &sampler);
        check(made && cb && countsUav && sampler, "the warp's shaders and inputs made");

        // The base constants: the same FOV for the output, the outer view and the focus view; vectors in the view's pixels
        // at the output's size (scale 1); depth 1 near (terms 0 and 0.05: distance = 0.05 / depth).
        const auto base = [&] {
            Constants c{};
            const float tanBox[4] = {-1, 1, 0.5f, -0.5f};
            std::memcpy(c.outTan, tanBox, sizeof(tanBox));
            std::memcpy(c.outerTan, tanBox, sizeof(tanBox));
            c.size[0] = OW, c.size[1] = OH, c.size[2] = VW, c.size[3] = VH;
            c.src[2] = OW, c.src[3] = OH;
            c.dst[2] = OW * 0.1f, c.dst[3] = simqvfr::layer::kWarpFraction;
            const simqvfr::layer::WarpThresholds t = simqvfr::layer::warp_thresholds(90);
            c.thr[0] = t.residualPx, c.thr[1] = t.motionPx, c.thr[2] = t.depthRatio, c.thr[3] = 1;
            c.misc[0] = 1, c.misc[1] = 1, c.misc[3] = 0;
            c.misc2[0] = 0.05f, c.misc2[1] = simqvfr::layer::kWarpStill, c.misc2[2] = 1;
            c.dsz[0] = DW, c.dsz[1] = DH;
            return c;
        };
        // push_ps into `push` (w x h) from `vectors` and `depth` with `c`.
        const auto draw_push = [&](Constants c, ID3D11ShaderResourceView* vectors, ID3D11ShaderResourceView* depthV,
                                   ID3D11RenderTargetView* push, unsigned w, unsigned h) {
            c.size[2] = static_cast<float>(w), c.size[3] = static_cast<float>(h);
            context->UpdateSubresource(cb.Get(), 0, nullptr, &c, 0, 0);
            context->VSSetShader(vs.Get(), nullptr, 0);
            context->IASetInputLayout(nullptr);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
            context->PSSetSamplers(0, 1, sampler.GetAddressOf());
            const D3D11_VIEWPORT pv{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
            context->RSSetViewports(1, &pv);
            context->OMSetRenderTargets(1, &push, nullptr);
            ID3D11ShaderResourceView* in[3] = {nullptr, vectors, depthV};
            context->PSSetShaderResources(0, 3, in);
            context->PSSetShader(pushPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[4] = {};
            context->PSSetShaderResources(0, 4, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
        };
        // ps into a DW x DH target from `colourV`, the push maps and the depth; the middle row's bar centre (white
        // weight's centroid, in the target's pixels; -1 none).
        const auto draw_warp = [&](const Constants& c, ID3D11ShaderResourceView* colourV, ID3D11ShaderResourceView* pushV,
                                   ID3D11ShaderResourceView* depthV, ID3D11ShaderResourceView* focusPushV, unsigned row,
                                   ID3D11ShaderResourceView* histV = nullptr, ID3D11ShaderResourceView* uiV = nullptr) {
            ComPtr<ID3D11Texture2D> target = texture(DW, DH, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0);
            ComPtr<ID3D11RenderTargetView> targetRtv = rtv_of(target.Get());
            context->UpdateSubresource(cb.Get(), 0, nullptr, &c, 0, 0);
            const D3D11_VIEWPORT wv{0, 0, DW, DH, 0, 1};
            context->RSSetViewports(1, &wv);
            ID3D11UnorderedAccessView* uavs[1] = {countsUav.Get()};
            context->OMSetRenderTargetsAndUnorderedAccessViews(1, targetRtv.GetAddressOf(), nullptr, 1, 1, uavs, nullptr);
            ID3D11ShaderResourceView* in[7] = {colourV, pushV, depthV, focusPushV, nullptr, histV, uiV};
            context->PSSetShaderResources(0, 7, in);
            context->PSSetShader(ps.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[7] = {};
            context->PSSetShaderResources(0, 7, none);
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
                const auto* r = reinterpret_cast<const uint32_t*>(static_cast<const char*>(m.pData) + size_t(row) * m.RowPitch);
                for (unsigned x = 0; x < DW; ++x) {
                    const double v = (r[x] & 0xff) / 255.0;
                    weight += v;
                    sum += v * (x + 0.5);
                }
                context->Unmap(readBack.Get(), 0);
            }
            return weight > 0 ? sum / weight : -1.0;
        };
        // Frame N: a white bar over black at output columns [x0, x1) in rows [r0, r1).
        const auto bar = [&](unsigned x0, unsigned x1, unsigned r0, unsigned r1) {
            std::vector<uint32_t> pixels(size_t(OW) * OH, 0xff000000u);
            for (unsigned r = r0; r < r1; ++r)
                for (unsigned c = x0; c < x1; ++c)
                    pixels[size_t(r) * OW + c] = 0xffffffffu;
            return texture(OW, OH, DXGI_FORMAT_R8G8B8A8_UNORM, pixels.data(), OW * 4);
        };
        if (made) {
            std::vector<float> farDepths(size_t(VW) * VH, 0.005f);  // 10 m
            ComPtr<ID3D11Texture2D> farDepth = texture(VW, VH, DXGI_FORMAT_R32_FLOAT, farDepths.data(), VW * 4);
            ComPtr<ID3D11Texture2D> pushT = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, nullptr, 0);
            ComPtr<ID3D11ShaderResourceView> farSrv = srv_of(farDepth.Get()), pushSrv = srv_of(pushT.Get());
            ComPtr<ID3D11RenderTargetView> pushRtv = rtv_of(pushT.Get());

            {  // (1) everything moved 8 px right: half a frame on, at half the output's size
                const auto v = halves(VW, VH, -8.0f);
                ComPtr<ID3D11Texture2D> motion = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, v.data(), VW * 4);
                ComPtr<ID3D11Texture2D> colour = bar(20, 24, 0, OH);
                const Constants c = base();
                draw_push(c, srv_of(motion.Get()).Get(), farSrv.Get(), pushRtv.Get(), VW, VH);
                const double centre = draw_warp(c, srv_of(colour.Get()).Get(), pushSrv.Get(), farSrv.Get(), nullptr, DH / 2);
                std::printf("     warp on the GPU: the bar's middle at %.2f of %u (frame N's at %.2f, half a frame on 13.00)\n",
                            centre, DW, 22.0 / 2);
                check(std::fabs(centre - 13.0) < 0.6, "the warp moves the bar half a frame on, the right way, at the target's size");
            }
            {  // (2) the cockpit's edge: texels 0-11 near (1 m) and still, 12 on far and moving toward it, under it (a push
               // of 4 output px left; the other way the world beside the edge is disoccluded: no content to move in)
                std::vector<DirectX::PackedVector::HALF> v(size_t(VW) * VH * 2, DirectX::PackedVector::XMConvertFloatToHalf(0.0f));
                std::vector<float> dep(size_t(VW) * VH, 0.005f);
                for (unsigned r = 0; r < VH; ++r)
                    for (unsigned x = 0; x < VW; ++x) {
                        if (x < 12)
                            dep[size_t(r) * VW + x] = 0.05f;  // 1 m: near
                        else
                            v[(size_t(r) * VW + x) * 2] = DirectX::PackedVector::XMConvertFloatToHalf(8.0f);
                    }
                ComPtr<ID3D11Texture2D> motion = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, v.data(), VW * 4);
                ComPtr<ID3D11Texture2D> nearDepth = texture(VW, VH, DXGI_FORMAT_R32_FLOAT, dep.data(), VW * 4);
                ComPtr<ID3D11ShaderResourceView> nearSrv = srv_of(nearDepth.Get());
                draw_push(base(), srv_of(motion.Get()).Get(), nearSrv.Get(), pushRtv.Get(), VW, VH);
                D3D11_TEXTURE2D_DESC rd{};
                rd.Width = VW, rd.Height = VH, rd.MipLevels = rd.ArraySize = 1, rd.SampleDesc.Count = 1;
                rd.Format = DXGI_FORMAT_R16G16_FLOAT, rd.Usage = D3D11_USAGE_STAGING, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ComPtr<ID3D11Texture2D> readBack;
                device->CreateTexture2D(&rd, nullptr, &readBack);
                context->CopyResource(readBack.Get(), pushT.Get());
                D3D11_MAPPED_SUBRESOURCE m{};
                float cockpitEdge = -1, worldEdge = -1;
                if (SUCCEEDED(context->Map(readBack.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    const auto* r = reinterpret_cast<const DirectX::PackedVector::HALF*>(static_cast<const char*>(m.pData) +
                                                                                         size_t(VH / 2) * m.RowPitch);
                    cockpitEdge = DirectX::PackedVector::XMConvertHalfToFloat(r[2 * 11]);
                    worldEdge = DirectX::PackedVector::XMConvertHalfToFloat(r[2 * 12]);
                    context->Unmap(readBack.Get(), 0);
                }
                std::printf("     the cockpit's edge: push at texels 11 (cockpit) %.2f, 12 (world) %.2f\n", cockpitEdge, worldEdge);
                check(std::fabs(cockpitEdge) < 0.05f && std::fabs(worldEdge + 4) < 0.05f,
                      "no dilation: the cockpit's stillness not spread into the world beside it");
                ComPtr<ID3D11Texture2D> world = bar(28, 30, 0, OH);    // the world beside the edge (output 24)
                ComPtr<ID3D11Texture2D> cockpit = bar(20, 24, 0, OH);  // the cockpit's last texels
                const Constants c = base();
                const double w = draw_warp(c, srv_of(world.Get()).Get(), pushSrv.Get(), nearSrv.Get(), nullptr, DH / 2);
                const double k = draw_warp(c, srv_of(cockpit.Get()).Get(), pushSrv.Get(), nearSrv.Get(), nullptr, DH / 2);
                std::printf("     beside the cockpit: the world's bar at %.2f (frame N's 14.50, moved in full 12.50), the cockpit's "
                            "edge at %.2f (still: 11.00)\n", w, k);
                check(std::fabs(w - 12.5) < 0.6, "the world beside the cockpit moved in full (not frozen by the cockpit's push)");
                check(std::fabs(k - 11.0) < 0.3, "the cockpit's edge kept");
                // Half a texel off: the edge's pixels take the two surfaces, each with its own push (counted at an edge).
                const uint32_t zero[4] = {};
                context->UpdateSubresource(counts.Get(), 0, nullptr, zero, 0, 0);
                Constants half = c;
                half.jit[0] = -0.5f;  // target pixel 12 (counted: every 4th) takes texels 11 and 12
                const double kh = draw_warp(half, srv_of(cockpit.Get()).Get(), pushSrv.Get(), nearSrv.Get(), nullptr, DH / 2);
                D3D11_BUFFER_DESC sd2{};
                sd2.ByteWidth = 32, sd2.Usage = D3D11_USAGE_STAGING, sd2.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ComPtr<ID3D11Buffer> countsRead;
                device->CreateBuffer(&sd2, nullptr, &countsRead);
                context->CopyResource(countsRead.Get(), counts.Get());
                uint32_t edges = 0;
                if (SUCCEEDED(context->Map(countsRead.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    edges = static_cast<const uint32_t*>(m.pData)[3];
                    context->Unmap(countsRead.Get(), 0);
                }
                std::printf("     half a texel off: the cockpit's edge at %.2f, %u counted pixels at an edge\n", kh, edges);
                check(edges > 0 && std::fabs(kh - 11.0) < 0.3, "an edge's pixels take the two surfaces (the cockpit's kept)");
            }
            {  // (5) the colour check: everything's vectors move 4 px on, but a bar (a shadow keeping pace with its car) was
               // in the same place in the real frame before: held (frame N's pixels), not moved. Where the frame before
               // had it where the vectors say (8 px back: a whole frame), it moves as before.
                const auto v = halves(VW, VH, -8.0f);
                ComPtr<ID3D11Texture2D> motion = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, v.data(), VW * 4);
                ComPtr<ID3D11Texture2D> colour = bar(30, 34, 0, OH);
                Constants c = base();
                draw_push(c, srv_of(motion.Get()).Get(), farSrv.Get(), pushRtv.Get(), VW, VH);
                // luma_ps: a frame's luma at half the output's size (OW/2 x OH/2), as framegen/warp_d3d11.cpp keeps it.
                const auto luma_of = [&](ID3D11Texture2D* frame) {
                    ComPtr<ID3D11Texture2D> l = texture(OW / 2, OH / 2, DXGI_FORMAT_R16_FLOAT, nullptr, 0);
                    ComPtr<ID3D11RenderTargetView> lr = rtv_of(l.Get());
                    context->UpdateSubresource(cb.Get(), 0, nullptr, &c, 0, 0);
                    const D3D11_VIEWPORT lv{0, 0, OW / 2, OH / 2, 0, 1};
                    context->RSSetViewports(1, &lv);
                    context->OMSetRenderTargets(1, lr.GetAddressOf(), nullptr);
                    const ComPtr<ID3D11ShaderResourceView> frameSrv = srv_of(frame);
                    ID3D11ShaderResourceView* lin[1] = {frameSrv.Get()};
                    context->PSSetShaderResources(0, 1, lin);
                    context->PSSetShader(lumaPs.Get(), nullptr, 0);
                    context->Draw(3, 0);
                    ID3D11ShaderResourceView* lnone[1] = {};
                    context->PSSetShaderResources(0, 1, lnone);
                    context->OMSetRenderTargets(0, nullptr, nullptr);
                    return srv_of(l.Get());
                };
                ComPtr<ID3D11Texture2D> beforeMoved = bar(22, 26, 0, OH);
                ComPtr<ID3D11ShaderResourceView> sameLuma = luma_of(colour.Get()), movedLuma = luma_of(beforeMoved.Get());
                c.hist[0] = 1, c.hist[1] = OW / 2, c.hist[2] = OH / 2, c.hist[3] = simqvfr::layer::kWarpColourMismatch;
                c.hrot0[0] = 1, c.hrot1[1] = 1, c.hrot2[2] = 1;  // no turn of the head
                const double held = draw_warp(c, srv_of(colour.Get()).Get(), pushSrv.Get(), farSrv.Get(), nullptr, DH / 2,
                                              sameLuma.Get());
                const double moved = draw_warp(c, srv_of(colour.Get()).Get(), pushSrv.Get(), farSrv.Get(), nullptr, DH / 2,
                                               movedLuma.Get());
                std::printf("     colour check: a bar in the same place the frame before at %.2f (held: 16.00), one where the "
                            "vectors say at %.2f (moved: 18.00)\n", held, moved);
                check(std::fabs(held - 16.0) < 0.6, "the colour check holds what doesn't move along its vector (a car's shadow)");
                check(std::fabs(moved - 18.0) < 0.6, "and moves what does");
            }
            {  // (6) the game's UI: everything's vectors move 4 px on; a bar the UI mask covers (1 - coverage: 0 there) is
               // kept where frame N had it, one it doesn't cover moves.
                const auto v = halves(VW, VH, -8.0f);
                ComPtr<ID3D11Texture2D> motion = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, v.data(), VW * 4);
                ComPtr<ID3D11Texture2D> colour = bar(30, 34, 0, OH);
                std::vector<uint8_t> mask(size_t(OW) * OH, 255);
                for (unsigned r = 0; r < OH; ++r)
                    for (unsigned x = 30; x < 34; ++x)
                        mask[size_t(r) * OW + x] = 0;
                ComPtr<ID3D11Texture2D> uiMask = texture(OW, OH, DXGI_FORMAT_R8_UNORM, mask.data(), OW);
                Constants c = base();
                draw_push(c, srv_of(motion.Get()).Get(), farSrv.Get(), pushRtv.Get(), VW, VH);
                c.ui[0] = 1;
                c.uiOuter[2] = 1, c.uiOuter[3] = 1;  // the outer view the whole mask
                const double kept = draw_warp(c, srv_of(colour.Get()).Get(), pushSrv.Get(), farSrv.Get(), nullptr, DH / 2,
                                              nullptr, srv_of(uiMask.Get()).Get());
                c.ui[0] = 0;
                const double moved = draw_warp(c, srv_of(colour.Get()).Get(), pushSrv.Get(), farSrv.Get(), nullptr, DH / 2);
                std::printf("     the game's UI: a bar under the UI mask at %.2f (kept: 16.00), without the mask %.2f (moved: "
                            "18.00)\n", kept, moved);
                check(std::fabs(kept - 16.0) < 0.6, "the game's UI kept from the real frame (not moved with the world behind it)");
                check(std::fabs(moved - 18.0) < 0.6, "without its mask it moves with the world");
            }
            {  // (7) the head's motion to the slot, drawn by the warp: nothing moved in the scene. The slot's eye turned left
               // by atan(1/8) (an eighth of a tangent: 4 output px at the centre): the bar comes out 4 px right. Moved
               // 10 cm right at 1 m: the near bar comes out 3.2 px left.
                const auto v = halves(VW, VH, 0.0f);
                ComPtr<ID3D11Texture2D> motion = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, v.data(), VW * 4);
                ComPtr<ID3D11Texture2D> colour = bar(30, 34, 0, OH);
                std::vector<float> metre(size_t(VW) * VH, 0.05f);  // 1 m
                ComPtr<ID3D11Texture2D> nearDepth = texture(VW, VH, DXGI_FORMAT_R32_FLOAT, metre.data(), VW * 4);
                ComPtr<ID3D11ShaderResourceView> nearSrv = srv_of(nearDepth.Get());
                Constants c = base();
                draw_push(c, srv_of(motion.Get()).Get(), farSrv.Get(), pushRtv.Get(), VW, VH);
                const float s = 0.12403473f, k = 0.99227788f;  // sin, cos of atan(1/8)
                c.hrel0[0] = k, c.hrel0[2] = s;
                c.hrel1[1] = 1;
                c.hrel2[0] = -s, c.hrel2[2] = k;
                c.head[3] = 1;
                const double turned = draw_warp(c, srv_of(colour.Get()).Get(), pushSrv.Get(), farSrv.Get(), nullptr, DH / 2);
                Constants m = base();
                m.hrel0[0] = 1, m.hrel1[1] = 1, m.hrel2[2] = 1;
                m.head[0] = 0.1f, m.head[3] = 1;
                const double moved = draw_warp(m, srv_of(colour.Get()).Get(), pushSrv.Get(), nearSrv.Get(), nullptr, DH / 2);
                std::printf("     the head to the slot: turned left the bar at %.2f (18.00), moved right 10 cm at 1 m %.2f "
                            "(14.40)\n", turned, moved);
                check(std::fabs(turned - 18.0) < 0.6, "the head's turn to the slot drawn by the warp (the view turns, the bar stays)");
                check(std::fabs(moved - 14.4) < 0.6, "the head's move to the slot drawn with depth (parallax)");
            }
            {  // (9) the glitch capture: the change metric counts the moved bar's pixels; copy_ps puts an eye's part into a
               // small image (the bar at an eighth of its place).
                const auto v = halves(VW, VH, -8.0f);
                ComPtr<ID3D11Texture2D> motion = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, v.data(), VW * 4);
                ComPtr<ID3D11Texture2D> colour = bar(20, 24, 0, OH);
                const Constants c = base();
                draw_push(c, srv_of(motion.Get()).Get(), farSrv.Get(), pushRtv.Get(), VW, VH);
                const uint32_t zero[8] = {};
                context->UpdateSubresource(counts.Get(), 0, nullptr, zero, 0, 0);
                draw_warp(c, srv_of(colour.Get()).Get(), pushSrv.Get(), farSrv.Get(), nullptr, DH / 2);
                D3D11_BUFFER_DESC rd{};
                rd.ByteWidth = 32, rd.Usage = D3D11_USAGE_STAGING, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ComPtr<ID3D11Buffer> back;
                device->CreateBuffer(&rd, nullptr, &back);
                context->CopyResource(back.Get(), counts.Get());
                uint32_t u[8] = {};
                D3D11_MAPPED_SUBRESOURCE m{};
                if (SUCCEEDED(context->Map(back.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    std::memcpy(u, m.pData, sizeof(u));
                    context->Unmap(back.Get(), 0);
                }
                std::printf("     the change metric: %u of %u counted pixels changed (periphery %u, focus box %u)\n",
                            u[6] + u[7], u[0], u[6], u[7]);
                check(u[0] > 0 && u[6] > 0 && u[7] == 0, "the change metric counts the moved bar's pixels (periphery, no focus box)");
                // copy_ps: the whole 64x32 eye into an 8x4 image: the bar (output 20-24) at 2.5-3 there.
                ComPtr<ID3D11Texture2D> tiny = texture(8, 4, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0);
                ComPtr<ID3D11RenderTargetView> smallRtv = rtv_of(tiny.Get());
                Constants k = base();
                k.dst[0] = 0, k.dst[1] = 0, k.dsz[0] = 8, k.dsz[1] = 4;
                k.snap[2] = 1, k.snap[3] = 1;
                context->UpdateSubresource(cb.Get(), 0, nullptr, &k, 0, 0);
                const D3D11_VIEWPORT sv{0, 0, 8, 4, 0, 1};
                context->RSSetViewports(1, &sv);
                context->OMSetRenderTargets(1, smallRtv.GetAddressOf(), nullptr);
                const ComPtr<ID3D11ShaderResourceView> colourSrv = srv_of(colour.Get());
                ID3D11ShaderResourceView* in[1] = {colourSrv.Get()};
                context->PSSetShaderResources(0, 1, in);
                context->PSSetShader(copyPs.Get(), nullptr, 0);
                context->Draw(3, 0);
                ID3D11ShaderResourceView* none[1] = {};
                context->PSSetShaderResources(0, 1, none);
                context->OMSetRenderTargets(0, nullptr, nullptr);
                D3D11_TEXTURE2D_DESC sd{};
                sd.Width = 8, sd.Height = 4, sd.MipLevels = sd.ArraySize = 1, sd.SampleDesc.Count = 1;
                sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.Usage = D3D11_USAGE_STAGING, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ComPtr<ID3D11Texture2D> sb;
                device->CreateTexture2D(&sd, nullptr, &sb);
                context->CopyResource(sb.Get(), tiny.Get());
                double weight = 0, sum = 0;
                if (SUCCEEDED(context->Map(sb.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    const auto* r = reinterpret_cast<const uint32_t*>(static_cast<const char*>(m.pData) + 2 * m.RowPitch);
                    for (unsigned x = 0; x < 8; ++x) {
                        const double val = (r[x] & 0xff) / 255.0;
                        weight += val;
                        sum += val * (x + 0.5);
                    }
                    context->Unmap(sb.Get(), 0);
                }
                const double at = weight > 0 ? sum / weight : -1;
                std::printf("     copy_ps: the bar at %.2f of 8 (2.75)\n", at);
                check(std::fabs(at - 2.75) < 0.6, "the glitch capture's copy: an eye's part into a small image");
            }
            {  // (3) the focus box: outer vectors still; the focus view's own moving 8 px; the box the output's middle half
                const auto still = halves(VW, VH, 0.0f), moving = halves(VW, VH, -8.0f);
                ComPtr<ID3D11Texture2D> outerMotion = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, still.data(), VW * 4);
                ComPtr<ID3D11Texture2D> focusMotion = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, moving.data(), VW * 4);
                ComPtr<ID3D11Texture2D> focusPush = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, nullptr, 0);
                Constants c = base();
                draw_push(c, srv_of(outerMotion.Get()).Get(), farSrv.Get(), pushRtv.Get(), VW, VH);
                Constants fc = c;
                fc.misc[0] = 0.5f, fc.misc[1] = 0.5f;  // the focus view spans half the tangents at the same pixels: finer
                draw_push(fc, srv_of(focusMotion.Get()).Get(), farSrv.Get(), rtv_of(focusPush.Get()).Get(), VW, VH);
                const float focusBox[4] = {-0.5f, 0.5f, 0.25f, -0.25f};  // the middle half each way
                std::memcpy(c.focusTan, focusBox, sizeof(focusBox));
                c.rot0[0] = 1, c.rot1[1] = 1, c.rot2[2] = 1;  // unturned
                c.focus[0] = 1, c.focus[1] = 0.0f, c.focus[2] = VW, c.focus[3] = VH;
                ComPtr<ID3D11Texture2D> inside = bar(30, 34, 0, OH);   // in the box (output 16-48)
                ComPtr<ID3D11Texture2D> outside = bar(4, 8, 0, OH);    // left of it
                const double in = draw_warp(c, srv_of(inside.Get()).Get(), pushSrv.Get(), farSrv.Get(),
                                            srv_of(focusPush.Get()).Get(), DH / 2);
                const double out = draw_warp(c, srv_of(outside.Get()).Get(), pushSrv.Get(), farSrv.Get(),
                                             srv_of(focusPush.Get()).Get(), DH / 2);
                std::printf("     focus box: a bar inside it at %.2f (frame N's 16.00, its own vectors' push 2 output px: "
                            "17.00), one outside at %.2f (still: 3.00)\n",
                            in, out);
                check(std::fabs(in - 17.0) < 0.6, "inside the focus box the push is the focus view's own (its finer vectors)");
                check(std::fabs(out - 3.0) < 0.6, "outside it the outer view's (still)");
            }
            {  // (4) DLSS's jitter: the depth and vectors drawn 8 texels off the (unjittered) image the warp moves. Vectors
               // from texel 18 on move (a push of 4 output px); a bar at output 26-30 (texels 13-15) is still unjittered,
               // and with the jitter its push read 8 texels on: moved 4 px (target 14 -> 16).
                std::vector<DirectX::PackedVector::HALF> v(size_t(VW) * VH * 2, DirectX::PackedVector::XMConvertFloatToHalf(0.0f));
                for (unsigned r = 0; r < VH; ++r)
                    for (unsigned x = 18; x < VW; ++x)
                        v[(size_t(r) * VW + x) * 2] = DirectX::PackedVector::XMConvertFloatToHalf(-8.0f);
                ComPtr<ID3D11Texture2D> motion = texture(VW, VH, DXGI_FORMAT_R16G16_FLOAT, v.data(), VW * 4);
                ComPtr<ID3D11Texture2D> colour = bar(26, 30, 0, OH);
                Constants c = base();
                draw_push(c, srv_of(motion.Get()).Get(), farSrv.Get(), pushRtv.Get(), VW, VH);
                const double plain = draw_warp(c, srv_of(colour.Get()).Get(), pushSrv.Get(), farSrv.Get(), nullptr, DH / 2);
                c.jit[0] = 8;
                const double jittered = draw_warp(c, srv_of(colour.Get()).Get(), pushSrv.Get(), farSrv.Get(), nullptr, DH / 2);
                std::printf("     jitter: a bar at 14.00 without it %.2f, its push read 8 texels on %.2f (moved: 16.00)\n", plain,
                            jittered);
                check(std::fabs(plain - 14.0) < 0.6 && std::fabs(jittered - 16.0) < 0.6,
                      "the push read where the jittered depth and vectors hold the point (DLSS on)");
            }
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
