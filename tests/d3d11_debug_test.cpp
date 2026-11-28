// Offline check of Direct3D's debug layer on a game's device (engine/d3d11_debug.h): device creation detoured, the next
// device made with the debug layer (where the Graphics Tools feature is installed), an invalid call's error in the log
// when drained. Without the debug layer installed: the device made as asked, nothing else checked.
#include <cstdio>

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "engine/d3d11_debug.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

int SIM_QVFR_TEST_MAIN() {
    namespace dd = simqvfr::d3d11_debug;
    check(dd::install("d3d11 debug test"), "device creation detoured");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device,
                                         nullptr, &context);
    check(SUCCEEDED(hr) && device, "the device made");
    if (!dd::device()) {
        std::printf("     the debug layer isn't installed here (Graphics Tools): made without it\n");
        return test_result();
    }
    check(dd::device() == device.Get(), "the debug layer on the device the game made");
    // An invalid call: CopyResource between textures of different sizes (the debug layer's error, the copy dropped)
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = 16;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> a, b;
    device->CreateTexture2D(&td, nullptr, &a);
    td.Width = 32;
    device->CreateTexture2D(&td, nullptr, &b);
    context->CopyResource(a.Get(), b.Get());
    check(dd::drain() >= 1, "the invalid copy's error drained into the log");
    return test_result();
}
