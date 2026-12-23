// Offline check of the D3D11 compositor (quad/d3d11_compositor.h) on a WARP device: one image holding four views
// in eye columns (outer views on top, focus views below), each eye's outer and focus view a colour of its own,
// composed into a double-wide output. Each eye must show its own outer view at its edges and its own focus view
// in the middle (the focus box, centred), and the game's pipeline state must be as it was. With the FOV crop
// (outputSize) each eye is drawn into the top left of its half only. The helmet: its built-in look lit by the
// frame's light, the light read back, the loaded pieces, and its own layer (only its bands). Native quad views'
// focus views over the runtime's focus view: the box inside, texel for texel, the outer view around it.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "png_test_util.h"
#include "quad/d3d11_compositor.h"
#include "quad/fov_crop.h"
#include "quad/native_quad.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using namespace simqvfr;

namespace {

constexpr UINT kW = 256, kH = 192;          // the views' image: two eye columns of 128, outer 128 high, focus 64
constexpr UINT kOutW = 2 * 96, kOutH = 96;  // the output: two eyes of 96 x 96
// RGBA8: outer left red, outer right blue, focus left green, focus right white.
constexpr uint32_t kOuter[2] = {0xff0000ff, 0xffff0000}, kFocus[2] = {0xff00ff00, 0xffffffff};

// A copy of `texture` (RGBA8) as rows of pixels.
struct Image {
    std::vector<uint32_t> px;
    UINT width = 0;
    uint32_t at(UINT x, UINT y) const { return px[y * width + x]; }
    uint8_t channel(UINT x, UINT y, int c) const { return static_cast<uint8_t>(at(x, y) >> (8 * c)); }
};
Image read_image(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture, UINT slice = 0) {
    D3D11_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    Image image;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging)))
        return image;
    context->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(context->Map(staging.Get(), slice, D3D11_MAP_READ, 0, &mapped)))
        return image;
    image.width = desc.Width;
    image.px.resize(static_cast<size_t>(desc.Width) * desc.Height);
    for (UINT y = 0; y < desc.Height; ++y)
        std::memcpy(&image.px[static_cast<size_t>(y) * desc.Width],
                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, desc.Width * 4);
    context->Unmap(staging.Get(), slice);
    return image;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        std::puts("no WARP D3D11 device");
        return 2;
    }
    std::vector<uint32_t> pixels(kW * kH);
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x)
            pixels[y * kW + x] = y < 128 ? kOuter[x / 128] : kFocus[x / 128];
    D3D11_TEXTURE2D_DESC desc{kW, kH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                              D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET};
    D3D11_SUBRESOURCE_DATA init{pixels.data(), kW * 4};
    ComPtr<ID3D11Texture2D> views, output, readback;
    device->CreateTexture2D(&desc, &init, &views);
    desc.Width = kOutW;
    desc.Height = kOutH;
    device->CreateTexture2D(&desc, nullptr, &output);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    device->CreateTexture2D(&desc, nullptr, &readback);

    D3D11Compositor compositor;
    check(compositor.initialize(device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM), "the compositor starts on WARP");

    // The game's state: a viewport of its own, which the composition must leave as it was.
    const D3D11_VIEWPORT gameViewport{3, 4, 50, 60, 0, 1};
    context->RSSetViewports(1, &gameViewport);

    EyeComposition eyes[2] = {};
    for (int e = 0; e < 2; ++e) {
        const float outer[4] = {-1, 1, 1, -1}, focus[4] = {-0.4f, 0.4f, 0.4f, -0.4f};  // a 40% box, centred
        std::memcpy(eyes[e].outerTan, outer, sizeof(outer));
        std::memcpy(eyes[e].focusTan, focus, sizeof(focus));
        eyes[e].rotation[0] = eyes[e].rotation[4] = eyes[e].rotation[8] = 1;
        const float outerSrc[4] = {e * 0.5f, 0, 0.5f, 128.0f / kH}, focusSrc[4] = {e * 0.5f, 128.0f / kH, 0.5f, 64.0f / kH};
        std::memcpy(eyes[e].outerSource, outerSrc, sizeof(outerSrc));
        std::memcpy(eyes[e].focusSource, focusSrc, sizeof(focusSrc));
        eyes[e].feather = 0.1f;
    }
    check(compositor.compose(views.Get(), output.Get(), eyes), "compose");

    UINT count = 1;
    D3D11_VIEWPORT after{};
    context->RSGetViewports(&count, &after);
    check(count == 1 && std::memcmp(&after, &gameViewport, sizeof(after)) == 0, "the game's viewport is as it was");

    context->CopyResource(readback.Get(), output.Get());
    D3D11_MAPPED_SUBRESOURCE mapped;
    context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    const auto at = [&](UINT x, UINT y) { return static_cast<const uint32_t*>(mapped.pData)[y * mapped.RowPitch / 4 + x]; };
    for (int e = 0; e < 2; ++e) {
        const UINT x0 = e * kOutW / 2, mid = x0 + kOutW / 4;
        char what[96];
        std::snprintf(what, sizeof(what), "eye %d: its focus view in the middle (0x%08x)", e, at(mid, kOutH / 2));
        check(at(mid, kOutH / 2) == kFocus[e], what);
        std::snprintf(what, sizeof(what), "eye %d: its outer view at the edges (0x%08x, 0x%08x)", e, at(x0 + 2, 2),
                      at(x0 + kOutW / 2 - 3, kOutH - 3));
        check(at(x0 + 2, 2) == kOuter[e] && at(x0 + kOutW / 2 - 3, kOutH - 3) == kOuter[e], what);
        // The box spans tangents +-0.4 of +-1: 40% of the eye, centred; outside it plus the feather, the outer view.
        std::snprintf(what, sizeof(what), "eye %d: the outer view just outside the box (0x%08x)", e,
                      at(x0 + kOutW / 2 * 27 / 100, kOutH / 2));
        check(at(x0 + kOutW / 2 * 27 / 100, kOutH / 2) == kOuter[e], what);
    }
    context->Unmap(readback.Get(), 0);

    // Both output layouts must keep the focus box at the same angular size and clear every pixel
    // outside the crop, including pixels drawn by the previous frame.
    for (int scenario = 0; scenario < 3; ++scenario) {
        const bool live = scenario == 1, topAndOuter = scenario == 2;
        EyeComposition padded[2] = {eyes[0], eyes[1]};
        D3D11_RECT clips[2];
        const FovCrop launch = topAndOuter ? fov_crop(20, 0, 20, 0) : live ? FovCrop{} : fov_crop(20, 20, 0, 0);
        const FovCrop shown = live ? fov_crop(30, 20, 20, 0) : launch;
        for (int e = 0; e < 2; ++e) {
            auto& eye = padded[e];
            std::memcpy(eye.viewTan, eyes[e].outerTan, sizeof(eye.viewTan));
            shown_tangents(eye.viewTan, {}, launch, e, eye.outerTan);
            const ShownRect r = stereo_crop_rect(eye.viewTan, eye.outerTan, kOutW / 2, kOutH, e, launch,
                                                  live ? &shown : nullptr);
            clips[e] = {r.x, r.y, r.x + r.w, r.y + r.h};
        }
        for (bool slices : {false, true}) {
            ComPtr<ID3D11Texture2D> target = output;
            if (slices) {
                D3D11_TEXTURE2D_DESC arrayDesc;
                output->GetDesc(&arrayDesc);
                arrayDesc.Width /= 2;
                arrayDesc.ArraySize = 2;
                if (FAILED(device->CreateTexture2D(&arrayDesc, nullptr, target.ReleaseAndGetAddressOf())))
                    return 2;
            }
            check(compositor.compose(views.Get(), target.Get(), padded, clips), "compose into a fixed stereo FOV");
            for (int e = 0; e < 2; ++e) {
                const Image image = read_image(device.Get(), context.Get(), target.Get(), slices ? e : 0);
                if (image.px.empty())
                    return 2;
                const UINT left = slices ? 0 : e * kOutW / 2, centre = left + kOutW / 4;
                // Round inward on the 96-pixel grid. A 20% inset removes 20 pixels and 30% removes 29.
                const UINT top = live ? 29 : 20, bottom = topAndOuter ? kOutH : 76;
                bool bars = true;
                for (UINT y = 0; y < kOutH; ++y)
                    for (UINT x = 0; x < kOutW / 2; ++x) {
                        const bool outside = y < top || y >= bottom || ((live || topAndOuter) && (e ? x >= 76 : x < 20));
                        bars &= (image.at(left + x, y) == 0xff000000) == outside;
                    }
                check(bars && image.at(centre, 48) == kFocus[e] && image.at(centre, 70) == kOuter[e] &&
                          image.at(centre, bottom - 1) == kOuter[e] && image.at(left + 24, top) == kOuter[e],
                      topAndOuter ? "top and outer crop leaves the inner and bottom edges visible"
                      : live      ? "a tighter live mask preserves the focus position"
                                  : "vertical crop preserves proportions between the black bars");
            }
        }
    }

    // focus_layer: each eye's focus view (128 x 64 in the views' image) drawn texel for texel into its rect of the
    // focus layer, premultiplied, alpha its feather: opaque in the middle, clear at the edge, half way through the
    // feather band (10% of the box) about half.
    {
        D3D11_TEXTURE2D_DESC focusDesc{256, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET};
        ComPtr<ID3D11Texture2D> focusLayer;
        device->CreateTexture2D(&focusDesc, nullptr, &focusLayer);
        const int rects[2][4] = {{0, 0, 128, 64}, {128, 0, 128, 64}};
        check(compositor.draw_focus_layer(views.Get(), focusLayer.Get(), eyes, rects), "the focus layer");
        UINT n = 1;
        D3D11_VIEWPORT kept{};
        context->RSGetViewports(&n, &kept);
        check(n == 1 && std::memcmp(&kept, &gameViewport, sizeof(kept)) == 0, "focus layer: the game's viewport as it was");
        const Image fq = read_image(device.Get(), context.Get(), focusLayer.Get());
        for (int e = 0; e < 2; ++e) {
            const UINT x0 = e * 128;
            char what[128];
            std::snprintf(what, sizeof(what), "focus layer, eye %d: its focus view, opaque, in the middle (0x%08x)", e,
                          fq.at(x0 + 64, 32));
            check(fq.at(x0 + 64, 32) == kFocus[e], what);
            std::snprintf(what, sizeof(what), "focus layer, eye %d: clear at the edge (alpha %u)", e, fq.channel(x0, 32, 3));
            // (the first texel centre is half a texel in: 1/256 of the width, 1/128 of the height, alpha ~1 and ~5)
            check(fq.channel(x0, 32, 3) <= 2 && fq.channel(x0 + 64, 0, 3) <= 6, what);
            const uint8_t a = fq.channel(x0 + 6, 32, 3);
            bool premultiplied = true;
            for (int c = 0; c < 3; ++c)
                premultiplied &= fq.channel(x0 + 6, 32, c) <= a + 1;
            std::snprintf(what, sizeof(what), "focus layer, eye %d: half way through the feather about half (alpha %u), "
                          "premultiplied", e, a);
            check(a >= 100 && a <= 160 && premultiplied, what);
        }
        // Native quad views (viewTan.x 1): opaque throughout, the outer view blended into the edge by the feather (the
        // box's edge shows the outer view's colour), the outline (3% thick) 10% in from the edge.
        EyeComposition native[2] = {eyes[0], eyes[1]};
        for (EyeComposition& n : native) {
            n.viewTan[0] = 1;
            n.viewTan[1] = 0.10f;
            n.border = 0.03f;
            const float magenta[4] = {1, 0, 1, 1};
            std::memcpy(n.borderColor, magenta, sizeof(magenta));
        }
        check(compositor.draw_focus_layer(views.Get(), focusLayer.Get(), native, rects), "the native focus views");
        const Image nq = read_image(device.Get(), context.Get(), focusLayer.Get());
        for (int e = 0; e < 2; ++e) {
            const UINT x0 = e * 128;
            char what[160];
            std::snprintf(what, sizeof(what), "native, eye %d: the focus view in the middle (0x%08x), the outer view at the "
                          "edge (0x%08x)", e, nq.at(x0 + 64, 32), nq.at(x0, 32));
            // (the edge texel's centre is half a texel in: a trace of the focus view, a step or two of 255)
            bool edgeOuter = true;
            for (int c = 0; c < 4; ++c)
                edgeOuter &= std::abs(static_cast<int>(nq.channel(x0, 32, c)) - static_cast<int>((kOuter[e] >> (8 * c)) & 0xff)) <= 2;
            check(nq.at(x0 + 64, 32) == kFocus[e] && edgeOuter, what);
            bool opaque = true;
            for (UINT x = x0; x < x0 + 128; x += 3)
                for (UINT y = 0; y < 64; y += 3)
                    opaque &= nq.channel(x, y, 3) == 255;
            std::snprintf(what, sizeof(what), "native, eye %d: opaque everywhere", e);
            check(opaque, what);
            std::snprintf(what, sizeof(what), "native, eye %d: the outline 10%% in (0x%08x), not at the edge", e,
                          nq.at(x0 + 14, 32));
            check(nq.at(x0 + 14, 32) == 0xffff00ff && nq.at(x0 + 2, 32) != 0xffff00ff, what);
        }

        // Native quad views over the runtime's focus view (regionTan, eye frame), wider than the box (+-0.4, 128 x 64
        // texels: 160 and 80 per tangent): -0.6..0.2 across, 0.5..-0.3 up/down. On the box's grid the image is 128 x 64,
        // the box from texel 32, 8: the focus view there texel for texel, the outer view left of and above it, the
        // outline 10% in from the box's edge (not the image's), opaque throughout.
        const float region[4] = {-0.6f, 0.2f, 0.5f, -0.3f};
        RegionImage image;
        check(focus_region_image(eyes[0].focusTan, 128, 64, region, image) && image.width == 128 && image.height == 64 &&
                  image.boxX == 32 && image.boxY == 8,
              "region: the image on the box's grid, the box at 32, 8");
        EyeComposition over[2] = {native[0], native[1]};
        for (EyeComposition& o : over)
            std::memcpy(o.regionTan, image.tan, sizeof(o.regionTan));
        check(compositor.draw_focus_layer(views.Get(), focusLayer.Get(), over, rects), "the focus views over the region");
        const Image rq = read_image(device.Get(), context.Get(), focusLayer.Get());
        for (int e = 0; e < 2; ++e) {
            const UINT x0 = e * 128;
            char what[200];
            std::snprintf(what, sizeof(what), "region, eye %d: the focus view in the box (0x%08x), the outer view left "
                          "of it (0x%08x) and above it (0x%08x)", e, rq.at(x0 + 32 + 64, 8 + 32), rq.at(x0 + 16, 40),
                          rq.at(x0 + 100, 4));
            check(rq.at(x0 + 32 + 64, 8 + 32) == kFocus[e] && rq.at(x0 + 16, 40) == kOuter[e] &&
                      rq.at(x0 + 100, 4) == kOuter[e],
                  what);
            std::snprintf(what, sizeof(what), "region, eye %d: the outline 10%% in from the box's edge (0x%08x), not "
                          "the image's (0x%08x)", e, rq.at(x0 + 32 + 14, 40), rq.at(x0 + 14, 40));
            check(rq.at(x0 + 32 + 14, 40) == 0xffff00ff && rq.at(x0 + 14, 40) != 0xffff00ff, what);
            bool opaque = true;
            for (UINT x = x0; x < x0 + 128; x += 3)
                for (UINT y = 0; y < 64; y += 3)
                    opaque &= rq.channel(x, y, 3) == 255;
            std::snprintf(what, sizeof(what), "region, eye %d: opaque everywhere", e);
            check(opaque, what);
        }
        // Texel for texel: each focus view a pattern (its texel's column and row in red and green); inside the box, past
        // the feather and the outline, the image over the region holds exactly the focus view's texels, shifted by the
        // box's place in it (no resampling).
        {
            std::vector<uint32_t> patterned(pixels);
            for (UINT y = 128; y < kH; ++y)
                for (UINT x = 0; x < kW; ++x)
                    patterned[y * kW + x] = 0xff000000u | ((x % 128) * 2) | (((y - 128) * 4) << 8) | ((x / 128) << 16);
            D3D11_TEXTURE2D_DESC patternDesc{kW, kH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                             D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET};
            D3D11_SUBRESOURCE_DATA patternInit{patterned.data(), kW * 4};
            ComPtr<ID3D11Texture2D> pattern;
            device->CreateTexture2D(&patternDesc, &patternInit, &pattern);
            check(compositor.draw_focus_layer(pattern.Get(), focusLayer.Get(), over, rects), "the patterned focus views");
            const Image tq = read_image(device.Get(), context.Get(), focusLayer.Get());
            for (int e = 0; e < 2; ++e) {
                int wrong = 0, checked = 0;
                for (UINT j = 10; j < 54; ++j)
                    for (UINT i = 20; i < 96; ++i, ++checked) {  // the region ends 96 texels into the box
                        const uint32_t got = tq.at(e * 128 + 32 + i, 8 + j), want = patterned[(128 + j) * kW + e * 128 + i];
                        if (got != want && wrong++ < 6)
                            std::printf("     eye %d texel %u,%u: 0x%08x, the focus view's 0x%08x\n", e, i, j, got, want);
                    }
                char what[128];
                std::snprintf(what, sizeof(what), "region, eye %d: the box texel for texel (%d of %d texels differ)", e,
                              wrong, checked);
                check(wrong == 0, what);
            }
        }
        // A region reaching past the eye's rendered FOV (tangent -1): black there, the outer view inside it.
        const float past[4] = {-1.4f, -0.6f, 0.3f, -0.3f};
        check(focus_region_image(eyes[0].focusTan, 128, 64, past, image) && image.width == 128 && image.height == 48,
              "region past the eye: the image on the box's grid");
        for (EyeComposition& o : over)
            std::memcpy(o.regionTan, image.tan, sizeof(o.regionTan));
        const int pastRects[2][4] = {{0, 0, 128, 48}, {128, 0, 128, 48}};
        check(compositor.draw_focus_layer(views.Get(), focusLayer.Get(), over, pastRects), "the focus views past the eye");
        const Image pq = read_image(device.Get(), context.Get(), focusLayer.Get());
        for (int e = 0; e < 2; ++e) {
            const UINT x0 = e * 128;
            char what[160];
            std::snprintf(what, sizeof(what), "region past the eye, eye %d: black past it (0x%08x), the outer view "
                          "inside (0x%08x)", e, pq.at(x0 + 16, 20), pq.at(x0 + 100, 20));
            check(pq.at(x0 + 16, 20) == 0xff000000 && pq.at(x0 + 100, 20) == kOuter[e], what);
        }
    }

    // The FOV crop: each eye drawn into the top left of its half (outputSize, 75% x 50%); the rest of the half is
    // left as it was (cleared here to black), the drawn part as before.
    const float black[4] = {0, 0, 0, 0};
    ComPtr<ID3D11RenderTargetView> rtv;
    device->CreateRenderTargetView(output.Get(), nullptr, &rtv);
    context->ClearRenderTargetView(rtv.Get(), black);
    for (int e = 0; e < 2; ++e) {
        eyes[e].outputSize[0] = 0.75f;
        eyes[e].outputSize[1] = 0.5f;
    }
    check(compositor.compose(views.Get(), output.Get(), eyes), "compose, cropped");
    context->CopyResource(readback.Get(), output.Get());
    context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    for (int e = 0; e < 2; ++e) {
        const UINT x0 = e * kOutW / 2, w = kOutW / 2 * 3 / 4, h = kOutH / 2;
        char what[128];
        std::snprintf(what, sizeof(what), "eye %d cropped: drawn in its top left (0x%08x, 0x%08x)", e, at(x0 + 2, 2),
                      at(x0 + w - 2, h - 2));
        check(at(x0 + 2, 2) == kOuter[e] && at(x0 + w - 2, h - 2) == kOuter[e], what);
        std::snprintf(what, sizeof(what), "eye %d cropped: its focus view in the drawn part's middle (0x%08x)", e,
                      at(x0 + w / 2, h / 2));
        check(at(x0 + w / 2, h / 2) == kFocus[e], what);
        std::snprintf(what, sizeof(what), "eye %d cropped: nothing right of or below it (0x%08x, 0x%08x)", e,
                      at(x0 + w + 1, 2), at(x0 + 2, h + 1));
        check(at(x0 + w + 1, 2) == 0 && at(x0 + 2, h + 1) == 0, what);
    }
    context->Unmap(readback.Get(), 0);

    // The helmet's built-in look: eye 0's output covers tangents -2..2, the game rendered -1..1 (the opening).
    // Inside the opening past the rim the view is untouched; the lip just inside its edge and the shell outside it
    // take the frame's light (eye 0's outer view is red), the lip brighter; eye 1 stays as it was.
    for (int e = 0; e < 2; ++e)
        eyes[e].outputSize[0] = eyes[e].outputSize[1] = 0;
    const float wide[4] = {-2, 2, 2, -2}, opening[4] = {-1, 1, 1, -1};
    std::memcpy(eyes[0].viewTan, wide, sizeof(wide));
    std::memcpy(eyes[0].helmetOpening, opening, sizeof(opening));
    eyes[0].helmetRim = 0.1f;
    eyes[0].helmetLight = 1;
    eyes[0].helmet = 1;
    float light[2][4][3] = {};
    check(!compositor.read_light(light), "helmet light: nothing to read before it is asked for");
    compositor.request_light();
    check(compositor.compose(views.Get(), output.Get(), eyes), "compose with the helmet");
    {
        const Image hq = read_image(device.Get(), context.Get(), output.Get());
        const UINT half = kOutW / 2;
        check(hq.at(half / 2, kOutH / 2) == kFocus[0], "helmet: eye 0's focus view in the middle, untouched");
        check(hq.at(static_cast<UINT>(0.30f * half), kOutH / 2) == kOuter[0], "helmet: inside the opening, the scene");
        const UINT lipX = static_cast<UINT>(0.252f * half), shellX = static_cast<UINT>(0.05f * half);
        const uint8_t lipR = hq.channel(lipX, kOutH / 2, 0), shellR = hq.channel(shellX, kOutH / 2, 0);
        const bool lit = lipR > 40 && lipR < 200 && hq.channel(lipX, kOutH / 2, 1) < 12 && hq.channel(lipX, kOutH / 2, 2) < 12 &&
                         shellR > 5 && shellR < lipR && hq.channel(shellX, kOutH / 2, 1) < 8;
        char what[96];
        std::snprintf(what, sizeof(what), "helmet: lip red %u brighter than the shell's %u, both in red light", lipR, shellR);
        check(lit, what);
        check(hq.at(half + half / 2, kOutH / 2) == kFocus[1], "helmet: eye 1 as it was");
    }
    // The light for the log: eye 0's sides red, eye 1's blue (its outer view), read once the GPU has copied it.
    bool readLight = false;
    for (int i = 0; i < 200 && !readLight; ++i) {
        context->Flush();
        readLight = compositor.read_light(light);
        if (!readLight)
            Sleep(1);
    }
    bool sides = readLight;
    for (int side = 0; side < 4; ++side)
        sides = sides && std::fabs(light[0][side][0] - 1) < 0.01f && light[0][side][2] < 0.01f &&
                std::fabs(light[1][side][2] - 1) < 0.01f && light[1][side][0] < 0.01f;
    check(sides && !compositor.read_light(light), "helmet light read back once: eye 0 red, eye 1 blue at every side");
    // The light diagnostic: the shell shows the frame's light itself.
    eyes[0].helmet = 3;
    check(compositor.compose(views.Get(), output.Get(), eyes), "compose with the helmet's light diagnostic");
    check(read_image(device.Get(), context.Get(), output.Get()).at(static_cast<UINT>(0.05f * kOutW / 2), kOutH / 2) ==
              kOuter[0],
          "helmet light diagnostic: the shell is the frame's light (red)");

    // The pieces (light 0: as drawn) over the whole output (tangents -2..2, no turn), 8 rows each: the top
    // piece's first quarter white, the rest clear; the scene through the clear part.
    const std::wstring top = temp_path(L"simqvfr-d3d11-helmet-top.png");
    const uint32_t clear = 0xFFFFFF00;
    const bool loaded = write_png(top, {0xFFFFFFFF, 0xFFFFFFFF, clear, clear, clear, clear, clear, clear}) &&
                        compositor.load_helmet_piece(HelmetPiece::Top, top);
    check(loaded && compositor.has_helmet_pieces() && std::fabs(compositor.helmet_edge(HelmetPiece::Top) - 0.25) < 1e-9 &&
              compositor.helmet_aspect() == 8,
          "helmet pieces: loaded, the top piece's opaque edge found down the middle");
    const float identity[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    std::memcpy(eyes[0].helmetRotation, identity, sizeof(identity));
    eyes[0].helmetTanHalf[0] = eyes[0].helmetTanHalf[1] = 2;
    eyes[0].helmetLight = 0;
    eyes[0].helmet = 2;
    check(compositor.compose(views.Get(), output.Get(), eyes), "compose with the helmet's pieces");
    {
        const Image pq = read_image(device.Get(), context.Get(), output.Get());
        const UINT x = static_cast<UINT>(0.30f * kOutW / 2);
        check(pq.at(x, static_cast<UINT>(0.05f * kOutH)) == 0xffffffff, "helmet pieces: the top piece at the top");
        check(pq.at(x, static_cast<UINT>(0.60f * kOutH)) == kOuter[0], "helmet pieces: the scene through the clear part");
    }

    // The helmet's own layer (light 0: as drawn), the quad over exactly the images: the top piece white and
    // opaque, the clear middle transparent; then only a band drawn, the rest of the image left as it was.
    D3D11_TEXTURE2D_DESC layerDesc{64, 64, 1, 1, kHelmetLayerFormat, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET};
    ComPtr<ID3D11Texture2D> layer;
    device->CreateTexture2D(&layerDesc, nullptr, &layer);
    HelmetLayerDraw draw{};
    draw.coverTan[0] = draw.coverTan[1] = draw.imageTan[0] = draw.imageTan[1] = 1;
    std::memcpy(draw.outerSource[0], eyes[0].outerSource, sizeof(draw.outerSource[0]));
    std::memcpy(draw.outerSource[1], eyes[1].outerSource, sizeof(draw.outerSource[1]));
    check(compositor.draw_helmet_layer(views.Get(), layer.Get(), draw), "the helmet layer");
    {
        const Image lq = read_image(device.Get(), context.Get(), layer.Get());
        check(lq.at(32, 6) == 0xffffffff && lq.at(32, 42) == 0, "helmet layer: the top piece opaque white, the middle clear");
    }
    ComPtr<ID3D11RenderTargetView> layerRtv;
    device->CreateRenderTargetView(layer.Get(), nullptr, &layerRtv);
    const float magenta[4] = {1, 0, 1, 1};
    context->ClearRenderTargetView(layerRtv.Get(), magenta);
    draw.bands = {{0, 0.25f}};
    check(compositor.draw_helmet_layer(views.Get(), layer.Get(), draw), "the banded helmet layer");
    {
        const Image bq = read_image(device.Get(), context.Get(), layer.Get());
        check(bq.at(32, 4) == 0xffffffff && bq.at(32, 48) == 0xffff00ff,
              "helmet layer: only its band drawn (below it the image is untouched)");
    }
    check(compositor.load_helmet_piece(HelmetPiece::Top, L"") && !compositor.has_helmet_pieces() &&
              !compositor.draw_helmet_layer(views.Get(), layer.Get(), draw),
          "helmet pieces dropped: no layer drawn");
    DeleteFileW(top.c_str());
    compositor.shutdown();

    // wmr fixed output (draw_scaled): each eye's region enlarged into its half of the output, no colour from outside
    // the region or from the other eye at the edges (both regions sit side by side in the compositor's own texture).
    {
        constexpr UINT kEyeW = 64, kEyeH = 48, kScaledW = 96, kScaledH = 96;
        // Eye 0: red inside (8, 6) 32x24, blue around it; eye 1: green inside (16, 12) 40x30, yellow around it.
        constexpr uint32_t kInside[2] = {0xff0000ff, 0xff00ff00}, kAround[2] = {0xffff0000, 0xff00ffff};
        const int from[2][4] = {{8, 6, 32, 24}, {16, 12, 40, 30}};
        ComPtr<ID3D11Texture2D> eyeImage[2];
        for (int e = 0; e < 2; ++e) {
            std::vector<uint32_t> eyePixels(kEyeW * kEyeH);
            for (UINT y = 0; y < kEyeH; ++y)
                for (UINT x = 0; x < kEyeW; ++x) {
                    const int ix = static_cast<int>(x), iy = static_cast<int>(y);
                    const bool inside = ix >= from[e][0] && ix < from[e][0] + from[e][2] && iy >= from[e][1] &&
                                        iy < from[e][1] + from[e][3];
                    eyePixels[y * kEyeW + x] = inside ? kInside[e] : kAround[e];
                }
            // As LMU's swapchain images: a render target, no shader-resource binding.
            D3D11_TEXTURE2D_DESC eyeDesc{kEyeW, kEyeH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                         D3D11_BIND_RENDER_TARGET};
            D3D11_SUBRESOURCE_DATA eyeInit{eyePixels.data(), kEyeW * 4};
            device->CreateTexture2D(&eyeDesc, &eyeInit, &eyeImage[e]);
        }
        ID3D11Texture2D* const sources[2] = {eyeImage[0].Get(), eyeImage[1].Get()};
        D3D11_TEXTURE2D_DESC scaledDesc{2 * kScaledW, kScaledH, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS, {1, 0},
                                        D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET};
        ComPtr<ID3D11Texture2D> scaled;
        device->CreateTexture2D(&scaledDesc, nullptr, &scaled);
        const int dst[2][4] = {{0, 0, kScaledW, kScaledH}, {kScaledW, 0, kScaledW, kScaledH}};

        D3D11Compositor scaler;
        bool remade = true;
        check(scaler.ready_for(device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, &remade) && !remade &&
                  scaler.view_format() == DXGI_FORMAT_R8G8B8A8_UNORM,
              "ready_for: made for its first format (not a remake)");
        check(scaler.ready_for(device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, &remade) && !remade,
              "ready_for: the same format again leaves it as it is");
        check(scaler.draw_scaled(sources, from, scaled.Get(), dst), "draw_scaled");
        {
            const Image sq = read_image(device.Get(), context.Get(), scaled.Get());
            bool each = true;
            for (int e = 0; e < 2; ++e)
                for (UINT y = 0; y < kScaledH; ++y)
                    for (UINT x = 0; x < kScaledW; ++x)
                        each &= sq.at(e * kScaledW + x, y) == kInside[e];
            check(each, "draw_scaled: each eye's half is its region alone, edges and corners included");
        }
        const int outside[2][4] = {{40, 30, 32, 24}, {16, 12, 40, 30}};  // eye 0's region past its image
        check(!scaler.draw_scaled(sources, outside, scaled.Get(), dst),
              "draw_scaled: a region past the image is refused");

        // The view format: a grey of 0x80 read from a UNORM image and written to the typeless output, through UNORM
        // (0x80) and, once remade for an sRGB eye chain, through sRGB (0x80 is 0.502 linear, encoded 0xbc).
        std::vector<uint32_t> grey(kEyeW * kEyeH, 0xff808080);
        D3D11_TEXTURE2D_DESC greyDesc{kEyeW, kEyeH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                      D3D11_BIND_RENDER_TARGET};
        D3D11_SUBRESOURCE_DATA greyInit{grey.data(), kEyeW * 4};
        ComPtr<ID3D11Texture2D> greyImage;
        device->CreateTexture2D(&greyDesc, &greyInit, &greyImage);
        ID3D11Texture2D* const greys[2] = {greyImage.Get(), greyImage.Get()};
        const int whole[2][4] = {{0, 0, kEyeW, kEyeH}, {0, 0, kEyeW, kEyeH}};
        const auto red_at_centre = [&] {
            const Image gq = read_image(device.Get(), context.Get(), scaled.Get());
            return static_cast<int>(gq.channel(kScaledW / 2, kScaledH / 2, 0));
        };
        check(scaler.draw_scaled(greys, whole, scaled.Get(), dst) && std::abs(red_at_centre() - 0x80) <= 2,
              "view format UNORM: the grey written as it is");
        check(scaler.ready_for(device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, &remade) && remade &&
                  scaler.view_format() == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
              "ready_for: another format remakes it (remade reported)");
        check(scaler.draw_scaled(greys, whole, scaled.Get(), dst) && std::abs(red_at_centre() - 0xbc) <= 2,
              "remade for sRGB: the grey written through sRGB");
        scaler.shutdown();
    }

    return test_result();
}
