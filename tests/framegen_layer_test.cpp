// Offline check of frame generation with focus_layer (layer/framegen_warp.h): the focus layer's alpha after the warp.
// The focus layer is the focus view with the box's fade in alpha (premultiplied); the box doesn't move between real
// frames, so a generated slot keeps frame N's alpha at each place and is never more opaque there than frame N, less
// where the push came from nearer the edge (or from outside the box: the warped periphery under it shows through).
// (1) warp_layer_alpha, the C++ twin of the shader's layer_alpha, for each alpha mode (8 linear, 7 sRGB-encoded,
// 0 unpremultiplied). (2) The warp's shaders on a WARP device (as tests/framegen_vectors_test.cpp draws them): a focus
// layer with an 8-pixel fade at its left and right edges and a white bar, everything moving 8 px right (4 px half a
// frame on). With the cbuffer's `layer` on: the bar moves, the alpha is frame N's in the middle and at the right edge
// (where the push came from more opaque texels), lower at the left edge (filled from the periphery, counted), and
// nowhere more than frame N's. With it off (a composed eye, as before): the fade moves with the picture.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include "layer/framegen_warp.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using simqvfr::layer::WarpLayerColour;
using simqvfr::layer::warp_layer_alpha;

namespace {

bool same(const WarpLayerColour& a, const WarpLayerColour& b, float eps) {
    return close_to(a.r, b.r, eps) && close_to(a.g, b.g, eps) && close_to(a.b, b.b, eps) && close_to(a.a, b.a, eps);
}

// The warp's cbuffer (framegen.cpp WarpConstants, the shader's `W`), whole: the layer field is its last.
struct Constants {
    float outTan[4], outerTan[4], size[4], src[4], dst[4], thr[4], misc[4], misc2[4], dsz[4];
    float focusTan[4], rot0[4], rot1[4], rot2[4], focus[4];
    float jit[4];
    float hist[4], hrot0[4], hrot1[4], hrot2[4];
    float ui[4], uiOuter[4], uiFocus[4];
    float hrel0[4], hrel1[4], hrel2[4], head[4];
    float snap[4];
    float hm0[4], hm1[4], hm2[4], hmTan[4], hmPrev[4], hmSize[4], hmMisc[4];
    float react[4], react2[4], glass[4], hmVar[4], diag[4], cnt[4];
    float layer[4];
};

// The fade: 0 at the image's left and right edges, 1 from 8 px in (texel centres).
float fade(unsigned x, unsigned w) {
    const float c = static_cast<float>(x) + 0.5f;
    const float l = std::fmin(1.0f, c / 8.0f), r = std::fmin(1.0f, (static_cast<float>(w) - c) / 8.0f);
    return std::fmax(0.0f, std::fmin(l, r));
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    {  // (1) the alpha's rule, per mode
        const WarpLayerColour grey{0.25f, 0.25f, 0.25f, 0.5f};  // premultiplied 0.5 grey at alpha 0.5
        check(same(warp_layer_alpha(grey, 0.5f, 8), grey, 1e-6f), "mode 8: the same alpha as frame N's here: unchanged");
        const WarpLayerColour down = warp_layer_alpha(grey, 0.25f, 8);
        check(same(down, {0.125f, 0.125f, 0.125f, 0.25f}, 1e-6f),
              "mode 8: from a more opaque place: frame N's alpha here, the colour scaled with it (still 0.5 grey)");
        check(same(warp_layer_alpha(grey, 1.0f, 8), grey, 1e-6f),
              "mode 8: from a less opaque place (nearer the edge): its own alpha (the periphery shows through)");
        const WarpLayerColour none = warp_layer_alpha({0, 0, 0, 0}, 1.0f, 8);
        check(same(none, {0, 0, 0, 0}, 1e-6f), "mode 8: from outside the box (alpha 0): transparent");
        // Mode 7: premultiplied in sRGB-encoded values, the texel decoded to linear (as an sRGB view reads it).
        const float c = 0.5f, a = 0.8f;
        const float stored = simqvfr::layer::warp_srgb_decode(a * simqvfr::layer::warp_srgb_encode(c));
        const WarpLayerColour seven = warp_layer_alpha({stored, stored, stored, a}, 0.4f, 7);
        const float want = simqvfr::layer::warp_srgb_decode(0.4f * simqvfr::layer::warp_srgb_encode(c));
        check(same(seven, {want, want, want, 0.4f}, 1e-5f),
              "mode 7: scaled in sRGB-encoded values (what the runtime's blend undoes): the same colour at alpha 0.4");
        const WarpLayerColour zero = warp_layer_alpha({0.3f, 0.2f, 0.1f, 0.9f}, 0.6f, 0);
        check(same(zero, {0.3f, 0.2f, 0.1f, 0.6f}, 1e-6f), "mode 0 (unpremultiplied): the colour kept, the lower alpha");
    }

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                                 &context))) {
        check(false, "a WARP device");
        return test_result();
    }
    // (2) the shaders. A focus layer OW x OH, its vectors at the same size (scale 1), drawn at the same size.
    constexpr unsigned OW = 64, OH = 16;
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
    ComPtr<ID3DBlob> vsCode, psCode, pushCode, errors;
    const auto compile = [&](const char* entry, const char* profile, ComPtr<ID3DBlob>& code) {
        errors.Reset();
        const bool ok = SUCCEEDED(D3DCompile(simqvfr::layer::kWarpShader, sizeof(simqvfr::layer::kWarpShader) - 1, "warp",
                                             nullptr, nullptr, entry, profile, 0, 0, &code, &errors));
        if (!ok && errors)
            std::printf("     %s: %s\n", entry, static_cast<const char*>(errors->GetBufferPointer()));
        return ok;
    };
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps, pushPs;
    const bool made = compile("vs", "vs_5_0", vsCode) && compile("ps", "ps_5_0", psCode) &&
                      compile("push_ps", "ps_5_0", pushCode) &&
                      SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)) &&
                      SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)) &&
                      SUCCEEDED(device->CreatePixelShader(pushCode->GetBufferPointer(), pushCode->GetBufferSize(), nullptr,
                                                          &pushPs));
    check(made, "the warp's shaders compile (with the focus layer's alpha)");
    if (!made)
        return test_result();
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(Constants), cbd.Usage = D3D11_USAGE_DEFAULT, cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> cb, counts;
    device->CreateBuffer(&cbd, nullptr, &cb);
    D3D11_BUFFER_DESC cd{};
    cd.ByteWidth = simqvfr::layer::kWarpCountsTotal * 4, cd.Usage = D3D11_USAGE_DEFAULT,
    cd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    cd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    device->CreateBuffer(&cd, nullptr, &counts);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_TYPELESS, ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = simqvfr::layer::kWarpCountsTotal, ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    ComPtr<ID3D11UnorderedAccessView> countsUav;
    device->CreateUnorderedAccessView(counts.Get(), &ud, &countsUav);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> sampler;
    device->CreateSamplerState(&sd, &sampler);

    // Frame N's focus layer: grey 0.5 with a white bar at columns 30-33, premultiplied by the fade (mode 8, linear).
    std::vector<uint32_t> pixels(size_t(OW) * OH);
    for (unsigned y = 0; y < OH; ++y)
        for (unsigned x = 0; x < OW; ++x) {
            const float a = fade(x, OW), c = (x >= 30 && x < 34 ? 1.0f : 0.5f) * a;
            const uint32_t cv = static_cast<uint32_t>(std::lround(c * 255)), av = static_cast<uint32_t>(std::lround(a * 255));
            pixels[size_t(y) * OW + x] = cv | cv << 8 | cv << 16 | av << 24;
        }
    ComPtr<ID3D11Texture2D> colour = texture(OW, OH, DXGI_FORMAT_R8G8B8A8_UNORM, pixels.data(), OW * 4);
    // Everything moving 8 px right (the vectors point to the frame before), 10 m away.
    std::vector<DirectX::PackedVector::HALF> v(size_t(OW) * OH * 2);
    for (size_t i = 0; i < v.size(); i += 2) {
        v[i] = DirectX::PackedVector::XMConvertFloatToHalf(-8.0f);
        v[i + 1] = DirectX::PackedVector::XMConvertFloatToHalf(0.0f);
    }
    ComPtr<ID3D11Texture2D> motion = texture(OW, OH, DXGI_FORMAT_R16G16_FLOAT, v.data(), OW * 4);
    std::vector<float> depths(size_t(OW) * OH, 0.005f);
    ComPtr<ID3D11Texture2D> depth = texture(OW, OH, DXGI_FORMAT_R32_FLOAT, depths.data(), OW * 4);
    ComPtr<ID3D11Texture2D> pushT = texture(OW, OH, DXGI_FORMAT_R16G16_FLOAT, nullptr, 0);
    ComPtr<ID3D11ShaderResourceView> colourSrv = srv_of(colour.Get()), motionSrv = srv_of(motion.Get()),
                                     depthSrv = srv_of(depth.Get()), pushSrv = srv_of(pushT.Get());
    ComPtr<ID3D11RenderTargetView> pushRtv = rtv_of(pushT.Get());

    const auto base = [&] {
        Constants c{};
        const float tanBox[4] = {-0.4f, 0.4f, 0.1f, -0.1f};
        std::memcpy(c.outTan, tanBox, sizeof(tanBox));
        std::memcpy(c.outerTan, tanBox, sizeof(tanBox));
        c.size[0] = OW, c.size[1] = OH, c.size[2] = OW, c.size[3] = OH;
        c.src[2] = OW, c.src[3] = OH;
        c.dst[2] = OW * 0.2f, c.dst[3] = simqvfr::layer::kWarpFraction;
        const simqvfr::layer::WarpThresholds t = simqvfr::layer::warp_thresholds(90);
        c.thr[0] = t.residualPx, c.thr[1] = t.motionPx, c.thr[2] = t.depthRatio, c.thr[3] = 1;
        c.misc[0] = 1, c.misc[1] = 1;
        c.misc2[0] = 0.05f, c.misc2[1] = simqvfr::layer::kWarpStill, c.misc2[2] = 1;
        c.dsz[0] = OW, c.dsz[1] = OH;
        return c;
    };
    // The push map, then the warp into a fresh OW x OH target; its middle row read back (RGBA, 0-1) and the counters.
    struct Row {
        float r[OW], a[OW];
        uint32_t counted = 0, filled = 0;
    };
    const auto run = [&](const Constants& c) {
        Row row{};
        context->UpdateSubresource(cb.Get(), 0, nullptr, &c, 0, 0);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        context->PSSetSamplers(0, 1, sampler.GetAddressOf());
        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(OW), static_cast<float>(OH), 0, 1};
        context->RSSetViewports(1, &vp);
        context->OMSetRenderTargets(1, pushRtv.GetAddressOf(), nullptr);
        ID3D11ShaderResourceView* pin[3] = {nullptr, motionSrv.Get(), depthSrv.Get()};
        context->PSSetShaderResources(0, 3, pin);
        context->PSSetShader(pushPs.Get(), nullptr, 0);
        context->Draw(3, 0);
        ID3D11ShaderResourceView* none[8] = {};
        context->PSSetShaderResources(0, 8, none);
        static const uint32_t zero[simqvfr::layer::kWarpCountsTotal] = {};
        context->UpdateSubresource(counts.Get(), 0, nullptr, zero, 0, 0);
        ComPtr<ID3D11Texture2D> target = texture(OW, OH, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0);
        ComPtr<ID3D11RenderTargetView> targetRtv = rtv_of(target.Get());
        ID3D11UnorderedAccessView* uavs[1] = {countsUav.Get()};
        context->OMSetRenderTargetsAndUnorderedAccessViews(1, targetRtv.GetAddressOf(), nullptr, 1, 1, uavs, nullptr);
        ID3D11ShaderResourceView* in[3] = {colourSrv.Get(), pushSrv.Get(), depthSrv.Get()};
        context->PSSetShaderResources(0, 3, in);
        context->PSSetShader(ps.Get(), nullptr, 0);
        context->Draw(3, 0);
        context->PSSetShaderResources(0, 8, none);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        D3D11_TEXTURE2D_DESC rd{};
        rd.Width = OW, rd.Height = OH, rd.MipLevels = rd.ArraySize = 1, rd.SampleDesc.Count = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, rd.Usage = D3D11_USAGE_STAGING, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> readBack;
        device->CreateTexture2D(&rd, nullptr, &readBack);
        context->CopyResource(readBack.Get(), target.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(readBack.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            const auto* p = reinterpret_cast<const uint32_t*>(static_cast<const char*>(m.pData) + size_t(OH / 2) * m.RowPitch);
            for (unsigned x = 0; x < OW; ++x) {
                row.r[x] = (p[x] & 0xff) / 255.0f;
                row.a[x] = (p[x] >> 24) / 255.0f;
            }
            context->Unmap(readBack.Get(), 0);
        }
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = simqvfr::layer::kWarpCountsTotal * 4, bd.Usage = D3D11_USAGE_STAGING,
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Buffer> back;
        device->CreateBuffer(&bd, nullptr, &back);
        context->CopyResource(back.Get(), counts.Get());
        if (SUCCEEDED(context->Map(back.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            const auto* u = static_cast<const uint32_t*>(m.pData);
            row.counted = u[simqvfr::layer::kWarpLayerOffset + simqvfr::layer::kWarpLayerCounted];
            row.filled = u[simqvfr::layer::kWarpLayerOffset + simqvfr::layer::kWarpLayerFilled];
            context->Unmap(back.Get(), 0);
        }
        return row;
    };
    // The bar's middle: the unpremultiplied white's centroid over the opaque middle.
    const auto bar_centre = [](const Row& row) {
        double w = 0, s = 0;
        for (unsigned x = 12; x < OW - 12; ++x) {
            const double white = row.a[x] > 0.5f ? std::fmax(0.0, row.r[x] / row.a[x] - 0.5) : 0.0;
            w += white;
            s += white * (x + 0.5);
        }
        return w > 0 ? s / w : -1.0;
    };

    Constants on = base();
    on.layer[0] = 1, on.layer[1] = 8;
    const Row layer = run(on);
    const double centre = bar_centre(layer);
    std::printf("     focus layer: the bar's middle at %.2f (frame N's 32.00, half a frame on 36.00); alpha at x 6: %.2f "
                "(frame N's %.2f), x 32: %.2f, x 60: %.2f (frame N's %.2f); counted %u, edge filled %u\n",
                centre, layer.a[6], fade(6, OW), layer.a[32], layer.a[60], fade(60, OW), layer.counted, layer.filled);
    check(std::fabs(centre - 36.0) < 0.75, "the focus layer's picture moves half a frame on, the right way");
    bool neverMore = true;
    for (unsigned x = 0; x < OW; ++x)
        neverMore &= layer.a[x] <= fade(x, OW) + 2.5f / 255;
    check(neverMore, "the focus layer is nowhere more opaque than frame N's at that place");
    check(std::fabs(layer.a[32] - 1.0f) < 2.5f / 255, "the middle stays opaque");
    check(std::fabs(layer.a[60] - fade(60, OW)) < 3.0f / 255,
          "the right edge keeps frame N's fade (its push came from more opaque texels)");
    check(layer.a[6] < fade(6, OW) - 0.2f, "the left edge is filled from the periphery (its push came from the box's edge)");
    check(layer.counted > 0 && layer.filled > 0 && layer.filled < layer.counted,
          "the focus layer's pixels counted, some of them edge filled");

    const Row composed = run(base());  // the cbuffer's layer off: a composed eye, as before focus_layer
    std::printf("     layer off: alpha at x 60: %.2f (the fade moved with the picture); counted %u\n", composed.a[60],
                composed.counted);
    check(composed.a[60] > fade(60, OW) + 0.2f, "without the layer's rule the fade moves with the picture (why it's needed)");
    check(composed.counted == 0, "a composed eye counts no focus layer pixels");
    return test_result();
}
