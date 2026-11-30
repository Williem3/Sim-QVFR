// Offline check of the copy guard (engine/d3d11_copy_guard.h): copy_inside over the cases that matter, and on WARP a copy
// out of bounds skipped (the destination untouched) while one inside goes through.
#include <cstdio>

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "engine/d3d11_copy_guard.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using simqvfr::CopyExtent;

int SIM_QVFR_TEST_MAIN() {
    const CopyExtent drawn{3080, 1248, 1}, atlas{6228, 5000, 1};
    // the 2026-11-28 crash: the right focus view's shown box (3114x2500 at x 3116) from its drawn-size image
    const D3D11_BOX shownRight{3116, 0, 0, 3116 + 3114, 2500, 1};
    check(!simqvfr::copy_inside(drawn, atlas, 3114, 2500, 0, &shownRight), "the 300% crash's copy: refused");
    const D3D11_BOX shownLeft{0, 0, 0, 3114, 2500, 1};
    check(!simqvfr::copy_inside(drawn, atlas, 0, 2500, 0, &shownLeft), "the left one too (taller than its source)");
    const CopyExtent shown{6232, 2512, 1};
    check(simqvfr::copy_inside(shown, atlas, 3114, 2500, 0, &shownRight), "the same copy from the shown-size image: inside");
    const D3D11_BOX empty{10, 0, 0, 10, 5, 1};
    check(!simqvfr::copy_inside(shown, atlas, 0, 0, 0, &empty), "an empty box: refused");
    check(simqvfr::copy_inside(drawn, CopyExtent{3080, 1248, 1}, 0, 0, 0, nullptr), "a whole copy to its own size: inside");
    check(!simqvfr::copy_inside(shown, drawn, 0, 0, 0, nullptr), "a whole copy into a smaller destination: refused");
    const D3D11_BOX edge{0, 0, 0, 6232, 2512, 1};
    check(!simqvfr::copy_inside(shown, atlas, 1, 0, 0, &edge), "one pixel past the destination: refused");

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr,
                                 &context))) {
        std::printf("FAIL no WARP device\n");
        return 1;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 8;
    td.Height = 8;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> little, big;
    device->CreateTexture2D(&td, nullptr, &little);
    td.Width = td.Height = 32;
    device->CreateTexture2D(&td, nullptr, &big);
    const D3D11_BOX past{0, 0, 0, 16, 16, 1};
    check(!simqvfr::copy_region(context, big.Get(), 0, 0, 0, 0, little.Get(), 0, &past, "test past"),
          "a box past its 8x8 source: not copied");
    const D3D11_BOX inside{0, 0, 0, 8, 8, 1};
    check(simqvfr::copy_region(context, big.Get(), 0, 4, 4, 0, little.Get(), 0, &inside, "test inside"), "inside: copied");
    return test_result();
}
