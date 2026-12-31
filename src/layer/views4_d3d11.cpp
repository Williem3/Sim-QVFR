// views4 on D3D11: composing the game's four views into the eyes' output chain, or, with focus_layer and native quad
// views, the focus views' own layer and the periphery (the state: v4d3d11, state.h). Called from views4_submit.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

#include <dxgi1_4.h>
#include <wrl/client.h>

#include "engine/context_hooks.h"
#include "engine/d3d11_copy_guard.h"
#include "probe/frame_parts.h"
#include "games/adapter.h"
#include "log.h"
#include "probe/d3d11_capture.h"
#include "quad/compositor.h"
#include "quad/even_rect.h"
#include "quad/focus_turn.h"
#include "quad/fov_crop.h"
#include "quad/helmet.h"
#include "quad/native_quad.h"
#include "quad/output_density.h"
#include "quad/showcase.h"
#include "engine/gpu_marks.h"
#include "xr.h"
#include "layer/layer.h"
#include "layer/mirror.h"
#include "layer/views4_internal.h"

namespace simqvfr::layer {

namespace {

// wmr fixed output (v4d3d11_fixed_again): `chain` is about to be destroyed, so the views last sent on it can't go out
// again.
void v4d3d11_forget_fixed_last(XrSwapchain chain) {
    if (v4d3d11.fixedLastValid && v4d3d11.fixedLast[0].subImage.swapchain == chain)
        v4d3d11.fixedLastValid = false;
}

// The D3D11 output chain and compositor, made at the first composition (the game's format, double wide, each eye the
// native eye at the focus density's scale: quad/output_density.h). Made again larger when a live change wants more
// than it holds; the old chain goes a few compositions later. False: v4d3d11.failed, with the reason logged once.
bool v4d3d11_resources(XrSession session, int64_t format) {
    if (v4d3d11.retiredChain && --v4d3d11.retiredFrames <= 0) {
        v4d3d11_forget_fixed_last(v4d3d11.retiredChain);
        next.DestroySwapchain(v4d3d11.retiredChain);
        v4d3d11.retiredChain = XR_NULL_HANDLE;
    }
    const bool growing = v4d3d11.outChain != XR_NULL_HANDLE;
    static unsigned vramRetry = 0;
    static double vramLogged = 0;
    if (growing) {
        bool grow;
        {
            std::lock_guard guard(quad.mutex);
            // A chain capped by the video memory left: memory is looked at again every 900 compositions (a remake's
            // twins gone, the runtime's own memory back), the chain grown when it now fits.
            if (v4d3d11.outDensity.vramCap >= 1 && ++vramRetry >= 900) {
                vramRetry = 0;
                v4d3d11.outDensity.vramCap = 0;  // (the next composition's views4_output_density lifts the cap)
            }
            const OutputDensity& d = v4d3d11.outDensity;
            grow = !v4d3d11.growFailed && d.target > d.chainScale + 1e-9 && d.cap > d.chainScale + 1e-9;
        }
        // Not while its image is left acquired (a timed-out wait) or the last old chain is still waiting to go.
        if (!grow || v4d3d11.outPending.acquired || v4d3d11.retiredChain)
            return true;
    }
    if (v4d3d11.failed)
        return false;
    if (!growing)
        v4d3d11.failed = true;  // until everything below is made
    uint32_t nativeW, nativeH;
    ID3D11Device* device;
    OutputDensity density;
    {
        std::lock_guard guard(quad.mutex);
        nativeW = quad.nativeW;
        nativeH = quad.nativeH;
        device = sessionGraphics.d3d11;
        density = v4d3d11.outDensity;
        if (nativeW && nativeH)
            views4_output_chain(density, true);
    }
    if (!device || !nativeW || !nativeH) {
        log_line("views4 d3d11: no D3D11 device or native eye size; the headset shows views 0-1");
        return growing;
    }
    // Within the video memory left (output_vram_scale): a chain the game's memory can't take is made smaller, and the
    // output density stays capped there for the session (no larger chain asked for every frame).
    if (density.chainScale > 1) {
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
        DXGI_QUERY_VIDEO_MEMORY_INFO m{};
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter.As(&adapter3)) &&
            SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m)) && m.Budget) {
            // (a larger chain replaces the one held: its memory comes back)
            const double held = growing ? 2.0 * 4.0 * 2.0 * v4d3d11.outW * v4d3d11.outH * 3 : 0.0;
            const double headroom = static_cast<double>(m.Budget) - static_cast<double>(m.CurrentUsage) + held;
            const double reserve = 1024.0 * 1024.0 * 1024.0;
            const double fits = output_vram_scale(density.chainScale, nativeW, nativeH, 3, headroom, reserve);
            const bool capped = fits < density.chainScale - 1e-9;
            if (!capped || std::fabs(fits - vramLogged) > 1e-9)
                logf("views4 d3d11: video memory %llu MB used of a %llu MB budget before the output chain at %.0f%% of the "
                     "native eye%s",
                     static_cast<unsigned long long>(m.CurrentUsage >> 20), static_cast<unsigned long long>(m.Budget >> 20),
                     density.chainScale * 100, capped ? "" : " (it fits)");
            if (capped) {
                std::lock_guard guard(quad.mutex);
                const double was = density.chainScale;
                v4d3d11.outDensity.vramCap = fits;
                density.vramCap = fits;
                views4_output_chain(density);
                if (std::fabs(fits - vramLogged) > 1e-9)
                    logf("views4 d3d11: the output chain at %.0f%% of the native eye, not %.0f%%: the video memory left (%.0f "
                         "MB, 1024 MB kept for the game) takes no more; looked at again every 900 compositions",
                         density.chainScale * 100, was * 100, headroom / (1024.0 * 1024.0));
                vramLogged = fits;
                if (growing && density.chainScale <= v4d3d11.outDensity.chainScale + 1e-9) {
                    v4d3d11.outDensity.cap = std::min(v4d3d11.outDensity.cap, fits);
                    return true;  // the chain it has is as large as memory allows
                }
            }
        }
    }
    if (!v4d3d11.compositor.ready() && !v4d3d11.compositor.initialize(device, static_cast<DXGI_FORMAT>(format))) {
        log_line("views4 d3d11: compositor unavailable; the headset shows views 0-1");
        return false;
    }
    XrSwapchainCreateInfo out{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    out.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    out.format = format;
    out.sampleCount = out.faceCount = out.mipCount = 1;
    // Both eyes side by side, or (density.slices: two don't fit across the runtime's largest image, Varjo) each in a
    // slice of its own at the whole width.
    out.arraySize = density.slices ? 2 : 1;
    out.width = density.slices ? density.eyeW : 2 * density.eyeW;
    out.height = density.eyeH;
    XrSwapchain chain = XR_NULL_HANDLE;
    XrResult r = next.CreateSwapchain(session, &out, &chain);
    uint32_t count = 0;
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(chain, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(r)) {
        if (chain)
            next.DestroySwapchain(chain);
        if (growing) {  // the chain it has stays, at its own size
            logf("views4 d3d11: a larger output chain %ux%u (%u slices) failed (%d); the output stays %ux%u per eye",
                 out.width, out.height, out.arraySize, r, v4d3d11.outW, v4d3d11.outH);
            v4d3d11.growFailed = true;
            return true;
        }
        logf("views4 d3d11: output swapchain %ux%u (%u slices) failed (%d); the headset shows views 0-1", out.width,
             out.height, out.arraySize, r);
        v4d3d11.compositor.shutdown();
        return false;
    }
    if (growing) {
        // The old chain's last image went out with an earlier frame; the runtime may still read it for a few.
        v4d3d11.retiredChain = v4d3d11.outChain;
        v4d3d11.retiredFrames = 8;
        v4d3d11.outImages.clear();
    }
    v4d3d11.outChain = chain;
    v4d3d11.outLast = UINT32_MAX;
    v4d3d11.outFormat = out.format;
    for (const auto& image : images)
        v4d3d11.outImages.push_back(image.texture);
    d3d11_capture_images(chain, images.data(), count);  // d3d11_capture_frame saves the composed output too
    {
        std::lock_guard guard(quad.mutex);
        v4d3d11.outDensity = density;
        v4d3d11.outDensity.logged = 0;  // its scale logged again at the next composition
    }
    v4d3d11.outW = density.eyeW;
    v4d3d11.outH = density.eyeH;
    v4d3d11.failed = false;
    logf("views4 d3d11: %soutput chain %p %ux%u%s (%u images, format %lld, ~%.0f MB at 4 bytes a pixel; %.0f%% of the "
         "%ux%u native eye, up to %.0f%%), focus box %.0f%% x %.0f%%, feather %.0f%%",
         growing ? "larger " : "", static_cast<void*>(chain), out.width, out.height,
         density.slices ? ", one slice per eye (two eyes don't fit across the runtime's largest image)" : "", count,
         static_cast<long long>(format), 4.0 * out.width * out.height * out.arraySize * count / (1024.0 * 1024.0),
         density.chainScale * 100, nativeW, nativeH, density.cap * 100,
         experiment.box_x() * 100, experiment.box_y() * 100, experiment.feather * 100);
    return true;
}

// The showcase's Stock (quad/showcase.h): after kStockIdleFrames frames of the eyes submitted as they are, the output
// chain is let go, and v4d3d11_resources makes it again at the first composition back. Left alone while Stock shows,
// Windows pages it out to make room for the native-size eyes and back in at the switch: a 5 s freeze on a 16 GB card at
// native-size targets.
constexpr int kStockIdleFrames = 8;  // the runtime is surely done with the chain's last image
int stockIdleFrames = 0;
void v4d3d11_release_for_stock() {
    if (v4d3d11.retiredChain) {
        v4d3d11_forget_fixed_last(v4d3d11.retiredChain);
        next.DestroySwapchain(v4d3d11.retiredChain);
        v4d3d11.retiredChain = XR_NULL_HANDLE;
        v4d3d11.retiredFrames = 0;
    }
    if (!v4d3d11.outChain || v4d3d11.outPending.acquired)
        return;
    const double mb = 4.0 * 2 * v4d3d11.outW * v4d3d11.outH * static_cast<double>(v4d3d11.outImages.size()) /
                      (1024.0 * 1024.0);
    v4d3d11_forget_fixed_last(v4d3d11.outChain);
    next.DestroySwapchain(v4d3d11.outChain);
    v4d3d11.outChain = XR_NULL_HANDLE;
    v4d3d11.outImages.clear();
    v4d3d11.outW = v4d3d11.outH = 0;
    v4d3d11.growFailed = false;
    logf("views4 d3d11: showcase: Stock: the output chain let go (~%.0f MB), made again at the switch back", mb);
    log_vram("Stock, the output chain let go");
}

// focus_layer: the compositor (no output chain: nothing is composed at native size). False: v4d3d11.failed.
// With wmr fixed output it is made early, at the game's first colour swapchain (v4d3d11_prepare); a game whose first
// such chain isn't its eye chain gets it made again here, once, for the eye chain's format (typeless images are read
// and written through it).
bool v4d3d11_compositor_ready(int64_t format) {
    const DXGI_FORMAT wanted = static_cast<DXGI_FORMAT>(format);
    if (v4d3d11.compositor.ready() && v4d3d11.compositor.view_format() == wanted)
        return true;
    if (v4d3d11.failed)
        return false;
    const DXGI_FORMAT made = v4d3d11.compositor.ready() ? v4d3d11.compositor.view_format() : DXGI_FORMAT_UNKNOWN;
    ID3D11Device* device;
    {
        std::lock_guard guard(quad.mutex);
        device = sessionGraphics.d3d11;
    }
    bool remade = false;
    if (!device || !v4d3d11.compositor.ready_for(device, wanted, &remade)) {
        log_line("views4 d3d11: compositor unavailable; the headset shows views 0-1");
        v4d3d11.failed = true;
        return false;
    }
    if (remade) {
        logf("views4 d3d11: compositor remade for the eye chain's format %lld (made for %d at an earlier swapchain)",
             static_cast<long long>(format), static_cast<int>(made));
        std::lock_guard guard(quad.mutex);
        for (auto& tried : quad.helmetPiecesTried)
            tried.clear();  // the pieces went with the old compositor: helmet_pieces loads them again
    }
    return true;
}

// focus_layer: the focus views' swapchain, both eyes side by side, each `w` x `h` (the game's view images: no focus
// view is larger). False: v4d3d11.focusFailed (then composed as without focus_layer), the reason logged once.
bool v4d3d11_focus_resources(XrSession session, uint32_t w, uint32_t h) {
    if (v4d3d11.focusChain)
        return true;
    if (v4d3d11.focusFailed)
        return false;
    if (!w || !h)
        return false;  // not known yet: composed this frame, tried again at the next
    v4d3d11.focusFailed = true;  // until it is made
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.format = kHelmetLayerFormat;  // RGBA8 sRGB: alpha for the feather, whatever the game's format
    info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
    info.width = 2 * w;
    info.height = h;
    XrSwapchain chain = XR_NULL_HANDLE;
    XrResult r = next.CreateSwapchain(session, &info, &chain);
    uint32_t count = 0;
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(chain, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_SUCCEEDED(r) && count)
        r = next.EnumerateSwapchainImages(chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(r) || !count) {
        logf("views4 d3d11: focus_layer: its swapchain %ux%u failed (%d); composed as without it", info.width,
             info.height, r);
        if (chain)
            next.DestroySwapchain(chain);
        return false;
    }
    v4d3d11.focusChain = chain;
    mirror_focus_chain(chain);  // its layers are the focus the clean mirror stacks (layer/mirror.h)
    v4d3d11.focusLast = UINT32_MAX;
    v4d3d11.focusFormat = info.format;
    v4d3d11.focusImages.clear();
    for (const auto& image : images)
        v4d3d11.focusImages.push_back(image.texture);
    d3d11_capture_images(chain, images.data(), count);  // the capture hotkey saves the focus layer's image too
    v4d3d11.focusW = w;
    v4d3d11.focusH = h;
    v4d3d11.focusFailed = false;
    logf("views4 d3d11: focus_layer: focus views' swapchain %p %ux%u (%u images, RGBA8 sRGB, alpha per focus_layer_alpha); "
         "no %ux%u output chain",
         static_cast<void*>(chain), info.width, info.height, count, 2 * quad.nativeW, quad.nativeH);
    return true;
}

}  // namespace

bool v4d3d11_tracks_chains() {
    return experiment.views4ComposeD3D11 || (experiment.views4 && game->qvfr_wants_game_image());
}

namespace {
constexpr uint64_t kHeldNoteFrames = 5400;  // reads between copy_at_release notes (~1 min at 90 Hz)

// copy_at_release applies: a chain holding the game's whole target (not separate views: those are read from the
// game's own eye images, LMU's qvfr_views_atlas_rects).
bool copy_at_release_on() {
    return experiment.copyAtRelease && experiment.views4ComposeD3D11 && !game->qvfr_separate_views();
}
}  // namespace

ID3D11Texture2D* v4d3d11_image(V4D3D11::Chain& chain) {
    if (chain.acquired >= chain.images.size())
        return nullptr;
    if (!copy_at_release_on())
        return chain.images[chain.acquired];
    chain.read = true;  // copied from its next release on
    const uint64_t reads = v4d3d11.heldCopies + v4d3d11.heldMisses;
    static uint64_t notedAt = 0;  // the count last noted: one note however many reads a frame makes
    if (reads >= notedAt + kHeldNoteFrames && (notedAt = reads, true))
        logf("views4 d3d11: copy_at_release: %llu copies, %llu reads without one (read after release), %llu failed",
             static_cast<unsigned long long>(v4d3d11.heldCopies), static_cast<unsigned long long>(v4d3d11.heldMisses),
             static_cast<unsigned long long>(v4d3d11.heldFailed));
    if (chain.held)
        return chain.held.Get();  // the copy of the image as the game released it
    ++v4d3d11.heldMisses;  // the first frame, or a copy that failed: the released image itself
    return chain.images[chain.acquired];
}

void v4d3d11_hold_released(XrSwapchain swapchain) {
    if (!copy_at_release_on())
        return;
    std::lock_guard guard(v4d3d11.mutex);
    const auto it = v4d3d11.chains.find(swapchain);
    if (it == v4d3d11.chains.end())
        return;
    V4D3D11::Chain& chain = it->second;
    if (!chain.read || chain.acquired >= chain.images.size())
        return;  // a chain the layer doesn't read (a menu, the game's spare): nothing copied
    ID3D11Texture2D* const image = chain.images[chain.acquired];
    D3D11_TEXTURE2D_DESC desc;
    image->GetDesc(&desc);
    const auto fail = [&](const char* why, HRESULT hr) {
        if (v4d3d11.heldFailed++ == 0)
            logf("views4 d3d11: copy_at_release: the game's %ux%u image (format %u) can't be copied (%s, 0x%08lX): read "
                 "after its release, as before",
                 desc.Width, desc.Height, static_cast<unsigned>(desc.Format), why, static_cast<unsigned long>(hr));
        chain.held.Reset();
    };
    if (chain.held) {
        D3D11_TEXTURE2D_DESC have;
        chain.held->GetDesc(&have);
        if (have.Width != desc.Width || have.Height != desc.Height || have.Format != desc.Format ||
            have.ArraySize != desc.ArraySize || have.MipLevels != desc.MipLevels ||
            have.SampleDesc.Count != desc.SampleDesc.Count)
            chain.held.Reset();  // the game made its chain again at another size
    }
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    image->GetDevice(&device);
    if (!chain.held) {
        D3D11_TEXTURE2D_DESC own = desc;
        own.Usage = D3D11_USAGE_DEFAULT;
        own.CPUAccessFlags = 0;
        own.MiscFlags = 0;  // not shared: the runtime's flags stay on its own image
        own.BindFlags = desc.BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
        if (!own.BindFlags)
            own.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const HRESULT hr = device->CreateTexture2D(&own, nullptr, &chain.held);
        if (FAILED(hr))
            return fail("CreateTexture2D", hr);
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    context->CopyResource(chain.held.Get(), image);
    ++v4d3d11.heldCopies;
    if (!v4d3d11.heldLogged) {
        v4d3d11.heldLogged = true;
        logf("views4 d3d11: copy_at_release: the game's %ux%u image (format %u, chain %p) copied as it releases it; "
             "composed from the copy, not the runtime's image",
             desc.Width, desc.Height, static_cast<unsigned>(desc.Format), static_cast<void*>(swapchain));
    }
}

namespace {
// Frame generation on a runtime that shares released images (framegen_copy_before_release): our chain's image as it
// went out, copied just before its release; the slot between reads this, not the released image (black on Varjo).
// Under v4d3d11.mutex.
struct FgHeld {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
    uint32_t index = UINT32_MAX;  // the chain's image it holds (UINT32_MAX: none, read the released image)
};
FgHeld fgHeldOut, fgHeldFocus;
uint64_t fgHeldCopies = 0, fgHeldFailed = 0;
bool fgHeldFailLogged = false;

uint64_t texture_bytes(const D3D11_TEXTURE2D_DESC& d) {
    const uint64_t bpp =
        d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || d.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? 8 : 4;
    return static_cast<uint64_t>(d.Width) * d.Height * d.ArraySize * d.SampleDesc.Count * bpp;
}

// Before `image` (chain image `index`) is released: copied into `held` when the copy is on and frame generation is.
void fg_hold(FgHeld& held, ID3D11Texture2D* image, uint32_t index, const char* what) {
    held.index = UINT32_MAX;  // set again only by a copy taken now
    if (!experiment.framegen || !framegen_copy_before_release() || !image) {
        held.copy.Reset();
        return;
    }
    D3D11_TEXTURE2D_DESC desc;
    image->GetDesc(&desc);
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    image->GetDevice(&device);
    if (held.copy) {
        D3D11_TEXTURE2D_DESC have;
        held.copy->GetDesc(&have);
        Microsoft::WRL::ComPtr<ID3D11Device> haveDevice;
        held.copy->GetDevice(&haveDevice);
        if (haveDevice != device || have.Width != desc.Width || have.Height != desc.Height ||
            have.Format != desc.Format || have.ArraySize != desc.ArraySize || have.MipLevels != desc.MipLevels ||
            have.SampleDesc.Count != desc.SampleDesc.Count)
            held.copy.Reset();  // the chain made again (live size) or a new session's device
    }
    if (!held.copy) {
        D3D11_TEXTURE2D_DESC own = desc;
        own.Usage = D3D11_USAGE_DEFAULT;
        own.CPUAccessFlags = 0;
        own.MiscFlags = 0;  // not shared: the runtime's flags stay on its own image
        own.BindFlags = desc.BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
        own.BindFlags |= D3D11_BIND_SHADER_RESOURCE;  // the warp samples it
        const HRESULT hr = device->CreateTexture2D(&own, nullptr, &held.copy);
        if (FAILED(hr)) {
            ++fgHeldFailed;
            if (!fgHeldFailLogged) {
                fgHeldFailLogged = true;
                logf(
                    "framegen: copy before release: the %s's %ux%u image (format %u) can't be copied "
                    "(CreateTexture2D 0x%08lX): the slot between reads the released image (black on a runtime that "
                    "shares it)",
                    what, desc.Width, desc.Height, static_cast<unsigned>(desc.Format), static_cast<unsigned long>(hr));
            }
            return;
        }
        logf(
            "framegen: copy before release: the %s's %ux%u image (format %u, %u slices) copied before each release, "
            "%.1f MB of our own; the slot between reads the copy",
            what, desc.Width, desc.Height, static_cast<unsigned>(desc.Format), desc.ArraySize,
            static_cast<double>(texture_bytes(desc)) / (1024.0 * 1024.0));
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const context_hooks::Bypass ours;  // the layer's copy, not the game's: its adapter's hooks don't take it
    context->CopyResource(held.copy.Get(), image);
    held.index = index;
    ++fgHeldCopies;
}
}  // namespace

void v4d3d11_release_output(uint32_t index) {
    if (index < v4d3d11.outImages.size())
        fg_hold(fgHeldOut, v4d3d11.outImages[index], index, "output");  // before the runtime shares it
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    next.ReleaseSwapchainImage(v4d3d11.outChain, &release);
    v4d3d11.outLast = index;
}

void v4d3d11_framegen_copies(uint64_t& copies, uint64_t& failed, uint64_t& bytes) {
    std::lock_guard guard(v4d3d11.mutex);
    copies = std::exchange(fgHeldCopies, 0);
    failed = std::exchange(fgHeldFailed, 0);
    bytes = 0;
    for (const FgHeld* h : {&fgHeldOut, &fgHeldFocus})
        if (h->copy) {
            D3D11_TEXTURE2D_DESC d;
            h->copy->GetDesc(&d);
            bytes += texture_bytes(d);
        }
}

void v4d3d11_framegen_copies_end() {
    fgHeldOut = FgHeld{};
    fgHeldFocus = FgHeld{};
    fgHeldCopies = fgHeldFailed = 0;
    fgHeldFailLogged = false;
}

// The game's image (eye columns: the whole target in the first eye's swapchain) to the game's adapter, with each
// view's rect in it as views4_source places it (GameAdapter::qvfr_game_image), before anything composes it.
void v4d3d11_game_image(const XrCompositionLayerProjection* proj, const Views4Layout& layout) {
    ID3D11Texture2D* image = nullptr;
    {
        std::lock_guard guard(v4d3d11.mutex);
        const auto it = v4d3d11.chains.find(proj->views[0].subImage.swapchain);
        if (it == v4d3d11.chains.end() || !(image = v4d3d11_image(it->second)))
            return;
    }
    D3D11_TEXTURE2D_DESC desc;
    image->GetDesc(&desc);
    const XrExtent2Di eye = proj->views[0].subImage.imageRect.extent;
    const XrOffset2Di origin = proj->views[0].subImage.imageRect.offset;
    int rects[4][4];
    for (int v = 0; v < 4; ++v) {
        const ViewRect r = views4_rect_eye_columns(layout, v, 2 * eye.width, eye.height);
        rects[v][0] = origin.x + r.left;
        rects[v][1] = origin.y + r.top;
        rects[v][2] = r.width;
        rects[v][3] = r.height;
    }
    game->qvfr_game_image(image, rects);
}

namespace {

// Native quad views: the outline this far in from the focus box's edge (its share of the box, inside_box), past the
// strip the runtime fades into the eyes (Pimax: the outermost lines hardly showed).
constexpr float kNativeOutlineInset = 0.05f;

// Native quad views: each eye's focus image over the runtime's focus view `region` (tangents, eye frame) for a box of
// `boxW` x `boxH` texels (the focus view as rendered): on the box's own texel grid when the focus camera is the eye's
// unturned (copied texel for texel, focus_region_image), else the region at the box's density. False: no image.
bool v4d3d11_region_image(const EyeComposition& eye, int boxW, int boxH, const float (&region)[4], RegionImage& out,
                          bool& aligned) {
    aligned = true;
    for (int i = 0; i < 9; ++i)
        aligned &= std::fabs(eye.rotation[i] - (i % 4 == 0 ? 1.0f : 0.0f)) < 1e-5f;
    if (aligned)
        return focus_region_image(eye.focusTan, boxW, boxH, region, out);
    const double sx = boxW / std::max(1e-6, static_cast<double>(eye.focusTan[1]) - eye.focusTan[0]);
    const double sy = boxH / std::max(1e-6, static_cast<double>(eye.focusTan[2]) - eye.focusTan[3]);
    out = {};
    std::memcpy(out.tan, region, sizeof(out.tan));
    out.width = static_cast<int>(std::ceil((region[1] - region[0]) * sx));
    out.height = static_cast<int>(std::ceil((region[2] - region[3]) * sy));
    return out.width >= 1 && out.height >= 1 && out.width <= 65536 && out.height <= 65536;
}

// Native quad views, every 900 race frames: how the focus views sat in the runtime's (v4d3d11.region*).
void v4d3d11_region_note() {
    const uint64_t frames = v4d3d11.regionFrames + v4d3d11.regionNone;
    if (frames < 900)
        return;
    if (v4d3d11.regionFrames)
        logf("native quad views: %llu race frames over the runtime's focus views: the focus box %.1f%% inside them on "
             "average, %.1f%% at the least (the rest shows at the periphery's density); %llu drawn smaller (larger "
             "than the focus chain), %llu not texel for texel (a turned focus camera); %llu without the runtime's "
             "focus views (the box alone)",
             static_cast<unsigned long long>(v4d3d11.regionFrames),
             100.0 * v4d3d11.regionShareSum / static_cast<double>(v4d3d11.regionFrames), 100.0 * v4d3d11.regionShareMin,
             static_cast<unsigned long long>(v4d3d11.regionScaled),
             static_cast<unsigned long long>(v4d3d11.regionUnaligned),
             static_cast<unsigned long long>(v4d3d11.regionNone));
    else
        logf("native quad views: %llu race frames without the runtime's focus views located: the box alone, at the FOV "
             "of the focus camera (a runtime that draws views 2-3 into its own focus region shows it misplaced)",
             static_cast<unsigned long long>(v4d3d11.regionNone));
    v4d3d11.regionFrames = v4d3d11.regionScaled = v4d3d11.regionUnaligned = v4d3d11.regionNone = 0;
    v4d3d11.regionShareSum = 0;
    v4d3d11.regionShareMin = 1;
}

// Native quad views with the FOV crop, a race frame (under v4d3d11.mutex): each eye's periphery as rendered (`copy`,
// the game's own image) copied texel for texel into the pad chain over the runtime's whole located eye, black around
// it, and `copy` pointed there with that FOV. The runtime may draw views 0-1 over its eye whatever FOV they carry
// (issue 29: Pimax stretched the cropped periphery over the whole eye, a picture in the picture). False: `copy` as it
// was (no crop, the runtime's eyes unknown, or a chain, view or copy that failed or wasn't ready this frame).
// `device` the session's (sessionGraphics.d3d11): read by the caller, which may hold quad.mutex (the race path does), so
// this takes no lock but v4d3d11.mutex's, held by the caller too.
// `grade` (colour correction, color_grade_constants'; a race frame's): the periphery drawn graded into the pad chain
// instead of copied (compose_shader.h GradePS), padded or not (without the runtime's eyes too: each eye as rendered), so
// it matches the graded focus views; `*graded` says whether it was, the focus views graded only then.
// `own` (focus_layer on eye columns, ACC): the periphery always copied into the chain, padded or not, so the runtime
// never reads the game's image around it (the focus views sit right below the outer views there: a reprojected frame
// showed them creeping up from the bottom).
// `stereoEyes` (a fixed stereo FOV, pad_stereo_crop): each eye's FOV as the runtime located it, padded out to and
// submitted in place of the quad view session's eyes.
bool v4d3d11_pad_periphery(XrSession session, XrTime displayTime, std::vector<XrCompositionLayerProjectionView>& copy,
                           ID3D11Device* device, const float (*grade)[3] = nullptr, bool* graded = nullptr,
                           bool own = false, const XrFovf* stereoEyes = nullptr,
                           ID3D11Texture2D* atlas = nullptr, const int (*atlasRect)[4] = nullptr) {
    if (graded)
        *graded = false;
    if (v4d3d11.padRetired && --v4d3d11.padRetiredFrames <= 0) {
        next.DestroySwapchain(v4d3d11.padRetired);
        v4d3d11.padRetired = XR_NULL_HANDLE;
    }
    if (grade && v4d3d11.padGradeRetry > 0) {  // a graded copy failed lately: ungraded (and the focus views) a while
        --v4d3d11.padGradeRetry;
        grade = nullptr;
    }
    if (grade && v4d3d11.padGradeFailed)
        grade = nullptr;
    float runtimeEyes[2][4];
    if (stereoEyes)
        for (int e = 0; e < 2; ++e)
            fov_tangents(stereoEyes[e], runtimeEyes[e]);
    const bool eyesKnown = stereoEyes || runtime_eye_tangents(displayTime, runtimeEyes);
    if (!device || v4d3d11.padFailed || copy.size() < 2 || (!eyesKnown && !grade && !own))
        return false;
    RegionImage pad[2];
    bool any = false;
    for (int e = 0; e < 2; ++e) {
        const XrExtent2Di ext = copy[e].subImage.imageRect.extent;
        float tan[4];
        fov_tangents(copy[e].fov, tan);  // the FOV the view was rendered over
        if (eyesKnown && narrower_than_eye(tan, runtimeEyes[e]) &&
            eye_pad_image(tan, ext.width, ext.height, runtimeEyes[e], pad[e])) {
            any = true;
            continue;
        }
        std::memcpy(pad[e].tan, tan, sizeof(pad[e].tan));  // this eye as it is, in the pad chain too
        pad[e].width = ext.width;
        pad[e].height = ext.height;
        pad[e].boxX = pad[e].boxY = 0;
    }
    if (!any && !grade && !own)
        return false;
    // Off for the session: the padding when the crop needed it (with colour correction, both), only colour correction
    // when the copy was for it alone, so a crop turned on later is still padded (issue 29).
    // focus_layer's own copy (`own`, eye columns): off for the session too, so a failure isn't retried every frame;
    // the runtime then reads the game's image around the periphery, as before focus_layer copied it.
    const auto fail = [any, own](const char* why) {
        if (own && !any) {
            logf("focus_layer: the periphery can't be copied into its own chain (%s): the game's image as rendered, for "
                 "the session",
                 why);
            v4d3d11.padFailed = true;
        } else if (any) {
            logf("native quad views: the FOV crop's periphery can't be padded out to the runtime's eyes (%s): views 0-1 "
                 "as rendered (the runtime may stretch them)",
                 why);
            v4d3d11.padFailed = true;
        } else {
            logf("native quad views: colour correction off: the periphery can't be copied to grade it (%s)", why);
            v4d3d11.padGradeFailed = true;
        }
        return false;
    };
    ID3D11Texture2D* source[2] = {};
    int64_t format = 0;
    for (int e = 0; e < 2; ++e) {
        const auto it = v4d3d11.chains.find(copy[e].subImage.swapchain);
        if (it == v4d3d11.chains.end())
            return false;  // not this frame
        if (!atlas && !(source[e] = v4d3d11_image(it->second)))
            return false;
        if (e == 1 && it->second.format != format)
            return fail("the eyes' images in different formats");
        format = it->second.format;
    }
    if (atlas)
        source[0] = source[1] = atlas;
    D3D11_TEXTURE2D_DESC sourceDesc;
    source[0]->GetDesc(&sourceDesc);
    if (sourceDesc.SampleDesc.Count > 1)
        return fail("multisampled eye images");
    const uint32_t needW = static_cast<uint32_t>(std::max(pad[0].width, pad[1].width));
    const uint32_t needH = static_cast<uint32_t>(std::max(pad[0].height, pad[1].height));
    if (!v4d3d11.padChain || needW > v4d3d11.padW || needH > v4d3d11.padH || format != v4d3d11.padFormat) {
        // Not while its image is left acquired (a timed-out wait) or the last old chain is still waiting to go.
        if (v4d3d11.padChain && (v4d3d11.padPending.acquired || v4d3d11.padRetired))
            return false;
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        info.format = format;
        info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
        // A few texels to spare, for live resolution's small changes.
        const uint32_t eyeW = std::min<uint32_t>(8192, needW + 16), eyeH = std::min<uint32_t>(16384, needH + 16);
        info.width = 2 * eyeW;
        info.height = eyeH;
        XrSwapchain chain = XR_NULL_HANDLE;
        XrResult r = next.CreateSwapchain(session, &info, &chain);
        uint32_t count = 0;
        if (XR_SUCCEEDED(r))
            r = next.EnumerateSwapchainImages(chain, 0, &count, nullptr);
        std::vector<XrSwapchainImageD3D11KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        if (XR_SUCCEEDED(r) && count)
            r = next.EnumerateSwapchainImages(chain, count, &count,
                                              reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
        if (XR_FAILED(r) || !count) {
            if (chain)
                next.DestroySwapchain(chain);
            logf("native quad views: the periphery's pad chain %ux%u failed (%d)", info.width, info.height, r);
            return fail("its swapchain failed");
        }
        if (v4d3d11.padChain) {
            // The old chain's last image went out with an earlier frame; the runtime may still read it for a few.
            v4d3d11.padRetired = v4d3d11.padChain;
            v4d3d11.padRetiredFrames = 8;
        }
        for (ID3D11RenderTargetView* t : v4d3d11.padTargets)  // the old images' views (the runtime never sees them)
            if (t)
                t->Release();
        v4d3d11.padTargets.assign(count, nullptr);
        v4d3d11.padChain = chain;
        v4d3d11.padImages.clear();
        for (const auto& image : images)
            v4d3d11.padImages.push_back(image.texture);
        d3d11_capture_images(chain, images.data(), count);  // and the periphery's own chain
        v4d3d11.padFormat = format;
        v4d3d11.padW = eyeW;
        v4d3d11.padH = eyeH;
        v4d3d11.padPending = {};
        logf("%s: the periphery %s in a chain of its own %ux%u (%u images, "
             "format %lld; eye 0: its %dx%d texels at %d,%d of %dx%d over tangents %.3f %.3f %.3f %.3f, black around)",
             stereoEyes ? "fixed stereo FOV" : nativeQuad.active ? "native quad views" : "focus_layer",
             any ? "padded out to the runtime's eyes" : "copied out of the game's image", info.width, info.height, count, static_cast<long long>(format), copy[0].subImage.imageRect.extent.width,
             copy[0].subImage.imageRect.extent.height, pad[0].boxX, pad[0].boxY, pad[0].width, pad[0].height,
             pad[0].tan[0], pad[0].tan[1], pad[0].tan[2], pad[0].tan[3]);
    }
    uint32_t index = 0;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const XrResult waited = acquire_wait(v4d3d11.padChain, v4d3d11.padPending, kImageWaitNs, kImageWaitTries, index,
                                         "native quad views: pad image wait");
    if (waited != XR_SUCCESS)
        return false;  // timed out: waited on again at the next frame
    if (index >= v4d3d11.padImages.size() || index >= v4d3d11.padTargets.size() || !device) {
        next.ReleaseSwapchainImage(v4d3d11.padChain, &release);
        return false;
    }
    ID3D11Texture2D* target = v4d3d11.padImages[index];
    if (!v4d3d11.padTargets[index]) {
        D3D11_RENDER_TARGET_VIEW_DESC rtv{};
        rtv.Format = static_cast<DXGI_FORMAT>(format);
        rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device->CreateRenderTargetView(target, &rtv, &v4d3d11.padTargets[index]))) {
            v4d3d11.padTargets[index] = nullptr;
            next.ReleaseSwapchainImage(v4d3d11.padChain, &release);
            return fail("no render target view of its image");
        }
    }
    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);
    const float black[4] = {0, 0, 0, 1};
    context->ClearRenderTargetView(v4d3d11.padTargets[index], black);
    // Colour correction: each eye drawn graded, texel for texel, where it would be copied. A source the compositor's
    // views can't read (an array image) turns colour correction off here for the session (the focus views with it).
    bool drewGraded = false;
    if (grade) {
        D3D11_TEXTURE2D_DESC d;
        source[0]->GetDesc(&d);
        if (d.ArraySize > 1 || (!atlas && (copy[0].subImage.imageArrayIndex || copy[1].subImage.imageArrayIndex))) {
            v4d3d11.padGradeFailed = true;  // the images stay arrays: for the session
            log_line("native quad views: colour correction off: the game's eye images are arrays (the periphery's "
                     "copy can't be graded)");
        } else {
            int from[2][4], to[2][2];
            for (int e = 0; e < 2; ++e) {
                if (atlas && atlasRect) {
                    from[e][0] = atlasRect[e][0];
                    from[e][1] = atlasRect[e][1];
                    from[e][2] = atlasRect[e][2];
                    from[e][3] = atlasRect[e][3];
                } else {
                    const XrRect2Di rect = copy[e].subImage.imageRect;
                    from[e][0] = rect.offset.x;
                    from[e][1] = rect.offset.y;
                    from[e][2] = rect.extent.width;
                    from[e][3] = rect.extent.height;
                }
                to[e][0] = static_cast<int>(e * v4d3d11.padW) + pad[e].boxX;
                to[e][1] = pad[e].boxY;
            }
            drewGraded = v4d3d11.compositor.draw_graded(source, from, v4d3d11.padTargets[index], to, *grade);
            if (!drewGraded) {  // tried again in a second or so, the focus views ungraded meanwhile
                v4d3d11.padGradeRetry = 90;
                if (!v4d3d11.padGradeLogged)
                    log_line("native quad views: the periphery's graded copy failed: colour correction paused, tried "
                             "again in a second");
                v4d3d11.padGradeLogged = true;
            }
        }
    }
    if (graded)
        *graded = drewGraded;
    for (int e = 0; !drewGraded && e < 2; ++e) {
        D3D11_TEXTURE2D_DESC d;
        source[e]->GetDesc(&d);
        const int rx = atlas && atlasRect ? atlasRect[e][0] : copy[e].subImage.imageRect.offset.x;
        const int ry = atlas && atlasRect ? atlasRect[e][1] : copy[e].subImage.imageRect.offset.y;
        const int rw = atlas && atlasRect ? atlasRect[e][2] : copy[e].subImage.imageRect.extent.width;
        const int rh = atlas && atlasRect ? atlasRect[e][3] : copy[e].subImage.imageRect.extent.height;
        const UINT arr = atlas ? 0u : copy[e].subImage.imageArrayIndex;
        const D3D11_BOX box{static_cast<UINT>(rx), static_cast<UINT>(ry), 0,
                            static_cast<UINT>(rx + rw), static_cast<UINT>(ry + rh), 1};
        simqvfr::copy_region(context, target, 0, static_cast<UINT>(e * v4d3d11.padW + pad[e].boxX),
                                       static_cast<UINT>(pad[e].boxY), 0, source[e],
                                       D3D11CalcSubresource(0, arr, d.MipLevels), &box, "views4_d3d11.cpp:511");
    }
    context->Release();
    if (experiment.d3d11CaptureFrame) {  // the periphery as the runtime gets it (d3d11_capture_hotkey)
        d3d11_capture_acquired(v4d3d11.padChain, index);
        d3d11_capture_release(v4d3d11.padChain, endFrames);
    }
    next.ReleaseSwapchainImage(v4d3d11.padChain, &release);
    for (int e = 0; e < 2; ++e) {
        copy[e].fov = stereoEyes ? stereoEyes[e] : tangents_fov(pad[e].tan);
        copy[e].subImage.swapchain = v4d3d11.padChain;
        copy[e].subImage.imageRect = {{static_cast<int32_t>(e * v4d3d11.padW), 0}, {pad[e].width, pad[e].height}};
        copy[e].subImage.imageArrayIndex = 0;
    }
    ++v4d3d11.padded;
    return true;
}

// A crop asked tighter than the one the game renders with (live_ini.cpp crop_shown_apply: Assetto Corsa, whose crop
// waits for its next race): each composed eye submitted as its part inside the crop shown now, with the FOV that part
// covers (fov_crop.h shown_rect, rounded inward, nothing stretched), so the runtime shows nothing past it, as it shows
// nothing past a crop the game rendered. The composed image is the same; colour correction and sharpening as before.
// Not with the helmet on: its shell is drawn past the launch's crop and stays as it is (the asked crop shows at the next
// race). experiment.cropMasked is set only for a game whose crop is held (live_ini.cpp crop_held). Not with
// pad_stereo_crop: compose clips to the shown crop instead.
void v4d3d11_crop_mask(std::vector<XrCompositionLayerProjectionView>& copy, bool helmetOn) {
    static FovCrop said;
    static bool saidHelmet = false, saidOn = false;
    if (!experiment.cropMasked || copy.size() < 2 || pad_stereo_crop()) {
        saidOn = false;
        return;
    }
    const FovCrop launch = experiment.crop(), shown = experiment.crop_shown();
    if (helmetOn) {
        if (!saidHelmet)
            log_line("views4 d3d11: the asked FOV crop isn't masked live with the helmet on (its shell covers past the "
                     "launch's crop as before); it applies at the next race");
        saidHelmet = true;
        return;
    }
    saidHelmet = false;
    ShownRect rects[2];
    for (uint32_t v = 0; v < 2; ++v) {
        float image[4], view[4];
        fov_tangents(copy[v].fov, image);
        shown_tangents(image, launch, shown, static_cast<int>(v), view);
        const XrRect2Di r = copy[v].subImage.imageRect;
        rects[v] = shown_rect(image, r.extent.width, r.extent.height, view);
        if (rects[v].w <= 0 || rects[v].h <= 0)
            return;  // nothing left (never with kCropMax): as composed
    }
    for (uint32_t v = 0; v < 2; ++v) {
        XrRect2Di& r = copy[v].subImage.imageRect;
        r.offset.x += rects[v].x;
        r.offset.y += rects[v].y;
        r.extent = {rects[v].w, rects[v].h};
        copy[v].fov = tangents_fov(rects[v].tan);
    }
    if (!saidOn || shown.top != said.top || shown.bottom != said.bottom || shown.outer != said.outer ||
        shown.inner != said.inner) {
        logf("views4 d3d11: the asked FOV crop shown as a mask: eye 0 submitted as %dx%d at %d,%d of its composed image, "
             "eye 1 %dx%d at %d,%d",
             rects[0].w, rects[0].h, rects[0].x, rects[0].y, rects[1].w, rects[1].h, rects[1].x, rects[1].y);
        said = shown;
        saidOn = true;
    }
}

// focus_layer, for a frame with four views (under v4d3d11.mutex and quad.mutex): each focus view drawn texel for
// texel into the focus chain, its feather in alpha, and `focus` pointed at them with the focus cameras' poses and
// FOVs; `copy` (the periphery) keeps the game's own images, cut to the outer views as rendered, with their FOV (never
// sharpened: only the focus views are).
// Native quad views: views 2-3 cover exactly the runtime's focus views located for `displayTime` (a runtime may draw
// them into its own focus region whatever FOV they carry): the focus box drawn inside, the periphery around it.
// False: nothing changed (the caller composes as without focus_layer), or, `*focusTimedOut` set, the focus chain's
// image wasn't ready in time (this frame only: the caller submits the game's views as they are).
bool v4d3d11_layered(XrSession session, const XrCompositionLayerProjection* proj, const Views4Frame& frame,
                     const EyeComposition (&eyes)[2], ID3D11Texture2D* views, float texW, float texH,
                     const float (&texelsPerPixel)[2], XrTime displayTime,
                     std::vector<XrCompositionLayerProjectionView>& copy, XrCompositionLayerProjectionView (&focus)[2],
                     bool* focusTimedOut) {
    int render[2] = {}, output[2] = {};
    game->qvfr_target_sizes(render, output);  // the game's view images (LMU: one size for all four)
    // Eye columns (ACC): no image per view; any focus view (live sizes included) fits in one eye's column of the game's
    // image (views4_rect_eye_columns: at most half its width, its whole height), the game's eye rect's size.
    const bool separate = game->qvfr_separate_views();
    if (!separate) {
        const XrExtent2Di column = proj->views[0].subImage.imageRect.extent;
        render[0] = column.width;
        render[1] = column.height;
    }
    // Each view's size as rendered (live resolution), from its region of the views' image.
    const auto pixels = [](float share, float size, uint32_t most) {
        return static_cast<int32_t>(std::clamp<long>(std::lround(share * size), 1, static_cast<long>(most)));
    };
    const uint32_t most[2] = {static_cast<uint32_t>(std::max(render[0], 1)), static_cast<uint32_t>(std::max(render[1], 1))};
    int boxPx[2][2];
    for (int e = 0; e < 2; ++e) {
        boxPx[e][0] = pixels(eyes[e].focusSource[2], texW, most[0]);
        boxPx[e][1] = pixels(eyes[e].focusSource[3], texH, most[1]);
    }
    // Native quad views: the image over the runtime's focus views, each eye's.
    float regions[2][4];
    RegionImage regionImage[2];
    bool aligned[2] = {true, true};
    bool overRegion = nativeQuad.active && runtime_focus_regions(displayTime, regions);
    for (int e = 0; overRegion && e < 2; ++e)
        overRegion = v4d3d11_region_image(eyes[e], boxPx[e][0], boxPx[e][1], regions[e], regionImage[e], aligned[e]);
    // The focus chain, made at the first such frame: the game's view images, or the runtime's focus views at the
    // focus density (the launch density: live changes stay at or under it) and a few texels more, within 8192 per eye
    // across. Not made while the game's view size is unknown.
    uint32_t chainW = render[0] > 0 && render[1] > 0 ? most[0] : 0, chainH = chainW ? most[1] : 0;
    if (overRegion && chainW)
        for (const RegionImage& r : regionImage) {
            chainW = std::max(chainW, static_cast<uint32_t>(std::min(8192, r.width + 16)));
            chainH = std::max(chainH, static_cast<uint32_t>(std::min(16384, r.height + 16)));
        }
    if (!v4d3d11_focus_resources(session, chainW, chainH))
        return false;
    int rects[2][4];
    XrExtent2Di outer[2];
    bool scaled = false;
    for (int e = 0; e < 2; ++e) {
        rects[e][0] = e * static_cast<int>(v4d3d11.focusW);
        rects[e][1] = 0;
        rects[e][2] = std::min(overRegion ? regionImage[e].width : boxPx[e][0], static_cast<int>(v4d3d11.focusW));
        rects[e][3] = std::min(overRegion ? regionImage[e].height : boxPx[e][1], static_cast<int>(v4d3d11.focusH));
        scaled |= overRegion && (rects[e][2] < regionImage[e].width || rects[e][3] < regionImage[e].height);
        const XrExtent2Di gameRect = proj->views[e].subImage.imageRect.extent;
        outer[e] = {pixels(eyes[e].outerSource[2], texW, static_cast<uint32_t>(std::max(gameRect.width, 1))),
                    pixels(eyes[e].outerSource[3], texH, static_cast<uint32_t>(std::max(gameRect.height, 1)))};
    }
    uint32_t index = 0;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    // Bounded (in the game's xrEndFrame, under v4d3d11.mutex and quad.mutex). Timed out: the image stays acquired (not
    // released), waited on again at the next frame; this one goes out without its focus layer.
    const XrResult waited = acquire_wait(v4d3d11.focusChain, v4d3d11.focusPending, kImageWaitNs, kImageWaitTries, index,
                                         "views4 d3d11: focus layer image wait");
    if (waited == XR_TIMEOUT_EXPIRED) {
        *focusTimedOut = true;
        return false;
    }
    if (waited != XR_SUCCESS)
        return false;
    if (index >= v4d3d11.focusImages.size()) {
        next.ReleaseSwapchainImage(v4d3d11.focusChain, &release);
        return false;
    }
    // A quad view session: opaque focus views (the runtime blends them into the eyes itself, and takes no alpha from
    // a projection layer's views 2-3), the periphery blended into their edge by the feather and the outline drawn
    // kNativeOutlineInset in from it (FocusLayerPS); otherwise the feather in alpha.
    // focus_layer: opaque too, the feather blended here in linear light as the composed picture does (FocusLayerPS's
    // viewTan.x 1), so the runtime's alpha blend (sRGB-encoded on some: a pale ring around the focus, Pimax )
    // never touches it; the layer's edge is the periphery's own texels, under which the periphery layer shows the same.
    EyeComposition drawn[2] = {eyes[0], eyes[1]};
    const int alphaMode = experiment.focusLayerAlpha.load(std::memory_order_relaxed);
    for (int e = 0; e < 2; ++e) {
        EyeComposition& d = drawn[e];
        d.viewTan[0] = 1;
        // focus_layer: the outermost focusLayerEdge of the box is the periphery's own colour, its alpha fading 1 -> 0
        // outward (viewTan.w; unpremultiplied, so where the two layers match the runtime's blend changes nothing in any
        // colour space), the feather and the outline moved in by it.
        const float edge = nativeQuad.active ? 0.0f : experiment.focusLayerEdge;
        d.viewTan[1] = nativeQuad.active ? kNativeOutlineInset : edge;
        d.viewTan[2] = 0;
        // The alpha mode in its tens (FocusLayerPS: edge = w mod 10, mode = w / 10), the edge at most 0.2.
        d.viewTan[3] = edge + (nativeQuad.active ? 0.0f : 10.0f * static_cast<float>(alphaMode));
        if (overRegion)
            std::memcpy(d.regionTan, regionImage[e].tan, sizeof(d.regionTan));
    }
    // Sharpening: the focus views' texels per display pixel (FocusLayerPS sharpens at the display's scale above 1.25).
    for (int e = 0; e < 2; ++e)
        drawn[e].viewTan[2] = texelsPerPixel[e];
    // The periphery: the game's own image (its outer view at the top left), the FOV it was rendered over. The game's
    // depth info, if any, is dropped as when composed (the proof's: its rect would need cutting too). Made in a copy of
    // `copy`, which stays as it was if the focus layer fails below.
    std::vector<XrCompositionLayerProjectionView> periphery = copy;
    for (uint32_t v = 0; v < 2; ++v) {
        periphery[v].fov = tangents_fov(eyes[v].outerTan);
        periphery[v].next = nullptr;
        periphery[v].subImage.imageRect.extent = outer[v];
        // Eye columns (ACC): each eye's image is the game's whole image (OpenComposite copies all of it into each eye's
        // swapchain), so its outer view sits where the layout put it, not at the eye rect's corner.
        if (!separate)
            periphery[v].subImage.imageRect.offset = {
                static_cast<int32_t>(std::lround(eyes[v].outerSource[0] * texW)),
                static_cast<int32_t>(std::lround(eyes[v].outerSource[1] * texH))};
    }
    // Native quad views: the periphery padded out to the runtime's eyes with the FOV crop (issue 29), and drawn graded
    // with colour correction. First, so the focus views are graded only when the periphery was: the two always match.
    // With focus_layer alone the runtime shows the game's own periphery, so neither is graded.
    // Under quad.mutex (v4d3d11_compose): the device read here, not inside (a second lock of it threw: issue 29).
    // Eye columns (ACC): the periphery copied into a chain of its own (graded there with colour correction), never
    // submitted out of the game's image with the focus views right below it.
    const bool atlasPeriphery = separate && game->qvfr_focus_own_targets();
    int outerAtlasRect[2][4] = {};
    if (atlasPeriphery) {
        for (int e = 0; e < 2; ++e) {
            outerAtlasRect[e][0] = static_cast<int>(std::lround(eyes[e].outerSource[0] * texW));
            outerAtlasRect[e][1] = static_cast<int>(std::lround(eyes[e].outerSource[1] * texH));
            outerAtlasRect[e][2] = outer[e].width;
            outerAtlasRect[e][3] = outer[e].height;
        }
    }
    const bool ownPeriphery = nativeQuad.active || !separate;
    const bool wantGrade = ownPeriphery && drawn[0].color[0] > 0;
    bool graded = false;
    const bool padded = ownPeriphery && v4d3d11_pad_periphery(
        session, displayTime, periphery, sessionGraphics.d3d11,
        wantGrade ? &drawn[0].color : nullptr, &graded, !separate || atlasPeriphery, nullptr,
        atlasPeriphery ? views : nullptr, atlasPeriphery ? outerAtlasRect : nullptr);
    if (!separate && !padded && !v4d3d11.ownPeripheryFailLogged) {
        v4d3d11.ownPeripheryFailLogged = true;
        log_line("views4 d3d11: focus_layer: the periphery's own chain isn't there: submitted out of the game's image "
                 "(a reprojected frame may show the focus views below it)");
    }
    if (!graded)
        for (EyeComposition& d : drawn)
            std::memset(d.color, 0, sizeof(d.color));
    v4d3d11.gradeState = wantGrade ? (graded ? 0 : 1) : eyes[0].color[0] > 0 && !ownPeriphery ? 2 : 0;
    if (eyes[0].color[0] > 0 && !ownPeriphery && !v4d3d11.gradeLayerLogged) {
        v4d3d11.gradeLayerLogged = true;
        log_line("views4 d3d11: focus_layer: colour correction isn't applied (the runtime shows the game's own periphery)");
    }
    const bool ok = v4d3d11.compositor.draw_focus_layer(views, v4d3d11.focusImages[index], drawn, rects);
    if (ok && experiment.d3d11CaptureFrame) {  // the focus layer as the runtime gets it (alpha not kept in the PNG)
        d3d11_capture_acquired(v4d3d11.focusChain, index);
        d3d11_capture_release(v4d3d11.focusChain, endFrames);
    }
    fg_hold(fgHeldFocus, v4d3d11.focusImages[index], index, "focus layer");  // before the runtime shares it
    next.ReleaseSwapchainImage(v4d3d11.focusChain, &release);
    v4d3d11.focusLast = index;
    if (!ok)
        return false;
    for (uint32_t v = 0; v < 2; ++v) {
        // The focus view: the eye's position, the focus camera's turn (a direction in the eye's frame is in the
        // focus view's after the inverse turn, views4_eye), its own FOV and pixels.
        // Over the runtime's focus view: the eye's own pose and the region image's FOV (the runtime's, out to whole
        // texels of the box's grid).
        focus[v] = periphery[v];
        focus[v].pose.orientation = overRegion ? periphery[v].pose.orientation : qmul(periphery[v].pose.orientation, frame.turn[v]);
        focus[v].fov = overRegion ? tangents_fov(regionImage[v].tan) : tangents_fov(eyes[v].focusTan);
        focus[v].subImage.swapchain = v4d3d11.focusChain;
        focus[v].subImage.imageRect = {{rects[v][0], rects[v][1]}, {rects[v][2], rects[v][3]}};
        focus[v].subImage.imageArrayIndex = 0;
    }
    // focus_layer_even_rows (quad/even_rect.h): each view an even number of texels each way, its FOV cut by the texel left
    // off (not over the runtime's focus views: native quad views' regions are the runtime's own).
    if (experiment.focusLayerEvenRows && !nativeQuad.active) {
        bool changed = false;
        for (uint32_t v = 0; v < 2; ++v)
            for (XrCompositionLayerProjectionView* view : {&periphery[v], &focus[v]}) {
                float tan[4];
                fov_tangents(view->fov, tan);
                if (even_rect(view->subImage.imageRect.extent.width, view->subImage.imageRect.extent.height, tan)) {
                    view->fov = tangents_fov(tan);
                    changed = true;
                }
            }
        static int32_t said[4] = {};  // once per size
        const int32_t now[4] = {outer[0].width, outer[0].height, rects[0][2], rects[0][3]};
        if (changed && std::memcmp(said, now, sizeof(now)) != 0) {
            std::memcpy(said, now, sizeof(now));
            logf("views4 d3d11: focus_layer_even_rows: periphery %dx%d -> %dx%d, focus %dx%d -> %dx%d (the FOV cut by the "
                 "texel left off)", now[0], now[1], periphery[0].subImage.imageRect.extent.width,
                 periphery[0].subImage.imageRect.extent.height, now[2], now[3], focus[0].subImage.imageRect.extent.width,
                 focus[0].subImage.imageRect.extent.height);
        }
    }
    copy.swap(periphery);
    if (nativeQuad.active) {
        if (overRegion) {
            ++v4d3d11.regionFrames;
            v4d3d11.regionScaled += scaled;
            v4d3d11.regionUnaligned += !(aligned[0] && aligned[1]);
            for (int e = 0; e < 2; ++e) {
                const double share = box_share_in_region(eyes[e].focusTan, regions[e]);
                v4d3d11.regionShareSum += 0.5 * share;
                v4d3d11.regionShareMin = std::min(v4d3d11.regionShareMin, share);
            }
            if (!v4d3d11.regionLogged) {
                v4d3d11.regionLogged = true;
                logf("native quad views: the first race frame over the runtime's focus views (eye 0: the runtime's "
                     "%.3f %.3f %.3f %.3f, the box %.3f %.3f %.3f %.3f in tangents; the image %dx%d, the box's %dx%d "
                     "texels at %d,%d in it%s; the focus chain %ux%u per eye)",
                     regions[0][0], regions[0][1], regions[0][2], regions[0][3], eyes[0].focusTan[0], eyes[0].focusTan[1],
                     eyes[0].focusTan[2], eyes[0].focusTan[3], regionImage[0].width, regionImage[0].height,
                     boxPx[0][0], boxPx[0][1], regionImage[0].boxX, regionImage[0].boxY,
                     aligned[0] ? ", texel for texel" : ", resampled (a turned focus camera)", v4d3d11.focusW,
                     v4d3d11.focusH);
            }
        } else {
            ++v4d3d11.regionNone;
        }
        v4d3d11_region_note();
    }
    if (v4d3d11.layered++ == 0 || v4d3d11.lastFallback) {
        logf("views4 d3d11: %s (eye 0: periphery %dx%d of the game's image at %d,%d, FOV tangents %.3f %.3f %.3f %.3f; "
             "focus %dx%d over tangents %.3f %.3f %.3f %.3f, feather %.0f%%, edge fade %.0f%%, alpha mode %d)%s",
             nativeQuad.active ? "native quad views: the eyes and the focus views as one four-view layer"
             : padded          ? "focus_layer: two layers, the periphery from a chain of its own, the focus opaque with "
                                 "its feather blended in"
                               : "focus_layer: two layers, the focus opaque with its feather blended in",
             outer[0].width, outer[0].height, copy[0].subImage.imageRect.offset.x, copy[0].subImage.imageRect.offset.y,
             eyes[0].outerTan[0], eyes[0].outerTan[1], eyes[0].outerTan[2], eyes[0].outerTan[3], rects[0][2],
             rects[0][3], eyes[0].focusTan[0], eyes[0].focusTan[1], eyes[0].focusTan[2], eyes[0].focusTan[3],
             experiment.feather * 100, nativeQuad.active ? 0.0f : experiment.focusLayerEdge * 100,
             nativeQuad.active ? 0 : alphaMode,
             padded && nativeQuad.active ? "; the periphery padded out to the runtime's eyes" : "");
        v4d3d11.lastFallback = nullptr;
    }
    return true;
}

// wmr fixed output on the D3D11 path for separate views (LMU; issue 32), as fixed_output.cpp does it for AC Evo: a frame
// with nothing composed (the session's first frames, menus before their first composition, loading, Stock) goes out on
// our output chain at the runtime's recommended eye size, the game's eyes enlarged into it, never on the game's own
// chain. Windows Mixed Reality shows a smaller picture black, and with LMU's frame 2 (the first with an image, right at
// FOCUSED) on LMU's own 2542x2478 chain and frame 3 on ours, about 1 start in 3 stayed black (paced at 12.04 ms for
// the whole session). Each eye: the rect LMU submitted, cut to the part it rendered (qvfr_eye_extent, as views4.cpp's
// own fallback cuts it), submitted with LMU's pose and FOV. True: `copy` names our chain.
bool v4d3d11_fixed_upscale(XrSession session, const XrCompositionLayerProjection* proj,
                           ID3D11Texture2D* const (&eyeImages)[2], int64_t format,
                           std::vector<XrCompositionLayerProjectionView>& copy, const char* why) {
    if (!experiment.fixedOutput || copy.size() < 2 || !eyeImages[0] || !eyeImages[1])
        return false;
    if (!v4d3d11_resources(session, format) || !v4d3d11.outChain)
        return false;
    uint32_t nativeW, nativeH;
    bool slices;
    {
        std::lock_guard guard(quad.mutex);
        nativeW = quad.nativeW;
        nativeH = quad.nativeH;
        slices = v4d3d11.outDensity.slices;
    }
    if (!nativeW || !nativeH)
        return false;
    // Both eyes cut or neither, as views4.cpp's fallback decides it.
    unsigned ew[2] = {}, eh[2] = {};
    bool cut = game->qvfr_eye_extent(ew, eh);
    for (uint32_t v = 0; v < 2 && cut; ++v) {
        const XrRect2Di& r = proj->views[v].subImage.imageRect;
        cut = ew[v] > 0 && eh[v] > 0 && static_cast<int32_t>(ew[v]) <= r.extent.width &&
              static_cast<int32_t>(eh[v]) <= r.extent.height;
    }
    int from[2][4];
    for (uint32_t v = 0; v < 2; ++v) {
        const XrRect2Di r = proj->views[v].subImage.imageRect;
        from[v][0] = r.offset.x;
        from[v][1] = r.offset.y;
        from[v][2] = cut ? static_cast<int>(ew[v]) : r.extent.width;
        from[v][3] = cut ? static_cast<int>(eh[v]) : r.extent.height;
    }
    int dst[2][4];
    for (uint32_t v = 0; v < 2; ++v) {
        const XrRect2Di r = fixed_output_rect(v, v4d3d11.outW, slices, nativeW, nativeH);
        dst[v][0] = r.offset.x;
        dst[v][1] = r.offset.y;
        dst[v][2] = r.extent.width;
        dst[v][3] = r.extent.height;
    }
    uint32_t index = 0;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    // Bounded, as a composition's: timed out, our chain's last image goes out again (the caller).
    {
        FramePartTimer part(FramePart::chain);
        if (acquire_wait(v4d3d11.outChain, v4d3d11.outPending, kImageWaitNs, kImageWaitTries, index,
                         "wmr fixed output: output image wait") != XR_SUCCESS)
            return false;
    }
    if (index >= v4d3d11.outImages.size()) {
        next.ReleaseSwapchainImage(v4d3d11.outChain, &release);
        return false;
    }
    bool ok;
    {
        FramePartTimer part(FramePart::compose);
        ok = v4d3d11.compositor.draw_scaled(eyeImages, from, v4d3d11.outImages[index], dst);
    }
    {
        FramePartTimer part(FramePart::chain);
        v4d3d11_release_output(index);
    }
    if (!ok)
        return false;
    for (uint32_t v = 0; v < 2; ++v) {
        copy[v] = proj->views[v];  // LMU's own pose and FOV
        copy[v].next = nullptr;    // depth info would describe LMU's image
        copy[v].subImage.swapchain = v4d3d11.outChain;
        copy[v].subImage.imageRect = fixed_output_rect(v, v4d3d11.outW, slices, nativeW, nativeH);
        copy[v].subImage.imageArrayIndex = slices ? v : 0;
        v4d3d11.fixedLast[v] = copy[v];
    }
    v4d3d11.fixedLastValid = true;
    if (v4d3d11.fixedUpscaled++ == 0)
        logf("wmr fixed output: frame %llu: nothing composed (%s): the game's eyes (%dx%d at %d,%d and %dx%d at %d,%d of "
             "their images) enlarged into our chain at %ux%u per eye, submitted with the game's own pose and FOV",
             static_cast<unsigned long long>(endFrames + 1), why, from[0][2], from[0][3], from[0][0], from[0][1],
             from[1][2], from[1][3], from[1][0], from[1][1], nativeW, nativeH);
    return true;
}

// wmr fixed output: a frame with nothing of ours this time (an image wait timed out, the compositor failed): our chain's
// last image again, with the pose and FOV it was drawn for, so the runtime reprojects it; the game's chain only before
// ours ever held an image. Separate views (LMU) only: the eye-column games' frames are as before. True: `copy` names
// our chain.
bool v4d3d11_fixed_again(std::vector<XrCompositionLayerProjectionView>& copy, const char* why) {
    if (!experiment.fixedOutput || copy.size() < 2 || !game->qvfr_separate_views())
        return false;
    if (!v4d3d11.fixedLastValid) {
        if (v4d3d11.fixedGameChain++ == 0)
            logf("wmr fixed output: frame %llu: the game's own chain goes out (%s): nothing of ours drawn yet",
                 static_cast<unsigned long long>(endFrames + 1), why);
        return false;
    }
    copy[0] = v4d3d11.fixedLast[0];
    copy[1] = v4d3d11.fixedLast[1];
    if (v4d3d11.fixedResubmitted++ == 0)
        logf("wmr fixed output: frame %llu: nothing drawn into our chain this frame (%s): its last image again, with its "
             "own pose and FOV",
             static_cast<unsigned long long>(endFrames + 1), why);
    return true;
}

}  // namespace

// A frame that goes out with the game's own views 0-1 (no four views: menus, loading, or multi-view without its focus
// views) under native quad views with the FOV crop: padded out to the runtime's eyes as a race frame's periphery is.
// The same with a fixed stereo FOV (pad_stereo_crop).
bool v4d3d11_pad_eyes(XrSession session, std::vector<XrCompositionLayerProjectionView>& copy, XrTime displayTime) {
    if (!nativeQuad.active && !experiment.fixedStereoFov)
        return false;
    std::lock_guard guard(v4d3d11.mutex);
    ID3D11Device* device;
    XrFovf stereoEyes[2];
    const bool stereo = !nativeQuad.active;
    {
        std::lock_guard quadGuard(quad.mutex);  // after v4d3d11.mutex, as v4d3d11_compose takes them
        if (stereo) {
            if (!pad_stereo_crop())
                return false;
            std::copy_n(quad.v4RuntimeFov, 2, stereoEyes);
        }
        device = sessionGraphics.d3d11;
    }
    if (!v4d3d11_pad_periphery(session, displayTime, copy, device, nullptr, nullptr, false, stereo ? stereoEyes : nullptr))
        return false;
    for (int e = 0; e < 2; ++e)
        copy[e].next = nullptr;  // the game's depth info would describe its own image, not the pad
    ++v4d3d11.paddedEyesOnly;
    return true;
}

// Composes both eyes of `proj` (the game's two eye views, eye columns of `layout`) into the output chain and
// points `copy` (its views) at it. False: nothing changed, the caller submits views 0-1 as they are.
// With focus_layer (`focus` given, separate views, the helmet off): nothing composed; `copy` the periphery and
// `focus` the focus views' layer (v4d3d11_layered, over the runtime's focus views for `displayTime` under native quad
// views), `*layered` true.
bool v4d3d11_compose(XrSession session, const XrCompositionLayerProjection* proj,
                     std::vector<XrCompositionLayerProjectionView>& copy,
                     XrCompositionLayerProjectionView (*focus)[2], bool* layered,
                     XrTime displayTime) {
    // What this frame's views were rendered with (the game's record, frame_records.h), taken before anything can
    // skip the frame, so later compositions stay in step with the frames rendered.
    Views4Frame frame{};
    const bool recorded = game->qvfr_take_frame(frame);
    std::lock_guard guard(v4d3d11.mutex);
    // wmr fixed output: not views 0-1 on the game's chain once ours held an image, but our last image again (true).
    const auto fallback = [&copy](const char* why) {
        ++v4d3d11.fallbacks;
        const bool again = v4d3d11_fixed_again(copy, why);
        if (v4d3d11.lastFallback != why)
            logf("views4 d3d11: not composed (%s); the headset shows %s", why,
                 again ? "our chain's last image again (wmr fixed output)" : "views 0-1");
        v4d3d11.lastFallback = why;
        return again;
    };
    const auto it = v4d3d11.chains.find(proj->views[0].subImage.swapchain);
    if (it == v4d3d11.chains.end() || it->second.acquired >= it->second.images.size())
        return fallback("the game's eye image is unknown");
    // focus_layer needs only the compositor; whether this frame is layered is known once its views are (below). The
    // output chain is made there too, before quad.mutex is taken (v4d3d11_resources takes it).
    const bool tryLayered =
        focus && layered && (experiment.focusLayer || nativeQuad.active) && !v4d3d11.focusFailed;
    if (layered)
        *layered = false;
    if (!v4d3d11_compositor_ready(it->second.format))
        return false;
    ID3D11Texture2D* views = v4d3d11_image(it->second);
    // Separate views (qvfr_separate_views, LMU): each eye's image holds only its outer view; the adapter's atlas holds all
    // four, the submitted eyes copied in, with each view's region.
    const bool separate = game->qvfr_separate_views();
    float atlasUv[4][4] = {};
    ID3D11Texture2D* uiMask = nullptr;  // frame generation's (adapter.h qvfr_ui_mask), laid out as the atlas
    if (separate) {
        const auto right = v4d3d11.chains.find(proj->views[1].subImage.swapchain);
        if (right == v4d3d11.chains.end() || right->second.acquired >= right->second.images.size())
            return fallback("the game's right eye image is unknown");
        ID3D11Texture2D* const eyeImages[2] = {views, v4d3d11_image(right->second)};
        {
            FramePartTimer part(FramePart::atlas);
            const XrRect2Di rects[2] = {proj->views[0].subImage.imageRect, proj->views[1].subImage.imageRect};
            views = game->qvfr_views_atlas_rects(eyeImages, rects, atlasUv);
            uiMask = views ? game->qvfr_ui_mask() : nullptr;
        }
        if (!views) {
            // wmr fixed output (issue 32): the game's eyes enlarged into our chain at the recommended size, from the
            // session's first frame with layers on; never its own smaller chain. Our chain isn't let go for Stock then.
            if (experiment.fixedOutput) {
                if (v4d3d11_fixed_upscale(session, proj, eyeImages, it->second.format, copy, "no four views this frame")) {
                    ++v4d3d11.fallbacks;  // still a frame not composed
                    return true;
                }
                return fallback("no four views this frame");
            }
            if (stock_active() && ++stockIdleFrames >= kStockIdleFrames && (v4d3d11.outChain || v4d3d11.retiredChain))
                v4d3d11_release_for_stock();
            return fallback("no four views this frame");
        }
    }
    stockIdleFrames = 0;
    D3D11_TEXTURE2D_DESC desc;
    views->GetDesc(&desc);
    const float texW = static_cast<float>(desc.Width), texH = static_cast<float>(desc.Height);
    // focus_layer only for a scene frame (the game's atlas of its four views: two of its view images wide and high)
    // with the helmet off. The menus (a native-size image of their own) and the helmet are composed as without it.
    bool useLayered = false;
    if (tryLayered) {
        int render[2] = {}, output[2] = {};
        game->qvfr_target_sizes(render, output);
        bool helmetOn;
        bool pad;
        {
            std::lock_guard helmetGuard(quad.mutex);
            helmetOn = helmetSettings.on;
            pad = pad_stereo_crop();
        }
        // Eye columns (ACC): a frame the game recorded with its four views (its record places them in its image), not
        // one with its eyes only.
        const bool sceneAtlas = separate
            ? (game->qvfr_focus_own_targets()
                   ? (recorded && !frame.eyesOnly && render[0] > 0 && render[1] > 0 &&
                      atlasUv[2][2] > 0 && atlasUv[2][3] > 0 && atlasUv[3][2] > 0 && atlasUv[3][3] > 0)
                   : (render[0] > 0 && render[1] > 0 &&
                      desc.Width == 2u * static_cast<UINT>(render[0]) &&
                      desc.Height == 2u * static_cast<UINT>(render[1])))
            : recorded && !frame.eyesOnly;
        // A separate focus layer would require its own narrower projection on a fixed-FOV runtime.
        useLayered = sceneAtlas && !helmetOn && !pad;
        if (sceneAtlas && helmetOn && !v4d3d11.helmetComposedLogged) {
            log_line("views4 d3d11: focus_layer: the helmet is on: composed as without focus_layer while it is");
            v4d3d11.helmetComposedLogged = true;
        }
        if (sceneAtlas && pad && !v4d3d11.padComposedLogged) {
            log_line("views4 d3d11: focus_layer: the FOV crop is padded to the runtime's fixed FOV: composed as without "
                     "focus_layer while it is");
            v4d3d11.padComposedLogged = true;
        }
    }
    if (!useLayered && !v4d3d11_resources(session, it->second.format))
        return false;
    // Before the game's first record (or with no projection in it), the submitted FOVs, centred and unturned.
    if (!recorded || !(frame.outerTan[0][1] > frame.outerTan[0][0]) || !(frame.outerTan[1][1] > frame.outerTan[1][0]))
        frame = views4_unrecorded_frame({proj->views[0].fov, proj->views[1].fov});
    // The game's target as the eyes' rects give it (eye e: the half from e x W), as views4_submit reads it.
    const XrExtent2Di eye = proj->views[0].subImage.imageRect.extent;
    const XrOffset2Di origin = proj->views[0].subImage.imageRect.offset;
    const Views4Layout layout = views4_with_live(experiment.views4Layout, frame.live, frame.width, frame.height);
    const auto source = [&](int view, float (&uv)[4]) {
        if (separate) {
            std::memcpy(uv, atlasUv[view], sizeof(uv));
            return;
        }
        views4_source(layout, view, true, 2 * eye.width, eye.height, origin, static_cast<int>(desc.Width),
                      static_cast<int>(desc.Height), uv);
    };
    // The helmet and the FOV crop, as the D3D12 path (views4_helmet_eye): each eye's submitted FOV and its size in
    // the output, from the top left of its half.
    std::lock_guard quadGuard(quad.mutex);
    const HelmetSettings& helmet = helmetSettings;
    V4Helmet helmetFrame = views4_helmet_start(helmet);
    EyeComposition eyes[2] = {};
    XrFovf submitFov[2];
    XrExtent2Di extent[2];
    // The output's density only for a composed frame: with focus_layer the runtime samples the focus views itself, and
    // the eyes' sizes stay the native eye's (the display's pixels, for the sharpening's footprint below).
    OutputDensity layeredDensity;  // scale 1, the native eye
    // Clip both views to the visible area so a focus box crossing an edge cannot paint over the black bars.
    // Helmet pieces drawn in the scene need the full output.
    const bool pad = pad_stereo_crop();
    const bool clip = pad && !helmetFrame.piecesInScene;
    const bool masked = clip && !helmet.on && experiment.cropMasked;
    const FovCrop shown = masked ? experiment.crop_shown() : FovCrop{};
    D3D11_RECT clips[2];
    for (int e = 0; e < 2; ++e) {
        views4_eye(frame, e, source, eyes[e]);
        views4_helmet_eye(helmet, helmetFrame, e, eyes[e], submitFov[e], extent[e],
                          useLayered ? layeredDensity : v4d3d11.outDensity,
                          useLayered ? 0.0 : static_cast<double>(eyes[e].focusSource[2]) * texW);
        if (clip) {
            const ShownRect r = stereo_crop_rect(eyes[e].viewTan, eyes[e].outerTan, extent[e].width, extent[e].height,
                                                 e, quad.v4Crop, masked ? &shown : nullptr);
            clips[e] = {r.x, r.y, r.x + r.w, r.y + r.h};
        }
    }
    if (!useLayered)
        views4_output_density(v4d3d11.outDensity, "views4 d3d11");
    if (helmet.on)
        log_helmet_light();
    if (useLayered) {
        // The focus views' texels per display pixel across: their pixels per tangent over the native eye's (the
        // output's size over the FOV it covers, as composed), for the runtime that shows them (FocusLayerPS).
        float texelsPerPixel[2] = {};
        for (int e = 0; e < 2; ++e) {
            float fov[4];
            fov_tangents(submitFov[e], fov);
            const float focusPerTan = eyes[e].focusSource[2] * texW / std::max(eyes[e].focusTan[1] - eyes[e].focusTan[0], 1e-6f);
            const float nativePerTan = static_cast<float>(extent[e].width) / std::max(fov[1] - fov[0], 1e-6f);
            texelsPerPixel[e] = nativePerTan > 0 ? focusPerTan / nativePerTan : 0.0f;
        }
        if (eyes[0].sharpness > 0 && std::abs(texelsPerPixel[0] - v4d3d11.loggedTexelsPerPixel) > 0.05f) {
            logf("views4 d3d11: sharpening: the focus views at %.2f texels per display pixel%s", texelsPerPixel[0],
                 texelsPerPixel[0] > 1.25f ? " (sharpened at the display's scale)" : "");
            v4d3d11.loggedTexelsPerPixel = texelsPerPixel[0];
        }
        bool focusTimedOut = false;
        v4d3d11.gradeState = 0;  // v4d3d11_layered says otherwise; composed frames are always graded
        if (v4d3d11_layered(session, proj, frame, eyes, views, texW, texH, texelsPerPixel,
                            displayTime, copy, *focus, &focusTimedOut)) {
            *layered = true;
            return true;
        }
        if (focusTimedOut)  // a slow image, not a broken layer: focus_layer stays on, this frame goes out as it is
            return fallback("the focus layer's image wasn't ready in time");
        // Composed from now on: the output chain can't be made here (under quad.mutex), so this frame only if a menu
        // made it already; otherwise the next frame makes it.
        if (!v4d3d11.focusFailed)
            log_line("views4 d3d11: focus_layer: the focus layer failed; composed as without focus_layer from now on");
        v4d3d11.focusFailed = true;
        if (!v4d3d11.outChain)
            return fallback("focus_layer failed, the output chain is made at the next frame");
    }
    uint32_t outIndex = 0;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    // Bounded (in the game's xrEndFrame, under v4d3d11.mutex and quad.mutex). Timed out: views 0-1 this frame, the
    // image (still acquired, not released) waited on again at the next.
    XrResult waited;
    {
        FramePartTimer part(FramePart::chain);
        waited = acquire_wait(v4d3d11.outChain, v4d3d11.outPending, kImageWaitNs, kImageWaitTries, outIndex,
                              "views4 d3d11: output image wait");
    }
    if (waited == XR_TIMEOUT_EXPIRED)
        return fallback("output wait timed out");
    if (waited != XR_SUCCESS)
        return fallback("output acquire failed");
    if (outIndex >= v4d3d11.outImages.size()) {
        next.ReleaseSwapchainImage(v4d3d11.outChain, &release);
        return fallback("output acquire failed");
    }
    bool ok;
    {
        FramePartTimer part(FramePart::compose);
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> marked;
        if (gpu_marks::armed() && sessionGraphics.d3d11)
            sessionGraphics.d3d11->GetImmediateContext(&marked);
        gpu_marks::mark(marked.Get(), "before the layer's composition", outIndex);
        ok = v4d3d11.compositor.compose(views, v4d3d11.outImages[outIndex], eyes, clip ? clips : nullptr);
        gpu_marks::mark(marked.Get(), "after the layer's composition", outIndex);
    }
    if (ok && experiment.d3d11CaptureFrame) {
        d3d11_capture_acquired(v4d3d11.outChain, outIndex);
        d3d11_capture_release(v4d3d11.outChain, endFrames);
    }
    {
        FramePartTimer part(FramePart::chain);
        v4d3d11_release_output(outIndex);
    }
    if (!ok)
        return fallback("compose failed");
    for (int e = 0; e < 2; ++e) {  // frame generation's motion map (layer/framegen_warp.h)
        std::memcpy(v4d3d11.fgOuterTan[e], eyes[e].outerTan, sizeof(v4d3d11.fgOuterTan[e]));
        std::memcpy(v4d3d11.fgFocusTan[e], eyes[e].focusTan, sizeof(v4d3d11.fgFocusTan[e]));
        std::memcpy(v4d3d11.fgRotation[e], eyes[e].rotation, sizeof(v4d3d11.fgRotation[e]));
    }
    v4d3d11.fgFeather = eyes[0].feather;
    v4d3d11.fgUiMask = uiMask;
    for (int e = 0; e < 2; ++e) {
        std::memcpy(v4d3d11.fgOuterSource[e], eyes[e].outerSource, sizeof(v4d3d11.fgOuterSource[e]));
        std::memcpy(v4d3d11.fgFocusSource[e], eyes[e].focusSource, sizeof(v4d3d11.fgFocusSource[e]));
    }
    v4d3d11.fgComposedFrame = endFrames;
    {
        FramePartTimer part(FramePart::helmet);
        views4_helmet_layer(helmet, helmetFrame, eyes, views);
    }
    if (v4d3d11.composed++ == 0 || v4d3d11.lastFallback) {
        logf("views4 d3d11: composing (eye 0: outer %.0f,%.0f %.0fx%.0f, focus %.0f,%.0f %.0fx%.0f of the game's "
             "%ux%u image; focus tangents +-%.3f x +-%.3f)",
             eyes[0].outerSource[0] * texW, eyes[0].outerSource[1] * texH, eyes[0].outerSource[2] * texW,
             eyes[0].outerSource[3] * texH, eyes[0].focusSource[0] * texW, eyes[0].focusSource[1] * texH,
             eyes[0].focusSource[2] * texW, eyes[0].focusSource[3] * texH, desc.Width, desc.Height, eyes[0].focusTan[1],
             eyes[0].focusTan[2]);
        if (clip)
            logf("fixed stereo FOV: full eye %dx%d, visible rects L [%ld,%ld,%ld,%ld] R [%ld,%ld,%ld,%ld]",
                 extent[0].width, extent[0].height, clips[0].left, clips[0].top, clips[0].right, clips[0].bottom,
                 clips[1].left, clips[1].top, clips[1].right, clips[1].bottom);
        v4d3d11.lastFallback = nullptr;
    }
    for (uint32_t v = 0; v < 2; ++v) {
        // The game's own pose; the FOV the output was composed over (the game's rendered projection, or with the
        // helmet's pieces in the scene the uncropped eye), which the runtime must display it with.
        // With pad_stereo_crop: the FOV the runtime located.
        copy[v].fov = submitFov[v];
        copy[v].next = nullptr;  // depth info would describe the game's views, not the output
        // Side by side, eye v from v x the eye's width; in slices (Varjo), eye v in slice v from its left.
        const bool slices = v4d3d11.outDensity.slices;
        copy[v].subImage.swapchain = v4d3d11.outChain;
        copy[v].subImage.imageRect = {{slices ? 0 : static_cast<int32_t>(v * v4d3d11.outW), 0}, extent[v]};
        copy[v].subImage.imageArrayIndex = slices ? v : 0;
    }
    v4d3d11_crop_mask(copy, helmet.on);
    if (experiment.fixedOutput && separate) {  // what a frame without anything of ours sends again (v4d3d11_fixed_again)
        v4d3d11.fixedLast[0] = copy[0];
        v4d3d11.fixedLast[1] = copy[1];
        v4d3d11.fixedLastValid = true;
    }
    return true;
}

// wmr fixed output: the compositor made as the game makes its first colour swapchain (layerCreateSwapchain), seconds
// before FOCUSED on WMR, rather than at the first frame with layers: its shaders took ~370 ms there, and that frame is
// the runtime's first picture (issue 32: frame 2 reached WMR ~370 ms late in every start).
void v4d3d11_prepare(int64_t format) {
    if (!experiment.fixedOutput || !experiment.views4ComposeD3D11)
        return;
    {
        std::lock_guard guard(quad.mutex);
        if (!sessionGraphics.d3d11)
            return;  // not a D3D11 session: nothing to make (and nothing marked failed)
    }
    std::lock_guard guard(v4d3d11.mutex);
    if (!v4d3d11.compositor.ready() && !v4d3d11.failed)
        v4d3d11_compositor_ready(format);
}

// Frame generation (layer/framegen/): the image `chain` last showed (the layer's output or focus layer chain, or
// one of the game's), with the format its chain was made with. False: not a chain known here.
ID3D11Texture2D* v4d3d11_framegen_acquire(XrSwapchain chain) {
    std::lock_guard guard(v4d3d11.mutex);
    if (chain == XR_NULL_HANDLE || chain != v4d3d11.outChain || v4d3d11.outPending.acquired || v4d3d11.outImages.size() < 2)
        return nullptr;
    uint32_t index = 0;
    if (acquire_wait(v4d3d11.outChain, v4d3d11.outPending, kImageWaitNs, kImageWaitTries, index,
                     "framegen: output image wait") != XR_SUCCESS)
        return nullptr;
    if (index >= v4d3d11.outImages.size() || index == v4d3d11.outLast) {  // (never in a round robin; kept safe)
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        next.ReleaseSwapchainImage(v4d3d11.outChain, &release);
        return nullptr;
    }
    return v4d3d11.outImages[index];
}

// Like v4d3d11_framegen_acquire, but allows acquiring outLast (before xrEndFrame has consumed it, when Picture
// Perfect has already copied real frame N into its own history texture and overwrites the output with N-0.5).
ID3D11Texture2D* v4d3d11_framegen_acquire_any(XrSwapchain chain) {
    std::lock_guard guard(v4d3d11.mutex);
    if (chain == XR_NULL_HANDLE || chain != v4d3d11.outChain || v4d3d11.outPending.acquired || v4d3d11.outImages.size() < 2)
        return nullptr;
    uint32_t index = 0;
    if (acquire_wait(v4d3d11.outChain, v4d3d11.outPending, kImageWaitNs, kImageWaitTries, index,
                     "framegen: output image wait") != XR_SUCCESS)
        return nullptr;
    if (index >= v4d3d11.outImages.size()) {
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        next.ReleaseSwapchainImage(v4d3d11.outChain, &release);
        return nullptr;
    }
    return v4d3d11.outImages[index];
}

int v4d3d11_out_index(ID3D11Texture2D* image) {
    std::lock_guard guard(v4d3d11.mutex);
    for (size_t i = 0; i < v4d3d11.outImages.size(); ++i)
        if (v4d3d11.outImages[i] == image)
            return static_cast<int>(i);
    if (image && image == fgHeldOut.copy.Get() && fgHeldOut.index < v4d3d11.outImages.size())
        return static_cast<int>(fgHeldOut.index);
    return -1;
}

void v4d3d11_framegen_release(XrSwapchain chain) {
    std::lock_guard guard(v4d3d11.mutex);
    if (chain != v4d3d11.outChain)
        return;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    next.ReleaseSwapchainImage(v4d3d11.outChain, &release);
}

bool v4d3d11_composed_eyes(XrSwapchain chain, ComposedEyes& eyes) {
    std::lock_guard guard(v4d3d11.mutex);
    if (chain == XR_NULL_HANDLE || chain != v4d3d11.outChain || v4d3d11.fgComposedFrame != endFrames)
        return false;
    std::memcpy(eyes.outerTan, v4d3d11.fgOuterTan, sizeof(eyes.outerTan));
    std::memcpy(eyes.focusTan, v4d3d11.fgFocusTan, sizeof(eyes.focusTan));
    std::memcpy(eyes.rotation, v4d3d11.fgRotation, sizeof(eyes.rotation));
    eyes.feather = v4d3d11.fgFeather;
    eyes.focus = eyes.focusTan[0][1] > eyes.focusTan[0][0];
    eyes.uiMask = v4d3d11.fgUiMask.Get();
    std::memcpy(eyes.outerSource, v4d3d11.fgOuterSource, sizeof(eyes.outerSource));
    std::memcpy(eyes.focusSource, v4d3d11.fgFocusSource, sizeof(eyes.focusSource));
    return true;
}

bool v4d3d11_submitted_image(XrSwapchain chain, ID3D11Texture2D** image, int64_t* format) {
    std::lock_guard guard(v4d3d11.mutex);
    if (chain == XR_NULL_HANDLE)
        return false;
    if (chain == v4d3d11.outChain) {
        if (v4d3d11.outLast >= v4d3d11.outImages.size())
            return false;
        // A runtime that shares released images: the copy taken before the release (fg_hold).
        *image = fgHeldOut.index == v4d3d11.outLast ? fgHeldOut.copy.Get() : v4d3d11.outImages[v4d3d11.outLast];
        *format = v4d3d11.outFormat;
        return true;
    }
    if (chain == v4d3d11.focusChain) {
        if (v4d3d11.focusLast >= v4d3d11.focusImages.size())
            return false;
        *image =
            fgHeldFocus.index == v4d3d11.focusLast ? fgHeldFocus.copy.Get() : v4d3d11.focusImages[v4d3d11.focusLast];
        *format = v4d3d11.focusFormat;
        return true;
    }
    const auto it = v4d3d11.chains.find(chain);
    if (it == v4d3d11.chains.end() || it->second.acquired >= it->second.images.size())
        return false;
    *image = v4d3d11_image(it->second);
    *format = it->second.format;
    return *image != nullptr;
}

}  // namespace simqvfr::layer
