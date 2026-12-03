// Offline check of rFactor 2's D3D11 compositor on a WARP device, including its HDR CAS shader.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "games/rf2/compositor.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using namespace simqvfr::games::rf2;

int SIM_QVFR_TEST_MAIN() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                         D3D11_SDK_VERSION, &device, nullptr, &context);
    check(SUCCEEDED(hr), "rf2 compositor: a WARP device");
    if (FAILED(hr))
        return test_result();

    constexpr UINT W = 256, H = 256;
    const D3D11_TEXTURE2D_DESC desc = {
        W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};

    ComPtr<ID3D11Texture2D> target;
    check(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &target)), "rf2 compositor: an FP16 HDR target");
    if (!target)
        return test_result();

    AtlasLayout layout;
    layout.width = W;
    layout.height = H;
    layout.outerW = 64;
    layout.outerH = 64;
    layout.focusW = 128;
    layout.focusH = 128;

    const float box[4] = {0.25f, 0.25f, 0.75f, 0.75f};
    const float color[4] = {0, 1, 0, 1};

    Compositor compositor;
    compositor.set_look(0.1, 0.0, false, color);
    compositor.set_sharpness(1.0);
    check(compositor.compose(context.Get(), target.Get(), 0, desc.Format, 0, box, layout),
          "rf2 compositor: the HDR CAS shader compiles and composes");

    return test_result();
}