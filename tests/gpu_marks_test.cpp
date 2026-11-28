// Offline check of the GPU progress marks (engine/gpu_marks.h) on WARP: started on a D3D11.4 device, nothing issued
// until armed, marks issued in order on the immediate context and passed by the GPU, none from a deferred context,
// the armed frames counted down by frame_end.
#include <cstdio>

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "engine/gpu_marks.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

int SIM_QVFR_TEST_MAIN() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr,
                                 &context))) {
        std::printf("FAIL no WARP device\n");
        return 1;
    }
    namespace gm = simqvfr::gpu_marks;
    check(gm::start(device.Get(), "gpu marks test"), "started on a D3D11.4 device");
    gm::mark(context.Get(), "unarmed", 1);
    check(gm::issued_count() == 0, "nothing issued before armed");
    gm::arm(2);
    for (int i = 0; i < 3; ++i)
        gm::mark(context.Get(), "armed", static_cast<uint64_t>(i));
    ComPtr<ID3D11DeviceContext> deferred;
    device->CreateDeferredContext(0, &deferred);
    gm::mark(deferred.Get(), "deferred", 0);
    check(gm::issued_count() == 3, "three marks issued, none from a deferred context");
    context->Flush();
    for (int k = 0; k < 200 && gm::completed_count() < 3; ++k)
        Sleep(10);
    check(gm::completed_count() == 3, "the GPU passed all three");
    gm::frame_end(context.Get(), 1);
    gm::frame_end(context.Get(), 2);
    check(!gm::armed() && gm::issued_count() == 5, "two frame ends: marked, then disarmed");
    gm::mark(context.Get(), "after", 0);
    check(gm::issued_count() == 5, "nothing issued once disarmed");
    gm::stop();
    return test_result();
}
