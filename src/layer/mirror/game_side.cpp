// The clean mirror's game side (layer/mirror.h): the shared slots on the game's device, the copy at each release and
// the frame published at its xrEndFrame, for the base eye and the focus layer.
#include "layer/mirror/shared.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "log.h"
#include "quad/mirror_crop.h"
#include "quad/mirror_focus.h"
#include "layer/layer.h"

namespace simqvfr::layer {

// views4.cpp (state.h's game adapter, whose name this file's own `game` would hide): marks this thread's D3D12 work as
// the layer's, so a mod hooking the game's command lists (ACE's replay) never records the mirror's copies as the game's.
void layer_gpu_scope(bool ours);

namespace mirror_impl {

namespace {

// The mirror's D3D12 recording on the game's queue, inside the game's xrReleaseSwapchainImage, as the layer's own work.
struct OurGpuWork {
    OurGpuWork() { layer_gpu_scope(true); }
    ~OurGpuWork() { layer_gpu_scope(false); }
    OurGpuWork(const OurGpuWork&) = delete;
    OurGpuWork& operator=(const OurGpuWork&) = delete;
};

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

// A chain submitted as the eye's final image within this many xrEndFrames is copied at its releases; one that hasn't
// been (a menu chain the game stopped submitting, but still renders into) isn't: its copies were never shown and cost
// a full-size GPU copy each (4106 copies for 2053 published). Frame generation alternates two chains, and
// a late real frame lets the generated chain show twice in a row, so 4 keeps both live; a chain that comes back after
// longer is copied at its xrEndFrame instead (D3D11), as a chain's first frame is.
constexpr uint64_t kCopyWindowFrames = 4;

std::atomic<uint64_t> staleReleases{0};  // releases of an eye chain not submitted lately: not copied

// The two shared handles the game's side makes for a slot texture, logged as one line on failure.
const char* api_name(Api a) { return a == Api::D3D11 ? "D3D11" : a == Api::D3D12 ? "D3D12" : "none"; }

}  // namespace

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

namespace {

// The slots for a crop of `w` x `h` from an image of resource format `resource` (typed view `view`), made on the
// game's device and shared. Logged once made, and once if it fails (then the mirror stays off this session).
//
// The slots only grow: a crop that fits goes in their top left, its size published with the frame (slotSize). Two
// sources of different sizes in turn (LMU's menu: its own 1820x1461 eye chain and the layer's 5190-wide output, every
// frame) once made the slots again twice a frame, ~160 MB each time, until the game crashed.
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
    // tests/mirror_share_test.cpp; ACE's first run), and D3D12 copies between formats of one typeless group.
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

}  // namespace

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

namespace {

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

}  // namespace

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

namespace {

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

}  // namespace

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

namespace {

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

}  // namespace

Publish game_publish(XrSwapchain chain, uint32_t released, const XrRect2Di& rect, uint32_t arrayIndex, bool last,
                     const FocusSubmit* focus) {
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

}  // namespace mirror_impl

}  // namespace simqvfr::layer
