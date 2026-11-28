// Offline check of the GPU progress marks (engine/gpu_marks.h), on the GPU's own device (a hardware immediate context,
// as the game's) and on WARP: nothing issued until armed, marks issued in order on the immediate context (also through
// another interface pointer of it, as a hooked call may hand it) and passed by the GPU, none from a deferred context,
// the armed frames counted down by frame_end.
#include <cstdio>

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include "engine/gpu_marks.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

int SIM_QVFR_TEST_MAIN() {
    namespace gm = simqvfr::gpu_marks;
    int devices = 0;
    for (const D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        const char* name = type == D3D_DRIVER_TYPE_HARDWARE ? "hardware" : "WARP";
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
        if (FAILED(D3D11CreateDevice(nullptr, type, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context))) {
            std::printf("     %s: no device\n", name);
            continue;
        }
        ++devices;
        std::printf("     on the %s device\n", name);
        check(gm::start(device.Get(), "gpu marks test"), "started on a D3D11.4 device");
        const uint64_t base = gm::issued_count();
        gm::mark(context.Get(), "unarmed", 1);
        check(gm::issued_count() == base, "nothing issued before armed");
        gm::arm(2);
        for (int i = 0; i < 3; ++i)
            gm::mark(context.Get(), "armed", static_cast<uint64_t>(i));
        ComPtr<ID3D11DeviceContext> deferred;
        device->CreateDeferredContext(0, &deferred);
        gm::mark(deferred.Get(), "deferred", 0);
        check(gm::issued_count() == base + 3, "three marks issued, none from a deferred context");
        ComPtr<ID3D11DeviceContext1> c1;
        context.As(&c1);
        gm::mark(c1.Get(), "through ID3D11DeviceContext1", 0);
        check(gm::issued_count() == base + 4, "a mark through ID3D11DeviceContext1's pointer");
        context->Flush();
        for (int k = 0; k < 200 && gm::completed_count() < base + 4; ++k)
            Sleep(10);
        check(gm::completed_count() == base + 4, "the GPU passed all four");
        gm::frame_end(context.Get(), 1);
        gm::frame_end(context.Get(), 2);
        check(!gm::armed() && gm::issued_count() == base + 6, "two frame ends: marked, then disarmed");
        gm::mark(context.Get(), "after", 0);
        check(gm::issued_count() == base + 6, "nothing issued once disarmed");
        gm::stop();
    }
    check(devices > 0, "at least one device");
    return test_result();
}
