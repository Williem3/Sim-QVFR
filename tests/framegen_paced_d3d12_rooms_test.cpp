// Offline check that the D3D12 paced frame generator's stand-ins are never taken for the game's targets by the
// multi-view service (engine/d3d12_multiview.h): with the service's real hooks on the device (mv12::early, an eye atlas
// of the stand-ins' size), a swapchain made through the engine gets stand-ins that are not rooms (no second slice for
// the focus views), while a texture the game makes of the same size is one. In AC Evo the eye atlas's stand-ins were
// taken for rooms: its final pass then wrote a room, not a submitted image, and the focus views were never drawn again.
//
// | Check                                                        | Its control (planted defect)                    |
// |--------------------------------------------------------------|-------------------------------------------------|
// | the stand-ins are no rooms, one slice each                   | standInsUnowned: made outside our own scope     |
// | (the hooks are on: the game's texture of that size is a room)| (a check of the check itself)                   |
//
// mv12's hooks are on for the whole process from mv12::early: a test of its own.
#include "framegen_paced_d3d12_fake.h"

#include <dxgi1_4.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include "engine/d3d12_multiview.h"
#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "layer/layer.h"
#include "layer/state.h"
#include "log.h"
#include "test_util.h"

namespace {

using namespace simqvfr::layer;
namespace fg = simqvfr::layer::framegen_paced_d3d12;
namespace mv = simqvfr::mv12;

constexpr UINT kEye = 512, kH = 256;  // one eye of the atlas; the swapchain holds both side by side

void gate(const char* rung, bool ok, const std::string& values) {
    std::printf("framegen_paced_d3d12_rooms gate %s: %s -> %s\n", rung, values.c_str(), ok ? "PASS" : "CHECK");
    check(ok, rung);
}
void control(const char* rung, bool failed, const std::string& values) {
    std::printf("framegen_paced_d3d12_rooms gate %s control: %s -> %s\n", rung, values.c_str(),
                failed ? "FAIL as it must" : "PASSED (CHECK: the check can't fail)");
    check(failed, (std::string(rung) + " control").c_str());
}
std::string n(int64_t v) {
    return std::to_string(v);
}

ComPtr<ID3D12Device> device;
ComPtr<ID3D12CommandQueue> gameQueue;
Dispatch runtime;

XrResult XRAPI_CALL fake_begin_session(XrSession, const XrSessionBeginInfo*) {
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_end_session(XrSession) {
    fakeXr->frames.end_session();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_destroy_session(XrSession) {
    fakeXr->destroy_session();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_proc(XrInstance, const char* name, PFN_xrVoidFunction* f) {
    *f = std::strcmp(name, "xrWaitSwapchainImage") ? nullptr : reinterpret_cast<PFN_xrVoidFunction>(&fake_wait_image);
    return *f ? XR_SUCCESS : XR_ERROR_FUNCTION_UNSUPPORTED;
}
Dispatch fake_dispatch() {
    Dispatch d;
    d.GetInstanceProcAddr = fake_proc;
    d.EnumerateViewConfigurationViews = fake_view_configuration_views;
    d.CreateSession = fake_create_session;
    d.DestroySession = fake_destroy_session;
    d.BeginSession = fake_begin_session;
    d.EndSession = fake_end_session;
    d.WaitFrame = fake_wait;
    d.BeginFrame = fake_begin;
    d.EndFrame = fake_end;
    d.CreateSwapchain = fake_create_swapchain;
    d.DestroySwapchain = fake_destroy_swapchain;
    d.EnumerateSwapchainImages = fake_images;
    d.AcquireSwapchainImage = fake_acquire;
    d.WaitSwapchainImage = fake_wait_image;
    d.ReleaseSwapchainImage = fake_release;
    d.DestroySpace = fake_destroy_space;
    return d;
}

struct Seen {
    bool made = false;
    int standIns = 0, rooms = 0, slicesOver1 = 0;
};

// A session through the engine, the eyes' swapchain (the atlas's size, AC Evo's format): its stand-ins looked at.
Seen stand_ins(const fg::Faults& faults) {
    Seen out;
    fakeXr = new FakeXr12(20'000'000, Blocks::InWait);  // (left behind: its session ends here, its images may stay)
    fakeXr->readBack = false;
    fg::set_faults(faults);
    XrGraphicsBindingD3D12KHR b{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    b.device = device.Get();
    b.queue = gameQueue.Get();
    XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
    ci.next = &b;
    ci.systemId = 1;
    XrSession session = XR_NULL_HANDLE;
    if (XR_FAILED(runtime.CreateSession(XR_NULL_HANDLE, &ci, &session)) || !fg::owns(session)) return out;
    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.format = DXGI_FORMAT_R8G8B8A8_TYPELESS;  // (27, as AC Evo's eye atlas in its log)
    sc.sampleCount = sc.faceCount = sc.mipCount = sc.arraySize = 1;
    sc.width = 2 * kEye;
    sc.height = kH;
    XrSwapchain chain = XR_NULL_HANDLE;
    if (XR_SUCCEEDED(runtime.CreateSwapchain(session, &sc, &chain))) {
        out.made = true;
        uint32_t count = 0;
        runtime.EnumerateSwapchainImages(chain, 0, &count, nullptr);
        std::vector<XrSwapchainImageD3D12KHR> im(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        runtime.EnumerateSwapchainImages(chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data()));
        for (const auto& i : im) {
            ++out.standIns;
            out.rooms += mv::is_room(i.texture);
            out.slicesOver1 += i.texture->GetDesc().DepthOrArraySize != 1;
        }
        runtime.DestroySwapchain(chain);
    }
    runtime.EndSession(session);
    runtime.DestroySession(session);
    fg::set_faults({});
    return out;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    mv::Options o;  // the service's hooks, as for AC Evo: before the game's device
    o.eyeW = kEye;
    o.eyeH = kH;
    o.cacheDir = (std::filesystem::temp_directory_path() / L"mv12-rooms-cache").wstring();
    if (!mv::early(o)) {
        check(false, "the multi-view service's hooks");
        return test_result();
    }
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        check(false, "a WARP device");
        return test_result();
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gameQueue));
    experiment.framegen = experiment.views4 = experiment.views4Compose = experiment.cpuSettings = true;
    runtime = fake_dispatch();
    LiveSettings on;
    on.fgOn = true;
    fg::wrap_dispatch(runtime, on);

    // The check of the check: the game's own texture of the atlas's size is a room, the hooks are on.
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 2 * kEye,
                                 kH,
                                 1,
                                 1,
                                 DXGI_FORMAT_R8G8B8A8_TYPELESS,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> games;
    const bool gameRoom = SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td,
                                                                    D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                                    IID_PPV_ARGS(&games))) &&
                          mv::is_room(games.Get());
    gate("hooks_on", gameRoom, "the game's texture of the atlas's size a room " + n(gameRoom));

    const Seen s = stand_ins({});
    gate("stand_ins_no_rooms", s.made && s.standIns > 0 && !s.rooms && !s.slicesOver1,
         "the eyes' swapchain (" + n(2 * kEye) + "x" + n(kH) + ", format 27): stand-ins " + n(s.standIns) + ", rooms " +
             n(s.rooms) + ", with more than one slice " + n(s.slicesOver1));
    fg::Faults f;
    f.standInsUnowned = true;
    const Seen c = stand_ins(f);
    control("stand_ins_no_rooms", c.rooms > 0 || c.slicesOver1 > 0,
            "made outside our own scope: rooms " + n(c.rooms) + ", with more than one slice " + n(c.slicesOver1) + " of " +
                n(c.standIns));
    return test_result();
}
