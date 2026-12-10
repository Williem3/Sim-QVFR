// The clean streaming mirror (layer/mirror.h): the final-image tap on the game's side, and the mirror's own thread
// (device, window, Spout2 feed). Every log line starts "mirror:", so `findstr "mirror:"` on a session log shows its
// whole story: what it found, what it made, what failed and why, and every 30 s how it kept up.
#include "layer/mirror.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "log.h"
#include "quad/mirror_crop.h"
#include "quad/mirror_focus.h"
#include "quad/mirror_settings.h"
#include "layer/layer.h"
#include "layer/spout_sender.h"

namespace simqvfr::layer {

// views4.cpp (state.h's game adapter, whose name this file's own `game` would hide): marks this thread's D3D12 work as
// the layer's, so a mod hooking the game's command lists (ACE's replay) never records the mirror's copies as the game's.
void layer_gpu_scope(bool ours);

namespace {

using Microsoft::WRL::ComPtr;

// The mirror's D3D12 recording on the game's queue, inside the game's xrReleaseSwapchainImage, as the layer's own work.
struct OurGpuWork {
    OurGpuWork() { layer_gpu_scope(true); }
    ~OurGpuWork() { layer_gpu_scope(false); }
    OurGpuWork(const OurGpuWork&) = delete;
    OurGpuWork& operator=(const OurGpuWork&) = delete;
};

// Shared texture slots: copies waiting for their frame's xrEndFrame (frame generation: two threads' at once), the one
// the mirror is reading, and one to write.
constexpr uint32_t kSlots = 4;
constexpr int64_t kStatsMs = 30000;      // the periodic "kept up" lines
constexpr int64_t kSettingsMs = 500;     // [mirror] re-read
constexpr wchar_t kWindowClass[] = L"SimQvfrMirror";
constexpr wchar_t kWindowTitle[] = L"Sim-QVFR Mirror";
constexpr char kSpoutName[] = "Sim-QVFR";

// ---- formats ----

DXGI_FORMAT typeless_of(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default:
        return f;  // R11G11B10_FLOAT and others: no typeless family, shared as they are
    }
}

bool is_srgb(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

bool is_float(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT;
}

// ---- what the wrapped calls learn ----

struct ChainInfo {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // the view format the swapchain was made with
    uint32_t width = 0, height = 0, samples = 1, arraySize = 1, mips = 1;
    uint64_t usage = 0;
    uint32_t acquired = UINT32_MAX;            // the image index last acquired
    uint32_t released = UINT32_MAX;            // the image index last released (what an xrEndFrame shows)
    std::vector<void*> images;                 // ID3D11Texture2D* or ID3D12Resource*, the runtime's
    bool enumerated = false;
    bool focus = false;  // the layer's focus_layer chain (mirror_focus_chain): its quads are the focus, not a helmet's
};

// Where an eye's final image sat the last time a chain was submitted with it (the first projection layer the runtime
// got). With frame generation the eye alternates between chains (the layer's output for real frames, frame gen's own
// chain for the generated ones), each with its own rectangle, so each chain keeps its own.
struct EyeSub {
    XrRect2Di rect{};
    uint32_t arrayIndex = 0;
    XrFovf fov{};
    XrQuaternionf orientation[2]{};  // both eyes' (the crop's centre: the head's forward)
    uint64_t lastFrame = 0;          // the xrEndFrame (mirrorEndFrames) that last submitted this chain for the eye
};

// A chain submitted as the eye's final image within this many xrEndFrames is copied at its releases; one that hasn't
// been (a menu chain the game stopped submitting, but still renders into) isn't: its copies were never shown and cost
// a full-size GPU copy each (2026-12-09: 4106 copies for 2053 published). Frame generation alternates two chains, and
// a late real frame lets the generated chain show twice in a row, so 4 keeps both live; a chain that comes back after
// longer is copied at its xrEndFrame instead (D3D11), as a chain's first frame is.
constexpr uint64_t kCopyWindowFrames = 4;

struct Real {  // the runtime's functions the wrappers call
    PFN_xrCreateSwapchain CreateSwapchain = nullptr;
    PFN_xrDestroySwapchain DestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
} real;

// The focus layer (focus_layer=1: a second projection layer, focus_layer=2: a quad per eye) over the wanted eye's base,
// where it sat the last time a chain was submitted with it: its whole submitted rect is copied at the chain's release.
enum class FocusKind { Projection, Quad };
struct FocusSub {
    XrRect2Di rect{};
    uint32_t arrayIndex = 0;
    FocusKind kind = FocusKind::Projection;
    uint64_t lastFrame = 0;  // as EyeSub::lastFrame
};

std::mutex chainsMutex;  // chains, eyeSubs, focusSubs, focusPresent
std::map<XrSwapchain, ChainInfo> chains;
std::map<XrSwapchain, EyeSub> eyeSubs[2];
std::map<XrSwapchain, FocusSub> focusSubs;  // the wanted eye's focus chains (frame generation: real and generated)
bool focusPresent = false;  // the last xrEndFrame had a focus layer (mirror_focus_presence)
std::atomic<bool> focusEver{false};  // a focus layer was seen this session (until then releases skip its half)
uint64_t mirrorEndFrames = 0;  // xrEndFrame calls with a projection layer (under chainsMutex)
std::atomic<uint64_t> staleReleases{0};  // releases of an eye chain not submitted lately: not copied

// Read by the game's threads on every release: whether a copy is wanted at all (the mirror is on and has an output).
std::atomic<bool> wanted{false};
std::atomic<int> eyeWanted{0}, fovWanted{90};
std::atomic<bool> relogCrop{true};  // the next copy logs its crop (the source moved, or the session began)

// ---- shared between the game's side and the mirror thread ----

struct Published {  // under pubMutex
    uint32_t generation = 0;             // bumped whenever the slots are made again
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, viewFormat = DXGI_FORMAT_UNKNOWN;
    HANDLE slots[kSlots]{};
    HANDLE written = nullptr;            // the game's fence: value n = frame n submitted (its slot: `latest`)
    HANDLE readFence = nullptr;          // the mirror's fence (it makes it): value n = done reading frame n
    uint32_t readGeneration = 0;
    LUID adapter{};
    bool adapterKnown = false;
    const char* api = "none";
    // The focus slots (a pool of their own, made only once a focus layer is seen): grow-only as the base's.
    uint32_t focusGeneration = 0;
    uint32_t focusWidth = 0, focusHeight = 0;
    DXGI_FORMAT focusFormat = DXGI_FORMAT_UNKNOWN, focusViewFormat = DXGI_FORMAT_UNKNOWN;
    HANDLE focusSlots[kSlots]{};
};
std::mutex pubMutex;
Published pub;
// The newest frame submitted: its fence value << 8 | its slot.
std::atomic<uint64_t> latest{0};
std::atomic<uint32_t> slotSize[kSlots]{};  // the crop each slot holds: width << 16 | height (the slots may be larger)
HANDLE frameEvent = nullptr;  // set after each frame published
// The slot generation the mirror couldn't open on its device (0: none), base and focus: the game side then makes them
// once more in the other kind of format (typed <-> typeless, game_make_slots), and gives up after that.
std::atomic<uint32_t> slotsOpenFailed{0}, focusOpenFailed{0};

// What the frame in base slot i stacks over it (written at its xrEndFrame before the fence signal, every frame: a frame
// without a focus layer has hasFocus false, so a focus slot from before is never drawn). Geometry in the base eye's
// view (quad/mirror_focus.h); the mirror's psf reads it as constants.
struct FrameMeta {
    uint64_t value = 0;  // the frame (fence value) it describes
    bool hasFocus = false;
    FocusKind kind = FocusKind::Projection;
    uint32_t focusSlot = 0, focusGeneration = 0;
    uint32_t focusW = 0, focusH = 0;  // the focus view's submitted rect, copied whole into its slot's top left
    int blend = 0;                    // mirror_blend_mode
    MirrorTan crop;                   // the mirror crop's tangent box in the base eye
    float rotation[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // base eye -> focus view (Projection)
    MirrorTan focusTan;                               // the focus view's tangents (Projection)
    MirrorQuadInEye quad;                             // the quad in the base eye (Quad)
};
std::mutex metaMutex;
FrameMeta meta[kSlots];

// ---- the game's side ----

enum class Api { None, D3D11, D3D12 };

struct GameSide {  // under gameMutex (the game's release calls; session create and destroy)
    Api api = Api::None;
    ComPtr<ID3D11Device5> d11;
    ComPtr<ID3D11DeviceContext4> ctx;
    ComPtr<ID3D12Device> d12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocators[kSlots];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> copyFence;  // the layer's own: when a slot's allocator is free again
    uint64_t copyValue = 0, slotCopyValue[kSlots]{};
    // the slots
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, viewFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> t11[kSlots];
    ComPtr<ID3D12Resource> t12[kSlots];
    HANDLE handles[kSlots]{};
    ComPtr<ID3D11Fence> f11;
    ComPtr<ID3D12Fence> f12;
    HANDLE fenceHandle = nullptr;
    uint64_t value = 0;            // the last value signalled (frames published)
    uint64_t slotValue[kSlots]{};  // the frame each slot holds (0: none, or a copy not submitted)
    uint32_t nextSlot = 0;
    struct Pending {  // a copy made at a release, published at the xrEndFrame that submits that image
        uint32_t slot = 0, index = 0, arrayIndex = 0;
        XrRect2Di rect{};
        MirrorBox box{};   // the crop copied (base copies), in the rect
        MirrorFov fov{};   // the FOV it was cut for
    };
    std::map<XrSwapchain, Pending> pending;
    // The focus slots: the focus view's whole submitted rect per frame, paired with the base's at xrEndFrame.
    struct Focus {
        uint32_t width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, viewFormat = DXGI_FORMAT_UNKNOWN;
        ComPtr<ID3D11Texture2D> t11[kSlots];
        ComPtr<ID3D12Resource> t12[kSlots];
        HANDLE handles[kSlots]{};
        ComPtr<ID3D12CommandAllocator> allocators[kSlots];
        uint64_t slotCopyValue[kSlots]{};
        uint64_t slotValue[kSlots]{};  // the frame each holds (0: none, or a copy not attached)
        uint32_t nextSlot = 0;
        std::map<XrSwapchain, Pending> pending;
        uint32_t generation = 0, remakes = 0;
        bool broken = false, msaaLogged = false, flipped = false;
        uint64_t copies = 0, missed = 0;  // stats since the last line
    } focus;
    // the mirror's read fence, opened here
    uint32_t readGeneration = 0;
    ComPtr<ID3D11Fence> read11;
    ComPtr<ID3D12Fence> read12;
    bool broken = false;  // a creation failed: no more copies this session (logged once)
    uint32_t remakes = 0;  // slot creations this session (game_make_slots' guard)
    uint32_t generation = 0;  // pub.generation of the slots made
    // The mirror couldn't open the slots in the kind of format tried first (D3D12: typed, D3D11: typeless): the other
    // kind first now (once).
    bool flipped = false;
    bool msaaLogged = false, cropLogged = false;
    // stats since the last line
    uint64_t copies = 0, published = 0, dropped = 0, noSlot = 0;
    int64_t cpuTicks = 0, cpuMaxTicks = 0, statsAt = 0;
};
std::mutex gameMutex;
GameSide game;
// Outside this namespace `game` also names layer::game (state.h, the game adapter): code there uses this instead.
GameSide& game_side() { return game; }

// ---- the mirror thread ----

struct MirrorThread {
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    bool stop = false;
};
MirrorThread mt;

double ms_of(int64_t ticks) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1000.0 * static_cast<double>(ticks) / static_cast<double>(f.QuadPart);
}

// The two shared handles the game's side makes for a slot texture, logged as one line on failure.
const char* api_name(Api a) { return a == Api::D3D11 ? "D3D11" : a == Api::D3D12 ? "D3D12" : "none"; }

void close_handle(HANDLE& h) {
    if (h)
        CloseHandle(h);
    h = nullptr;
}

// Everything the slots hold (the caller holds gameMutex). The mirror thread reopens from the next generation.
void game_release_slots() {
    if (game.api == Api::D3D12 && game.copyFence && game.copyValue) {  // the GPU done with the last copy first
        if (game.copyFence->GetCompletedValue() < game.copyValue) {
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (done && SUCCEEDED(game.copyFence->SetEventOnCompletion(game.copyValue, done)))
                WaitForSingleObject(done, 1000);
            if (done)
                CloseHandle(done);
        }
    }
    for (uint32_t i = 0; i < kSlots; ++i) {
        game.t11[i].Reset();
        game.t12[i].Reset();
        close_handle(game.handles[i]);
        game.slotValue[i] = 0;
    }
    game.pending.clear();
    game.width = game.height = 0;
}

// The slots for a crop of `w` x `h` from an image of resource format `resource` (typed view `view`), made on the
// game's device and shared. Logged once made, and once if it fails (then the mirror stays off this session).
//
// The slots only grow: a crop that fits goes in their top left, its size published with the frame (slotSize). Two
// sources of different sizes in turn (LMU's menu: its own 1820x1461 eye chain and the layer's 5190-wide output, every
// frame) once made the slots again twice a frame, ~160 MB each time, until the game crashed (sqvfr-mirror2, 2026-12-08).
bool game_make_slots(uint32_t w, uint32_t h, DXGI_FORMAT resource, DXGI_FORMAT view) {
    if (w <= game.width && h <= game.height && game.viewFormat == view)
        return true;
    if (game.viewFormat == view) {  // grow to hold both
        w = std::max(w, game.width);
        h = std::max(h, game.height);
    }
    // A guard: slots made again and again (a format flipping between sources) would cost the game memory and time;
    // the mirror steps aside for the session instead.
    if (++game.remakes > 16) {
        logf("mirror: the shared slots were made %u times this session (the sources keep changing: last %ux%u format "
             "%d): the mirror is off for the rest of this session, the game untouched",
             game.remakes - 1, w, h, static_cast<int>(view));
        game.broken = true;
        return false;
    }
    game_release_slots();
    const DXGI_FORMAT family = typeless_of(resource != DXGI_FORMAT_UNKNOWN ? resource : view);
    DXGI_FORMAT made = family;
    HRESULT hr = E_FAIL;
    // D3D11: typeless first (some drivers share only typed textures: then typed). D3D12: typed first: a TYPELESS D3D12
    // shared texture never opens on a D3D11 device (OpenSharedResource1 E_INVALIDARG on an RTX 5070 Ti and on WARP,
    // tests/mirror_share_test.cpp; ACE's first run, 2026-12-09), and D3D12 copies between formats of one typeless group.
    const bool typedFirst = (game.api == Api::D3D12) != game.flipped;
    for (int attempt = 0; attempt < 2; ++attempt) {
        made = (attempt == 0) != typedFirst ? family : view;
        hr = S_OK;
        for (uint32_t i = 0; i < kSlots && SUCCEEDED(hr); ++i) {
            if (game.api == Api::D3D11) {
                D3D11_TEXTURE2D_DESC d{};
                d.Width = w;
                d.Height = h;
                d.MipLevels = d.ArraySize = 1;
                d.Format = made;
                d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_DEFAULT;
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                hr = game.d11->CreateTexture2D(&d, nullptr, &game.t11[i]);
                ComPtr<IDXGIResource1> shared;
                if (SUCCEEDED(hr))
                    hr = game.t11[i].As(&shared);
                if (SUCCEEDED(hr))
                    hr = shared->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                    nullptr, &game.handles[i]);
            } else {
                D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width = w;
                d.Height = h;
                d.DepthOrArraySize = d.MipLevels = 1;
                d.Format = made;
                d.SampleDesc.Count = 1;
                d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                hr = game.d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON,
                                                       nullptr, IID_PPV_ARGS(&game.t12[i]));
                if (SUCCEEDED(hr))
                    hr = game.d12->CreateSharedHandle(game.t12[i].Get(), nullptr, GENERIC_ALL, nullptr,
                                                      &game.handles[i]);
            }
        }
        if (SUCCEEDED(hr))
            break;
        game_release_slots();
        if (made == family && family == view)
            break;
    }
    if (FAILED(hr)) {
        logf("mirror: the shared slots (%ux%u, format %d or %d) couldn't be made on the game's %s device "
             "(0x%08lx): no mirror this session",
             w, h, static_cast<int>(family), static_cast<int>(view), api_name(game.api), static_cast<unsigned long>(hr));
        game.broken = true;
        return false;
    }
    game.width = w;
    game.height = h;
    game.format = made;
    game.viewFormat = view;
    {
        std::lock_guard guard(pubMutex);
        game.generation = ++pub.generation;
        pub.width = w;
        pub.height = h;
        pub.format = made;
        pub.viewFormat = view;
        for (uint32_t i = 0; i < kSlots; ++i)
            pub.slots[i] = game.handles[i];
        pub.written = game.fenceHandle;
    }
    logf("mirror: %u shared slots %ux%u (format %d %s, shown as %d) made on the game's %s device (generation %u)", kSlots,
         w, h, static_cast<int>(made), made == view ? "typed" : "typeless", static_cast<int>(view), api_name(game.api),
         game.generation);
    return true;
}

// The mirror couldn't open the slots it was given (slotsOpenFailed / focusOpenFailed holds their generation): they are
// made again once in the other kind of format (typed <-> typeless), the next copy making them; a second failure turns
// that pool off for the session (the base: no mirror; the focus: the periphery only). The caller holds gameMutex.
// False: give up.
bool game_reopen_check(std::atomic<uint32_t>& failed, uint32_t generation, bool& flipped, uint32_t& width, bool& broken,
                       const char* what) {
    const uint32_t g = failed.load(std::memory_order_relaxed);
    if (!g || g != generation)
        return true;
    if (flipped) {
        logf("mirror: the mirror's device couldn't open the %s in either kind of format (typed or typeless): %s this "
             "session",
             what, std::strcmp(what, "focus slots") == 0 ? "the periphery only" : "no mirror");
        broken = true;
        return false;
    }
    flipped = true;
    width = 0;  // made again at this copy
    logf("mirror: the mirror's device couldn't open the %s (generation %u): made again in the other kind of format "
         "(typed <-> typeless), once",
         what, g);
    return true;
}

// The game's device and its shared fence, at session start. False (logged): no mirror this session.
bool game_start(const XrBaseInStructure* binding) {
    HRESULT hr = E_FAIL;
    LUID adapter{};
    if (binding && binding->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) {
        ID3D11Device* device = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(binding)->device;
        game.api = Api::D3D11;
        hr = device->QueryInterface(IID_PPV_ARGS(&game.d11));
        if (FAILED(hr)) {
            logf("mirror: the game's D3D11 device has no ID3D11Device5 (0x%08lx; Windows 10 1703 or later needed): "
                 "no mirror",
                 static_cast<unsigned long>(hr));
            return false;
        }
        ComPtr<ID3D11DeviceContext> immediate;
        game.d11->GetImmediateContext(&immediate);
        hr = immediate.As(&game.ctx);
        if (SUCCEEDED(hr))
            hr = game.d11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&game.f11));
        if (SUCCEEDED(hr))
            hr = game.f11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &game.fenceHandle);
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> a;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&a)) &&
            SUCCEEDED(a->GetDesc(&desc)))
            adapter = desc.AdapterLuid;
    } else if (binding && binding->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) {
        const auto* b = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(binding);
        game.api = Api::D3D12;
        game.d12 = b->device;
        game.queue = b->queue;
        const D3D12_COMMAND_LIST_TYPE type = game.queue->GetDesc().Type;
        if (type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            logf("mirror: the game's D3D12 queue is type %d, not a direct queue: no mirror", static_cast<int>(type));
            return false;
        }
        hr = S_OK;
        for (uint32_t i = 0; i < kSlots && SUCCEEDED(hr); ++i)
            hr = game.d12->CreateCommandAllocator(type, IID_PPV_ARGS(&game.allocators[i]));
        if (SUCCEEDED(hr))
            hr = game.d12->CreateCommandList(0, type, game.allocators[0].Get(), nullptr, IID_PPV_ARGS(&game.list));
        if (SUCCEEDED(hr))
            hr = game.list->Close();
        if (SUCCEEDED(hr))
            hr = game.d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&game.copyFence));
        if (SUCCEEDED(hr))
            hr = game.d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&game.f12));
        if (SUCCEEDED(hr))
            hr = game.d12->CreateSharedHandle(game.f12.Get(), nullptr, GENERIC_ALL, nullptr, &game.fenceHandle);
        adapter = game.d12->GetAdapterLuid();
    } else {
        logf("mirror: the game's graphics binding (type %d) isn't D3D11 or D3D12: no mirror this session "
             "(Vulkan comes later)",
             binding ? static_cast<int>(binding->type) : 0);
        return false;
    }
    if (FAILED(hr)) {
        logf("mirror: the %s copy kit (fence, command list) failed (0x%08lx): no mirror", api_name(game.api),
             static_cast<unsigned long>(hr));
        return false;
    }
    std::lock_guard guard(pubMutex);
    pub.adapter = adapter;
    pub.adapterKnown = true;
    pub.api = api_name(game.api);
    pub.written = game.fenceHandle;
    return true;
}

// The mirror's read fence opened on the game's device, when the mirror thread has made a new one.
void game_open_read_fence() {
    uint32_t generation;
    HANDLE handle;
    {
        std::lock_guard guard(pubMutex);
        generation = pub.readGeneration;
        handle = pub.readFence;
    }
    if (generation == game.readGeneration)
        return;
    game.readGeneration = generation;
    game.read11.Reset();
    game.read12.Reset();
    if (!handle)
        return;
    const HRESULT hr = game.api == Api::D3D11 ? game.d11->OpenSharedFence(handle, IID_PPV_ARGS(&game.read11))
                                              : game.d12->OpenSharedHandle(handle, IID_PPV_ARGS(&game.read12));
    if (FAILED(hr))
        logf("mirror: the mirror's read fence couldn't be opened on the game's device (0x%08lx): copies go on "
             "without it (a rare torn mirror frame possible)",
             static_cast<unsigned long>(hr));
}

uint64_t game_read_done() {
    if (game.read11)
        return game.read11->GetCompletedValue();
    if (game.read12)
        return game.read12->GetCompletedValue();
    return UINT64_MAX;  // no read fence: nothing to wait for
}

void game_stats(int64_t now) {
    if (!game.statsAt) {
        game.statsAt = now;
        return;
    }
    if (now - game.statsAt < qpc_ms(kStatsMs))
        return;
    logf("mirror: game side, last %.0f s: %llu copies at release, %llu published (submitted as the eye's final image), "
         "%llu dropped (released but not what the frame submitted), %llu skipped (no free slot: the mirror behind), "
         "%llu not copied (a chain not submitted in the last %llu frames); copy CPU avg %.3f ms, max %.3f ms; "
         "%llu focus copies, %llu focus missed (a frame with a focus layer published with the periphery only)",
         ms_of(now - game.statsAt) / 1000.0, static_cast<unsigned long long>(game.copies),
         static_cast<unsigned long long>(game.published), static_cast<unsigned long long>(game.dropped),
         static_cast<unsigned long long>(game.noSlot),
         static_cast<unsigned long long>(staleReleases.exchange(0, std::memory_order_relaxed)),
         static_cast<unsigned long long>(kCopyWindowFrames),
         game.copies ? ms_of(game.cpuTicks) / static_cast<double>(game.copies) : 0.0, ms_of(game.cpuMaxTicks),
         static_cast<unsigned long long>(game.focus.copies), static_cast<unsigned long long>(game.focus.missed));
    game.copies = game.published = game.dropped = game.noSlot = 0;
    game.focus.copies = game.focus.missed = 0;
    game.cpuTicks = game.cpuMaxTicks = 0;
    game.statsAt = now;
}

// A slot to copy into for `chain` (the caller holds gameMutex), or kSlots if none is free. Free: no other chain's copy
// waiting in it, the mirror done reading the frame it held (or that frame long superseded: the mirror reads only the
// newest), and on D3D12 its command allocator back from the GPU. The game never waits for one.
uint32_t game_free_slot(XrSwapchain chain) {
    const uint64_t readDone = game_read_done();
    for (uint32_t tries = 0; tries < kSlots; ++tries) {
        const uint32_t slot = (game.nextSlot + tries) % kSlots;
        bool held = false;
        for (const auto& [c, p] : game.pending)
            held |= c != chain && p.slot == slot;
        if (held)
            continue;
        const uint64_t v = game.slotValue[slot];
        if (v && readDone < v && v + kSlots - 1 > game.value)
            continue;
        if (game.api == Api::D3D12 && game.copyFence->GetCompletedValue() < game.slotCopyValue[slot])
            continue;
        game.nextSlot = (slot + 1) % kSlots;
        return slot;
    }
    return kSlots;
}

// The release wrapper, before the runtime gets the image back: if `chain` has held the wanted eye's final image,
// copy that crop of image `index` (the one being released) into a free slot. It's published only if the xrEndFrame that
// follows submits this very image at this place (game_publish); a release that isn't submitted (frame gen letting an
// image go unused) is dropped. D3D11 also copies at xrEndFrame when the place changed (mirror_end_frame).
void game_copy(XrSwapchain chain, uint32_t index) {
    const int eye = eyeWanted.load(std::memory_order_relaxed);
    EyeSub sub;
    ChainInfo info;
    void* image = nullptr;
    {
        std::lock_guard guard(chainsMutex);
        auto where = eyeSubs[eye].find(chain);
        auto it = chains.find(chain);
        if (where == eyeSubs[eye].end() || it == chains.end() || index == UINT32_MAX)
            return;
        if (where->second.lastFrame + kCopyWindowFrames < mirrorEndFrames) {
            staleReleases.fetch_add(1, std::memory_order_relaxed);
            return;  // not submitted lately: this image wouldn't be shown
        }
        ChainInfo& c = it->second;
        if (!c.enumerated) {
            c.enumerated = true;
            uint32_t count = 0;
            if (XR_SUCCEEDED(real.EnumerateSwapchainImages(chain, 0, &count, nullptr)) && count) {
                if (game.api == Api::D3D11) {
                    std::vector<XrSwapchainImageD3D11KHR> list(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
                    if (XR_SUCCEEDED(real.EnumerateSwapchainImages(
                            chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(list.data()))))
                        for (auto& i : list)
                            c.images.push_back(i.texture);
                } else {
                    std::vector<XrSwapchainImageD3D12KHR> list(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
                    if (XR_SUCCEEDED(real.EnumerateSwapchainImages(
                            chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(list.data()))))
                        for (auto& i : list)
                            c.images.push_back(i.texture);
                }
            }
            logf("mirror: source chain %p: %ux%u, %u images, format %d, %u samples, array %u, usage 0x%llx",
                 static_cast<void*>(chain), c.width, c.height, static_cast<unsigned>(c.images.size()),
                 static_cast<int>(c.format), c.samples, c.arraySize, static_cast<unsigned long long>(c.usage));
        }
        if (index >= c.images.size())
            return;
        image = c.images[index];
        info.format = c.format;
        info.samples = c.samples;
        info.mips = c.mips;
        info.acquired = index;
        sub = where->second;
    }
    std::lock_guard guard(gameMutex);
    if (game.broken || game.api == Api::None || !image)
        return;
    if (info.samples > 1) {
        if (!game.msaaLogged)
            logf("mirror: the final image's swapchain is multisampled (%u samples): not mirrored yet", info.samples);
        game.msaaLogged = true;
        return;
    }
    const int64_t start = qpc_now();
    const XrRect2Di& rect = sub.rect;
    const XrFovf& fov = sub.fov;
    float tx = 0, ty = 0;
    auto q = [](const XrQuaternionf& o) { return MirrorQuat{o.x, o.y, o.z, o.w}; };
    if (!mirror_forward_in_eye(q(sub.orientation[eye]), q(sub.orientation[0]), q(sub.orientation[1]), tx, ty))
        tx = ty = 0;
    const MirrorFov f{fov.angleLeft, fov.angleRight, fov.angleUp, fov.angleDown};
    const MirrorBox box = mirror_crop(f, static_cast<uint32_t>(rect.extent.width),
                                      static_cast<uint32_t>(rect.extent.height), tx, ty,
                                      fovWanted.load(std::memory_order_relaxed), 16, 9);
    if (!box.ok()) {
        if (!game.cropLogged)
            logf("mirror: no crop fits: eye rect %dx%d, FOV L%.1f R%.1f U%.1f D%.1f deg, centre %.3f,%.3f",
                 rect.extent.width, rect.extent.height, fov.angleLeft * 57.2958f, fov.angleRight * 57.2958f,
                 fov.angleUp * 57.2958f, fov.angleDown * 57.2958f, tx, ty);
        game.cropLogged = true;
        return;
    }
    DXGI_FORMAT resourceFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t mips = info.mips;
    if (game.api == Api::D3D11) {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(image)->GetDesc(&d);
        resourceFormat = d.Format;
        mips = d.MipLevels;
    } else {
        const D3D12_RESOURCE_DESC d = static_cast<ID3D12Resource*>(image)->GetDesc();
        resourceFormat = d.Format;
        mips = d.MipLevels;
    }
    if (relogCrop.exchange(false))
        logf("mirror: eye %s from chain %p: rect %d,%d %dx%d array %u, image format %d (view %d), FOV L%.1f R%.1f U%.1f "
             "D%.1f deg, head forward at %.3f,%.3f in the eye: crop %ux%u at %d,%d (%d deg, 16:9)",
             eye ? "right" : "left", static_cast<void*>(chain), rect.offset.x, rect.offset.y, rect.extent.width,
             rect.extent.height, sub.arrayIndex, static_cast<int>(resourceFormat), static_cast<int>(info.format),
             fov.angleLeft * 57.2958f, fov.angleRight * 57.2958f, fov.angleUp * 57.2958f, fov.angleDown * 57.2958f, tx,
             ty, box.width, box.height, box.x, box.y, fovWanted.load());
    if (!game_reopen_check(slotsOpenFailed, game.generation, game.flipped, game.width, game.broken, "shared slots") ||
        !game_make_slots(box.width, box.height, resourceFormat, info.format))
        return;
    game_open_read_fence();
    const uint32_t slot = game_free_slot(chain);
    if (slot >= kSlots) {
        game.pending.erase(chain);
        ++game.noSlot;
        game_stats(qpc_now());
        return;
    }
    const UINT srcSub = sub.arrayIndex * mips;  // mip 0 of that array slice
    const int32_t left = rect.offset.x + box.x, top = rect.offset.y + box.y;
    if (game.api == Api::D3D11) {
        const D3D11_BOX b{static_cast<UINT>(left), static_cast<UINT>(top), 0, static_cast<UINT>(left) + box.width,
                          static_cast<UINT>(top) + box.height, 1};
        game.ctx->CopySubresourceRegion(game.t11[slot].Get(), 0, 0, 0, 0, static_cast<ID3D11Texture2D*>(image),
                                        srcSub, &b);
    } else {
        const OurGpuWork ours;  // barriers, copy, Close and Execute: never the game's (ACE's replay hooks)
        auto* src = static_cast<ID3D12Resource*>(image);
        ID3D12CommandAllocator* allocator = game.allocators[slot].Get();
        allocator->Reset();
        game.list->Reset(allocator, nullptr);
        D3D12_RESOURCE_BARRIER to[2]{};
        to[0].Type = to[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to[0].Transition = {src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
        to[1].Transition = {game.t12[slot].Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        game.list->ResourceBarrier(2, to);
        D3D12_TEXTURE_COPY_LOCATION dst{game.t12[slot].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        from.SubresourceIndex = srcSub;
        const D3D12_BOX b{static_cast<UINT>(left), static_cast<UINT>(top), 0, static_cast<UINT>(left) + box.width,
                          static_cast<UINT>(top) + box.height, 1};
        game.list->CopyTextureRegion(&dst, 0, 0, 0, &from, &b);
        std::swap(to[0].Transition.StateBefore, to[0].Transition.StateAfter);
        std::swap(to[1].Transition.StateBefore, to[1].Transition.StateAfter);
        game.list->ResourceBarrier(2, to);
        game.list->Close();
        ID3D12CommandList* lists[] = {game.list.Get()};
        game.queue->ExecuteCommandLists(1, lists);
        game.queue->Signal(game.copyFence.Get(), ++game.copyValue);
        game.slotCopyValue[slot] = game.copyValue;
    }
    game.slotValue[slot] = 0;  // holds a copy not yet submitted
    slotSize[slot].store(box.width << 16 | box.height, std::memory_order_relaxed);
    game.pending[chain] = {slot, info.acquired, sub.arrayIndex, rect, box, f};
    const int64_t end = qpc_now();
    ++game.copies;
    game.cpuTicks += end - start;
    game.cpuMaxTicks = std::max(game.cpuMaxTicks, end - start);
    game_stats(end);
}

// ---- the focus layer, on the game's side ----

// The focus slots' textures freed (the caller holds gameMutex), the GPU done with their copies first (D3D12).
void game_release_focus_slots() {
    GameSide::Focus& f = game.focus;
    if (game.api == Api::D3D12 && game.copyFence && game.copyValue &&
        game.copyFence->GetCompletedValue() < game.copyValue) {
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (done && SUCCEEDED(game.copyFence->SetEventOnCompletion(game.copyValue, done)))
            WaitForSingleObject(done, 1000);
        if (done)
            CloseHandle(done);
    }
    for (uint32_t i = 0; i < kSlots; ++i) {
        f.t11[i].Reset();
        f.t12[i].Reset();
        close_handle(f.handles[i]);
        f.slotValue[i] = 0;
    }
    f.pending.clear();
    f.width = f.height = 0;
}

// The focus slots for a whole focus rect of `w` x `h` (resource format `resource`, view `view`), as game_make_slots
// makes the base's: grow-only, shared, the same guard against making them again and again. A failure turns the focus
// off for the session (logged); the base mirror goes on.
bool game_make_focus_slots(uint32_t w, uint32_t h, DXGI_FORMAT resource, DXGI_FORMAT view) {
    GameSide::Focus& f = game.focus;
    if (w <= f.width && h <= f.height && f.viewFormat == view)
        return true;
    if (f.viewFormat == view) {
        w = std::max(w, f.width);
        h = std::max(h, f.height);
    }
    if (++f.remakes > 16) {
        logf("mirror: the focus slots were made %u times this session (last %ux%u format %d): the mirror shows the "
             "periphery only for the rest of this session",
             f.remakes - 1, w, h, static_cast<int>(view));
        f.broken = true;
        return false;
    }
    game_release_focus_slots();
    HRESULT hr = S_OK;
    if (game.api == Api::D3D12)
        for (uint32_t i = 0; i < kSlots && SUCCEEDED(hr); ++i)
            if (!f.allocators[i])
                hr = game.d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.allocators[i]));
    const DXGI_FORMAT family = typeless_of(resource != DXGI_FORMAT_UNKNOWN ? resource : view);
    DXGI_FORMAT made = family;
    const bool typedFirst = (game.api == Api::D3D12) != f.flipped;  // as game_make_slots
    const HRESULT kitHr = hr;
    for (int attempt = 0; attempt < 2 && SUCCEEDED(kitHr); ++attempt) {
        made = (attempt == 0) != typedFirst ? family : view;
        hr = S_OK;
        for (uint32_t i = 0; i < kSlots && SUCCEEDED(hr); ++i) {
            if (game.api == Api::D3D11) {
                D3D11_TEXTURE2D_DESC d{};
                d.Width = w;
                d.Height = h;
                d.MipLevels = d.ArraySize = 1;
                d.Format = made;
                d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_DEFAULT;
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                hr = game.d11->CreateTexture2D(&d, nullptr, &f.t11[i]);
                ComPtr<IDXGIResource1> shared;
                if (SUCCEEDED(hr))
                    hr = f.t11[i].As(&shared);
                if (SUCCEEDED(hr))
                    hr = shared->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                    nullptr, &f.handles[i]);
            } else {
                D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width = w;
                d.Height = h;
                d.DepthOrArraySize = d.MipLevels = 1;
                d.Format = made;
                d.SampleDesc.Count = 1;
                d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                hr = game.d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON,
                                                       nullptr, IID_PPV_ARGS(&f.t12[i]));
                if (SUCCEEDED(hr))
                    hr = game.d12->CreateSharedHandle(f.t12[i].Get(), nullptr, GENERIC_ALL, nullptr, &f.handles[i]);
            }
        }
        if (SUCCEEDED(hr))
            break;
        game_release_focus_slots();
        if (made == family && family == view)
            break;
    }
    if (FAILED(hr)) {
        logf("mirror: the focus slots (%ux%u, format %d or %d) couldn't be made on the game's %s device (0x%08lx): the "
             "mirror shows the periphery only this session",
             w, h, static_cast<int>(family), static_cast<int>(view), api_name(game.api), static_cast<unsigned long>(hr));
        f.broken = true;
        return false;
    }
    f.width = w;
    f.height = h;
    f.format = made;
    f.viewFormat = view;
    ++f.generation;
    {
        std::lock_guard guard(pubMutex);
        pub.focusGeneration = f.generation;
        pub.focusWidth = w;
        pub.focusHeight = h;
        pub.focusFormat = made;
        pub.focusViewFormat = view;
        for (uint32_t i = 0; i < kSlots; ++i)
            pub.focusSlots[i] = f.handles[i];
    }
    logf("mirror: %u focus slots %ux%u (format %d %s, shown as %d) made on the game's %s device (generation %u)", kSlots,
         w, h, static_cast<int>(made), made == view ? "typed" : "typeless", static_cast<int>(view), api_name(game.api),
         f.generation);
    return true;
}

// A focus slot to copy into for `chain` (the caller holds gameMutex), or kSlots if none is free: as game_free_slot.
uint32_t game_free_focus_slot(XrSwapchain chain) {
    GameSide::Focus& f = game.focus;
    const uint64_t readDone = game_read_done();
    for (uint32_t tries = 0; tries < kSlots; ++tries) {
        const uint32_t slot = (f.nextSlot + tries) % kSlots;
        bool held = false;
        for (const auto& [c, p] : f.pending)
            held |= c != chain && p.slot == slot;
        if (held)
            continue;
        const uint64_t v = f.slotValue[slot];
        if (v && readDone < v && v + kSlots - 1 > game.value)
            continue;
        if (game.api == Api::D3D12 && game.copyFence->GetCompletedValue() < f.slotCopyValue[slot])
            continue;
        f.nextSlot = (slot + 1) % kSlots;
        return slot;
    }
    return kSlots;
}

// The release wrapper's focus half: if `chain` has held the wanted eye's focus view lately, its WHOLE submitted rect of
// image `index` is copied into a free focus slot's top left (the same commands and barriers as the base's copy). It is
// attached to the frame whose xrEndFrame submits this very image at this place (game_publish), else dropped.
void game_copy_focus(XrSwapchain chain, uint32_t index) {
    FocusSub sub;
    void* image = nullptr;
    uint32_t samples = 1, viewFormat = 0;
    {
        std::lock_guard guard(chainsMutex);
        auto where = focusSubs.find(chain);
        auto it = chains.find(chain);
        if (where == focusSubs.end() || it == chains.end() || index == UINT32_MAX)
            return;
        if (where->second.lastFrame + kCopyWindowFrames < mirrorEndFrames)
            return;  // not submitted lately
        ChainInfo& c = it->second;
        if (!c.enumerated) {
            c.enumerated = true;
            uint32_t count = 0;
            if (XR_SUCCEEDED(real.EnumerateSwapchainImages(chain, 0, &count, nullptr)) && count) {
                if (game.api == Api::D3D11) {
                    std::vector<XrSwapchainImageD3D11KHR> list(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
                    if (XR_SUCCEEDED(real.EnumerateSwapchainImages(
                            chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(list.data()))))
                        for (auto& i : list)
                            c.images.push_back(i.texture);
                } else {
                    std::vector<XrSwapchainImageD3D12KHR> list(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
                    if (XR_SUCCEEDED(real.EnumerateSwapchainImages(
                            chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(list.data()))))
                        for (auto& i : list)
                            c.images.push_back(i.texture);
                }
            }
            logf("mirror: focus source chain %p: %ux%u, %u images, format %d, %u samples, array %u",
                 static_cast<void*>(chain), c.width, c.height, static_cast<unsigned>(c.images.size()),
                 static_cast<int>(c.format), c.samples, c.arraySize);
        }
        if (index >= c.images.size())
            return;
        image = c.images[index];
        samples = c.samples;
        viewFormat = static_cast<uint32_t>(c.format);
        sub = where->second;
    }
    std::lock_guard guard(gameMutex);
    GameSide::Focus& f = game.focus;
    if (game.broken || f.broken || game.api == Api::None || !image)
        return;
    if (samples > 1) {
        if (!f.msaaLogged)
            logf("mirror: the focus layer's swapchain is multisampled (%u samples): the periphery only", samples);
        f.msaaLogged = true;
        return;
    }
    const XrRect2Di& rect = sub.rect;  // the submitted rect, never the image's size (even-row rounding)
    if (rect.extent.width <= 0 || rect.extent.height <= 0 || rect.offset.x < 0 || rect.offset.y < 0)
        return;
    DXGI_FORMAT resourceFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t mips = 1;
    if (game.api == Api::D3D11) {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(image)->GetDesc(&d);
        resourceFormat = d.Format;
        mips = d.MipLevels;
    } else {
        const D3D12_RESOURCE_DESC d = static_cast<ID3D12Resource*>(image)->GetDesc();
        resourceFormat = d.Format;
        mips = d.MipLevels;
    }
    const uint32_t w = static_cast<uint32_t>(rect.extent.width), h = static_cast<uint32_t>(rect.extent.height);
    if (!game_reopen_check(focusOpenFailed, f.generation, f.flipped, f.width, f.broken, "focus slots") ||
        !game_make_focus_slots(w, h, resourceFormat, static_cast<DXGI_FORMAT>(viewFormat)))
        return;
    game_open_read_fence();
    const uint32_t slot = game_free_focus_slot(chain);
    if (slot >= kSlots) {
        f.pending.erase(chain);
        return;  // counted as focus missed when its frame publishes
    }
    const UINT srcSub = sub.arrayIndex * mips;
    const UINT left = static_cast<UINT>(rect.offset.x), top = static_cast<UINT>(rect.offset.y);
    if (game.api == Api::D3D11) {
        const D3D11_BOX b{left, top, 0, left + w, top + h, 1};
        game.ctx->CopySubresourceRegion(f.t11[slot].Get(), 0, 0, 0, 0, static_cast<ID3D11Texture2D*>(image), srcSub, &b);
    } else {
        const OurGpuWork ours;  // as game_copy's
        auto* src = static_cast<ID3D12Resource*>(image);
        ID3D12CommandAllocator* allocator = f.allocators[slot].Get();
        allocator->Reset();
        game.list->Reset(allocator, nullptr);
        D3D12_RESOURCE_BARRIER to[2]{};
        to[0].Type = to[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to[0].Transition = {src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
        to[1].Transition = {f.t12[slot].Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        game.list->ResourceBarrier(2, to);
        D3D12_TEXTURE_COPY_LOCATION dst{f.t12[slot].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        from.SubresourceIndex = srcSub;
        const D3D12_BOX b{left, top, 0, left + w, top + h, 1};
        game.list->CopyTextureRegion(&dst, 0, 0, 0, &from, &b);
        std::swap(to[0].Transition.StateBefore, to[0].Transition.StateAfter);
        std::swap(to[1].Transition.StateBefore, to[1].Transition.StateAfter);
        game.list->ResourceBarrier(2, to);
        game.list->Close();
        ID3D12CommandList* lists[] = {game.list.Get()};
        game.queue->ExecuteCommandLists(1, lists);
        game.queue->Signal(game.copyFence.Get(), ++game.copyValue);
        f.slotCopyValue[slot] = game.copyValue;
    }
    f.slotValue[slot] = 0;  // holds a copy not yet attached
    f.pending[chain] = {slot, index, sub.arrayIndex, rect, {}, {}};
    ++f.copies;
}

// Whether `chain`'s focus copy made at its release is of image `released` at this place (D3D11 copies again at
// xrEndFrame when not, as the base does).
bool game_focus_ready(XrSwapchain chain, uint32_t released, const XrRect2Di& rect, uint32_t arrayIndex) {
    std::lock_guard guard(gameMutex);
    auto it = game.focus.pending.find(chain);
    return it != game.focus.pending.end() && it->second.index == released && it->second.arrayIndex == arrayIndex &&
           !std::memcmp(&it->second.rect, &rect, sizeof(rect));
}

// What xrEndFrame submitted over the wanted eye's base (mirror_end_frame), for game_publish to pair with the base.
struct FocusSubmit {
    FocusKind kind = FocusKind::Projection;
    XrSwapchain chain = XR_NULL_HANDLE;
    uint32_t released = UINT32_MAX, arrayIndex = 0;
    XrRect2Di rect{};
    XrCompositionLayerFlags flags = 0;
    XrPosef basePose{}, pose{};  // the base eye's view pose; the focus view's (Projection) or the quad's (Quad)
    XrFovf fov{};                // the focus view's (Projection)
    XrExtent2Df size{};          // the quad's (Quad)
};

MirrorQuat mq(const XrQuaternionf& o) { return MirrorQuat{o.x, o.y, o.z, o.w}; }

// The frame's metadata for the focus attached in focus slot `slot` (the caller holds gameMutex): the geometry of
// quad/mirror_focus.h in the base eye's view. `p` is the base's copy (its crop box, FOV and rect).
FrameMeta focus_meta(const GameSide::Pending& p, const FocusSubmit& s, uint32_t slot) {
    FrameMeta m;
    m.hasFocus = true;
    m.kind = s.kind;
    m.focusSlot = slot;
    m.focusGeneration = game.focus.generation;
    m.focusW = static_cast<uint32_t>(s.rect.extent.width);
    m.focusH = static_cast<uint32_t>(s.rect.extent.height);
    m.blend = mirror_blend_mode((s.flags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) != 0,
                                (s.flags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT) != 0);
    m.crop = mirror_crop_tangents(p.fov, static_cast<uint32_t>(p.rect.extent.width),
                                  static_cast<uint32_t>(p.rect.extent.height), p.box);
    if (s.kind == FocusKind::Projection) {
        mirror_base_to_focus(mq(s.basePose.orientation), mq(s.pose.orientation), m.rotation);
        m.focusTan = mirror_tangents(MirrorFov{s.fov.angleLeft, s.fov.angleRight, s.fov.angleUp, s.fov.angleDown});
    } else {
        const auto pose = [](const XrPosef& x) {
            return MirrorPose{mq(x.orientation), MirrorVec3{x.position.x, x.position.y, x.position.z}};
        };
        m.quad = mirror_quad_in_eye(pose(s.basePose), pose(s.pose), s.size.width, s.size.height);
    }
    return m;
}

// At xrEndFrame, before the runtime gets it: the wanted eye's image is in `chain`, image `released`, at `rect`. If the
// copy made at its release is of that image and place, the frame is published: the shared fence signalled on the
// game's queue (after the copy) and the mirror woken. Every real and every generated frame that reaches the headset is
// published this way, in order; none is shown twice or skipped by the tap itself.
enum class Publish { Done, NoCopy, Mismatch, Off };
//
// `focus` (null: the frame has no focus layer): the focus copy made at its release is attached if it is of the image and
// place submitted (its metadata written for the base slot before the fence signal), else the frame goes out with the
// periphery only, counted as focus missed. Every published frame writes its slot's metadata, so a frame without a focus
// layer never shows a focus slot from before.
Publish game_publish(XrSwapchain chain, uint32_t released, const XrRect2Di& rect, uint32_t arrayIndex, bool last,
                     const FocusSubmit* focus = nullptr) {
    std::lock_guard guard(gameMutex);
    if (game.broken || game.api == Api::None)
        return Publish::Off;
    auto it = game.pending.find(chain);
    if (it == game.pending.end())
        return Publish::NoCopy;
    const GameSide::Pending p = it->second;
    if (p.index != released || p.arrayIndex != arrayIndex || std::memcmp(&p.rect, &rect, sizeof(rect))) {
        game.pending.erase(it);
        // D3D11 copies again now (the image stays readable on the game's context); D3D12 drops the frame.
        if (last || game.api != Api::D3D11)
            ++game.dropped;
        return Publish::Mismatch;
    }
    game.pending.erase(it);
    const uint64_t n = ++game.value;
    FrameMeta m;  // no focus: the base alone, as without a focus layer
    if (focus) {
        GameSide::Focus& f = game.focus;
        auto fit = f.pending.find(focus->chain);
        const bool match = fit != f.pending.end() && fit->second.index == focus->released &&
                           fit->second.arrayIndex == focus->arrayIndex &&
                           !std::memcmp(&fit->second.rect, &focus->rect, sizeof(XrRect2Di));
        if (match && !f.broken) {
            m = focus_meta(p, *focus, fit->second.slot);
            f.slotValue[fit->second.slot] = n;
        } else {
            ++f.missed;
        }
        if (fit != f.pending.end())
            f.pending.erase(fit);
    }
    m.value = n;
    {
        std::lock_guard g(metaMutex);
        meta[p.slot] = m;
    }
    if (game.api == Api::D3D11)
        game.ctx->Signal(game.f11.Get(), n);
    else
        game.queue->Signal(game.f12.Get(), n);
    game.slotValue[p.slot] = n;
    ++game.published;
    latest.store(n << 8 | p.slot, std::memory_order_release);
    SetEvent(frameEvent);
    return Publish::Done;
}

bool game_is_d3d11() {
    std::lock_guard guard(gameMutex);
    return game.api == Api::D3D11 && !game.broken;
}

// ---- the wrappers ----

XrResult XRAPI_CALL mirror_create_swapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain) {
    const XrResult r = real.CreateSwapchain(session, info, chain);
    if (XR_SUCCEEDED(r) && info) {
        std::lock_guard guard(chainsMutex);
        ChainInfo& c = chains[*chain];
        c = {};
        c.format = static_cast<DXGI_FORMAT>(info->format);
        c.width = info->width;
        c.height = info->height;
        c.samples = info->sampleCount;
        c.arraySize = info->arraySize;
        c.mips = info->mipCount;
        c.usage = info->usageFlags;
    }
    return r;
}

XrResult XRAPI_CALL mirror_destroy_swapchain(XrSwapchain chain) {
    {
        std::lock_guard guard(chainsMutex);
        chains.erase(chain);
        eyeSubs[0].erase(chain);
        eyeSubs[1].erase(chain);
        focusSubs.erase(chain);
    }
    {
        std::lock_guard guard(gameMutex);
        game.pending.erase(chain);
        game.focus.pending.erase(chain);
    }
    return real.DestroySwapchain(chain);
}

XrResult XRAPI_CALL mirror_acquire(XrSwapchain chain, const XrSwapchainImageAcquireInfo* info, uint32_t* index) {
    const XrResult r = real.AcquireSwapchainImage(chain, info, index);
    if (XR_SUCCEEDED(r) && index) {
        std::lock_guard guard(chainsMutex);
        if (auto it = chains.find(chain); it != chains.end())
            it->second.acquired = *index;
    }
    return r;
}

XrResult XRAPI_CALL mirror_release(XrSwapchain chain, const XrSwapchainImageReleaseInfo* info) {
    uint32_t released = UINT32_MAX;
    {
        std::lock_guard guard(chainsMutex);
        if (auto it = chains.find(chain); it != chains.end())
            released = it->second.released = it->second.acquired;
    }
    if (wanted.load(std::memory_order_relaxed)) {
        game_copy(chain, released);
        if (focusEver.load(std::memory_order_relaxed))
            game_copy_focus(chain, released);  // a focus layer's chain (returns at once for any other)
    }
    return real.ReleaseSwapchainImage(chain, info);
}

// The focus layer over the base (the first projection layer, layers[base]) for eye `eye`, decided from what this
// xrEndFrame submits (focus_layer 0, 1 or 2, live): the next layer after the base that is a projection layer with two
// views or more (focus_layer=1: views[eye]), or a quad of the layer's focus chain seen by this eye (focus_layer=2, one
// per eye). The helmet's quads (its own chain, after the focus layer: views4_submit inserts the focus right over the
// periphery, the helmet over that), the overlay's and the menu's are passed over: their chains aren't focus chains.
// False: none (the periphery alone). The caller holds chainsMutex (ChainInfo::focus).
bool find_focus(const XrFrameEndInfo* info, uint32_t base, int eye, FocusSubmit& out) {
    const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[base]);
    const XrEyeVisibility mine = eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
    for (uint32_t i = base + 1; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* l = info->layers[i];
        if (!l)
            continue;
        if (l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            const auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(l);
            if (p->viewCount < 2 || p->space != proj->space)
                return false;  // not a focus layer the mirror can place
            const XrCompositionLayerProjectionView& v = p->views[eye];
            out.kind = FocusKind::Projection;
            out.chain = v.subImage.swapchain;
            out.rect = v.subImage.imageRect;
            out.arrayIndex = v.subImage.imageArrayIndex;
            out.flags = p->layerFlags;
            out.pose = v.pose;
            out.fov = v.fov;
            return true;
        }
        if (l->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            const auto* q = reinterpret_cast<const XrCompositionLayerQuad*>(l);
            if (q->eyeVisibility != mine && q->eyeVisibility != XR_EYE_VISIBILITY_BOTH)
                continue;
            auto it = chains.find(q->subImage.swapchain);
            if (it == chains.end() || !it->second.focus || q->space != proj->space)
                continue;
            out.kind = FocusKind::Quad;
            out.chain = q->subImage.swapchain;
            out.rect = q->subImage.imageRect;
            out.arrayIndex = q->subImage.imageArrayIndex;
            out.flags = q->layerFlags;
            out.pose = q->pose;
            out.size = q->size;
            return true;
        }
    }
    return false;
}

XrResult XRAPI_CALL mirror_end_frame(XrSession session, const XrFrameEndInfo* info) {
    if (info) {
        const XrCompositionLayerProjection* proj = nullptr;
        uint32_t baseIndex = 0;
        for (uint32_t i = 0; i < info->layerCount && !proj; ++i)
            if (info->layers[i] && info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                proj = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
                baseIndex = i;
            }
        if (proj && proj->viewCount >= 2) {
            const int eye = eyeWanted.load(std::memory_order_relaxed);
            const XrCompositionLayerProjectionView& v = proj->views[eye];
            uint32_t released = UINT32_MAX;
            bool newChain = false;
            size_t chainsSeen = 0;
            FocusSubmit focus;
            bool hasFocus = false;
            MirrorFocusEvent focusEvent = MirrorFocusEvent::None;
            {
                std::lock_guard guard(chainsMutex);
                ++mirrorEndFrames;
                for (int e = 0; e < 2; ++e) {
                    const XrCompositionLayerProjectionView& view = proj->views[e];
                    auto [where, added] = eyeSubs[e].try_emplace(view.subImage.swapchain);
                    EyeSub& sub = where->second;
                    if (e == eye)
                        newChain = added || std::memcmp(&sub.rect, &view.subImage.imageRect, sizeof(XrRect2Di)) != 0;
                    sub.rect = view.subImage.imageRect;
                    sub.arrayIndex = view.subImage.imageArrayIndex;
                    sub.fov = view.fov;
                    sub.orientation[0] = proj->views[0].pose.orientation;
                    sub.orientation[1] = proj->views[1].pose.orientation;
                    sub.lastFrame = mirrorEndFrames;
                }
                chainsSeen = eyeSubs[eye].size();
                if (auto it = chains.find(v.subImage.swapchain); it != chains.end())
                    released = it->second.released;
                // The focus layer, frame by frame: none -> the base alone (today's path), no focus slot drawn.
                hasFocus = find_focus(info, baseIndex, eye, focus);
                bool focusChanged = false;
                if (hasFocus) {
                    focus.basePose = v.pose;
                    auto [where, added] = focusSubs.try_emplace(focus.chain);
                    FocusSub& fs = where->second;
                    focusChanged = added || fs.kind != focus.kind ||
                                   std::memcmp(&fs.rect, &focus.rect, sizeof(XrRect2Di)) != 0;
                    fs.rect = focus.rect;
                    fs.arrayIndex = focus.arrayIndex;
                    fs.kind = focus.kind;
                    fs.lastFrame = mirrorEndFrames;
                    if (auto it = chains.find(focus.chain); it != chains.end())
                        focus.released = it->second.released;
                    focusEver.store(true, std::memory_order_relaxed);
                }
                focusEvent = mirror_focus_presence(focusPresent, hasFocus, focusChanged);
            }
            if (focusEvent == MirrorFocusEvent::Seen && wanted.load(std::memory_order_relaxed))
                logf("mirror: focus layer seen: %s chain %p rect %d,%d %dx%d array %u, flags 0x%llx (the mirror stacks it "
                     "over the periphery)",
                     focus.kind == FocusKind::Quad ? "quad" : "projection", static_cast<void*>(focus.chain),
                     focus.rect.offset.x, focus.rect.offset.y, focus.rect.extent.width, focus.rect.extent.height,
                     focus.arrayIndex, static_cast<unsigned long long>(focus.flags));
            else if (focusEvent == MirrorFocusEvent::Gone && wanted.load(std::memory_order_relaxed))
                log_line("mirror: focus layer gone, periphery only");
            if (newChain && wanted.load(std::memory_order_relaxed)) {
                // Frame generation shows as a second chain here (its generated frames' own), each logged once.
                logf("mirror: the %s eye's final image is in chain %p rect %d,%d %dx%d array %u (%zu chains seen for "
                     "it: 2 with frame generation, real and generated frames)",
                     eye ? "right" : "left", static_cast<void*>(v.subImage.swapchain), v.subImage.imageRect.offset.x,
                     v.subImage.imageRect.offset.y, v.subImage.imageRect.extent.width,
                     v.subImage.imageRect.extent.height, v.subImage.imageArrayIndex, chainsSeen);
                relogCrop.store(true);
            }
            if (wanted.load(std::memory_order_relaxed)) {
                const XrSwapchainSubImage& si = v.subImage;
                const FocusSubmit* f = hasFocus ? &focus : nullptr;
                // D3D11: the focus copy made here when its release didn't (a chain's first frame, a quad submitted
                // again without a release), as the base's below.
                if (f && game_is_d3d11() && !game_focus_ready(f->chain, f->released, f->rect, f->arrayIndex))
                    game_copy_focus(f->chain, f->released);
                const Publish p = game_publish(si.swapchain, released, si.imageRect, si.imageArrayIndex, false, f);
                // D3D11: a frame whose place differs from the chain's last (frame gen warping to another size in the
                // same chain), or a chain's first frame, is copied here instead, so none is lost.
                if ((p == Publish::Mismatch || p == Publish::NoCopy) && game_is_d3d11()) {
                    game_copy(si.swapchain, released);
                    game_publish(si.swapchain, released, si.imageRect, si.imageArrayIndex, true, f);
                }
            }
        }
    }
    return real.EndFrame(session, info);
}

// ---- the mirror thread: its device, window and Spout feed ----

constexpr char kShader[] = R"(
cbuffer C : register(b0) { float4 rect; float encode; float3 pad; };
Texture2D t : register(t0);
SamplerState s : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    V o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.uv = p;
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 srgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}
float4 ps(V i) : SV_Target {
    float3 c = t.Sample(s, rect.xy + i.uv * rect.zw).rgb;
    return float4(encode > 0.5 ? srgb(c) : saturate(c), 1);
}
)";

// The same view with the focus layer stacked over it (a frame with one: FrameMeta), the math of quad/mirror_focus.h
// per pixel: the pixel's tangent in the base eye from the crop's box (mirror_crop_dir), then the focus view's uv
// (projection: mirror_focus_projection_uv; quad: mirror_focus_quad_uv), blended by the layer's flags (mirror_blend).
constexpr char kFocusShader[] = R"(
cbuffer F : register(b0) {
    float4 rect;     // the base crop in its slot: offset, extent (uv)
    float encode;    // the output encoded to sRGB (the base's values linear)
    float kind;      // 1 projection, 2 quad
    float blend;     // 0 replace, 1 unpremultiplied alpha, 2 premultiplied alpha
    float convert;   // the focus sample into the base's space: 0 as it is, 1 linear -> sRGB-encoded, 2 the reverse
    float4 crop;     // the crop's tangent box in the base eye: l, r, u, d
    float4 ftan;     // the focus view's tangents: l, r, u, d (projection)
    float4 fuv;      // the focus rect's share of its slot (u, v), half a texel (u, v)
    float4 r0; float4 r1; float4 r2;  // base eye -> focus view, rows (projection)
    float4 qc;       // the quad's centre in the base eye, its width (quad)
    float4 qr;       // its right axis, its height
    float4 qu;       // its up axis
};
Texture2D t : register(t0);
Texture2D f : register(t1);
SamplerState s : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float3 srgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}
float3 linear_of(float3 c) {
    c = saturate(c);
    return lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c));
}
float4 psf(V i) : SV_Target {
    float3 c = t.Sample(s, rect.xy + i.uv * rect.zw).rgb;
    float tx = crop.x + i.uv.x * (crop.y - crop.x);
    float ty = crop.z - i.uv.y * (crop.z - crop.w);
    float3 dir = normalize(float3(tx, ty, -1));
    float2 uv = float2(-1, -1);
    if (kind < 1.5) {
        float3 d = float3(dot(r0.xyz, dir), dot(r1.xyz, dir), dot(r2.xyz, dir));
        if (d.z < 0) {
            float2 ft = d.xy / -d.z;
            uv = float2((ft.x - ftan.x) / (ftan.y - ftan.x), (ftan.z - ft.y) / (ftan.z - ftan.w));
        }
    } else {
        float3 n = cross(qr.xyz, qu.xyz);
        float den = dot(dir, n);
        if (abs(den) > 1e-6) {
            float hit = dot(qc.xyz, n) / den;
            if (hit > 0) {
                float3 local = dir * hit - qc.xyz;
                uv = float2(dot(local, qr.xyz) / qc.w + 0.5, 0.5 - dot(local, qu.xyz) / qr.w);
            }
        }
    }
    if (all(uv >= 0) && all(uv <= 1)) {
        float4 fc = f.SampleLevel(s, clamp(uv * fuv.xy, fuv.zw, fuv.xy - fuv.zw), 0);
        if (convert > 1.5)
            fc.rgb = linear_of(fc.rgb);
        else if (convert > 0.5)
            fc.rgb = srgb(fc.rgb);
        c = blend < 0.5 ? fc.rgb : blend < 1.5 ? lerp(c, fc.rgb, fc.a) : c * (1 - fc.a) + fc.rgb;
    }
    return float4(encode > 0.5 ? srgb(c) : saturate(c), 1);
}
)";

constexpr uint32_t kFocusConstants = 44;  // kFocusShader's cbuffer F, floats (11 float4)

struct Mirror {  // the mirror thread's own
    ComPtr<ID3D11Device5> device;
    ComPtr<ID3D11DeviceContext4> ctx;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11Fence> readFence;
    HANDLE readHandle = nullptr;
    // the game's slots, opened here
    uint32_t generation = 0, width = 0, height = 0;
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> slots[kSlots];
    ComPtr<ID3D11ShaderResourceView> srvs[kSlots];
    ComPtr<ID3D11Fence> written;
    uint64_t shown = 0;
    // the focus slots, opened here (FrameMeta says which frames use them)
    ComPtr<ID3D11PixelShader> psf;
    ComPtr<ID3D11Buffer> focusConstants;
    uint32_t focusGeneration = 0, focusWidth = 0, focusHeight = 0;
    DXGI_FORMAT focusViewFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> focusSlots[kSlots];
    ComPtr<ID3D11ShaderResourceView> focusSrvs[kSlots];
    uint64_t focusDrawn = 0;
    // the window
    HWND window = nullptr;
    bool userClosed = false, resize = false;
    // The window is painted by GDI from a DIB, not by a DXGI swapchain: OBS's Window Capture on "Automatic" uses
    // BitBlt, which reads only a window's GDI redirection surface. A DXGI window (flip or blt model) has none
    // that BitBlt sees, so OBS showed a stale frame (flip) or the screen behind the window (blt, 2026-12-08).
    // Each frame is drawn into windowTex, copied to a staging texture and read back one frame later (no stall).
    ComPtr<ID3D11Texture2D> windowTex;
    ComPtr<ID3D11RenderTargetView> backbuffer;
    ComPtr<ID3D11Texture2D> staging[2];
    bool stagingFull[2] = {};
    uint32_t stagingNext = 0;
    HDC memDc = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ oldBitmap = nullptr;
    void* dibBits = nullptr;
    uint32_t windowW = 0, windowH = 0;
    // the Spout feed
    ComPtr<ID3D11Texture2D> feed;
    ComPtr<ID3D11RenderTargetView> feedRtv;
    HANDLE feedHandle = nullptr;
    uint32_t feedW = 0, feedH = 0;
    SpoutSender spout;
    bool spoutFailed = false;
    // stats
    uint64_t drawn = 0, skipped = 0, presents = 0, spoutFrames = 0;
    int64_t presentTicks = 0, presentMaxTicks = 0, statsAt = 0;
    bool deviceFailed = false;
};

Mirror* mirrorForWindow = nullptr;  // the window procedure's (the mirror thread only)

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
        if (mirrorForWindow)
            mirrorForWindow->resize = true;
        return 0;
    case WM_ERASEBKGND:
        return 1;  // the DIB covers the client area
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        if (mirrorForWindow && mirrorForWindow->memDc && mirrorForWindow->window == hwnd) {
            RECT c{};
            GetClientRect(hwnd, &c);
            const Mirror& m = *mirrorForWindow;
            if (static_cast<uint32_t>(c.right) == m.windowW && static_cast<uint32_t>(c.bottom) == m.windowH)
                BitBlt(dc, 0, 0, c.right, c.bottom, m.memDc, 0, 0, SRCCOPY);
            else if (SetStretchBltMode(dc, COLORONCOLOR))
                StretchBlt(dc, 0, 0, c.right, c.bottom, m.memDc, 0, 0, m.windowW, m.windowH, SRCCOPY);
        } else {
            FillRect(dc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        if (mirrorForWindow) {
            mirrorForWindow->userClosed = true;
            log_line("mirror: window closed by the player (the Spout feed goes on; it comes back next session or "
                     "when [mirror] window is turned off and on)");
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (mirrorForWindow && mirrorForWindow->window == hwnd)
            mirrorForWindow->window = nullptr;
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;  // a click never takes focus from the game
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void mirror_close_slots(Mirror& m) {
    for (uint32_t i = 0; i < kSlots; ++i) {
        m.srvs[i].Reset();
        m.slots[i].Reset();
    }
    m.written.Reset();
    m.generation = 0;
    m.width = m.height = 0;
}

void mirror_close_focus_slots(Mirror& m) {
    for (uint32_t i = 0; i < kSlots; ++i) {
        m.focusSrvs[i].Reset();
        m.focusSlots[i].Reset();
    }
    m.focusGeneration = 0;
    m.focusWidth = m.focusHeight = 0;
}

void mirror_free_window_targets(Mirror& m) {
    m.backbuffer.Reset();
    m.windowTex.Reset();
    for (uint32_t i = 0; i < 2; ++i) {
        m.staging[i].Reset();
        m.stagingFull[i] = false;
    }
    if (m.memDc) {
        SelectObject(m.memDc, m.oldBitmap);
        DeleteDC(m.memDc);
    }
    if (m.dib)
        DeleteObject(m.dib);
    m.memDc = nullptr;
    m.dib = nullptr;
    m.oldBitmap = nullptr;
    m.dibBits = nullptr;
    m.windowW = m.windowH = 0;
}

void mirror_close_window(Mirror& m) {
    mirror_free_window_targets(m);
    if (m.window)
        DestroyWindow(m.window);
    m.window = nullptr;
}

void mirror_close_feed(Mirror& m) {
    m.spout.stop();
    m.feedRtv.Reset();
    m.feed.Reset();
    m.feedHandle = nullptr;
    m.feedW = m.feedH = 0;
}

void mirror_close_device(Mirror& m) {
    mirror_close_window(m);
    mirror_close_feed(m);
    mirror_close_slots(m);
    mirror_close_focus_slots(m);
    {
        std::lock_guard guard(pubMutex);
        pub.readFence = nullptr;
        ++pub.readGeneration;
    }
    close_handle(m.readHandle);
    m.readFence.Reset();
    m.constants.Reset();
    m.focusConstants.Reset();
    m.psf.Reset();
    m.sampler.Reset();
    m.ps.Reset();
    m.vs.Reset();
    m.factory.Reset();
    if (m.ctx)
        m.ctx->Flush();
    m.ctx.Reset();
    if (m.device)
        log_line("mirror: own device released");
    m.device.Reset();
}

bool mirror_make_device(Mirror& m) {
    if (m.device)
        return true;
    if (m.deviceFailed)
        return false;
    LUID luid;
    const char* api;
    {
        std::lock_guard guard(pubMutex);
        if (!pub.adapterKnown)
            return false;
        luid = pub.adapter;
        api = pub.api;
    }
    m.deviceFailed = true;  // until it all succeeds
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr))
        hr = factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    if (SUCCEEDED(hr))
        hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                               2, D3D11_SDK_VERSION, &device, nullptr, &ctx);
    if (SUCCEEDED(hr))
        hr = device.As(&m.device);
    if (SUCCEEDED(hr))
        hr = ctx.As(&m.ctx);
    if (SUCCEEDED(hr))
        hr = factory.As(&m.factory);
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    if (SUCCEEDED(hr))
        hr = D3DCompile(kShader, sizeof(kShader) - 1, "mirror", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, &errors);
    if (SUCCEEDED(hr))
        hr = D3DCompile(kShader, sizeof(kShader) - 1, "mirror", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psCode, &errors);
    if (SUCCEEDED(hr))
        hr = m.device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &m.vs);
    if (SUCCEEDED(hr))
        hr = m.device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &m.ps);
    if (SUCCEEDED(hr)) {
        D3D11_SAMPLER_DESC s{};
        s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.MaxLOD = D3D11_FLOAT32_MAX;
        hr = m.device->CreateSamplerState(&s, &m.sampler);
    }
    if (SUCCEEDED(hr)) {
        D3D11_BUFFER_DESC b{32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
        hr = m.device->CreateBuffer(&b, nullptr, &m.constants);
    }
    if (SUCCEEDED(hr))
        hr = m.device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&m.readFence));
    if (SUCCEEDED(hr))
        hr = m.readFence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &m.readHandle);
    if (FAILED(hr)) {
        logf("mirror: own D3D11 device on the game's GPU failed (0x%08lx)%s%s: no mirror this session",
             static_cast<unsigned long>(hr), errors ? ": " : "",
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        mirror_close_device(m);
        return false;
    }
    m.deviceFailed = false;
    {
        // The focus layer's shader and constants: a failure leaves the mirror as it was, the periphery only.
        ComPtr<ID3DBlob> psfCode, psfErrors;
        HRESULT fhr = D3DCompile(kFocusShader, sizeof(kFocusShader) - 1, "mirror_focus", nullptr, nullptr, "psf", "ps_5_0",
                                 0, 0, &psfCode, &psfErrors);
        if (SUCCEEDED(fhr))
            fhr = m.device->CreatePixelShader(psfCode->GetBufferPointer(), psfCode->GetBufferSize(), nullptr, &m.psf);
        if (SUCCEEDED(fhr)) {
            D3D11_BUFFER_DESC b{static_cast<UINT>(sizeof(float) * kFocusConstants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
            fhr = m.device->CreateBuffer(&b, nullptr, &m.focusConstants);
        }
        if (FAILED(fhr)) {
            logf("mirror: the focus layer's shader failed (0x%08lx)%s%s: the mirror shows the periphery only",
                 static_cast<unsigned long>(fhr), psfErrors ? ": " : "",
                 psfErrors ? static_cast<const char*>(psfErrors->GetBufferPointer()) : "");
            m.psf.Reset();
            m.focusConstants.Reset();
        }
    }
    {
        std::lock_guard guard(pubMutex);
        pub.readFence = m.readHandle;
        ++pub.readGeneration;
    }
    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);
    logf("mirror: own D3D11 device made on %ls (the game's GPU, LUID %08lx:%08lx; the game is %s)", desc.Description,
         static_cast<unsigned long>(luid.HighPart), luid.LowPart, api);
    return true;
}

// Every slot, its view and the game's fence open on the mirror's device.
bool mirror_slots_open(const Mirror& m) {
    if (!m.generation || !m.written)
        return false;
    for (uint32_t i = 0; i < kSlots; ++i)
        if (!m.slots[i] || !m.srvs[i])
            return false;
    return true;
}

bool mirror_focus_slots_open(const Mirror& m) {
    if (!m.focusGeneration)
        return false;
    for (uint32_t i = 0; i < kSlots; ++i)
        if (!m.focusSlots[i] || !m.focusSrvs[i])
            return false;
    return true;
}

bool mirror_open_slots(Mirror& m) {
    Published p;
    {
        std::lock_guard guard(pubMutex);
        p = pub;
    }
    // Open only when every slot and the fence are: a generation that failed to open stays failed (m.generation set,
    // nothing open) until the game makes new ones, and never reads as open (sqvfr-mirror7: a null fence waited on).
    if (!p.generation || p.generation == m.generation)
        return mirror_slots_open(m);
    mirror_close_slots(m);
    const char* call = "OpenSharedFence";
    uint32_t failedSlot = kSlots;
    HRESULT hr = m.device->OpenSharedFence(p.written, IID_PPV_ARGS(&m.written));
    for (uint32_t i = 0; i < kSlots && SUCCEEDED(hr); ++i) {
        call = "OpenSharedResource1";
        failedSlot = i;
        hr = m.device->OpenSharedResource1(p.slots[i], IID_PPV_ARGS(&m.slots[i]));
        if (SUCCEEDED(hr)) {
            D3D11_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = p.viewFormat;
            v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            v.Texture2D.MipLevels = 1;
            call = "CreateShaderResourceView";
            hr = m.device->CreateShaderResourceView(m.slots[i].Get(), &v, &m.srvs[i]);
        }
    }
    if (FAILED(hr)) {
        logf("mirror: the game's shared slots (generation %u, %ux%u, format %d shown as %d) couldn't be opened on the "
             "mirror's device (0x%08lx at %s, slot %d): the game side makes them again in the other kind of format",
             p.generation, p.width, p.height, static_cast<int>(p.format), static_cast<int>(p.viewFormat),
             static_cast<unsigned long>(hr), call, failedSlot < kSlots ? static_cast<int>(failedSlot) : -1);
        mirror_close_slots(m);
        m.generation = p.generation;  // not retried until the game makes new ones
        slotsOpenFailed.store(p.generation, std::memory_order_relaxed);
        return false;
    }
    m.generation = p.generation;
    m.width = p.width;
    m.height = p.height;
    m.viewFormat = p.viewFormat;
    m.shown = 0;
    logf("mirror: opened the game's slots (generation %u, %ux%u)", p.generation, p.width, p.height);
    return true;
}

// The game's focus slots, opened when it has made (new) ones. False: none to draw from (the periphery only).
bool mirror_open_focus_slots(Mirror& m) {
    uint32_t generation, w, h;
    DXGI_FORMAT format, view;
    HANDLE handles[kSlots];
    {
        std::lock_guard guard(pubMutex);
        generation = pub.focusGeneration;
        w = pub.focusWidth;
        h = pub.focusHeight;
        format = pub.focusFormat;
        view = pub.focusViewFormat;
        std::memcpy(handles, pub.focusSlots, sizeof(handles));
    }
    if (!generation || generation == m.focusGeneration)
        return mirror_focus_slots_open(m);
    mirror_close_focus_slots(m);
    m.focusGeneration = generation;  // not retried until the game makes new ones
    HRESULT hr = S_OK;
    const char* call = "OpenSharedResource1";
    uint32_t failedSlot = 0;
    for (uint32_t i = 0; i < kSlots && SUCCEEDED(hr); ++i) {
        call = "OpenSharedResource1";
        failedSlot = i;
        hr = m.device->OpenSharedResource1(handles[i], IID_PPV_ARGS(&m.focusSlots[i]));
        if (SUCCEEDED(hr)) {
            D3D11_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = view;
            v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            v.Texture2D.MipLevels = 1;
            call = "CreateShaderResourceView";
            hr = m.device->CreateShaderResourceView(m.focusSlots[i].Get(), &v, &m.focusSrvs[i]);
        }
    }
    if (FAILED(hr)) {
        logf("mirror: the game's focus slots (generation %u, %ux%u, format %d shown as %d) couldn't be opened on the "
             "mirror's device (0x%08lx at %s, slot %u): the periphery only until the game makes them again",
             generation, w, h, static_cast<int>(format), static_cast<int>(view), static_cast<unsigned long>(hr), call,
             failedSlot);
        mirror_close_focus_slots(m);
        m.focusGeneration = generation;
        focusOpenFailed.store(generation, std::memory_order_relaxed);
        return false;
    }
    m.focusWidth = w;
    m.focusHeight = h;
    m.focusViewFormat = view;
    logf("mirror: opened the game's focus slots (generation %u, %ux%u)", generation, w, h);
    return true;
}

bool mirror_make_window(Mirror& m) {
    if (m.window)
        return true;
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = window_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kWindowClass;
        registered = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
    RECT r{0, 0, 1280, 720};
    AdjustWindowRectEx(&r, WS_OVERLAPPEDWINDOW, FALSE, WS_EX_APPWINDOW | WS_EX_NOACTIVATE);
    m.window = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_NOACTIVATE, kWindowClass, kWindowTitle, WS_OVERLAPPEDWINDOW,
                               CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
    if (!m.window) {
        logf("mirror: the window couldn't be made (error %lu)", GetLastError());
        return false;
    }
    mirrorForWindow = &m;
    ShowWindow(m.window, SW_SHOWNOACTIVATE);
    m.resize = true;
    log_line("mirror: window \"Sim-QVFR Mirror\" open (1280x720; it never takes focus from the game)");
    return true;
}

// The window's own pixels are capped at 1920x1080 (a bigger window is stretched by GDI), so the readback stays
// at most ~8 MB a frame whatever the window's size.
constexpr uint32_t kWindowMaxW = 1920, kWindowMaxH = 1080;

bool mirror_window_targets(Mirror& m) {
    if (!m.window)
        return false;
    if (!m.resize && m.backbuffer)
        return true;
    m.resize = false;
    m.ctx->OMSetRenderTargets(0, nullptr, nullptr);
    mirror_free_window_targets(m);
    RECT c{};
    GetClientRect(m.window, &c);
    uint32_t w = static_cast<uint32_t>(std::max<LONG>(c.right - c.left, 8));
    uint32_t h = static_cast<uint32_t>(std::max<LONG>(c.bottom - c.top, 8));
    if (w > kWindowMaxW || h > kWindowMaxH) {
        const double scale = std::min(static_cast<double>(kWindowMaxW) / w, static_cast<double>(kWindowMaxH) / h);
        w = std::max<uint32_t>(8, static_cast<uint32_t>(w * scale));
        h = std::max<uint32_t>(8, static_cast<uint32_t>(h * scale));
    }
    D3D11_TEXTURE2D_DESC t{};
    t.Width = w;
    t.Height = h;
    t.MipLevels = t.ArraySize = 1;
    t.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    t.SampleDesc.Count = 1;
    t.Usage = D3D11_USAGE_DEFAULT;
    t.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(m.device->CreateTexture2D(&t, nullptr, &m.windowTex)) ||
        FAILED(m.device->CreateRenderTargetView(m.windowTex.Get(), nullptr, &m.backbuffer))) {
        mirror_free_window_targets(m);
        return false;
    }
    t.Usage = D3D11_USAGE_STAGING;
    t.BindFlags = 0;
    t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (uint32_t i = 0; i < 2; ++i)
        if (FAILED(m.device->CreateTexture2D(&t, nullptr, &m.staging[i]))) {
            mirror_free_window_targets(m);
            return false;
        }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = static_cast<LONG>(w);
    bi.bmiHeader.biHeight = -static_cast<LONG>(h);  // top-down, as the texture
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    m.memDc = CreateCompatibleDC(nullptr);
    m.dib = m.memDc ? CreateDIBSection(m.memDc, &bi, DIB_RGB_COLORS, &m.dibBits, nullptr, 0) : nullptr;
    if (!m.dib || !m.dibBits) {
        logf("mirror: the window's GDI bitmap %ux%u couldn't be made (error %lu)", w, h, GetLastError());
        mirror_free_window_targets(m);
        return false;
    }
    m.oldBitmap = SelectObject(m.memDc, m.dib);
    std::memset(m.dibBits, 0, static_cast<size_t>(w) * h * 4);
    m.stagingNext = 0;
    m.windowW = w;
    m.windowH = h;
    logf("mirror: window pixels %ux%u (painted by GDI, so OBS Window Capture works on any capture method)", w, h);
    return true;
}

// Queues this frame's copy for readback and paints the previous one, if the GPU is done with it (never waits).
bool mirror_window_paint(Mirror& m) {
    const uint32_t now = m.stagingNext, previous = now ^ 1u;
    m.ctx->CopyResource(m.staging[now].Get(), m.windowTex.Get());
    m.ctx->Flush();  // on its way now, so it's done by the next frame's read
    m.stagingFull[now] = true;
    m.stagingNext = previous;
    if (!m.stagingFull[previous])
        return false;
    D3D11_MAPPED_SUBRESOURCE map{};
    const HRESULT hr = m.ctx->Map(m.staging[previous].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        // Still on the GPU: the next frame overwrites this slot, so drop it rather than stall the mirror.
        m.stagingFull[previous] = false;
        return false;
    }
    if (FAILED(hr))
        return false;
    const size_t row = static_cast<size_t>(m.windowW) * 4;
    auto* dst = static_cast<uint8_t*>(m.dibBits);
    const auto* src = static_cast<const uint8_t*>(map.pData);
    for (uint32_t y = 0; y < m.windowH; ++y)
        std::memcpy(dst + y * row, src + static_cast<size_t>(y) * map.RowPitch, row);
    m.ctx->Unmap(m.staging[previous].Get(), 0);
    m.stagingFull[previous] = false;
    GdiFlush();
    InvalidateRect(m.window, nullptr, FALSE);
    UpdateWindow(m.window);  // WM_PAINT now, on this thread
    return true;
}

bool mirror_make_feed(Mirror& m, uint32_t width) {
    const uint32_t height = mirror_feed_height(width, 16, 9);
    if (m.feed && m.feedW == width && m.feedH == height)
        return true;
    if (m.spoutFailed)
        return false;
    m.feedRtv.Reset();
    m.feed.Reset();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = width;
    d.Height = height;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;  // a legacy handle: what Spout receivers open
    HRESULT hr = m.device->CreateTexture2D(&d, nullptr, &m.feed);
    ComPtr<IDXGIResource> shared;
    if (SUCCEEDED(hr))
        hr = m.feed.As(&shared);
    if (SUCCEEDED(hr))
        hr = shared->GetSharedHandle(&m.feedHandle);
    if (SUCCEEDED(hr))
        hr = m.device->CreateRenderTargetView(m.feed.Get(), nullptr, &m.feedRtv);
    if (FAILED(hr)) {
        logf("mirror: the Spout feed's texture (%ux%u) couldn't be made (0x%08lx): no Spout feed this session", width,
             height, static_cast<unsigned long>(hr));
        mirror_close_feed(m);
        m.spoutFailed = true;
        return false;
    }
    m.feedW = width;
    m.feedH = height;
    std::string error;
    if (m.spout.name().empty()) {
        if (!m.spout.start(kSpoutName, width, height, m.feedHandle, d.Format, error)) {
            logf("mirror: Spout sender couldn't start: %s", error.c_str());
            mirror_close_feed(m);
            m.spoutFailed = true;
            return false;
        }
        logf("mirror: Spout sender \"%s\" started, %ux%u BGRA8 (in OBS: Spout2 Capture, this sender)",
             m.spout.name().c_str(), width, height);
    } else {
        m.spout.update(width, height, m.feedHandle, d.Format);
        logf("mirror: Spout feed resized to %ux%u", width, height);
    }
    return true;
}

// `focus` (null: the base alone, as without a focus layer): kFocusShader's constants past its first 8 (mirror_focus_constants),
// the focus slot's view bound at t1 by the caller.
void mirror_draw(Mirror& m, ID3D11RenderTargetView* target, uint32_t tw, uint32_t th, bool letterbox, bool encode,
                 float u, float v, const float* focus = nullptr) {
    D3D11_VIEWPORT vp{0, 0, static_cast<float>(tw), static_cast<float>(th), 0, 1};
    if (letterbox) {
        const float src = 16.0f / 9.0f, dst = static_cast<float>(tw) / th;  // the view is 16:9 in angle
        if (dst > src) {
            vp.Width = th * src;
            vp.TopLeftX = (tw - vp.Width) * 0.5f;
        } else {
            vp.Height = tw / src;
            vp.TopLeftY = (th - vp.Height) * 0.5f;
        }
        const float black[4] = {0, 0, 0, 1};
        m.ctx->ClearRenderTargetView(target, black);
    }
    if (focus) {
        float constants[kFocusConstants];
        std::memcpy(constants, focus, sizeof(constants));
        constants[0] = constants[1] = 0;
        constants[2] = u;
        constants[3] = v;
        constants[4] = encode ? 1.0f : 0.0f;
        m.ctx->UpdateSubresource(m.focusConstants.Get(), 0, nullptr, constants, 0, 0);
    } else {
        const float constants[8] = {0, 0, u, v, encode ? 1.0f : 0.0f, 0, 0, 0};  // the crop: the slot's top left u x v
        m.ctx->UpdateSubresource(m.constants.Get(), 0, nullptr, constants, 0, 0);
    }
    m.ctx->OMSetRenderTargets(1, &target, nullptr);
    m.ctx->RSSetViewports(1, &vp);
    m.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m.ctx->IASetInputLayout(nullptr);
    m.ctx->VSSetShader(m.vs.Get(), nullptr, 0);
    m.ctx->PSSetShader(focus ? m.psf.Get() : m.ps.Get(), nullptr, 0);
    m.ctx->PSSetConstantBuffers(0, 1, focus ? m.focusConstants.GetAddressOf() : m.constants.GetAddressOf());
    m.ctx->PSSetSamplers(0, 1, m.sampler.GetAddressOf());
    m.ctx->Draw(3, 0);
}

// kFocusShader's constants for a frame with a focus layer (`fm`), the base's crop and encode filled by mirror_draw.
// `baseLinear`: the base's samples are linear light (the output encodes them); the focus sample is brought into the
// base's space when its view format's differs (an sRGB chain over a UNORM one read as sRGB-encoded, or the reverse).
void mirror_focus_constants(const Mirror& m, const FrameMeta& fm, bool baseLinear, bool unormSrgb,
                            float (&c)[kFocusConstants]) {
    std::memset(c, 0, sizeof(c));
    const bool focusLinear = is_srgb(m.focusViewFormat) || is_float(m.focusViewFormat) || !unormSrgb;
    c[5] = fm.kind == FocusKind::Quad ? 2.0f : 1.0f;
    c[6] = static_cast<float>(fm.blend);
    c[7] = baseLinear == focusLinear ? 0.0f : baseLinear ? 2.0f : 1.0f;
    c[8] = fm.crop.l, c[9] = fm.crop.r, c[10] = fm.crop.u, c[11] = fm.crop.d;
    c[12] = fm.focusTan.l, c[13] = fm.focusTan.r, c[14] = fm.focusTan.u, c[15] = fm.focusTan.d;
    float su = 0, sv = 0;
    mirror_uv_extent(fm.focusW, fm.focusH, m.focusWidth, m.focusHeight, su, sv);
    c[16] = su, c[17] = sv;
    c[18] = m.focusWidth ? 0.5f / static_cast<float>(m.focusWidth) : 0.0f;
    c[19] = m.focusHeight ? 0.5f / static_cast<float>(m.focusHeight) : 0.0f;
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k)
            c[20 + r * 4 + k] = fm.rotation[r * 3 + k];
    const MirrorQuadInEye& q = fm.quad;
    c[32] = q.centre.x, c[33] = q.centre.y, c[34] = q.centre.z, c[35] = q.width;
    c[36] = q.right.x, c[37] = q.right.y, c[38] = q.right.z, c[39] = q.height;
    c[40] = q.up.x, c[41] = q.up.y, c[42] = q.up.z;
}

void mirror_stats(Mirror& m, int64_t now) {
    if (!m.statsAt) {
        m.statsAt = now;
        return;
    }
    if (now - m.statsAt < qpc_ms(kStatsMs))
        return;
    logf("mirror: mirror side, last %.0f s: %llu frames drawn, %llu newer than the last drawn but passed over (the "
         "window's monitor slower than the headset), %llu window paints (avg %.2f ms, max %.2f ms on the mirror thread: readback + GDI), "
         "%llu Spout frames, %llu with the focus layer stacked",
         ms_of(now - m.statsAt) / 1000.0, static_cast<unsigned long long>(m.drawn), static_cast<unsigned long long>(m.skipped),
         static_cast<unsigned long long>(m.presents), m.presents ? ms_of(m.presentTicks) / m.presents : 0.0,
         ms_of(m.presentMaxTicks), static_cast<unsigned long long>(m.spoutFrames),
         static_cast<unsigned long long>(m.focusDrawn));
    m.drawn = m.skipped = m.presents = m.spoutFrames = m.focusDrawn = 0;
    m.presentTicks = m.presentMaxTicks = 0;
    m.statsAt = now;
}

void mirror_thread_main() {
    Mirror m;
    MirrorSettings s{}, logged{};
    bool first = true;
    int64_t settingsAt = 0;
    for (;;) {
        {
            std::lock_guard guard(mt.mutex);
            if (mt.stop)
                break;
        }
        MsgWaitForMultipleObjects(1, &frameEvent, FALSE, 100, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const int64_t now = qpc_now();
        if (now - settingsAt >= qpc_ms(kSettingsMs)) {
            settingsAt = now;
            s = read_mirror_settings(live.ini.c_str());
            eyeWanted.store(s.eye, std::memory_order_relaxed);
            fovWanted.store(s.fov, std::memory_order_relaxed);
            if (first || !(s == logged)) {
                logf("mirror: [mirror] enabled=%d window=%d spout=%d eye=%s fov=%d feed_width=%d unorm_srgb=%d%s",
                     s.on, s.window, s.spout, s.eye ? "right" : "left", s.fov, s.feedWidth, s.unormSrgb,
                     first ? " (at session start)" : " (changed live)");
                if (!s.window || !logged.window)
                    m.userClosed = false;  // turning the window off and on brings it back
                logged = s;
                first = false;
            }
        }
        if (!s.on) {
            wanted.store(false, std::memory_order_relaxed);
            if (m.device)
                mirror_close_device(m);
            continue;
        }
        if (!mirror_make_device(m)) {
            wanted.store(false, std::memory_order_relaxed);
            continue;
        }
        if (s.window && !m.userClosed)
            mirror_make_window(m);
        else if (m.window)
            mirror_close_window(m);
        if (!s.spout && m.feed)
            mirror_close_feed(m);
        const bool outputs = m.window || (s.spout && !m.spoutFailed);
        wanted.store(outputs, std::memory_order_relaxed);
        if (!outputs || !mirror_open_slots(m))
            continue;
        const uint64_t packed = latest.load(std::memory_order_acquire);
        const uint64_t v = packed >> 8;
        const uint32_t slot = static_cast<uint32_t>(packed & 0xff);
        if (v <= m.shown || slot >= kSlots)
            continue;
        if (m.shown)
            m.skipped += v - m.shown - 1;  // frames published while the mirror was busy (it shows only the newest)
        m.ctx->Wait(m.written.Get(), v);  // on the GPU: the game's copy of frame v done
        const bool encode = is_srgb(m.viewFormat) || is_float(m.viewFormat) || !s.unormSrgb;
        const uint32_t size = slotSize[slot].load(std::memory_order_relaxed);
        const float u = m.width ? std::min(1.0f, static_cast<float>(size >> 16) / m.width) : 1.0f;
        const float uv = m.height ? std::min(1.0f, static_cast<float>(size & 0xffff) / m.height) : 1.0f;
        ID3D11ShaderResourceView* nullSrv = nullptr;
        // This frame's focus layer, if it had one (FrameMeta, written before the frame's fence signal): stacked over
        // the base by psf. None, or its slots not open: the base alone, exactly as without a focus layer.
        FrameMeta fm;
        {
            std::lock_guard guard(metaMutex);
            fm = meta[slot];
        }
        float focusConstants[kFocusConstants];
        const float* focus = nullptr;
        if (fm.hasFocus && fm.value == v && fm.focusSlot < kSlots && m.psf && mirror_open_focus_slots(m) &&
            fm.focusGeneration == m.focusGeneration) {
            mirror_focus_constants(m, fm, encode, s.unormSrgb != 0, focusConstants);
            focus = focusConstants;
            ++m.focusDrawn;
        }
        if (s.spout && mirror_make_feed(m, static_cast<uint32_t>(s.feedWidth))) {
            m.ctx->PSSetShaderResources(0, 1, m.srvs[slot].GetAddressOf());
            if (focus)
                m.ctx->PSSetShaderResources(1, 1, m.focusSrvs[fm.focusSlot].GetAddressOf());
            mirror_draw(m, m.feedRtv.Get(), m.feedW, m.feedH, false, encode, u, uv, focus);
            ++m.spoutFrames;
        }
        const bool toWindow = m.window && mirror_window_targets(m);
        if (toWindow) {
            m.ctx->PSSetShaderResources(0, 1, m.srvs[slot].GetAddressOf());
            if (focus)
                m.ctx->PSSetShaderResources(1, 1, m.focusSrvs[fm.focusSlot].GetAddressOf());
            mirror_draw(m, m.backbuffer.Get(), m.windowW, m.windowH, true, encode, u, uv, focus);
        }
        m.ctx->PSSetShaderResources(0, 1, &nullSrv);
        if (focus)
            m.ctx->PSSetShaderResources(1, 1, &nullSrv);
        m.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        m.ctx->Signal(m.readFence.Get(), v);  // the slot's free once this is reached
        m.ctx->Flush();
        m.shown = v;
        ++m.drawn;
        if (toWindow) {
            const int64_t before = qpc_now();
            const bool painted = mirror_window_paint(m);
            const int64_t took = qpc_now() - before;
            if (painted) {
                ++m.presents;
                m.presentTicks += took;
                m.presentMaxTicks = std::max(m.presentMaxTicks, took);
            }
        }
        mirror_stats(m, qpc_now());
    }
    wanted.store(false, std::memory_order_relaxed);
    mirror_close_device(m);
    mirrorForWindow = nullptr;
}

}  // namespace

void mirror_wrap_dispatch(Dispatch& d) {
    real.CreateSwapchain = d.CreateSwapchain;
    real.DestroySwapchain = d.DestroySwapchain;
    real.EnumerateSwapchainImages = d.EnumerateSwapchainImages;
    real.AcquireSwapchainImage = d.AcquireSwapchainImage;
    real.ReleaseSwapchainImage = d.ReleaseSwapchainImage;
    real.EndFrame = d.EndFrame;
    d.CreateSwapchain = mirror_create_swapchain;
    d.DestroySwapchain = mirror_destroy_swapchain;
    d.AcquireSwapchainImage = mirror_acquire;
    d.ReleaseSwapchainImage = mirror_release;
    d.EndFrame = mirror_end_frame;
}

void mirror_focus_chain(XrSwapchain chain) {
    std::lock_guard guard(chainsMutex);
    if (auto it = chains.find(chain); it != chains.end())
        it->second.focus = true;
}

void mirror_session_created(const XrBaseInStructure* binding) {
    {
        std::lock_guard guard(gameMutex);
        game_side() = GameSide{};
        if (!game_start(binding)) {
            game_side().api = Api::None;
            return;
        }
    }
    latest.store(0);
    slotsOpenFailed.store(0);  // this session's generations start again at 1
    focusOpenFailed.store(0);
    if (!frameEvent)
        frameEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        std::lock_guard guard(mt.mutex);
        mt.stop = false;
    }
    mt.thread = std::thread(mirror_thread_main);
}

void mirror_session_destroyed() {
    if (mt.thread.joinable()) {
        {
            std::lock_guard guard(mt.mutex);
            mt.stop = true;
        }
        SetEvent(frameEvent);
        mt.thread.join();
    }
    wanted.store(false);
    {
        std::lock_guard guard(gameMutex);
        game_release_slots();
        game_release_focus_slots();
        close_handle(game_side().fenceHandle);
        {
            std::lock_guard g(pubMutex);
            pub = Published{};
        }
        game_side() = GameSide{};
    }
    std::lock_guard c(chainsMutex);
    eyeSubs[0].clear();
    eyeSubs[1].clear();
    focusSubs.clear();
    focusPresent = false;
    focusEver.store(false);
    mirrorEndFrames = 0;
    relogCrop.store(true);
}

}  // namespace simqvfr::layer
