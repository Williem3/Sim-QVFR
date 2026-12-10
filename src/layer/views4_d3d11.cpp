// views4 on D3D11: composing the game's four views into the eyes' output chain, or, with focus_layer and native quad
// views, the focus views' own layer and the periphery (the state: v4d3d11, state.h). Called from views4_submit.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <vector>

#include <dxgi1_4.h>
#include <wrl/client.h>

#include "engine/d3d11_copy_guard.h"
#include "probe/frame_parts.h"
#include "games/adapter.h"
#include "log.h"
#include "probe/d3d11_capture.h"
#include "quad/compositor.h"
#include "quad/even_rect.h"
#include "quad/focus_turn.h"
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

// The D3D11 output chain and compositor, made at the first composition (the game's format, double wide, each eye the
// native eye at the focus density's scale: quad/output_density.h). Made again larger when a live change wants more
// than it holds; the old chain goes a few compositions later. False: v4d3d11.failed, with the reason logged once.
bool v4d3d11_resources(XrSession session, int64_t format) {
    if (v4d3d11.retiredChain && --v4d3d11.retiredFrames <= 0) {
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
// native-size targets (2026-11-17).
constexpr int kStockIdleFrames = 8;  // the runtime is surely done with the chain's last image
int stockIdleFrames = 0;
void v4d3d11_release_for_stock() {
    if (v4d3d11.retiredChain) {
        next.DestroySwapchain(v4d3d11.retiredChain);
        v4d3d11.retiredChain = XR_NULL_HANDLE;
        v4d3d11.retiredFrames = 0;
    }
    if (!v4d3d11.outChain || v4d3d11.outPending.acquired)
        return;
    const double mb = 4.0 * 2 * v4d3d11.outW * v4d3d11.outH * static_cast<double>(v4d3d11.outImages.size()) /
                      (1024.0 * 1024.0);
    next.DestroySwapchain(v4d3d11.outChain);
    v4d3d11.outChain = XR_NULL_HANDLE;
    v4d3d11.outImages.clear();
    v4d3d11.outW = v4d3d11.outH = 0;
    v4d3d11.growFailed = false;
    logf("views4 d3d11: showcase: Stock: the output chain let go (~%.0f MB), made again at the switch back", mb);
    log_vram("Stock, the output chain let go");
}

// focus_layer: the compositor (no output chain: nothing is composed at native size). False: v4d3d11.failed.
bool v4d3d11_compositor_ready(int64_t format) {
    if (v4d3d11.compositor.ready())
        return true;
    if (v4d3d11.failed)
        return false;
    ID3D11Device* device;
    {
        std::lock_guard guard(quad.mutex);
        device = sessionGraphics.d3d11;
    }
    if (!device || !v4d3d11.compositor.initialize(device, static_cast<DXGI_FORMAT>(format))) {
        log_line("views4 d3d11: compositor unavailable; the headset shows views 0-1");
        v4d3d11.failed = true;
        return false;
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
    // Sampled too: frame generation reads frame N's focus layer from it (layer/framegen.cpp).
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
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
// strip the runtime fades into the eyes (Pimax: the outermost lines hardly showed, 2026-11-09).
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

// The pad chain replaced by a larger one goes once unused (8 frames), counted once per xrEndFrame: from the pad copy and
// from every composition (under v4d3d11.mutex), so it goes even when the copy stops (colour correction turned off live).
void v4d3d11_pad_retire_tick() {
    if (!v4d3d11.padRetired || v4d3d11.padRetireTick == endFrames)
        return;
    v4d3d11.padRetireTick = endFrames;
    if (--v4d3d11.padRetiredFrames <= 0) {
        next.DestroySwapchain(v4d3d11.padRetired);
        v4d3d11.padRetired = XR_NULL_HANDLE;
    }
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
// showed them creeping up from the bottom, 2026-12-09).
// `asRendered` (frame generation with focus_layer on LMU's separate views: the periphery copied into a chain of the
// layer's own only so the generated frame can be warped in place there): never padded out to the runtime's eyes, each
// eye exactly as the game rendered it (what the runtime gets without frame generation).
bool v4d3d11_pad_periphery(XrSession session, XrTime displayTime, std::vector<XrCompositionLayerProjectionView>& copy,
                           ID3D11Device* device, const float (*grade)[3] = nullptr, bool* graded = nullptr,
                           bool own = false, bool asRendered = false) {
    if (graded)
        *graded = false;
    v4d3d11_pad_retire_tick();
    if (grade && v4d3d11.padGradeRetry > 0) {  // a graded copy failed lately: ungraded (and the focus views) a while
        --v4d3d11.padGradeRetry;
        grade = nullptr;
    }
    if (grade && v4d3d11.padGradeFailed)
        grade = nullptr;
    float runtimeEyes[2][4];
    const bool eyesKnown = runtime_eye_tangents(displayTime, runtimeEyes);
    if (!device || v4d3d11.padFailed || copy.size() < 2 || (!eyesKnown && !grade && !own))
        return false;
    RegionImage pad[2];
    bool any = false;
    for (int e = 0; e < 2; ++e) {
        const XrExtent2Di ext = copy[e].subImage.imageRect.extent;
        float tan[4];
        fov_tangents(copy[e].fov, tan);  // the FOV the view was rendered over
        if (!asRendered && eyesKnown && narrower_than_eye(tan, runtimeEyes[e]) &&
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
        if (it == v4d3d11.chains.end() || !(source[e] = v4d3d11_image(it->second)))
            return false;  // not this frame
        if (e == 1 && it->second.format != format)
            return fail("the eyes' images in different formats");
        format = it->second.format;
    }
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
        // Sampled too: frame generation reads frame N's periphery from it (focus_layer, layer/framegen.cpp).
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                          XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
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
        v4d3d11.padLast = UINT32_MAX;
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
             nativeQuad.active ? "native quad views" : "focus_layer",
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
        if (d.ArraySize > 1 || copy[0].subImage.imageArrayIndex || copy[1].subImage.imageArrayIndex) {
            v4d3d11.padGradeFailed = true;  // the images stay arrays: for the session
            log_line("native quad views: colour correction off: the game's eye images are arrays (the periphery's "
                     "copy can't be graded)");
        } else {
            int from[2][4], to[2][2];
            for (int e = 0; e < 2; ++e) {
                const XrRect2Di rect = copy[e].subImage.imageRect;
                from[e][0] = rect.offset.x;
                from[e][1] = rect.offset.y;
                from[e][2] = rect.extent.width;
                from[e][3] = rect.extent.height;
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
        const XrRect2Di rect = copy[e].subImage.imageRect;
        const D3D11_BOX box{static_cast<UINT>(rect.offset.x), static_cast<UINT>(rect.offset.y), 0,
                            static_cast<UINT>(rect.offset.x + rect.extent.width),
                            static_cast<UINT>(rect.offset.y + rect.extent.height), 1};
        simqvfr::copy_region(context, target, 0, static_cast<UINT>(e * v4d3d11.padW + pad[e].boxX),
                                       static_cast<UINT>(pad[e].boxY), 0, source[e],
                                       D3D11CalcSubresource(0, copy[e].subImage.imageArrayIndex, d.MipLevels), &box, "views4_d3d11.cpp:511");
    }
    context->Release();
    if (experiment.d3d11CaptureFrame) {  // the periphery as the runtime gets it (d3d11_capture_hotkey)
        d3d11_capture_acquired(v4d3d11.padChain, index);
        d3d11_capture_release(v4d3d11.padChain, endFrames);
    }
    next.ReleaseSwapchainImage(v4d3d11.padChain, &release);
    v4d3d11.padLast = index;
    for (int e = 0; e < 2; ++e) {
        copy[e].fov = tangents_fov(pad[e].tan);
        copy[e].subImage.swapchain = v4d3d11.padChain;
        copy[e].subImage.imageRect = {{static_cast<int32_t>(e * v4d3d11.padW), 0}, {pad[e].width, pad[e].height}};
        copy[e].subImage.imageArrayIndex = 0;
    }
    ++v4d3d11.padded;
    return true;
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
    // viewTan.x 1), so the runtime's alpha blend (sRGB-encoded on some: a pale ring around the focus, Pimax 2026-12-09)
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
    // With focus_layer on separate views (LMU) and colour correction on, the periphery is copied into the pad chain too
    // (as rendered, never padded: no FOV crop without native quad views) only to be graded there; without colour
    // correction the runtime shows the game's own periphery, as before.
    // Under quad.mutex (v4d3d11_compose): the device read here, not inside (a second lock of it threw: issue 29).
    // Eye columns (ACC): the periphery copied into a chain of its own (graded there with colour correction), never
    // submitted out of the game's image with the focus views right below it.
    // Frame generation asked for (separate views, LMU): the periphery copied as rendered into the pad chain too, a chain
    // of the layer's own, so a generated frame can be warped in place into its next image (frame N's read from the
    // last). Colour correction on (separate views too): copied there to be graded. Without native quad views it is
    // never padded (`asRendered`): each eye exactly as the game rendered it.
    const bool gradeCapable = nativeQuad.active || !separate || drawn[0].color[0] > 0;
    const bool framegenCopy = separate && !nativeQuad.active && experiment.framegen;
    const bool asRendered = separate && !nativeQuad.active;
    const bool ownPeriphery = gradeCapable || framegenCopy;
    const bool wantGrade = gradeCapable && drawn[0].color[0] > 0;
    bool graded = false;
    const bool padded = ownPeriphery && v4d3d11_pad_periphery(session, displayTime, periphery, sessionGraphics.d3d11,
                                                              wantGrade ? &drawn[0].color : nullptr, &graded,
                                                              !separate || framegenCopy, asRendered);
    if (!separate && !padded && !v4d3d11.ownPeripheryFailLogged) {
        v4d3d11.ownPeripheryFailLogged = true;
        log_line("views4 d3d11: focus_layer: the periphery's own chain isn't there: submitted out of the game's image "
                 "(a reprojected frame may show the focus views below it)");
    }
    if (framegenCopy && !padded && !v4d3d11.ownPeripheryFailLogged) {
        v4d3d11.ownPeripheryFailLogged = true;
        log_line("views4 d3d11: focus_layer: frame generation's copy of the periphery failed: submitted out of the game's "
                 "image (generated frames then repeat frame N's two layers, not warped)");
    }
    if (!graded)
        for (EyeComposition& d : drawn)
            std::memset(d.color, 0, sizeof(d.color));
    v4d3d11.gradeState = wantGrade && !graded ? 1 : 0;
    // Colour correction's state, logged when it changes (the trail for "the colours don't match / aren't applied").
    const int gradeSay = !wantGrade ? 0 : graded ? 1 : 2;
    if (gradeSay != v4d3d11.gradeLayerSaid) {
        v4d3d11.gradeLayerSaid = gradeSay;
        static const char* const kGradeSaid[] = {
            "off", "on: the periphery graded in its copy (pad chain), the focus views too",
            "on, not this frame: the periphery's graded copy failed or isn't ready; neither layer graded"};
        logf("views4 d3d11: focus_layer: colour correction %s", kGradeSaid[gradeSay]);
    }
    const bool ok = v4d3d11.compositor.draw_focus_layer(views, v4d3d11.focusImages[index], drawn, rects);
    if (ok && experiment.d3d11CaptureFrame) {  // the focus layer as the runtime gets it (alpha not kept in the PNG)
        d3d11_capture_acquired(v4d3d11.focusChain, index);
        d3d11_capture_release(v4d3d11.focusChain, endFrames);
    }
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

}  // namespace

// A frame that goes out with the game's own views 0-1 (no four views: menus, loading, or multi-view without its focus
// views) under native quad views with the FOV crop: padded out to the runtime's eyes as a race frame's periphery is.
bool v4d3d11_pad_eyes(XrSession session, std::vector<XrCompositionLayerProjectionView>& copy, XrTime displayTime) {
    if (!nativeQuad.active)
        return false;
    std::lock_guard guard(v4d3d11.mutex);
    ID3D11Device* device;
    {
        std::lock_guard quadGuard(quad.mutex);  // after v4d3d11.mutex, as v4d3d11_compose takes them
        device = sessionGraphics.d3d11;
    }
    if (!v4d3d11_pad_periphery(session, displayTime, copy, device))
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
    v4d3d11_pad_retire_tick();
    const auto fallback = [](const char* why) {
        ++v4d3d11.fallbacks;
        if (v4d3d11.lastFallback != why)
            logf("views4 d3d11: not composed (%s); the headset shows views 0-1", why);
        v4d3d11.lastFallback = why;
        return false;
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
            if (stock_active() && ++stockIdleFrames >= kStockIdleFrames && (v4d3d11.outChain || v4d3d11.retiredChain))
                v4d3d11_release_for_stock();
            return fallback("no four views this frame");
        }
    }
    stockIdleFrames = 0;
    D3D11_TEXTURE2D_DESC desc;
    views->GetDesc(&desc);
    const float texW = static_cast<float>(desc.Width), texH = static_cast<float>(desc.Height);
    // focus_layer only for a scene frame (the game's atlas of its four views: two of its view images wide and high).
    // The menus (a native-size image of their own) are composed as without it. The helmet stays two layers: its own
    // head-locked layer over them (views4_helmet_layer, the built-in look included).
    bool useLayered = false;
    if (tryLayered) {
        int render[2] = {}, output[2] = {};
        game->qvfr_target_sizes(render, output);
        // Eye columns (ACC): a frame the game recorded with its four views (its record places them in its image), not
        // one with its eyes only.
        const bool sceneAtlas = separate ? render[0] > 0 && render[1] > 0 &&
                                               desc.Width == 2u * static_cast<UINT>(render[0]) &&
                                               desc.Height == 2u * static_cast<UINT>(render[1])
                                         : recorded && !frame.eyesOnly;
        useLayered = sceneAtlas;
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
    for (int e = 0; e < 2; ++e) {
        views4_eye(frame, e, source, eyes[e]);
        views4_helmet_eye(helmet, helmetFrame, e, eyes[e], submitFov[e], extent[e],
                          useLayered ? layeredDensity : v4d3d11.outDensity,
                          useLayered ? 0.0 : static_cast<double>(eyes[e].focusSource[2]) * texW);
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
            // The helmet's own layer over the two (pieces, or the built-in look: helmet_look_draw), submitted by
            // views4_submit (views4_helmet_submit) as for a composed frame.
            views4_helmet_layer(helmet, helmetFrame, eyes, views, true);
            if (helmet.on && !v4d3d11.helmetComposedLogged) {
                v4d3d11.helmetComposedLogged = true;
                logf("views4 d3d11: focus_layer: the helmet on: kept as two layers, the helmet in its own layer (%s)",
                     helmetFrame.pieces ? (helmetFrame.piecesInScene ? "none: its layer failed" : "pieces")
                                        : "built-in look");
            }
            // Frame generation with focus_layer (layer/framegen.cpp, v4d3d11_layer_view): this frame's two layers, with
            // the geometry a composed frame records (the focus view's tangents in its own frame, the eye -> focus turn).
            if (!nativeQuad.active) {
                for (int e = 0; e < 2; ++e) {
                    std::memcpy(v4d3d11.fgOuterTan[e], eyes[e].outerTan, sizeof(v4d3d11.fgOuterTan[e]));
                    std::memcpy(v4d3d11.fgFocusTan[e], eyes[e].focusTan, sizeof(v4d3d11.fgFocusTan[e]));
                    std::memcpy(v4d3d11.fgRotation[e], eyes[e].rotation, sizeof(v4d3d11.fgRotation[e]));
                    std::memcpy(v4d3d11.fgOuterSource[e], eyes[e].outerSource, sizeof(v4d3d11.fgOuterSource[e]));
                    std::memcpy(v4d3d11.fgFocusSource[e], eyes[e].focusSource, sizeof(v4d3d11.fgFocusSource[e]));
                    v4d3d11.fgLayerPeriphery[e] = copy[e].subImage.swapchain;
                    v4d3d11.fgLayerTurn[e] = frame.turn[e];
                }
                v4d3d11.fgFeather = eyes[0].feather;
                v4d3d11.fgUiMask = uiMask;
                v4d3d11.fgLayerAlpha = experiment.focusLayerAlpha.load(std::memory_order_relaxed);
                v4d3d11.fgLayeredFrame = endFrames;
            }
            // The heartbeat (every 600 layered frames, and on any change): what each layer is this frame.
            {
                static uint64_t layeredFrames = 0;
                static std::string last;
                const bool own = !nativeQuad.active && copy[0].subImage.swapchain == v4d3d11.padChain && v4d3d11.padChain;
                const char* helmetNow = !helmet.on ? "off" : helmetFrame.pieces ? "pieces" : "built-in look";
                char key[160];
                std::snprintf(key, sizeof(key), "%d|%dx%d|%d|%s", own ? 1 : 0, copy[0].subImage.imageRect.extent.width,
                              copy[0].subImage.imageRect.extent.height, v4d3d11.gradeLayerSaid, helmetNow);
                if (key != last || layeredFrames % 600 == 0) {
                    last = key;
                    logf("views4 d3d11: focus_layer: frame %llu: periphery %s %dx%d, graded %d, helmet %s, "
                         "framegen-recordable %d",
                         static_cast<unsigned long long>(layeredFrames), own ? "our copy (pad chain)" : "the game's image",
                         copy[0].subImage.imageRect.extent.width, copy[0].subImage.imageRect.extent.height,
                         v4d3d11.gradeLayerSaid == 1 ? 1 : 0, helmetNow, nativeQuad.active ? 0 : 1);
                }
                ++layeredFrames;
            }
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
        ok = v4d3d11.compositor.compose(views, v4d3d11.outImages[outIndex], eyes);
        gpu_marks::mark(marked.Get(), "after the layer's composition", outIndex);
    }
    if (ok && experiment.d3d11CaptureFrame) {
        d3d11_capture_acquired(v4d3d11.outChain, outIndex);
        d3d11_capture_release(v4d3d11.outChain, endFrames);
    }
    {
        FramePartTimer part(FramePart::chain);
        next.ReleaseSwapchainImage(v4d3d11.outChain, &release);
        v4d3d11.outLast = outIndex;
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
        v4d3d11.lastFallback = nullptr;
    }
    for (uint32_t v = 0; v < 2; ++v) {
        // The game's own pose; the FOV the output was composed over (the game's rendered projection, or with the
        // helmet's pieces in the scene the uncropped eye), which the runtime must display it with.
        copy[v].fov = submitFov[v];
        copy[v].next = nullptr;  // depth info would describe the game's views, not the output
        // Side by side, eye v from v x the eye's width; in slices (Varjo), eye v in slice v from its left.
        const bool slices = v4d3d11.outDensity.slices;
        copy[v].subImage.swapchain = v4d3d11.outChain;
        copy[v].subImage.imageRect = {{slices ? 0 : static_cast<int32_t>(v * v4d3d11.outW), 0}, extent[v]};
        copy[v].subImage.imageArrayIndex = slices ? v : 0;
    }
    return true;
}

// Frame generation (layer/framegen.cpp): the image `chain` last showed (the layer's output or focus layer chain, or
// one of the game's), with the format its chain was made with. False: not a chain known here.
namespace {
// A chain frame generation warps into in place: the composed output, or focus_layer's two chains of the layer's own
// (the periphery's copy, the focus layer). Its images, its timed-out image's record, and its image last released
// (frame N's). False: none of them.
struct InPlaceChain {
    std::vector<ID3D11Texture2D*>* images = nullptr;
    PendingImage* pending = nullptr;
    uint32_t* last = nullptr;
    const char* what = nullptr;
};
bool in_place_chain(XrSwapchain chain, InPlaceChain& c) {
    if (chain == XR_NULL_HANDLE)
        return false;
    if (chain == v4d3d11.outChain)
        c = {&v4d3d11.outImages, &v4d3d11.outPending, &v4d3d11.outLast, "framegen: output image wait"};
    else if (chain == v4d3d11.focusChain)
        c = {&v4d3d11.focusImages, &v4d3d11.focusPending, &v4d3d11.focusLast, "framegen: focus layer image wait"};
    else if (chain == v4d3d11.padChain)
        c = {&v4d3d11.padImages, &v4d3d11.padPending, &v4d3d11.padLast, "framegen: periphery image wait"};
    else
        return false;
    return true;
}
}  // namespace

ID3D11Texture2D* v4d3d11_framegen_acquire(XrSwapchain chain) {
    std::lock_guard guard(v4d3d11.mutex);
    InPlaceChain c;
    if (!in_place_chain(chain, c) || c.pending->acquired || c.images->size() < 2)
        return nullptr;
    uint32_t index = 0;
    if (acquire_wait(chain, *c.pending, kImageWaitNs, kImageWaitTries, index, c.what) != XR_SUCCESS)
        return nullptr;
    if (index >= c.images->size() || index == *c.last) {  // (never in a round robin; kept safe)
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        next.ReleaseSwapchainImage(chain, &release);
        return nullptr;
    }
    return (*c.images)[index];
}

int v4d3d11_out_index(ID3D11Texture2D* image) {
    std::lock_guard guard(v4d3d11.mutex);
    for (size_t i = 0; i < v4d3d11.outImages.size(); ++i)
        if (v4d3d11.outImages[i] == image)
            return static_cast<int>(i);
    return -1;
}

void v4d3d11_framegen_release(XrSwapchain chain) {
    std::lock_guard guard(v4d3d11.mutex);
    InPlaceChain c;
    if (!in_place_chain(chain, c))
        return;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    next.ReleaseSwapchainImage(chain, &release);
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

bool v4d3d11_layer_view(XrSwapchain chain, uint32_t view, FgLayerView& out) {
    std::lock_guard guard(v4d3d11.mutex);
    if (chain == XR_NULL_HANDLE || view > 1 || v4d3d11.fgLayeredFrame != endFrames)
        return false;
    if (chain == v4d3d11.focusChain)
        out.role = FgLayerRole::Focus;
    else if (chain == v4d3d11.fgLayerPeriphery[view])
        out.role = FgLayerRole::Periphery;
    else
        return false;
    ComposedEyes& eyes = out.eyes;
    std::memcpy(eyes.outerTan, v4d3d11.fgOuterTan, sizeof(eyes.outerTan));
    std::memcpy(eyes.focusTan, v4d3d11.fgFocusTan, sizeof(eyes.focusTan));
    std::memcpy(eyes.rotation, v4d3d11.fgRotation, sizeof(eyes.rotation));
    eyes.feather = v4d3d11.fgFeather;
    eyes.focus = eyes.focusTan[0][1] > eyes.focusTan[0][0];
    eyes.uiMask = v4d3d11.fgUiMask.Get();
    std::memcpy(eyes.outerSource, v4d3d11.fgOuterSource, sizeof(eyes.outerSource));
    std::memcpy(eyes.focusSource, v4d3d11.fgFocusSource, sizeof(eyes.focusSource));
    const XrQuaternionf q = out.role == FgLayerRole::Focus ? v4d3d11.fgLayerTurn[view] : XrQuaternionf{0, 0, 0, 1};
    out.turn[0] = q.x, out.turn[1] = q.y, out.turn[2] = q.z, out.turn[3] = q.w;
    out.alphaMode = v4d3d11.fgLayerAlpha;
    return true;
}

bool v4d3d11_submitted_image(XrSwapchain chain, ID3D11Texture2D** image, int64_t* format) {
    std::lock_guard guard(v4d3d11.mutex);
    if (chain == XR_NULL_HANDLE)
        return false;
    if (chain == v4d3d11.outChain) {
        if (v4d3d11.outLast >= v4d3d11.outImages.size())
            return false;
        *image = v4d3d11.outImages[v4d3d11.outLast];
        *format = v4d3d11.outFormat;
        return true;
    }
    if (chain == v4d3d11.focusChain) {
        if (v4d3d11.focusLast >= v4d3d11.focusImages.size())
            return false;
        *image = v4d3d11.focusImages[v4d3d11.focusLast];
        *format = v4d3d11.focusFormat;
        return true;
    }
    if (chain == v4d3d11.padChain) {  // the periphery's own copy (focus_layer with frame generation, native quad views)
        if (v4d3d11.padLast >= v4d3d11.padImages.size())
            return false;
        *image = v4d3d11.padImages[v4d3d11.padLast];
        *format = v4d3d11.padFormat;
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
