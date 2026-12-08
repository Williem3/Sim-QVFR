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
#include "quad/mirror_settings.h"
#include "layer/layer.h"
#include "layer/spout_sender.h"

namespace simqvfr::layer {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kSlots = 3;           // shared texture slots: the game writes one while the mirror reads another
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
    std::vector<void*> images;                 // ID3D11Texture2D* or ID3D12Resource*, the runtime's
    bool enumerated = false;
};

struct Source {  // the first projection layer of the last xrEndFrame the runtime got
    bool valid = false;
    XrSwapchain chain[2]{};
    XrRect2Di rect[2]{};
    uint32_t arrayIndex[2]{};
    XrFovf fov[2]{};
    XrQuaternionf orientation[2]{};
};

struct Real {  // the runtime's functions the wrappers call
    PFN_xrCreateSwapchain CreateSwapchain = nullptr;
    PFN_xrDestroySwapchain DestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
} real;

std::mutex chainsMutex;  // chains, source
std::map<XrSwapchain, ChainInfo> chains;
Source source;
XrSwapchain sourceLogged[2]{};
XrRect2Di rectLogged[2]{};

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
    HANDLE written = nullptr;            // the game's fence: value n = slot (n - 1) % kSlots holds frame n
    HANDLE readFence = nullptr;          // the mirror's fence (it makes it): value n = done reading frame n
    uint32_t readGeneration = 0;
    LUID adapter{};
    bool adapterKnown = false;
    const char* api = "none";
};
std::mutex pubMutex;
Published pub;
std::atomic<uint64_t> latest{0};  // the newest frame written (fence value)
HANDLE frameEvent = nullptr;      // set after each copy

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
    // the slots
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, viewFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> t11[kSlots];
    ComPtr<ID3D12Resource> t12[kSlots];
    HANDLE handles[kSlots]{};
    ComPtr<ID3D11Fence> f11;
    ComPtr<ID3D12Fence> f12;
    HANDLE fenceHandle = nullptr;
    uint64_t value = 0;  // the last value signalled
    // the mirror's read fence, opened here
    uint32_t readGeneration = 0;
    ComPtr<ID3D11Fence> read11;
    ComPtr<ID3D12Fence> read12;
    bool broken = false;  // a creation failed: no more copies this session (logged once)
    bool msaaLogged = false, cropLogged = false;
    // stats since the last line
    uint64_t copies = 0, behind = 0, busy = 0;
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
    if (game.api == Api::D3D12 && game.f12 && game.value) {  // the GPU done with the last copy first
        if (game.f12->GetCompletedValue() < game.value) {
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (done && SUCCEEDED(game.f12->SetEventOnCompletion(game.value, done)))
                WaitForSingleObject(done, 1000);
            if (done)
                CloseHandle(done);
        }
    }
    for (uint32_t i = 0; i < kSlots; ++i) {
        game.t11[i].Reset();
        game.t12[i].Reset();
        close_handle(game.handles[i]);
    }
    game.width = game.height = 0;
}

// The slots for a crop of `w` x `h` from an image of resource format `resource` (typed view `view`), made on the
// game's device and shared. Logged once made, and once if it fails (then the mirror stays off this session).
bool game_make_slots(uint32_t w, uint32_t h, DXGI_FORMAT resource, DXGI_FORMAT view) {
    if (game.width == w && game.height == h && game.viewFormat == view)
        return true;
    game_release_slots();
    const DXGI_FORMAT family = typeless_of(resource != DXGI_FORMAT_UNKNOWN ? resource : view);
    DXGI_FORMAT made = family;
    HRESULT hr = E_FAIL;
    for (int attempt = 0; attempt < 2; ++attempt) {
        made = attempt == 0 ? family : view;  // typeless first; some drivers share only typed textures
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
        if (made == view)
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
        ++pub.generation;
        pub.width = w;
        pub.height = h;
        pub.format = made;
        pub.viewFormat = view;
        for (uint32_t i = 0; i < kSlots; ++i)
            pub.slots[i] = game.handles[i];
        pub.written = game.fenceHandle;
    }
    logf("mirror: %u shared slots %ux%u (format %d, shown as %d) made on the game's %s device", kSlots, w, h,
         static_cast<int>(made), static_cast<int>(view), api_name(game.api));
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
    logf("mirror: game side, last %.0f s: %llu frames copied, %llu skipped (the mirror still reading that slot), %llu "
         "skipped (the GPU still on that slot's last copy); copy CPU avg %.3f ms, max %.3f ms",
         ms_of(now - game.statsAt) / 1000.0, static_cast<unsigned long long>(game.copies),
         static_cast<unsigned long long>(game.behind), static_cast<unsigned long long>(game.busy),
         game.copies ? ms_of(game.cpuTicks) / static_cast<double>(game.copies) : 0.0, ms_of(game.cpuMaxTicks));
    game.copies = game.behind = game.busy = 0;
    game.cpuTicks = game.cpuMaxTicks = 0;
    game.statsAt = now;
}

// Called by the release wrapper, before the runtime gets the image back: copy the crop if `chain` holds the wanted
// eye's final image.
void game_copy(XrSwapchain chain) {
    const int eye = eyeWanted.load(std::memory_order_relaxed);
    XrRect2Di rect;
    uint32_t arrayIndex;
    XrFovf fov;
    XrQuaternionf orientation[2];
    ChainInfo info;
    void* image = nullptr;
    {
        std::lock_guard guard(chainsMutex);
        if (!source.valid || source.chain[eye] != chain)
            return;
        auto it = chains.find(chain);
        if (it == chains.end() || it->second.acquired == UINT32_MAX)
            return;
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
        if (c.acquired >= c.images.size())
            return;
        image = c.images[c.acquired];
        info = c;
        rect = source.rect[eye];
        arrayIndex = source.arrayIndex[eye];
        fov = source.fov[eye];
        orientation[0] = source.orientation[0];
        orientation[1] = source.orientation[1];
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
    float tx = 0, ty = 0;
    auto q = [](const XrQuaternionf& o) { return MirrorQuat{o.x, o.y, o.z, o.w}; };
    if (!mirror_forward_in_eye(q(orientation[eye]), q(orientation[0]), q(orientation[1]), tx, ty))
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
    uint32_t mips = info.mips, arraySize = info.arraySize;
    if (game.api == Api::D3D11) {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(image)->GetDesc(&d);
        resourceFormat = d.Format;
        mips = d.MipLevels;
        arraySize = d.ArraySize;
    } else {
        const D3D12_RESOURCE_DESC d = static_cast<ID3D12Resource*>(image)->GetDesc();
        resourceFormat = d.Format;
        mips = d.MipLevels;
        arraySize = d.DepthOrArraySize;
    }
    if (relogCrop.exchange(false)) {
        logf("mirror: eye %s from chain %p: rect %d,%d %dx%d array %u, image format %d (view %d), FOV L%.1f R%.1f U%.1f "
             "D%.1f deg, head forward at %.3f,%.3f in the eye: crop %ux%u at %d,%d (%d deg, 16:9)",
             eye ? "right" : "left", static_cast<void*>(chain), rect.offset.x, rect.offset.y, rect.extent.width,
             rect.extent.height, arrayIndex, static_cast<int>(resourceFormat), static_cast<int>(info.format),
             fov.angleLeft * 57.2958f, fov.angleRight * 57.2958f, fov.angleUp * 57.2958f, fov.angleDown * 57.2958f, tx,
             ty, box.width, box.height, box.x, box.y, fovWanted.load());
    }
    if (!game_make_slots(box.width, box.height, resourceFormat, info.format))
        return;
    game_open_read_fence();
    const uint64_t n = game.value + 1;
    const uint32_t slot = static_cast<uint32_t>((n - 1) % kSlots);
    // The slot's last frame (n - kSlots) must be read by now, or this frame isn't copied: the game never waits.
    if (n > kSlots && game_read_done() < n - kSlots) {
        ++game.behind;
        game_stats(qpc_now());
        return;
    }
    const UINT srcSub = arrayIndex * mips;  // mip 0 of that array slice
    const int32_t left = rect.offset.x + box.x, top = rect.offset.y + box.y;
    if (game.api == Api::D3D11) {
        const D3D11_BOX b{static_cast<UINT>(left), static_cast<UINT>(top), 0, static_cast<UINT>(left) + box.width,
                          static_cast<UINT>(top) + box.height, 1};
        game.ctx->CopySubresourceRegion(game.t11[slot].Get(), 0, 0, 0, 0, static_cast<ID3D11Texture2D*>(image),
                                        srcSub, &b);
        game.ctx->Signal(game.f11.Get(), n);
    } else {
        if (n > kSlots && game.f12->GetCompletedValue() < n - kSlots) {  // that slot's allocator still in flight
            ++game.busy;
            game_stats(qpc_now());
            return;
        }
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
        game.queue->Signal(game.f12.Get(), n);
    }
    (void)arraySize;
    game.value = n;
    latest.store(n, std::memory_order_release);
    SetEvent(frameEvent);
    const int64_t end = qpc_now();
    ++game.copies;
    game.cpuTicks += end - start;
    game.cpuMaxTicks = std::max(game.cpuMaxTicks, end - start);
    game_stats(end);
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
        if (source.chain[0] == chain || source.chain[1] == chain)
            source.valid = false;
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
    if (wanted.load(std::memory_order_relaxed))
        game_copy(chain);
    return real.ReleaseSwapchainImage(chain, info);
}

XrResult XRAPI_CALL mirror_end_frame(XrSession session, const XrFrameEndInfo* info) {
    if (info) {
        const XrCompositionLayerProjection* proj = nullptr;
        for (uint32_t i = 0; i < info->layerCount && !proj; ++i)
            if (info->layers[i] && info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION)
                proj = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
        std::lock_guard guard(chainsMutex);
        if (proj && proj->viewCount >= 2) {
            source.valid = true;
            for (int e = 0; e < 2; ++e) {
                const XrCompositionLayerProjectionView& v = proj->views[e];
                source.chain[e] = v.subImage.swapchain;
                source.rect[e] = v.subImage.imageRect;
                source.arrayIndex[e] = v.subImage.imageArrayIndex;
                source.fov[e] = v.fov;
                source.orientation[e] = v.pose.orientation;
            }
            if (wanted.load(std::memory_order_relaxed)) {
                const int e = eyeWanted.load(std::memory_order_relaxed);
                if (source.chain[e] != sourceLogged[e] || std::memcmp(&source.rect[e], &rectLogged[e], sizeof(XrRect2Di))) {
                    sourceLogged[e] = source.chain[e];
                    rectLogged[e] = source.rect[e];
                    logf("mirror: the runtime's projection layer: %s eye in chain %p rect %d,%d %dx%d array %u (%u "
                         "layers in the frame)",
                         e ? "right" : "left", static_cast<void*>(source.chain[e]), source.rect[e].offset.x,
                         source.rect[e].offset.y, source.rect[e].extent.width, source.rect[e].extent.height,
                         source.arrayIndex[e], info->layerCount);
                    relogCrop.store(true);  // the next copy logs its crop again
                }
            }
        } else {
            source.valid = false;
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
    // the window
    HWND window = nullptr;
    bool userClosed = false, resize = false;
    ComPtr<IDXGISwapChain1> swapchain;
    ComPtr<ID3D11RenderTargetView> backbuffer;
    uint32_t windowW = 0, windowH = 0;
    // the Spout feed
    ComPtr<ID3D11Texture2D> feed;
    ComPtr<ID3D11RenderTargetView> feedRtv;
    HANDLE feedHandle = nullptr;
    uint32_t feedW = 0, feedH = 0;
    SpoutSender spout;
    bool spoutFailed = false;
    // stats
    uint64_t drawn = 0, presents = 0, spoutFrames = 0;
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

void mirror_close_window(Mirror& m) {
    m.backbuffer.Reset();
    m.swapchain.Reset();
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
    {
        std::lock_guard guard(pubMutex);
        pub.readFence = nullptr;
        ++pub.readGeneration;
    }
    close_handle(m.readHandle);
    m.readFence.Reset();
    m.constants.Reset();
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

bool mirror_open_slots(Mirror& m) {
    Published p;
    {
        std::lock_guard guard(pubMutex);
        p = pub;
    }
    if (!p.generation || p.generation == m.generation)
        return m.generation != 0;
    mirror_close_slots(m);
    HRESULT hr = m.device->OpenSharedFence(p.written, IID_PPV_ARGS(&m.written));
    for (uint32_t i = 0; i < kSlots && SUCCEEDED(hr); ++i) {
        hr = m.device->OpenSharedResource1(p.slots[i], IID_PPV_ARGS(&m.slots[i]));
        if (SUCCEEDED(hr)) {
            D3D11_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = p.viewFormat;
            v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            v.Texture2D.MipLevels = 1;
            hr = m.device->CreateShaderResourceView(m.slots[i].Get(), &v, &m.srvs[i]);
        }
    }
    if (FAILED(hr)) {
        logf("mirror: the game's shared slots (generation %u, %ux%u, format %d shown as %d) couldn't be opened on the "
             "mirror's device (0x%08lx)",
             p.generation, p.width, p.height, static_cast<int>(p.format), static_cast<int>(p.viewFormat),
             static_cast<unsigned long>(hr));
        mirror_close_slots(m);
        m.generation = p.generation;  // not retried until the game makes new ones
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
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = d.Height = 0;  // the client area
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    HRESULT hr = m.factory->CreateSwapChainForHwnd(m.device.Get(), m.window, &d, nullptr, nullptr, &m.swapchain);
    if (SUCCEEDED(hr))
        m.factory->MakeWindowAssociation(m.window, DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(hr)) {
        logf("mirror: the window's swapchain couldn't be made (0x%08lx)", static_cast<unsigned long>(hr));
        mirror_close_window(m);
        return false;
    }
    ShowWindow(m.window, SW_SHOWNOACTIVATE);
    m.resize = true;
    log_line("mirror: window \"Sim-QVFR Mirror\" open (1280x720; it never takes focus from the game)");
    return true;
}

bool mirror_window_targets(Mirror& m) {
    if (!m.swapchain)
        return false;
    if (m.resize || !m.backbuffer) {
        m.resize = false;
        m.backbuffer.Reset();
        m.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        m.ctx->Flush();
        RECT c{};
        GetClientRect(m.window, &c);
        const UINT w = std::max<LONG>(c.right - c.left, 8), h = std::max<LONG>(c.bottom - c.top, 8);
        if (FAILED(m.swapchain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0)))
            return false;
        ComPtr<ID3D11Texture2D> buffer;
        if (FAILED(m.swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer))) ||
            FAILED(m.device->CreateRenderTargetView(buffer.Get(), nullptr, &m.backbuffer)))
            return false;
        m.windowW = w;
        m.windowH = h;
    }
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

void mirror_draw(Mirror& m, ID3D11RenderTargetView* target, uint32_t tw, uint32_t th, bool letterbox, bool encode) {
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
    const float constants[8] = {0, 0, 1, 1, encode ? 1.0f : 0.0f, 0, 0, 0};
    m.ctx->UpdateSubresource(m.constants.Get(), 0, nullptr, constants, 0, 0);
    m.ctx->OMSetRenderTargets(1, &target, nullptr);
    m.ctx->RSSetViewports(1, &vp);
    m.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m.ctx->IASetInputLayout(nullptr);
    m.ctx->VSSetShader(m.vs.Get(), nullptr, 0);
    m.ctx->PSSetShader(m.ps.Get(), nullptr, 0);
    m.ctx->PSSetConstantBuffers(0, 1, m.constants.GetAddressOf());
    m.ctx->PSSetSamplers(0, 1, m.sampler.GetAddressOf());
    m.ctx->Draw(3, 0);
}

void mirror_stats(Mirror& m, int64_t now) {
    if (!m.statsAt) {
        m.statsAt = now;
        return;
    }
    if (now - m.statsAt < qpc_ms(kStatsMs))
        return;
    logf("mirror: mirror side, last %.0f s: %llu frames drawn, %llu window presents (avg %.2f ms, max %.2f ms "
         "blocked in Present), %llu Spout frames",
         ms_of(now - m.statsAt) / 1000.0, static_cast<unsigned long long>(m.drawn),
         static_cast<unsigned long long>(m.presents), m.presents ? ms_of(m.presentTicks) / m.presents : 0.0,
         ms_of(m.presentMaxTicks), static_cast<unsigned long long>(m.spoutFrames));
    m.drawn = m.presents = m.spoutFrames = 0;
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
        const uint64_t v = latest.load(std::memory_order_acquire);
        if (v <= m.shown)
            continue;
        const uint32_t slot = static_cast<uint32_t>((v - 1) % kSlots);
        m.ctx->Wait(m.written.Get(), v);  // on the GPU: the game's copy of frame v done
        const bool encode = is_srgb(m.viewFormat) || is_float(m.viewFormat) || !s.unormSrgb;
        ID3D11ShaderResourceView* nullSrv = nullptr;
        if (s.spout && mirror_make_feed(m, static_cast<uint32_t>(s.feedWidth))) {
            m.ctx->PSSetShaderResources(0, 1, m.srvs[slot].GetAddressOf());
            mirror_draw(m, m.feedRtv.Get(), m.feedW, m.feedH, false, encode);
            ++m.spoutFrames;
        }
        const bool toWindow = m.window && mirror_window_targets(m);
        if (toWindow) {
            m.ctx->PSSetShaderResources(0, 1, m.srvs[slot].GetAddressOf());
            mirror_draw(m, m.backbuffer.Get(), m.windowW, m.windowH, true, encode);
        }
        m.ctx->PSSetShaderResources(0, 1, &nullSrv);
        m.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        m.ctx->Signal(m.readFence.Get(), v);  // the slot's free once this is reached
        m.ctx->Flush();
        m.shown = v;
        ++m.drawn;
        if (toWindow) {
            const int64_t before = qpc_now();
            m.swapchain->Present(1, 0);
            const int64_t took = qpc_now() - before;
            ++m.presents;
            m.presentTicks += took;
            m.presentMaxTicks = std::max(m.presentMaxTicks, took);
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
        close_handle(game_side().fenceHandle);
        {
            std::lock_guard g(pubMutex);
            pub = Published{};
        }
        game_side() = GameSide{};
    }
    std::lock_guard c(chainsMutex);
    source = Source{};
    relogCrop.store(true);
}

}  // namespace simqvfr::layer
