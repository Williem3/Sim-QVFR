// Offline check of the composition's frame flow on a WARP device. A fake runtime enforces OpenXR's frame and
// swapchain rules (wait/begin/end order, acquire/release pairing, only released images submitted); a fake ACE draws
// its four views (views4) or its two eyes, and every submitted frame must be this layer's output, composed as the
// layout and the focus box say.
#include "layer/layer.h"
#include "quad/output_density.h"
#include "quad/focus_turn.h"
#include "../src/games/adapter.h"
#include "../src/games/ace/game.h"
#include "../src/quad/frame_records.h"
#include "engine/d3d12_multiview.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>

#include <dxgi1_6.h>
#include <wincodec.h>

namespace {

using Microsoft::WRL::ComPtr;

// The game under test: a D3D12 game whose engine side of views4 is this frame-record queue alone (as ACE's 4views path
// was, before ACE's QVFR became the API path): the fake frames below push their records, the composition takes them.
simqvfr::FrameRecords<simqvfr::Views4Frame> records{0, 3};  // none in flight, a backlog of 3 at most
void views4_push_frame(const simqvfr::Views4Frame& frame) { records.push(frame); }
// ACE's focus images on the API path (replay_compose): `have` an image (green, both eyes side by side) with `serial`,
// the frame's shares `fx` x `fy` (eye_region).
struct FakeFocusImages final : simqvfr::FocusImages {
    ID3D12Resource* image = nullptr;
    bool have = false;
    uint64_t serial = 1;
    float fx = 1, fy = 1;
    void early(const simqvfr::FocusImagesStart&) override {}
    bool start(const simqvfr::FocusImagesStart&) override { return true; }
    void frame_end() override {}
    void set_gaze(const float (&)[2][2]) override {}
    void set_size(double, double, double) override {}
    void set_box(double, double) override {}
    void set_eye_scale(double) override {}
    void set_stock(bool) override {}
    void set_eye_texture_match(double, double) override {}
    bool focus_image(simqvfr::FocusImage& out) override {
        if (!have || !image) return false;
        out = {};
        out.image = image;
        out.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        out.box = out.boxY = 0.2;
        out.serial = serial;
        return true;
    }
    bool eye_region(float& x, float& y) override {
        x = fx, y = fy;
        return fx < 1 || fy < 1;
    }
    void eye_allow(bool) override {}
    void gpu_scope(bool) override {}
    bool census(unsigned) override { return false; }
    void set_live_diag(unsigned) override {}
    void set_dlss_presets(int, int) override {}
    bool dlss_state(simqvfr::FocusDlssState&) override { return false; }
};
FakeFocusImages fakeFocus;
bool fakeFocusOn = false;
class FakeViews4Game final : public simqvfr::games::GameAdapter {
public:
  simqvfr::FocusImages* focus_images() override { return fakeFocusOn ? &fakeFocus : nullptr; }
  const simqvfr::games::GameInfo* info() const override { return &ace::kGame; }
  bool qvfr_start(const simqvfr::games::QvfrStart&) override { return true; }
  void qvfr_set_gaze(const float (&)[2][2], const bool (&)[2], bool) override {}
  bool qvfr_take_frame(simqvfr::Views4Frame& frame) override { return records.take(frame); }
  bool qvfr_latest_frame(simqvfr::Views4Frame& frame) override { return records.latest(frame); }
  void qvfr_set_live_layout(const simqvfr::Views4Layout&) override {}
  void qvfr_set_live(double, double, double, bool) override {}
  bool qvfr_dlss_held() override { return false; }
  void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override {
      render[0] = render[1] = output[0] = output[1] = 0;
  }
    void qvfr_note_views(const XrView*, uint32_t) override {}
    void qvfr_frame_end() override {}
};
FakeViews4Game fakeGame;

constexpr uint32_t kNativeW = 160, kNativeH = 144;  // runtime's recommended eye size (eye_scale floor is 64)
constexpr int64_t kFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
constexpr XrFovf kFullFov{-0.80f, 0.70f, 0.75f, -0.85f};  // left, right, up, down

XrBool32 mutableFov = XR_FALSE;
XrResult XRAPI_CALL fakeProperties(XrInstance, XrSystemId, XrViewConfigurationType type,
                                   XrViewConfigurationProperties* properties) {
    if (type != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO || properties->type != XR_TYPE_VIEW_CONFIGURATION_PROPERTIES)
        return XR_ERROR_VALIDATION_FAILURE;
    properties->fovMutable = mutableFov;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fakeProc(XrInstance, const char* name, PFN_xrVoidFunction* function) {
    if (std::strcmp(name, "xrGetViewConfigurationProperties") != 0)
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    *function = reinterpret_cast<PFN_xrVoidFunction>(fakeProperties);
    return XR_SUCCESS;
}

struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    UINT64 fenceValue = 0;

    void flush() {
        list->Close();
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), ++fenceValue);
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(fenceValue, e);
        WaitForSingleObject(e, INFINITE);
        CloseHandle(e);
        allocator->Reset();
        list->Reset(allocator.Get(), nullptr);
    }
} gpu;

struct FakeChain {
    uint32_t width = 0, height = 0;
    std::vector<ComPtr<ID3D12Resource>> images;
    uint32_t nextIndex = 0, acquired = 0, lastReleased = UINT32_MAX;
    std::vector<uint32_t> outstanding;  // acquired, not yet released, in order
};

struct FakeRuntime {
    XrFovf located[2] = {kFullFov, kFullFov};
    int waits = 0, begins = 0, ends = 0, violations = 0;
    bool waited = false, begun = false;
    XrTime time = 1000;
    std::vector<FakeChain> chains;  // handle = index + 1
    // last submitted frame
    XrSwapchain submittedChain = XR_NULL_HANDLE;
    uint32_t submittedImage = 0;
    XrCompositionLayerProjectionView submittedViews[2] = {};
    int submittedLayers = 0;
    int submittedProjectionAt = -1, submittedQuadAt = -1;  // layer indices (-1: none), the first quad's
    int submittedQuads = 0, submittedQuadsInRow = 0;       // quad layers, and how many follow the first in a row
    int submittedQuadEyes = 0;                             // bit per XrEyeVisibility the quads use
    XrCompositionLayerQuad submittedQuad{};                // the last quad layer
    int spaces = 0;
} rt;

void violation(const char* what) {
    if (rt.violations++ < 10)
        std::printf("runtime rule broken: %s\n", what);
}

FakeChain* chain_of(XrSwapchain h) {
    const auto i = reinterpret_cast<uintptr_t>(h);
    return i >= 1 && i <= rt.chains.size() ? &rt.chains[i - 1] : nullptr;
}

// The layer's output chain, to read its pixels: without one (the compositor did not start) the test
// stops with a failure rather than reading through a null chain.
FakeChain& output_chain(XrSwapchain h, const char* where) {
    FakeChain* chain = chain_of(h);
    if (!chain) {
        std::printf("FAIL %s: no output chain (the compositor did not start; see logs)\nRESULT: FAIL\n", where);
        std::exit(1);
    }
    return *chain;
}

XrResult XRAPI_CALL fakeViews(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t capacity, uint32_t* count,
                              XrViewConfigurationView* views) {
    *count = 2;
    for (uint32_t i = 0; i < capacity && i < 2; ++i) {
        views[i].recommendedImageRectWidth = kNativeW;
        views[i].recommendedImageRectHeight = kNativeH;
        views[i].recommendedSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL fakeCreateSwapchain(XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* out) {
    FakeChain c;
    c.width = info->width;
    c.height = info->height;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = info->width;
    d.Height = info->height;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;  // runtimes hand out typeless images
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (int i = 0; i < 3; ++i) {
        ComPtr<ID3D12Resource> r;
        if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&r))))
            return XR_ERROR_RUNTIME_FAILURE;
        c.images.push_back(r);
    }
    rt.chains.push_back(std::move(c));
    *out = reinterpret_cast<XrSwapchain>(static_cast<uintptr_t>(rt.chains.size()));
    return XR_SUCCESS;
}

XrResult XRAPI_CALL fakeEnumerateImages(XrSwapchain h, uint32_t capacity, uint32_t* count,
                                        XrSwapchainImageBaseHeader* images) {
    FakeChain* c = chain_of(h);
    if (!c)
        return XR_ERROR_HANDLE_INVALID;
    *count = static_cast<uint32_t>(c->images.size());
    auto* d3d = reinterpret_cast<XrSwapchainImageD3D12KHR*>(images);
    for (uint32_t i = 0; i < capacity && i < *count; ++i)
        d3d[i].texture = c->images[i].Get();
    return XR_SUCCESS;
}

XrResult XRAPI_CALL fakeAcquire(XrSwapchain h, const XrSwapchainImageAcquireInfo*, uint32_t* index) {
    FakeChain* c = chain_of(h);
    if (!c)
        return XR_ERROR_HANDLE_INVALID;
    if (c->outstanding.size() >= c->images.size())
        return violation("acquire with every image acquired"), XR_ERROR_CALL_ORDER_INVALID;
    *index = c->nextIndex;
    c->outstanding.push_back(*index);
    c->nextIndex = (c->nextIndex + 1) % c->images.size();
    return XR_SUCCESS;
}

XrSwapchain timeoutChain = XR_NULL_HANDLE;  // (a chain whose image waits time out: an output wait that times out)
XrResult XRAPI_CALL fakeWaitImage(XrSwapchain h, const XrSwapchainImageWaitInfo*) {
    if (h && h == timeoutChain) return XR_TIMEOUT_EXPIRED;
    return chain_of(h) ? XR_SUCCESS : XR_ERROR_HANDLE_INVALID;
}

XrResult XRAPI_CALL fakeRelease(XrSwapchain h, const XrSwapchainImageReleaseInfo*) {
    FakeChain* c = chain_of(h);
    if (!c)
        return XR_ERROR_HANDLE_INVALID;
    if (c->outstanding.empty())
        return violation("release with nothing acquired"), XR_ERROR_CALL_ORDER_INVALID;
    c->lastReleased = c->outstanding.front();
    c->outstanding.erase(c->outstanding.begin());
    return XR_SUCCESS;
}

XrResult XRAPI_CALL fakeWait(XrSession, const XrFrameWaitInfo*, XrFrameState* s) {
    ++rt.waits;
    rt.waited = true;
    s->predictedDisplayTime = rt.time += 11111;
    s->predictedDisplayPeriod = 11111;
    s->shouldRender = XR_TRUE;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fakeBegin(XrSession, const XrFrameBeginInfo*) {
    ++rt.begins;
    if (!rt.waited || rt.begun)
        violation("begin order");
    rt.waited = false;
    rt.begun = true;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fakeEnd(XrSession, const XrFrameEndInfo* info) {
    ++rt.ends;
    if (!rt.begun)
        violation("end without begin");
    rt.begun = false;
    rt.submittedLayers = static_cast<int>(info->layerCount);
    rt.submittedProjectionAt = rt.submittedQuadAt = -1;
    rt.submittedQuads = rt.submittedQuadsInRow = rt.submittedQuadEyes = 0;
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        if (info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            rt.submittedQuad = *reinterpret_cast<const XrCompositionLayerQuad*>(info->layers[i]);
            if (rt.submittedQuadAt < 0)
                rt.submittedQuadAt = static_cast<int>(i);
            if (static_cast<int>(i) == rt.submittedQuadAt + rt.submittedQuadsInRow)
                ++rt.submittedQuadsInRow;
            ++rt.submittedQuads;
            rt.submittedQuadEyes |= 1 << rt.submittedQuad.eyeVisibility;
            FakeChain* qc = chain_of(rt.submittedQuad.subImage.swapchain);
            if (!qc || qc->lastReleased == UINT32_MAX || !qc->outstanding.empty())
                violation("submitted a quad layer whose swapchain has no released image");
            continue;
        }
        if (info->layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION)
            continue;
        rt.submittedProjectionAt = static_cast<int>(i);
        auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
        FakeChain* c = chain_of(proj->views[0].subImage.swapchain);
        if (!c || c->lastReleased == UINT32_MAX)
            violation("submitted a swapchain with no released image");
        else if (!c->outstanding.empty())
            violation("submitted a swapchain with an image still acquired");
        rt.submittedChain = proj->views[0].subImage.swapchain;
        rt.submittedImage = c ? c->lastReleased : 0;
        rt.submittedViews[0] = proj->views[0];
        rt.submittedViews[1] = proj->views[1];
    }
    return info->displayTime == rt.time ? XR_SUCCESS : XR_ERROR_TIME_INVALID;
}
// A helmet top piece for the flow: 8 x 8, its first two rows opaque white.
void write_file_png(const std::wstring& path) {
    BYTE bgra[8 * 8 * 4] = {};
    for (int i = 0; i < 2 * 8 * 4; ++i)
        bgra[i] = 255;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
        SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
        SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
        SUCCEEDED(frame->SetSize(8, 8)) && SUCCEEDED(frame->SetPixelFormat(&format)))
        frame->WritePixels(8, 8 * 4, sizeof(bgra), bgra), frame->Commit(), encoder->Commit();
}

XrResult XRAPI_CALL fakeCreateReferenceSpace(XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* space) {
    *space = reinterpret_cast<XrSpace>(static_cast<uintptr_t>(0x5000 + ++rt.spaces));
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fakeDestroySpace(XrSpace) { return XR_SUCCESS; }
XrResult XRAPI_CALL fakeDestroySwapchain(XrSwapchain) { return XR_SUCCESS; }
XrResult XRAPI_CALL fakeLocate(XrSession, const XrViewLocateInfo*, XrViewState*, uint32_t capacity, uint32_t* count,
                               XrView* views) {
    *count = 2;
    for (uint32_t i = 0; i < capacity && i < 2; ++i) {
        views[i].pose = {{0, 0, 0, 1}, {i ? 0.032f : -0.032f, 1.2f, 0}};
        views[i].fov = rt.located[i];
    }
    return XR_SUCCESS;
}

// Eye gaze: the fake tracker looks at tangent (kGazeX, kGazeY) of the eye views.
constexpr double kGazeX = 0.5, kGazeY = -0.4;
const XrActionSet kGameSet = reinterpret_cast<XrActionSet>(0x800);
const XrAction kGameAction = reinterpret_cast<XrAction>(0x900);
struct FakeInput {
    std::map<std::string, XrPath> paths;
    uint32_t suggestedBindings = 0, attachedSets = 0, syncedSets = 0;
    int syncs = 0;
    uintptr_t nextAction = 0x200;           // each created action gets its own handle
    std::vector<XrAction> suggestedActions;  // the last eye gaze suggestion's actions
} input;

XrResult XRAPI_CALL fakeStringToPath(XrInstance, const char* s, XrPath* path) {
    auto [it, fresh] = input.paths.emplace(s, input.paths.size() + 1);
    *path = it->second;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fakeCreateActionSet(XrInstance, const XrActionSetCreateInfo*, XrActionSet* set) {
    *set = reinterpret_cast<XrActionSet>(0x100);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fakeCreateAction(XrActionSet, const XrActionCreateInfo*, XrAction* action) {
    *action = reinterpret_cast<XrAction>(input.nextAction++);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fakeSuggest(XrInstance, const XrInteractionProfileSuggestedBinding* s) {
    input.suggestedBindings = s->countSuggestedBindings;
    if (s->interactionProfile == input.paths["/interaction_profiles/ext/eye_gaze_interaction"]) {
        input.suggestedActions.clear();
        for (uint32_t i = 0; i < s->countSuggestedBindings; ++i)
            input.suggestedActions.push_back(s->suggestedBindings[i].action);
    }
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fakeAttach(XrSession, const XrSessionActionSetsAttachInfo* info) {
    if (input.attachedSets)
        return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    input.attachedSets = info->countActionSets;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fakeSync(XrSession, const XrActionsSyncInfo* info) {
    ++input.syncs;
    input.syncedSets = info->countActiveActionSets;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fakeCreateActionSpace(XrSession, const XrActionSpaceCreateInfo*, XrSpace* space) {
    *space = reinterpret_cast<XrSpace>(0x300);
    return XR_SUCCESS;
}
// xrLocateSpace calls, the test's own thread's apart: the gaze thread looks up on its own thread.
DWORD testThread = 0;
std::atomic<uint64_t> spaceLocates{0}, ownSpaceLocates{0};
XrResult XRAPI_CALL fakeLocateSpace(XrSpace, XrSpace, XrTime, XrSpaceLocation* location) {
    ++spaceLocates;
    if (GetCurrentThreadId() == testThread)
        ++ownSpaceLocates;
    // Rotation taking a = (0,0,-1) to the gaze direction b: q = normalize(1 + a.b, a x b), where
    // a.b = -bz and a x b = (by, -bx, 0).
    const double len = std::sqrt(kGazeX * kGazeX + kGazeY * kGazeY + 1);
    const double bx = kGazeX / len, by = kGazeY / len, bz = -1 / len;
    const double w = 1 - bz, x = by, y = -bx;
    const double n = std::sqrt(w * w + x * x + y * y);
    location->pose.orientation = {static_cast<float>(x / n), static_cast<float>(y / n), 0.0f, static_cast<float>(w / n)};
    location->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    return XR_SUCCESS;
}

// Fake ACE in views4: one frame drawing the four views where the layout puts them (outer views red
// and blue, focus views green and yellow, the unused rest of the target magenta), submitted as ACE
// does: the two halves of its double-wide target.
XrResult game_views4_frame(XrSwapchain chain, uint32_t eyeW, uint32_t eyeH) {
    using namespace simqvfr;
    using namespace simqvfr::layer;
    XrFrameState state{XR_TYPE_FRAME_STATE};
    layerWaitFrame(nullptr, nullptr, &state);
    layerBeginFrame(nullptr, nullptr);
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t count = 0;
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    XrViewState viewState{XR_TYPE_VIEW_STATE};
    layerLocateViews(nullptr, &locate, &viewState, 2, &count, views);

    uint32_t index = 0;
    layerAcquireSwapchainImage(chain, nullptr, &index);
    const float magenta[4] = {1, 0, 1, 1};
    const float colors[4][4] = {{1, 0, 0, 1}, {0, 0, 1, 1}, {0, 1, 0, 1}, {1, 1, 0, 1}};
    D3D12_RENDER_TARGET_VIEW_DESC v = {};
    v.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    gpu.device->CreateRenderTargetView(chain_of(chain)->images[index].Get(), &v, rtv);
    gpu.list->ClearRenderTargetView(rtv, magenta, 0, nullptr);
    for (int i = 0; i < 4; ++i) {
        const ViewRect r = views4_rect(experiment.views4Layout, i, static_cast<int>(2 * eyeW), static_cast<int>(eyeH));
        const D3D12_RECT rect{r.left, 0, r.left + r.width, r.height};
        gpu.list->ClearRenderTargetView(rtv, colors[i], 1, &rect);
    }
    gpu.flush();
    layerReleaseSwapchainImage(chain, nullptr);

    XrCompositionLayerProjectionView pv[2];
    for (int e = 0; e < 2; ++e) {
        pv[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        pv[e].pose = views[e].pose;
        pv[e].fov = views[e].fov;
        pv[e].subImage = {chain, {{static_cast<int32_t>(e * eyeW), 0}, {static_cast<int32_t>(eyeW),
                                                                        static_cast<int32_t>(eyeH)}}, 0};
    }
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    layer.viewCount = 2;
    layer.views = pv;
    const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer)};
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = state.predictedDisplayTime;
    end.layerCount = 1;
    end.layers = layers;
    return layerEndFrame(nullptr, &end);
}

// Fake ACE in views4, rendering a FOV of its own: each view is split at a tangent (x = `split`
// for a vertical boundary, or y = `split` for a horizontal one) into two colours, the outer views
// rendered with `rendered` tangents (red | blue), the focus views with that frame's focus tangents
// (green | yellow), the unused rest black. The frame's record goes to the composition first, as
// fill_focus_cameras would push it. If the composition maps both views with the geometry they were
// rendered with, both boundaries land on the same output tangent.
XrResult game_views4_split_frame(XrSwapchain chain, uint32_t eyeW, uint32_t eyeH, const simqvfr::Views4Frame& frame,
                                bool vertical, float split) {
    using namespace simqvfr;
    using namespace simqvfr::layer;
    XrFrameState state{XR_TYPE_FRAME_STATE};
    layerWaitFrame(nullptr, nullptr, &state);
    layerBeginFrame(nullptr, nullptr);
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t count = 0;
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    XrViewState viewState{XR_TYPE_VIEW_STATE};
    layerLocateViews(nullptr, &locate, &viewState, 2, &count, views);
    views4_push_frame(frame);

    uint32_t index = 0;
    layerAcquireSwapchainImage(chain, nullptr, &index);
    const float black[4] = {0, 0, 0, 1};
    const float colors[2][2][4] = {{{1, 0, 0, 1}, {0, 0, 1, 1}}, {{0, 1, 0, 1}, {1, 1, 0, 1}}};  // [focus][side]
    D3D12_RENDER_TARGET_VIEW_DESC v = {};
    v.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    gpu.device->CreateRenderTargetView(chain_of(chain)->images[index].Get(), &v, rtv);
    gpu.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    for (int i = 0; i < 4; ++i) {
        const ViewRect r = views4_rect(experiment.views4Layout, i, static_cast<int>(2 * eyeW), static_cast<int>(eyeH));
        const float* t = i < 2 ? frame.outerTan[i] : frame.focusTan[i - 2];
        const bool focus = i >= 2;
        if (vertical) {
            const LONG x = r.left + static_cast<LONG>(std::lround((split - t[0]) / (t[1] - t[0]) * r.width));
            const D3D12_RECT a{r.left, 0, x, r.height}, b{x, 0, r.left + r.width, r.height};
            gpu.list->ClearRenderTargetView(rtv, colors[focus][0], 1, &a);
            gpu.list->ClearRenderTargetView(rtv, colors[focus][1], 1, &b);
        } else {
            const LONG y = static_cast<LONG>(std::lround((t[2] - split) / (t[2] - t[3]) * r.height));
            const D3D12_RECT a{r.left, 0, r.left + r.width, y}, b{r.left, y, r.left + r.width, r.height};
            gpu.list->ClearRenderTargetView(rtv, colors[focus][0], 1, &a);
            gpu.list->ClearRenderTargetView(rtv, colors[focus][1], 1, &b);
        }
    }
    gpu.flush();
    layerReleaseSwapchainImage(chain, nullptr);

    XrCompositionLayerProjectionView pv[2];
    for (int e = 0; e < 2; ++e) {
        pv[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        pv[e].pose = views[e].pose;
        pv[e].fov = views[e].fov;  // ACE submits the located FOV, though it rendered another
        pv[e].subImage = {chain, {{static_cast<int32_t>(e * eyeW), 0}, {static_cast<int32_t>(eyeW),
                                                                        static_cast<int32_t>(eyeH)}}, 0};
    }
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    layer.viewCount = 2;
    layer.views = pv;
    const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer)};
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = state.predictedDisplayTime;
    end.layerCount = 1;
    end.layers = layers;
    return layerEndFrame(nullptr, &end);
}

std::vector<uint8_t> read_back(ID3D12Resource* image, UINT& pitch) {
    const D3D12_RESOURCE_DESC d = image->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT64 total = 0;
    gpu.device->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC b = {};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = total;
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(&buffer));
    D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    barrier.Transition = {image, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    gpu.list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{image, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    gpu.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    gpu.list->ResourceBarrier(1, &barrier);
    gpu.flush();
    std::vector<uint8_t> data(static_cast<size_t>(total));
    void* mapped = nullptr;
    buffer->Map(0, nullptr, &mapped);
    std::memcpy(data.data(), mapped, data.size());
    buffer->Unmap(0, nullptr);
    pitch = fp.Footprint.RowPitch;
    return data;
}

// Fake ACE on the API path (replay_compose): its two eyes drawn packed at `liveW` x `liveH` (eye e at e x liveW; 0: the
// launch size, each eye its half), red and blue over magenta; submitted with its launch-size rects and a depth info
// chained, as ACE does. `release` false: an xrEndFrame without a new release of its image.
XrCompositionLayerDepthInfoKHR aceDepth[2] = {{XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR},
                                              {XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR}};
XrResult game_api_frame(XrSwapchain chain, uint32_t eyeW, uint32_t eyeH, uint32_t liveW, uint32_t liveH,
                        bool release = true, const std::function<void(ID3D12Resource*)>& afterAcquire = {}) {
    using namespace simqvfr;
    using namespace simqvfr::layer;
    XrFrameState state{XR_TYPE_FRAME_STATE};
    layerWaitFrame(nullptr, nullptr, &state);
    layerBeginFrame(nullptr, nullptr);
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t count = 0;
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    XrViewState viewState{XR_TYPE_VIEW_STATE};
    layerLocateViews(nullptr, &locate, &viewState, 2, &count, views);
    if (release) {
        uint32_t index = 0;
        layerAcquireSwapchainImage(chain, nullptr, &index);
        if (afterAcquire) afterAcquire(chain_of(chain)->images[index].Get());  // (the core's final pass, as it tags)
        const float magenta[4] = {1, 0, 1, 1}, colors[2][4] = {{1, 0, 0, 1}, {0, 0, 1, 1}};
        D3D12_RENDER_TARGET_VIEW_DESC v = {};
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        gpu.device->CreateRenderTargetView(chain_of(chain)->images[index].Get(), &v, rtv);
        gpu.list->ClearRenderTargetView(rtv, magenta, 0, nullptr);
        const LONG w = static_cast<LONG>(liveW ? liveW : eyeW), h = static_cast<LONG>(liveH ? liveH : eyeH);
        for (int e = 0; e < 2; ++e) {
            const D3D12_RECT rect{e * w, 0, e * w + w, h};
            gpu.list->ClearRenderTargetView(rtv, colors[e], 1, &rect);
        }
        gpu.flush();
        layerReleaseSwapchainImage(chain, nullptr);
    }
    XrCompositionLayerProjectionView pv[2];
    for (int e = 0; e < 2; ++e) {
        pv[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        pv[e].next = &aceDepth[e];
        pv[e].pose = views[e].pose;
        pv[e].fov = views[e].fov;
        pv[e].subImage = {
            chain, {{static_cast<int32_t>(e * eyeW), 0}, {static_cast<int32_t>(eyeW), static_cast<int32_t>(eyeH)}}, 0};
    }
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    layer.viewCount = 2;
    layer.views = pv;
    const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer)};
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = state.predictedDisplayTime;
    end.layerCount = 1;
    end.layers = layers;
    return layerEndFrame(nullptr, &end);
}

std::string read_log(const std::wstring& path) {
    std::string logged;
    if (FILE* f = _wfopen(path.c_str(), L"rb")) {
        char buffer[4096];
        for (size_t n; (n = fread(buffer, 1, sizeof(buffer), f)) > 0;) logged.append(buffer, n);
        fclose(f);
    }
    return logged;
}
size_t log_hits(const std::wstring& path, const char* text) {
    const std::string logged = read_log(path);
    size_t n = 0;
    for (size_t at = logged.find(text); at != std::string::npos; at = logged.find(text, at + 1)) ++n;
    return n;
}

// The API path's frames not composed while ACE's eyes are drawn below their launch size (quad/live_tag.h): sent at the
// image's live tag (eye e at e x the live width, no depth info), or with no focus image the eyes composed alone; with
// no tag (live eyes off) everything as before.
void replay_uncomposed_checks(const std::function<void(bool, const char*)>& check, const std::wstring& logPath) {
    using namespace simqvfr;
    using namespace simqvfr::layer;
    {  // the earlier chains' adoption undone, as xrDestroySwapchain does
        std::lock_guard guard(quad.mutex);
        quad.compositor.shutdown();
        quad.appChain = quad.outChain = XR_NULL_HANDLE;
        quad.appImages.clear();
        quad.outImages.clear();
        quad.outDensity = {};
        quad.composed = quad.fallbacks = 0;
        quad.v4Composed = quad.v4FovValid = false;
        quad.v4Tag = {};
    }
    experiment.views4 = experiment.views4Compose = experiment.gaze = false;
    experiment.replayCompose = true;
    experiment.focusLayer = 0;
    experiment.fixedOutput = false;
    experiment.feather = 0.0;
    experiment.border = false;
    fakeFocusOn = true;
    // ACE's eye chain at the size it is offered on this path (the adoption matches its shape).
    XrViewConfigurationView offered[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t viewCount = 0;
    layerEnumerateViewConfigurationViews(nullptr, 0, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &viewCount, offered);
    const uint32_t eyeW = offered[0].recommendedImageRectWidth, eyeH = offered[0].recommendedImageRectHeight;
    std::printf("     uncomposed: ACE offered %ux%u per eye\n", eyeW, eyeH);
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = kFormat;
    ci.sampleCount = ci.faceCount = ci.arraySize = ci.mipCount = 1;
    ci.width = 2 * eyeW;
    ci.height = eyeH;
    XrSwapchain ace = XR_NULL_HANDLE;
    layerCreateSwapchain(nullptr, &ci, &ace);
    XrSwapchainImageD3D12KHR images[3] = {};
    for (auto& i : images) i.type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR;
    uint32_t count = 0;
    layerEnumerateSwapchainImages(ace, 3, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images));
    // The focus image: green, both eyes side by side.
    ComPtr<ID3D12Resource> focusTex;
    {
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = 64;
        d.Height = 32;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            nullptr, IID_PPV_ARGS(&focusTex));
        D3D12_RENDER_TARGET_VIEW_DESC v = {};
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        gpu.device->CreateRenderTargetView(focusTex.Get(), &v, rtv);
        const float green[4] = {0, 1, 0, 1};
        gpu.list->ClearRenderTargetView(rtv, green, 0, nullptr);
        gpu.flush();
    }
    fakeFocus.image = focusTex.Get();
    const bool adopted = quad.appChain == ace && quad.outChain != XR_NULL_HANDLE && focusTex && eyeW > 64 && eyeH > 64;
    check(adopted, "uncomposed: ACE's API-path chain adopted, our output chain made");
    if (!adopted) {
        fakeFocusOn = false;
        experiment.replayCompose = false;
        return;
    }
    const LiveTag none{}, at60{48, 48, eyeW, eyeH, true}, at67{64, 64, eyeW, eyeH, true}, whole{0, 0, eyeW, eyeH, true};
    const auto rect_is = [](int v, int32_t x, int32_t w, int32_t h) {
        const XrRect2Di& r = rt.submittedViews[v].subImage.imageRect;
        return r.offset.x == x && r.offset.y == 0 && r.extent.width == w && r.extent.height == h;
    };
    const auto ace_as_given = [&](bool depth) {  // ACE's layer: its chain, its launch-size rects
        return rt.submittedChain == ace && rect_is(0, 0, eyeW, eyeH) && rect_is(1, eyeW, eyeW, eyeH) &&
               (rt.submittedViews[0].next == (depth ? &aceDepth[0] : nullptr));
    };
    const auto ace_at_tag = [&](uint32_t w, uint32_t h) {
        return rt.submittedChain == ace && rect_is(0, 0, w, h) && rect_is(1, w, w, h) &&
               rt.submittedViews[0].next == nullptr && rt.submittedViews[1].next == nullptr;
    };
    // The output's pixel at (uu, vv) of eye e's composed extent.
    const auto out_px = [&](int e, double uu, double vv, uint8_t (&rgb)[3]) {
        FakeChain& oc = output_chain(quad.outChain, "uncomposed pixels");
        UINT pitch = 0;
        const auto px = read_back(oc.images[rt.submittedImage].Get(), pitch);
        const uint32_t outEyeW = quad.outDensity.eyeW ? quad.outDensity.eyeW : kNativeW;
        const UINT x = static_cast<UINT>(e * outEyeW + uu * quad.v4Extent[e].width),
                   y = static_cast<UINT>(vv * quad.v4Extent[e].height);
        std::memcpy(rgb, &px[y * pitch + x * 4], 3);
    };
    const auto is = [](const uint8_t (&c)[3], uint8_t r, uint8_t g, uint8_t b) {
        return c[0] == r && c[1] == g && c[2] == b;
    };
    uint64_t serial = 100;

    // Live eyes off (no tag): no focus image, ACE's layer exactly as it gave it.
    views4_live_tag_for_tests(true, none);
    fakeFocus.have = false;
    fakeFocus.fx = fakeFocus.fy = 1;
    game_api_frame(ace, eyeW, eyeH, 0, 0);
    const bool offAsGiven = ace_as_given(true);
    std::printf("quad flow gate uncomposed live-off: ACE's layer as given %d -> %s\n", offAsGiven ? 1 : 0,
                offAsGiven ? "PASS" : "CHECK");
    check(offAsGiven, "uncomposed: live eyes off, ACE's layer as it gave it (its rects, its depth info)");

    // No focus image at 60 %: the eyes composed alone, each read by the tag (eye 0 all red, eye 1 all blue).
    views4_live_tag_for_tests(true, at60);
    fakeFocus.fx = 0.5f, fakeFocus.fy = 0.6f;
    const size_t aloneLines = log_hits(logPath, "replay compose: eyes alone (no focus image this frame)");
    game_api_frame(ace, eyeW, eyeH, 48, 48);
    uint8_t c0[3] = {}, c0r[3] = {}, c1[3] = {}, c1l[3] = {};
    const bool aloneOut = rt.submittedChain == quad.outChain;
    if (aloneOut) {
        out_px(0, 0.5, 0.5, c0), out_px(0, 0.97, 0.5, c0r), out_px(1, 0.5, 0.5, c1), out_px(1, 0.03, 0.5, c1l);
    }
    const XrRect2Di aloneRect = rt.submittedViews[0].subImage.imageRect;
    const bool aloneOk = aloneOut && is(c0, 255, 0, 0) && is(c0r, 255, 0, 0) && is(c1, 0, 0, 255) &&
                         is(c1l, 0, 0, 255) &&
                         log_hits(logPath, "replay compose: eyes alone (no focus image this frame)") > aloneLines;
    std::printf(
        "quad flow gate uncomposed no-focus-60: our output %d, eye 0 %u,%u,%u right %u,%u,%u, eye 1 %u,%u,%u "
        "left %u,%u,%u -> %s\n",
        aloneOut ? 1 : 0, c0[0], c0[1], c0[2], c0r[0], c0r[1], c0r[2], c1[0], c1[1], c1[2], c1l[0], c1l[1], c1l[2],
        aloneOk ? "PASS" : "CHECK");
    check(aloneOk, "uncomposed: no focus image at 60 %: the eyes composed alone, each its own region");
    views4_live_tag_for_tests(true, none);
    game_api_frame(ace, eyeW, eyeH, 48, 48);
    const bool bugShows = ace_as_given(true);  // (both eyes small in the left one: the fault without the tag)
    std::printf(
        "quad flow gate uncomposed no-focus-60 control: no tag, ACE's launch rects over a packed image %d -> "
        "%s\n",
        bugShows ? 1 : 0, bugShows ? "FAIL as it must" : "CHECK");

    // Faded and back: a held image fades out (the eyes alone), a new one composes again and ends the run in one line.
    views4_live_tag_for_tests(true, at60);
    fakeFocus.have = true;
    fakeFocus.serial = ++serial;
    game_api_frame(ace, eyeW, eyeH, 48, 48);
    const bool firstComposed = rt.submittedChain == quad.outChain && !quad.v4EyesAlone;
    const XrRect2Di composedRect = rt.submittedViews[0].subImage.imageRect;
    const XrFovf composedFov = rt.submittedViews[0].fov;
    for (int i = 0; i < 8; ++i) game_api_frame(ace, eyeW, eyeH, 48, 48);
    const bool fadedAlone = rt.submittedChain == quad.outChain && quad.v4EyesAlone;
    const XrFovf aloneFov = rt.submittedViews[0].fov;
    const size_t runLines = log_hits(logPath, "(the focus faded out): ACE's eyes at 48x48, composed alone");
    fakeFocus.serial = ++serial;
    game_api_frame(ace, eyeW, eyeH, 48, 48);
    const bool back = rt.submittedChain == quad.outChain && !quad.v4EyesAlone;
    const bool runLine = log_hits(logPath, "(the focus faded out): ACE's eyes at 48x48, composed alone") > runLines;
    const bool fadeOk = firstComposed && fadedAlone && back && runLine;
    std::printf("quad flow gate uncomposed faded: composed %d, faded out alone %d, back %d, run line %d -> %s\n",
                firstComposed ? 1 : 0, fadedAlone ? 1 : 0, back ? 1 : 0, runLine ? 1 : 0, fadeOk ? "PASS" : "CHECK");
    check(fadeOk, "uncomposed: faded out, the eyes alone; a new image composes again, the run said once");
    // Crop padding: the eyes alone go out as composed frames do (the same rect, the same FOV over it).
    const bool padOk = std::memcmp(&aloneRect, &composedRect, sizeof(aloneRect)) == 0 &&
                       std::memcmp(&aloneFov, &composedFov, sizeof(aloneFov)) == 0;
    std::printf(
        "quad flow gate uncomposed padding: eyes alone rect %d,%d %dx%d, composed %d,%d %dx%d, same FOV %d -> "
        "%s\n",
        aloneRect.offset.x, aloneRect.offset.y, aloneRect.extent.width, aloneRect.extent.height, composedRect.offset.x,
        composedRect.offset.y, composedRect.extent.width, composedRect.extent.height,
        std::memcmp(&aloneFov, &composedFov, sizeof(aloneFov)) == 0 ? 1 : 0, padOk ? "PASS" : "CHECK");
    check(padOk, "uncomposed: the eyes alone keep the composed frames' rect and FOV (the crop's padding)");

    // Output wait timed out: ACE's layer at the tag (eye e at e x 48, no depth info), with a focus image and without.
    timeoutChain = quad.outChain;
    fakeFocus.serial = ++serial;
    game_api_frame(ace, eyeW, eyeH, 48, 48);
    const bool timedComposed = ace_at_tag(48, 48);
    fakeFocus.have = false;
    game_api_frame(ace, eyeW, eyeH, 48, 48);
    const bool timedAlone = ace_at_tag(48, 48);
    timeoutChain = XR_NULL_HANDLE;
    // End without release: the tag kept from the last release.
    game_api_frame(ace, eyeW, eyeH, 48, 48, false);
    const bool noRelease = ace_at_tag(48, 48);
    fakeFocus.have = true;
    fakeFocus.serial = ++serial;
    game_api_frame(ace, eyeW, eyeH, 48, 48);  // (composed: the runs end, their lines said)
    const bool timedLine =
        log_hits(logPath, "frame(s) without focus views (output wait timed out): ACE's eyes at 48x48") > 0;
    const bool endLine =
        log_hits(logPath, "frame(s) without focus views (an xrEndFrame without a new release): ACE's eyes at 48x48") >
        0;
    const bool waitOk = timedComposed && timedAlone && noRelease && timedLine && endLine;
    std::printf(
        "quad flow gate uncomposed wait-and-end: timed out composed %d, alone %d, end without release %d, "
        "lines %d %d -> %s\n",
        timedComposed ? 1 : 0, timedAlone ? 1 : 0, noRelease ? 1 : 0, timedLine ? 1 : 0, endLine ? 1 : 0,
        waitOk ? "PASS" : "CHECK");
    check(waitOk, "uncomposed: an output wait timed out or an end without release: ACE's layer at the live tag");

    // A loading image drawn whole while live is asked: tagged at the launch size, ACE's layer as given.
    views4_live_tag_for_tests(true, whole);
    fakeFocus.have = false;
    game_api_frame(ace, eyeW, eyeH, 0, 0);
    const bool loadingOk = ace_as_given(true);
    std::printf("quad flow gate uncomposed loading: drawn whole, ACE's layer as given %d -> %s\n", loadingOk ? 1 : 0,
                loadingOk ? "PASS" : "CHECK");
    check(loadingOk, "uncomposed: a loading image drawn whole while live is asked goes out whole");

    // The share changed while an old focus image is held: the eyes read by the image's tag (64), not the frame's
    // shares (48): eye 1's left edge blue. Control: without the tag, eye 0's red there.
    fakeFocus.have = true;
    fakeFocus.fx = 0.5f, fakeFocus.fy = 0.6f;
    views4_live_tag_for_tests(true, at67);
    fakeFocus.serial = ++serial;
    game_api_frame(ace, eyeW, eyeH, 64, 64);
    uint8_t heldEdge[3] = {}, untagged[3] = {};
    const bool heldOut = rt.submittedChain == quad.outChain;
    if (heldOut) out_px(1, 0.03, 0.5, heldEdge);
    views4_live_tag_for_tests(true, none);
    fakeFocus.serial = ++serial;
    game_api_frame(ace, eyeW, eyeH, 64, 64);
    if (rt.submittedChain == quad.outChain) out_px(1, 0.03, 0.5, untagged);
    const bool heldOk = heldOut && is(heldEdge, 0, 0, 255);
    std::printf("quad flow gate uncomposed share-changed: eye 1 left edge %u,%u,%u -> %s\n", heldEdge[0], heldEdge[1],
                heldEdge[2], heldOk ? "PASS" : "CHECK");
    check(heldOk, "uncomposed: a held focus image with a changed share: the eyes read by the image's tag");
    std::printf("quad flow gate uncomposed share-changed control: the frame's shares, eye 1 left edge %u,%u,%u -> %s\n",
                untagged[0], untagged[1], untagged[2], is(untagged, 255, 0, 0) ? "FAIL as it must" : "CHECK");

    // Live off identical: a tag at the frame's own shares composes the same bytes as no tag.
    views4_live_tag_for_tests(true, at60);
    fakeFocus.fx = at60.fx(), fakeFocus.fy = at60.fy();
    fakeFocus.serial = ++serial;
    game_api_frame(ace, eyeW, eyeH, 48, 48);
    UINT pitchA = 0, pitchB = 0;
    std::vector<uint8_t> tagged, plain;
    if (rt.submittedChain == quad.outChain)
        tagged = read_back(output_chain(quad.outChain, "uncomposed same").images[rt.submittedImage].Get(), pitchA);
    views4_live_tag_for_tests(true, none);
    fakeFocus.serial = ++serial;
    game_api_frame(ace, eyeW, eyeH, 48, 48);
    if (rt.submittedChain == quad.outChain)
        plain = read_back(output_chain(quad.outChain, "uncomposed same").images[rt.submittedImage].Get(), pitchB);
    const bool sameOk = !tagged.empty() && tagged == plain;
    std::printf("quad flow gate uncomposed same-shares: %zu bytes, identical %d -> %s\n", tagged.size(), sameOk ? 1 : 0,
                sameOk ? "PASS" : "CHECK");
    check(sameOk, "uncomposed: the tag at the frame's own shares composes the same bytes as before");

    // A launch-size tag with the frame's shares below 1 on a composed frame: the frame's shares, as before (the same
    // bytes as no tag at all).
    fakeFocus.fx = 0.6f, fakeFocus.fy = 0.6f;
    views4_live_tag_for_tests(true, whole);
    fakeFocus.serial = ++serial;
    game_api_frame(ace, eyeW, eyeH, 48, 43);
    std::vector<uint8_t> launchTagged, untaggedBytes;
    if (rt.submittedChain == quad.outChain)
        launchTagged = read_back(output_chain(quad.outChain, "launch tag").images[rt.submittedImage].Get(), pitchA);
    views4_live_tag_for_tests(true, none);
    fakeFocus.serial = ++serial;
    game_api_frame(ace, eyeW, eyeH, 48, 43);
    if (rt.submittedChain == quad.outChain)
        untaggedBytes = read_back(output_chain(quad.outChain, "launch tag").images[rt.submittedImage].Get(), pitchB);
    const bool launchOk = !launchTagged.empty() && launchTagged == untaggedBytes;
    std::printf("quad flow gate uncomposed launch-tag: shares 0.6 x 0.6, the same bytes as no tag %d -> %s\n",
                launchOk ? 1 : 0, launchOk ? "PASS" : "CHECK");
    check(launchOk, "uncomposed: a launch-size tag never overrides the frame's shares on a composed frame");

    // The core's own tag (mv12::image_live_tag) through the layer's acquire: set by "its final pass" after ACE's
    // acquire, no focus image: the eyes alone. Set before the acquire (an earlier frame's) and the image drawn whole:
    // not trusted, ACE's layer as given. Control: the core's rules off: the old tag trusted over the whole image.
    views4_live_tag_for_tests(false, none);
    fakeFocus.have = false;
    const auto tagNow = [&](ID3D12Resource* img) { mv12::image_live_tag_set_for_tests(img, 48, 48, eyeW, eyeH); };
    game_api_frame(ace, eyeW, eyeH, 48, 48, true, tagNow);
    const bool coreAlone = rt.submittedChain == quad.outChain && quad.v4EyesAlone;
    for (auto& img : chain_of(ace)->images) mv12::image_live_tag_set_for_tests(img.Get(), 48, 48, eyeW, eyeH);
    game_api_frame(ace, eyeW, eyeH, 0, 0);
    const bool coreOld = ace_as_given(true);
    std::printf(
        "quad flow gate uncomposed core-tag: after the acquire, eyes alone %d; an earlier frame's over a "
        "whole image, ACE's layer as given %d -> %s\n",
        coreAlone ? 1 : 0, coreOld ? 1 : 0, coreAlone && coreOld ? "PASS" : "CHECK");
    check(coreAlone && coreOld, "uncomposed: the core's tag trusted only from this frame's final pass");
    // The log says whether the fix is at work: a trusted tag used once, releases without one counted by why.
    const bool atWork =
        log_hits(logPath, "replay compose: live tag: a trusted tag used (48x48") == 1 &&
        log_hits(logPath, "without a trusted live tag at release") > 0 &&
        log_hits(logPath, "set before this acquire 1,") + log_hits(logPath, "set before this acquire 1 ") > 0;
    std::printf("quad flow gate uncomposed at-work lines: %d -> %s\n", atWork ? 1 : 0, atWork ? "PASS" : "CHECK");
    check(atWork, "uncomposed: the log says the fix is at work, and why a release had no trusted tag");
    mv12::live_tag_rules_for_tests(true);
    for (auto& img : chain_of(ace)->images) mv12::image_live_tag_set_for_tests(img.Get(), 48, 48, eyeW, eyeH);
    game_api_frame(ace, eyeW, eyeH, 0, 0);
    const bool oldCropped = rt.submittedChain == quad.outChain && quad.v4EyesAlone;
    mv12::live_tag_rules_for_tests(false);
    std::printf(
        "quad flow gate uncomposed core-tag control: rules off, a whole image cropped to the old tag %d -> %s\n",
        oldCropped ? 1 : 0, oldCropped ? "FAIL as it must" : "CHECK");
    for (auto& img : chain_of(ace)->images) mv12::image_tag_acquired(img.Get());
    check(rt.violations == 0, "uncomposed: runtime rules held");

    views4_live_tag_for_tests(false, none);
    fakeFocusOn = false;
    fakeFocus.image = nullptr;
    experiment.replayCompose = false;
    {
        std::lock_guard guard(quad.mutex);
        quad.compositor.shutdown();
        quad.appChain = quad.outChain = XR_NULL_HANDLE;
        quad.appImages.clear();
        quad.outImages.clear();
        quad.outDensity = {};
        quad.v4Composed = quad.v4FovValid = false;
        quad.v4Tag = {};
    }
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    using namespace simqvfr;
    using namespace simqvfr::layer;
    game = &fakeGame;  // views4 below is the fake game's
    testThread = GetCurrentThreadId();
    // The log goes to a file of the test's own (opened at its first line); the pacing check reads it back.
    wchar_t logDir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, logDir);
    const std::wstring logPath = std::wstring(logDir) + L"simqvfr-quad-flow-test.log";
    DeleteFileW(logPath.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", logPath.c_str());
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&gpu.device)))) {
        std::printf("FAIL: no WARP device\n");
        return 1;
    }
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    gpu.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gpu.queue));
    gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gpu.allocator));
    gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator.Get(), nullptr,
                                  IID_PPV_ARGS(&gpu.list));
    gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence));
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&gpu.rtvHeap));

    // The launcher's runtime report (SIM_QVFR_RUNTIME_INFO), read once by the layer.
    wchar_t tempDir[MAX_PATH];
    GetTempPathW(MAX_PATH, tempDir);
    const std::wstring runtimeInfo = std::wstring(tempDir) + L"simqvfr-quad-flow-runtime.ini";
    DeleteFileW(runtimeInfo.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_RUNTIME_INFO", runtimeInfo.c_str());
    next.EnumerateViewConfigurationViews = fakeViews;
    next.CreateSwapchain = fakeCreateSwapchain;
    next.CreateReferenceSpace = fakeCreateReferenceSpace;
    next.DestroySpace = fakeDestroySpace;
    next.DestroySwapchain = fakeDestroySwapchain;
    next.EnumerateSwapchainImages = fakeEnumerateImages;
    next.AcquireSwapchainImage = fakeAcquire;
    next.WaitSwapchainImage = fakeWaitImage;
    next.ReleaseSwapchainImage = fakeRelease;
    next.WaitFrame = fakeWait;
    next.BeginFrame = fakeBegin;
    next.EndFrame = fakeEnd;
    next.LocateViews = fakeLocate;
    next.StringToPath = fakeStringToPath;
    next.CreateActionSet = fakeCreateActionSet;
    next.CreateAction = fakeCreateAction;
    next.SuggestInteractionProfileBindings = fakeSuggest;
    next.AttachSessionActionSets = fakeAttach;
    next.SyncActions = fakeSync;
    next.CreateActionSpace = fakeCreateActionSpace;
    next.LocateSpace = fakeLocateSpace;
    // Composing (the gaze set is made, ACE's eye chain adopted), before views4 itself below.
    experiment.views4Compose = experiment.gaze = true;
    experiment.eyeScale = 0.5;
    experiment.focusFraction = 0.35;
    experiment.feather = 0.0;
    quad.device = gpu.device.Get();
    quad.queue = gpu.queue.Get();
    // ACE creates a short-lived instance before its real one: only the real one's actions may be suggested.
    gaze_init(reinterpret_cast<XrInstance>(1));
    const XrAction realGaze = reinterpret_cast<XrAction>(input.nextAction);
    gaze_init(reinterpret_cast<XrInstance>(2));

    // ACE's input setup: its own eye gaze binding, then its one attach.
    XrPath profile = XR_NULL_PATH, posePath = XR_NULL_PATH;
    fakeStringToPath(nullptr, "/interaction_profiles/ext/eye_gaze_interaction", &profile);
    fakeStringToPath(nullptr, "/user/eyes_ext/input/gaze_ext/pose", &posePath);
    const XrActionSuggestedBinding gameBinding{kGameAction, posePath};
    XrInteractionProfileSuggestedBinding suggest{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    suggest.interactionProfile = profile;
    suggest.countSuggestedBindings = 1;
    suggest.suggestedBindings = &gameBinding;
    layerSuggestInteractionProfileBindings(nullptr, &suggest);
    XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attach.countActionSets = 1;
    attach.actionSets = &kGameSet;
    const XrResult attachResult = layerAttachSessionActionSets(nullptr, &attach);

    // ACE's start-up: recommended size (halved by eye_scale), then its double-wide eye swapchain, scaled
    // by ACE's own VR resolution setting (a tester's ACE made 4412x1771 from 1297x1042 offered).
    XrViewConfigurationView cfg[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t count = 0;
    layerEnumerateViewConfigurationViews(nullptr, 0, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &count, cfg);
    const uint32_t offeredW = cfg[0].recommendedImageRectWidth, offeredH = cfg[0].recommendedImageRectHeight;
    const uint32_t eyeW = offeredW * 17 / 10, eyeH = offeredH * 17 / 10;
    XrSwapchainCreateInfo sci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sci.format = kFormat;
    sci.sampleCount = sci.faceCount = sci.arraySize = sci.mipCount = 1;
    sci.width = 2 * eyeW;
    sci.height = eyeH;
    XrSwapchain gameChain = XR_NULL_HANDLE;
    layerCreateSwapchain(nullptr, &sci, &gameChain);
    const bool scaledAdopted = quad.appChain == gameChain;
    XrSwapchainCreateInfo ui = sci;  // ACE's 1920x1080 UI chain: never the eye target
    ui.width = 1920;
    ui.height = 1080;
    XrSwapchain uiChain = XR_NULL_HANDLE;
    layerCreateSwapchain(nullptr, &ui, &uiChain);
    XrSwapchainImageD3D12KHR images[3] = {};
    for (auto& i : images)
        i.type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR;
    layerEnumerateSwapchainImages(gameChain, 3, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images));

    bool ok = true;
    auto check = [&](bool condition, const char* what) {
        std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
        ok &= condition;
    };
    check(offeredW == kNativeW / 2 && offeredH == kNativeH / 2, "ACE is offered the eye_scale size");
    check(GetPrivateProfileIntW(L"runtime", L"recommended_width", 0, runtimeInfo.c_str()) == kNativeW &&
              GetPrivateProfileIntW(L"runtime", L"recommended_height", 0, runtimeInfo.c_str()) == kNativeH,
          "the runtime's recommended size is reported for the launcher (SIM_QVFR_RUNTIME_INFO)");
    check(scaledAdopted && quad.outChain != XR_NULL_HANDLE && quad.appChain == gameChain,
          "output swapchain created for ACE's chain, scaled by ACE's own resolution setting");
    check(input.suggestedBindings == 2, "gaze binding added to ACE's eye gaze suggestion");
    check(input.suggestedActions.size() == 2 && input.suggestedActions[1] == realGaze,
          "only the second instance's gaze action is suggested (none left from the first instance)");
    check(XR_SUCCEEDED(attachResult) && input.attachedSets == 2, "gaze action set attached with ACE's");

    {  // ACE's xrSyncActions: the gaze set rides along with ACE's own.
        const XrActiveActionSet active{kGameSet, XR_NULL_PATH};
        XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        for (int i = 0; i < 3; ++i)
            layerSyncActions(nullptr, &sync);
        check(input.syncs == 3 && input.syncedSets == 2, "gaze action set synced with ACE's, once per ACE sync");
    }

    UINT pitch = 0;
    const double l = std::tan(kFullFov.angleLeft), r = std::tan(kFullFov.angleRight);
    const double u = std::tan(kFullFov.angleUp), d = std::tan(kFullFov.angleDown);
    const double ahead_u = -l / (r - l), ahead_v = u / (u - d);  // straight ahead in the eye's view

    // views4 with unequal views: periphery 50% of native, focus views 25% of the native eye size.
    // The layer must offer an eye of 0.75 x 0.5 native, compose outer = view e and focus = view e + 2
    // from wherever the layout puts them (never the unused rows), and without composition submit
    // views 0 and 1 at their own size.
    {
        experiment.gaze = false;
        experiment.views4 = experiment.views4Compose = true;
        experiment.views4Layout = views4_layout(0.5, 0.25);
        experiment.focusFraction = 0.35;
        experiment.feather = 0.0;
        {  // the first chain's adoption undone, as xrDestroySwapchain does
            std::lock_guard guard(quad.mutex);
            quad.compositor.shutdown();
            quad.appChain = quad.outChain = XR_NULL_HANDLE;
            quad.appImages.clear();
            quad.outImages.clear();
            quad.outDensity = {};
            quad.composed = quad.fallbacks = 0;
            quad.v4Composed = quad.v4FovValid = false;
        }
        layerEnumerateViewConfigurationViews(nullptr, 0, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &count, cfg);
        const uint32_t w4 = cfg[0].recommendedImageRectWidth, h4 = cfg[0].recommendedImageRectHeight;
        std::printf("     views4 offered %ux%u per eye\n", w4, h4);
        check(w4 == kNativeW * 3 / 4 && h4 == kNativeH / 2, "views4 offers outer + focus wide, the taller one high");
        // ACE scales what it was offered by its own resolution setting (x1.5 here).
        const uint32_t v4EyeW = w4 * 3 / 2, v4EyeH = h4 * 3 / 2;
        XrSwapchainCreateInfo v4ci = sci;
        v4ci.width = 2 * v4EyeW;
        v4ci.height = v4EyeH;
        XrSwapchain v4Chain = XR_NULL_HANDLE;
        layerCreateSwapchain(nullptr, &v4ci, &v4Chain);
        layerEnumerateSwapchainImages(v4Chain, 3, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images));
        check(quad.appChain == v4Chain && quad.outChain != XR_NULL_HANDLE, "views4 adopts ACE's four-view chain");

        int v4Errors = 0;
        for (int i = 0; i < 3; ++i)
            v4Errors += XR_FAILED(game_views4_frame(v4Chain, v4EyeW, v4EyeH)) ? 1 : 0;
        check(v4Errors == 0 && rt.violations == 0 && quad.composed == 3 && quad.fallbacks == 0,
              "views4: every frame composed, runtime rules held");
        check(rt.submittedChain == quad.outChain && rt.submittedViews[1].subImage.imageRect.extent.width ==
                                                        static_cast<int32_t>(kNativeW),
              "views4 submits the native-size output");
        FakeChain* v4Out = &output_chain(quad.outChain, "views4 pixels");
        const auto px4 = read_back(v4Out->images[rt.submittedImage].Get(), pitch);
        auto at4 = [&](int eye, double uu, double vv) {
            const UINT x = static_cast<UINT>((eye + uu) * kNativeW), y = static_cast<UINT>(vv * kNativeH);
            return &px4[y * pitch + x * 4];
        };
        // The focus box: focus_percent of the tangent extent, centred on the forward axis.
        const double hw = (r - l) * experiment.focusFraction / 2, hh = (u - d) * experiment.focusFraction / 2;
        const double boxL = (-hw - l) / (r - l), boxR = (hw - l) / (r - l);
        const double boxT = (u - hh) / (u - d), boxB = (u + hh) / (u - d);
        const uint8_t outerRgb[2][3] = {{255, 0, 0}, {0, 0, 255}}, focusRgb[2][3] = {{0, 255, 0}, {255, 255, 0}};
        for (int eye = 0; eye < 2; ++eye) {
            const struct {
                double uu, vv;
                bool focus;
                const char* where;
            } probes[] = {
                {0.03, 0.03, false, "top left"},           {0.98, 0.5, false, "right edge"},
                {0.02, 0.5, false, "left edge"},           {0.5, 0.98, false, "bottom edge"},
                {ahead_u, ahead_v, true, "box centre"},    {ahead_u, boxB - 0.02, true, "box bottom"},
                {boxL + 0.02, ahead_v, true, "box left"},  {boxR - 0.02, boxB - 0.02, true, "box bottom right"},
            };
            bool all = true;
            for (const auto& pr : probes) {
                const uint8_t* c = at4(eye, pr.uu, pr.vv);
                const uint8_t* want = pr.focus ? focusRgb[eye] : outerRgb[eye];
                const bool good = c[0] == want[0] && c[1] == want[1] && c[2] == want[2];
                if (!good)
                    std::printf("     eye %d %s (%.2f,%.2f) = %u,%u,%u, want %u,%u,%u\n", eye, pr.where, pr.uu, pr.vv, c[0],
                                c[1], c[2], want[0], want[1], want[2]);
                all &= good;
            }
            (void)boxT;
            check(all, eye ? "views4 eye 1: blue outer view, yellow focus view, no neighbour or unused rows"
                           : "views4 eye 0: red outer view, green focus view, no neighbour or unused rows");
        }

        // Headset-agnostic alignment: ACE renders a FOV other than the located one (vertically
        // asymmetric, and different every frame). The composition must use the frame's record (what
        // was rendered), submit the output with that FOV, and line the focus view up with the outer
        // view on both axes.
        {
            const float rendered[2][4] = {{-1.00f, 0.90f, 0.70f, -1.10f}, {-1.05f, 0.95f, 0.74f, -1.16f}};
            const struct {
                bool vertical;
                float split;
            } splits[] = {{true, 0.15f}, {false, -0.12f}};
            bool aligned = true, submittedRendered = true;
            for (int f = 0; f < 2; ++f) {
                Views4Frame frame{};
                for (int e = 0; e < 2; ++e) {
                    std::memcpy(frame.outerTan[e], rendered[f], sizeof(rendered[f]));
                    double hw, hh;
                    focus_extents(rendered[f], experiment.focusFraction, hw, hh);
                    const float focusTan[4] = {static_cast<float>(-hw), static_cast<float>(hw), static_cast<float>(hh),
                                               static_cast<float>(-hh)};
                    std::memcpy(frame.focusTan[e], focusTan, sizeof(focusTan));
                    frame.turn[e] = {0, 0, 0, 1};
                }
                const auto& sp = splits[f];
                if (XR_FAILED(game_views4_split_frame(v4Chain, v4EyeW, v4EyeH, frame, sp.vertical, sp.split)))
                    aligned = false;
                for (int e = 0; e < 2; ++e) {
                    const XrFovf& sub = rt.submittedViews[e].fov;
                    const float* t = rendered[f];
                    submittedRendered &= std::fabs(std::tan(sub.angleLeft) - t[0]) < 1e-4f &&
                                         std::fabs(std::tan(sub.angleRight) - t[1]) < 1e-4f &&
                                         std::fabs(std::tan(sub.angleUp) - t[2]) < 1e-4f &&
                                         std::fabs(std::tan(sub.angleDown) - t[3]) < 1e-4f;
                }
                const auto pxs = read_back(output_chain(quad.outChain, "views4 FOV pixels").images[rt.submittedImage].Get(), pitch);
                const float* t = rendered[f];
                auto colour = [&](int eye, double tx, double ty) {
                    const double uu = (tx - t[0]) / (t[1] - t[0]), vv = (t[2] - ty) / (t[2] - t[3]);
                    const UINT x = static_cast<UINT>((eye + uu) * kNativeW), y = static_cast<UINT>(vv * kNativeH);
                    return &pxs[y * pitch + x * 4];
                };
                constexpr double kStep = 0.08;
                for (int e = 0; e < 2; ++e) {
                    // (tangent x, tangent y, want): just before and after the split, inside the box
                    // (focus colours) and outside it (outer colours).
                    struct Probe {
                        double tx, ty;
                        uint8_t r, g, b;
                    };
                    const Probe vertical[] = {{sp.split - kStep, 0.0, 0, 255, 0},
                                              {sp.split + kStep, 0.0, 255, 255, 0},
                                              {sp.split - kStep, 0.55, 255, 0, 0},
                                              {sp.split + kStep, 0.55, 0, 0, 255}};
                    const Probe horizontal[] = {{0.0, sp.split + kStep, 0, 255, 0},
                                                {0.0, sp.split - kStep, 255, 255, 0},
                                                {-0.7, sp.split + kStep, 255, 0, 0},
                                                {-0.7, sp.split - kStep, 0, 0, 255}};
                    const Probe* list = sp.vertical ? vertical : horizontal;
                    for (int k = 0; k < 4; ++k) {
                        const Probe& pr = list[k];
                        const uint8_t* c = colour(e, pr.tx, pr.ty);
                        const bool good = c[0] == pr.r && c[1] == pr.g && c[2] == pr.b;
                        if (!good)
                            std::printf("     frame %d eye %d tangent (%.2f,%.2f) = %u,%u,%u, want %u,%u,%u\n", f, e, pr.tx,
                                        pr.ty, c[0], c[1], c[2], pr.r, pr.g, pr.b);
                        aligned &= good;
                    }
                }
            }
            check(submittedRendered, "views4 submits the output with the FOV ACE rendered, not the one it submitted");
            check(aligned, "views4 focus and outer views line up on both axes when ACE renders a FOV of its own");
        }

        // Without composition ACE's own image goes out: views 0 and 1 at their own size.
        experiment.views4Compose = false;
        game_views4_frame(v4Chain, v4EyeW, v4EyeH);
        const XrRect2Di& s0 = rt.submittedViews[0].subImage.imageRect;
        const XrRect2Di& s1 = rt.submittedViews[1].subImage.imageRect;
        std::printf("     views4 uncomposed rects %d,%d %dx%d and %d,%d %dx%d\n", s0.offset.x, s0.offset.y,
                    s0.extent.width, s0.extent.height, s1.offset.x, s1.offset.y, s1.extent.width, s1.extent.height);
        const ViewRect e1 = views4_rect(experiment.views4Layout, 1, static_cast<int>(2 * v4EyeW), static_cast<int>(v4EyeH));
        check(rt.submittedChain == v4Chain && s0.offset.x == 0 && s0.extent.width == e1.width &&
                  s1.offset.x == e1.left && s1.extent.width == e1.width && s1.extent.height == static_cast<int32_t>(v4EyeH) &&
                  e1.width == static_cast<int>(2 * v4EyeW) / 3,
              "views4 uncomposed: views 0 and 1 submitted at a third of the target each");

        // A compositor that cannot start (a shader that does not compile, say): no output chain, and ACE's
        // own image goes out, every frame, with nothing failing.
        experiment.views4Compose = true;
        {
            std::lock_guard guard(quad.mutex);
            quad.compositor.shutdown();
            quad.appChain = quad.outChain = XR_NULL_HANDLE;
            quad.appImages.clear();
            quad.outImages.clear();
            quad.composed = quad.fallbacks = 0;
            quad.v4Composed = quad.v4FovValid = false;
        }
        QuadCompositor::failInitialize = true;
        XrSwapchain broken = XR_NULL_HANDLE;
        layerCreateSwapchain(nullptr, &v4ci, &broken);
        layerEnumerateSwapchainImages(broken, 3, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images));
        int brokenErrors = 0;
        for (int i = 0; i < 3; ++i)
            brokenErrors += XR_FAILED(game_views4_frame(broken, v4EyeW, v4EyeH)) ? 1 : 0;
        QuadCompositor::failInitialize = false;
        check(quad.outChain == XR_NULL_HANDLE && brokenErrors == 0 && rt.violations == 0 && quad.composed == 0 &&
                  rt.submittedChain == broken,
              "views4 without a compositor: ACE's own image is submitted, nothing fails");

        // The helmet's pieces in their own head-locked layer, with the crop: the scene keeps the cropped FOV
        // ACE renders (so frame generation's depth and motion match it), the quad goes right after it, in VIEW
        // space, at the helmet's distance, its swapchain image released.
        {
            std::lock_guard guard(quad.mutex);
            quad.compositor.shutdown();
            quad.appChain = quad.outChain = XR_NULL_HANDLE;
            quad.appImages.clear();
            quad.outImages.clear();
            quad.composed = quad.fallbacks = 0;
            quad.v4Composed = quad.v4FovValid = false;
            for (int p = 0; p < 3; ++p)
                quad.helmetPiecesTried[p].clear();
        }
        const std::wstring brow = std::wstring(tempDir) + L"simqvfr-flow-top.png";
        write_file_png(brow);
        helmetSettings = HelmetSettings{};
        helmetSettings.on = true;
        helmetSettings.topImage = brow;
        helmetSettings.bottomImage = helmetSettings.visorImage = L"";
        helmetSettings.depth = 8;
        experiment.set_crop(fov_crop(20, 20, 0, 0));
        XrSwapchain helmeted = XR_NULL_HANDLE;
        layerCreateSwapchain(nullptr, &v4ci, &helmeted);
        layerEnumerateSwapchainImages(helmeted, 3, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images));
        int helmetErrors = 0;
        for (int i = 0; i < 4; ++i)
            helmetErrors += XR_FAILED(game_views4_frame(helmeted, v4EyeW, v4EyeH)) ? 1 : 0;
        const XrRect2Di& scene = rt.submittedViews[0].subImage.imageRect;
        const XrCompositionLayerQuad& hq = rt.submittedQuad;
        std::printf("     helmet: scene %dx%d (native %ux%u), %d quads from layer %d (scene %d), %.3f x %.3f m, %.3f m ahead\n",
                    scene.extent.width, scene.extent.height, kNativeW, kNativeH, rt.submittedQuads, rt.submittedQuadAt,
                    rt.submittedProjectionAt, hq.size.width, hq.size.height, -hq.pose.position.z);
        // At 8 cm it is still kHelmetFarM away (a nearer quad covers the game's menus and our overlay): one copy
        // per eye, 125 times the size of the 8 cm quad.
        check(helmetErrors == 0 && rt.violations == 0 && quad.helmetChain != XR_NULL_HANDLE &&
                  rt.submittedQuadAt == rt.submittedProjectionAt + 1 && rt.submittedQuads >= 2 &&
                  rt.submittedQuads % 2 == 0 && rt.submittedQuadsInRow == rt.submittedQuads &&
                  rt.submittedQuadEyes == ((1 << XR_EYE_VISIBILITY_LEFT) | (1 << XR_EYE_VISIBILITY_RIGHT)) &&
                  hq.subImage.swapchain == quad.helmetChain && hq.space == quad.helmetSpace &&
                  std::fabs(hq.pose.position.z + static_cast<float>(kHelmetFarM)) < 1e-3f &&
                  hq.size.width > 0.16f * static_cast<float>(kHelmetFarM / 0.08) &&
                  (hq.layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) &&
                  !(hq.layerFlags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT),
              "helmet: its own premultiplied quads over the scene, at 8 cm one per eye kept far");
        // ACE's target is 1.5x what it was offered, so its focus views (25% of the native width over 35% of the FOV)
        // carry 1.07 texels per native pixel: the output is 105% of the native eye (quad/output_density.h).
        check(std::fabs(quad.outDensity.scale - 1.05) < 1e-9 && quad.outDensity.eyeH >= static_cast<uint32_t>(kNativeH * 1.05),
              "output density: the output follows the focus views' texels (1.5x target: 105% of the native eye)");
        check(scene.extent.height == output_density_pixels(kNativeH, quad.outDensity.scale, 0.6, quad.outDensity.eyeH) &&
                  std::tan(rt.submittedViews[0].fov.angleUp) < std::tan(kFullFov.angleUp) - 0.01f,
              "helmet: the scene is submitted cropped, not over the whole eye");
        helmetSettings = HelmetSettings{};
        experiment.set_crop(FovCrop{});
        // Verify the stereo FOV policy through the shared projection and submission path.
        {
            const auto saved = next.GetInstanceProcAddr;
            next.GetInstanceProcAddr = nullptr;
            check(!fixed_stereo_fov(nullptr, 1, "Unknown"), "an unknown runtime without an FOV query keeps its default path");
            next.GetInstanceProcAddr = fakeProc;
            mutableFov = XR_TRUE;
            check(!fixed_stereo_fov(nullptr, 1, "SteamVR/OpenXR") && fixed_stereo_fov(nullptr, 1, "Oculus"),
                  "the runtime override applies to Oculus even when it reports a mutable FOV");
            mutableFov = XR_FALSE;
            experiment.fixedStereoFov = fixed_stereo_fov(nullptr, 1, "Test runtime");
            next.GetInstanceProcAddr = saved;
            check(experiment.fixedStereoFov, "a fixed stereo FOV requires padding for cropped views");
            const FovCrop launch = fov_crop(20, 20, 0, 0);
            experiment.set_crop(launch);
            // Record the cropped projection the renderer used for this frame.
            Views4Frame cropped{};
            for (int e = 0; e < 2; ++e) {
                fov_tangents(crop_fov(kFullFov, launch, e), cropped.outerTan[e]);
                const float focus[4] = {static_cast<float>(-hw), static_cast<float>(hw),
                                        static_cast<float>(hh), static_cast<float>(-hh)};
                std::memcpy(cropped.focusTan[e], focus, sizeof(focus));
                cropped.turn[e] = {0, 0, 0, 1};
            }
            views4_push_frame(cropped);
            const bool ok = XR_SUCCEEDED(game_views4_frame(helmeted, v4EyeW, v4EyeH));
            bool full = ok && rt.submittedChain == quad.outChain && !rt.violations &&
                        std::abs(quad.outDensity.scale - 1.05) < 1e-9;
            for (int e = 0; e < 2; ++e) {
                const auto& submitted = rt.submittedViews[e];
                full &= std::memcmp(&submitted.fov, &kFullFov, sizeof(kFullFov)) == 0 &&
                        submitted.subImage.imageRect.extent.height ==
                            output_density_pixels(kNativeH, 1.05, 1, quad.outDensity.eyeH) &&
                        quad.v4Fov[e].angleUp < kFullFov.angleUp && quad.v4Fov[e].angleDown > kFullFov.angleDown;
            }
            check(full, "the renderer sees the vertical crop and the runtime receives the original FOV and full height");
            const FovCrop off{};
            check(crop_waits(off, launch) && !crop_masks(shown_crop(off, launch), launch) &&
                      held_crop(off, launch, true).kept_height() == launch.kept_height(),
                  "disabling a held crop preserves the launch projection until restart");
            // Asymmetric projections expose swapped eyes or an outer crop applied on the same side of both eyes.
            rt.located[0] = {-0.9425f, 0.6981f, 0.7679f, -0.9599f};
            rt.located[1] = {-0.6981f, 0.9425f, 0.7679f, -0.9599f};
            const FovCrop topAndOuter = fov_crop(20, 0, 20, 0);
            experiment.set_crop(topAndOuter);
            // Capture this frame's extent before composition updates the density for the next frame.
            const int fullWidth = output_density_pixels(kNativeW, quad.outDensity.scale, 1, quad.outDensity.eyeW);
            const int fullHeight = output_density_pixels(kNativeH, quad.outDensity.scale, 1, quad.outDensity.eyeH);
            for (int e = 0; e < 2; ++e)
                fov_tangents(crop_fov(rt.located[e], topAndOuter, e), cropped.outerTan[e]);
            views4_push_frame(cropped);
            bool mirrored = XR_SUCCEEDED(game_views4_frame(helmeted, v4EyeW, v4EyeH)) &&
                            rt.submittedChain == quad.outChain && !rt.violations;
            for (int e = 0; e < 2; ++e) {
                const auto& submitted = rt.submittedViews[e];
                const XrFovf& seen = quad.v4Fov[e];
                mirrored &= std::memcmp(&submitted.fov, &rt.located[e], sizeof(XrFovf)) == 0 &&
                            submitted.subImage.imageRect.extent.width == fullWidth &&
                            submitted.subImage.imageRect.extent.height == fullHeight &&
                            std::abs(seen.angleUp - 0.4531f) < 0.0002f &&
                            std::abs(seen.angleDown + 0.9599f) < 0.0002f &&
                            std::abs((e ? seen.angleRight : -seen.angleLeft) - 0.7509f) < 0.0002f &&
                            std::abs((e ? -seen.angleLeft : seen.angleRight) - 0.6981f) < 0.0002f;
                rt.located[e] = kFullFov;
            }
            check(mirrored, "the outer crop mirrors across eyes and each eye retains its original projection");
            experiment.set_crop({});
            game_views4_frame(helmeted, v4EyeW, v4EyeH);
            check(!pad_stereo_crop(), "uncropped stereo views skip padding");
            experiment.fixedStereoFov = false;
        }

        DeleteFileW(brow.c_str());
    }
    // The pacing line: frames sorted by the display periods they took (a 22.5 ms frame is two of 11.1 ms).
    {
        pacing = Pacing{};
        pacing.periodMs = 11.1;
        pacing.interval = {11.0f, 22.5f, 22.0f, 33.4f, 50.0f};
        pacing.wait = {5.0f, 10.0f, 10.0f, 2.0f, 1.0f};
        report_pacing();
        std::string logged;
        if (FILE* f = _wfopen(logPath.c_str(), L"rb")) {
            char buffer[4096];
            for (size_t n; (n = fread(buffer, 1, sizeof(buffer), f)) > 0;)
                logged.append(buffer, n);
            fclose(f);
        }
        const size_t at = logged.rfind("views4 pacing:");
        const std::string line = at == std::string::npos ? "" : logged.substr(at, logged.find('\n', at) - at);
        std::printf("     %s\n", line.c_str());
        check(line.find("frames of 1/2/3/4+ display periods 1/2/1/1") != std::string::npos &&
                  line.find("display period 11.10 ms") != std::string::npos && pacing.interval.empty(),
              "pacing: frames counted by the display periods they took, then reset");
        check(line.find("frame time mean 27.78 ms, p95 50.00") != std::string::npos,
              "pacing: the mean frame time and its 95th percentile (any mode with measure: baseline=1 too)");
        // Varjo's half rate: the runtime gives a doubled period for a while; the budget stays the refresh's,
        // those frames are counted as half rate and their intervals as two periods each.
        pacing = Pacing{};
        constexpr XrDuration kRefresh = 11'111'111, kHalf = 2 * kRefresh;
        XrDuration steady = 0;
        for (int i = 0; i < 10; ++i)
            steady = pacing_waited(kRefresh);
        bool held = steady == kRefresh;
        for (int i = 0; i < 5; ++i)
            held = held && pacing_waited(kHalf) == kRefresh;
        check(held && pacing.slowFrames == 5 && pacing.sessionFrames == 15,
              "pacing: a doubled period from the runtime is not taken as the budget, and is counted");
        pacing.periodMs = static_cast<double>(kRefresh) / 1e6;
        pacing.interval = {11.1f, 11.1f, 22.2f, 22.2f};
        pacing.wait = {3.0f, 3.0f, 14.0f, 14.0f};
        report_pacing();
        std::string halfLogged;
        if (FILE* f = _wfopen(logPath.c_str(), L"rb")) {
            char buffer[4096];
            for (size_t n; (n = fread(buffer, 1, sizeof(buffer), f)) > 0;)
                halfLogged.append(buffer, n);
            fclose(f);
        }
        const size_t halfAt = halfLogged.rfind("views4 pacing: the runtime gave");
        const std::string halfLine =
            halfAt == std::string::npos ? "" : halfLogged.substr(halfAt, halfLogged.find('\n', halfAt) - halfAt);
        std::printf("     %s\n", halfLine.c_str());
        check(halfLine.find("5 of these frames a display period of up to 22.22 ms") != std::string::npos &&
                  halfLogged.find("display periods 2/2/0/0") != std::string::npos && summary.latePercent == 50 &&
                  std::fabs(summary.halfRatePercent - 100.0 / 3) < 0.1 && pacing.slowFrames == 0,
              "pacing: the half-rate frames logged and in the summary, late counted against the refresh");
        // A lasting change of the refresh is taken within two runs of waits.
        pacing = Pacing{};
        for (uint64_t i = 0; i < 3 * kCpuReportFrames; ++i)
            steady = pacing_waited(i < 10 ? kRefresh : kHalf);
        check(steady == kHalf, "pacing: a lasting longer period becomes the budget after two runs");
        pacing = Pacing{};
        // The load line: ACE's threads sampled (a second's worth), reported once, the window emptied.
        cpu_load_start();
        Sleep(1200);
        cpu_load_stop();  // no sample lands after the report
        report_load(22.2);
        std::string after;
        if (FILE* f = _wfopen(logPath.c_str(), L"rb")) {
            char buffer[4096];
            for (size_t n; (n = fread(buffer, 1, sizeof(buffer), f)) > 0;)
                after.append(buffer, n);
            fclose(f);
        }
        const size_t loadAt = after.rfind("views4 load:");
        const std::string load = loadAt == std::string::npos ? "" : after.substr(loadAt, after.find('\n', loadAt) - loadAt);
        std::printf("     %s\n", load.c_str());
        int left = 0;
        cpu_load_window(left);
        check(load.find("busiest game thread") != std::string::npos && load.find("GPU load unknown") != std::string::npos &&
                  left == 0,
              "load: the threads' line, the GPU unknown without its sampler; the window emptied");
    }
    {
        // Frame records: filled and composed in lockstep, each composition gets its own frame's record. Two
        // records filled and never composed (the focus lagging the eyes) put every composition two
        // frames behind; after a while of that the queue resyncs to the newest record.
        using namespace simqvfr;
        using namespace simqvfr::layer;
        const auto marked = [](float marker) {
            Views4Frame f{};
            f.outerTan[0][0] = marker;
            return f;
        };
        Views4Frame taken{};
        for (int i = 0; i < 200; ++i) {  // whatever earlier checks left: until a composition gets its own record
            views4_push_frame(marked(-1.0f - i));
            fakeGame.qvfr_take_frame(taken);
            if (taken.outerTan[0][0] == -1.0f - i)
                break;
        }
        bool lockstep = true;
        for (int i = 0; i < 200; ++i) {
            views4_push_frame(marked(1000.0f + i));
            fakeGame.qvfr_take_frame(taken);
            lockstep &= taken.outerTan[0][0] == 1000.0f + i;
        }
        check(lockstep, "frame records: filled and composed in lockstep, every composition gets its own frame's");
        views4_push_frame(marked(1.0f));  // filled, never composed
        views4_push_frame(marked(2.0f));
        int behindFrames = 0, firstOwn = -1;
        for (int i = 0; i < 200; ++i) {
            views4_push_frame(marked(5000.0f + i));
            fakeGame.qvfr_take_frame(taken);
            if (taken.outerTan[0][0] == 5000.0f + i) {
                if (firstOwn < 0)
                    firstOwn = i;
            } else if (firstOwn < 0 && taken.outerTan[0][0] == (i >= 2 ? 5000.0f + i - 2 : static_cast<float>(i + 1))) {
                ++behindFrames;
            }
        }
        std::printf("     two frames behind for %d compositions, own records from composition %d\n", behindFrames, firstOwn);
        check(firstOwn > 0 && firstOwn <= 100 && behindFrames == firstOwn,
              "frame records: two filled and never composed are made up within the drift window, not kept for good");
        bool stays = true;
        for (int i = 0; i < 200; ++i) {
            views4_push_frame(marked(9000.0f + i));
            fakeGame.qvfr_take_frame(taken);
            stays &= taken.outerTan[0][0] == 9000.0f + i;
        }
        check(stays, "frame records: in lockstep again afterwards");
    }
    {
        // The gaze thread (views4): ACE's xrLocateViews reads the latest gaze, the thread looks it up at its own
        // rate. Needs the gaze action attached and ACE syncing actions, as the quad frames above left it.
        bool ready;
        {
            std::lock_guard guard(gaze.mutex);
            ready = gaze.attached && gaze.appSyncs > 0;
        }
        check(ready, "gaze thread: the gaze action attached and ACE syncing (the precondition)");
        experiment.gazeThread = true;
        experiment.gazePollHz = 40;  // slow: lookups follow the thread's rate, not the calls
        const XrSpace base = reinterpret_cast<XrSpace>(0x200);
        XrVector3f d{};
        gaze_now(nullptr, base, 1000, d);  // starts the thread
        Sleep(100);
        // The counts are read around the calls; the thread looks up meanwhile at its own rate, however long the
        // calls take (the test's thread may lose its core to others under the full suite), a lookup in flight at
        // either end aside. The calls' own lookups are told apart by the thread they are made on.
        const auto t0 = std::chrono::steady_clock::now();
        uint64_t before;
        {
            std::lock_guard guard(gaze.mutex);
            before = gaze.queries;
        }
        const uint64_t ownBefore = ownSpaceLocates;
        bool got = true;
        for (int i = 0; i < 100; ++i)
            got &= gaze_now(nullptr, base, 1000 + i, d);
        const uint64_t own = ownSpaceLocates - ownBefore;
        uint64_t after;
        {
            std::lock_guard guard(gaze.mutex);
            after = gaze.queries;
        }
        const double callsMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const double len = std::sqrt(kGazeX * kGazeX + kGazeY * kGazeY + 1);
        std::printf("     gaze thread: %llu lookups during 100 calls (%.2f ms), %llu of them on the calls' thread, direction "
                    "%.3f,%.3f,%.3f\n",
                    static_cast<unsigned long long>(after - before), callsMs, static_cast<unsigned long long>(own), d.x,
                    d.y, d.z);
        check(got && std::abs(d.x - kGazeX / len) < 1e-3 && std::abs(d.y - kGazeY / len) < 1e-3,
              "gaze thread: xrLocateViews gets the tracked gaze the thread looked up");
        check(own == 0, "gaze thread: 100 xrLocateViews calls look nothing up themselves");
        check(after - before <= callsMs * experiment.gazePollHz / 1000 + 2,
              "gaze thread: the thread looks up at its own rate meanwhile, not the calls'");
        gaze_thread_stop();
        check(!gazeThread.thread.joinable(), "gaze thread: stops with the session");
        {  // A game that syncs for a moment and then stops for good (OpenComposite once it has found a controller).
            const XrSession session = reinterpret_cast<XrSession>(static_cast<uintptr_t>(0x5e5));
            const auto counts = [] {
                std::lock_guard guard(gaze.mutex);
                return std::pair{input.syncs, input.syncedSets};
            };
            const auto last_game_sync = [](int64_t msAgo, XrSessionState state) {
                std::lock_guard guard(gaze.mutex);
                gaze.appSyncQpc = qpc_now() - qpc_ms(msAgo);
                gaze.sessionState = state;
            };
            const XrActiveActionSet hands[2] = {{kGameSet, 1}, {kGameSet, 2}};
            XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
            sync.countActiveActionSets = 2;
            sync.activeActionSets = hands;
            layerSyncActions(session, &sync);
            last_game_sync(-60'000, XR_SESSION_STATE_FOCUSED);  // as if it went on syncing through the wait below
            const int syncing = counts().first;
            gaze_now(session, base, 3000, d);
            Sleep(150);
            check(counts().first == syncing, "gaze sync: the game syncing, the gaze thread adds none");
            last_game_sync(10'000, XR_SESSION_STATE_VISIBLE);
            Sleep(60);  // a lookup already past its check may still have seen the states above
            const int unfocused = counts().first;
            Sleep(100);
            check(counts().first == unfocused, "gaze sync: none by the layer while the session is not focused");
            last_game_sync(10'000, XR_SESSION_STATE_FOCUSED);
            for (int i = 0; i < 200 && counts().first < unfocused + 3; ++i)
                Sleep(10);
            check(counts().first >= unfocused + 3 && counts().second == 3,
                  "gaze sync: the game stopped, the gaze thread syncs on, the game's sets with the layer's");
            gaze_thread_stop();
            const bool threaded = experiment.gazeThread;
            experiment.gazeThread = false;
            const int direct = counts().first;
            gaze_now(session, base, 4000, d);
            check(counts().first == direct + 1, "gaze sync: the game stopped, the lookup without the thread syncs too");
            next.DestroyActionSet = [](XrActionSet) -> XrResult { return XR_SUCCESS; };
            layerDestroyActionSet(kGameSet);
            gaze_now(session, base, 5000, d);
            check(counts().first == direct + 2 && counts().second == 1,
                  "gaze sync: a set the game destroyed is left out");
            layerSyncActions(session, &sync);
            const int resumed = counts().first;
            gaze_now(session, base, 6000, d);
            check(counts().first == resumed && counts().second == 3,
                  "gaze sync: the game syncing again, the layer stops");
            experiment.gazeThread = threaded;
        }
        // ACE syncing no actions: no gaze thread (none runs then), gaze_now looks up inline. Checked with the thread
        // stopped: while it ran, its own lookups at 40 Hz fell inside this call's window (a fifth to a whole ms, the
        // runtime-info ini read) and counted as the call's, 3-7 in 300 calls under the full suite.
        {
            std::lock_guard guard(gaze.mutex);
            gaze.appSyncs = 0;
            before = gaze.queries;
        }
        const uint64_t ownInline = ownSpaceLocates, allInline = spaceLocates;
        gaze_now(nullptr, base, 2000, d);
        {
            std::lock_guard guard(gaze.mutex);
            after = gaze.queries;
        }
        std::printf("     gaze thread: without ACE syncing, %llu lookup counted, %llu xrLocateSpace (%llu on the calling "
                    "thread)\n",
                    static_cast<unsigned long long>(after - before),
                    static_cast<unsigned long long>(spaceLocates - allInline),
                    static_cast<unsigned long long>(ownSpaceLocates - ownInline));
        // With the gaze filter (or the trace) on, the lookup also locates the gaze against the layer's own VIEW space
        // (eye-in-head, quad/gaze_filter.h): two xrLocateSpace, both on the calling thread.
        const uint64_t wantLocates =
            (experiment.gazeFreezeMs > 0 || experiment.gazeJumpDeg > 0 || experiment.gazeTrace) ? 2 : 1;
        check(after - before == 1 && spaceLocates - allInline == wantLocates &&
                  ownSpaceLocates - ownInline == wantLocates &&
                  !gazeThread.thread.joinable(),
              "gaze thread: without ACE syncing actions, looked up inline as before (no thread started)");
    }
    replay_uncomposed_checks(check, logPath);
    {
        // The submission's trace (layer/submit_trace.cpp), under everything else: the compensator below is named, a
        // frame's shape is logged once with each layer's space (the game's LOCAL, our VIEW), a new shape again.
        layersBelow = "XR_APILAYER_MBUCCHIA_toolkit, XR_APILAYER_NOVENDOR_motion_compensation";
        static int tracedEnds = 0;  // a runtime of its own: the frames here carry no images for the fake's rules
        next.EndFrame = [](XrSession, const XrFrameEndInfo*) -> XrResult {
            ++tracedEnds;
            return XR_SUCCESS;
        };
        submit_trace_install();
        const XrSession traced = reinterpret_cast<XrSession>(static_cast<uintptr_t>(0x7ace));
        XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        spaceInfo.poseInReferenceSpace.orientation.w = 1;
        spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        XrSpace gameLocal = XR_NULL_HANDLE, ourView = XR_NULL_HANDLE;
        layerCreateReferenceSpace(traced, &spaceInfo, &gameLocal);  // the game's call, through the layer's hook
        spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        next.CreateReferenceSpace(traced, &spaceInfo, &ourView);  // the layer's own (the menu's, the overlay's)
        XrCompositionLayerProjectionView eyes[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                    {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
        XrCompositionLayerProjection scene{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        scene.space = gameLocal;
        scene.viewCount = 2;
        scene.views = eyes;
        XrCompositionLayerQuad panel{XR_TYPE_COMPOSITION_LAYER_QUAD};
        panel.space = ourView;
        panel.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        const XrCompositionLayerBaseHeader* both[] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&scene),
                                                      reinterpret_cast<const XrCompositionLayerBaseHeader*>(&panel)};
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.layers = both;
        end.layerCount = 2;
        bool passed = true;
        for (int frame = 0; frame < 3; ++frame) {
            end.layerCount = frame < 2 ? 2 : 1;  // the third without the panel: another shape
            passed = XR_SUCCEEDED(next.EndFrame(traced, &end)) && passed;
        }
        std::string logged;
        if (FILE* f = _wfopen(logPath.c_str(), L"rb")) {
            char buffer[4096];
            for (size_t n; (n = fread(buffer, 1, sizeof(buffer), f)) > 0;)
                logged.append(buffer, n);
            fclose(f);
        }
        const auto count = [&](const char* text) {
            size_t n = 0;
            for (size_t at = logged.find(text); at != std::string::npos; at = logged.find(text, at + 1))
                ++n;
            return n;
        };
        for (size_t at = logged.find("submitted:"); at != std::string::npos; at = logged.find("submitted:", at + 1))
            std::printf("     %s\n", logged.substr(at, logged.find_first_of("\r\n", at) - at).c_str());
        check(passed && tracedEnds == 3, "submit trace: every frame goes on below");
        check(count("motion compensation: layers below this one: [XR_APILAYER_NOVENDOR_motion_compensation]") == 1,
              "submit trace: the motion compensator below is named once, at the session's first frame");
        check(count("submitted: a new frame shape") == 2 && count("submitted: layer 1: quad for both eyes") == 1,
              "submit trace: a frame's shape is logged once, a new shape again");
        check(count("(LOCAL, the game's)") == 2 && count("(VIEW, ours)") == 1,
              "submit trace: the game's LOCAL space and our VIEW space told apart");
        submit_trace_session_ended();
    }
    DeleteFileW(logPath.c_str());
    std::printf("RESULT: %s\n", ok ? "pass" : "FAIL");
    return ok ? 0 : 1;
}
