// The paced frame generator's swapchains: the runtime's images stay with the presenter, everything above draws into
// stand-ins on the game's device.
//
// Ported from AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include <chrono>
#include <utility>

#include "layer/framegen_paced/state.h"

namespace simqvfr::layer::framegen_paced {

namespace {

constexpr int kImageWaitMs = 2000;  // the game for a stand-in image; then it gets it as it is

bool depth_format(int64_t format) {
    switch (format) {
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return true;
        default:
            return false;
    }
}

// The runtime's images of the chain.
XrResult real_images(Chain& c) {
    uint32_t n = 0;
    XrResult r = g.api.images(c.h, 0, &n, nullptr);
    if (XR_FAILED(r)) return r;
    std::vector<XrSwapchainImageD3D11KHR> im(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    r = g.api.images(c.h, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data()));
    if (XR_SUCCEEDED(r))
        for (const auto& i : im) c.real.push_back(i.texture);
    return r;
}

// A depth image like the runtime's, on the game's device alone.
bool make_private(Session& s, const Chain& c, Texture& out) {
    if (c.real.empty() || !c.real[0]) return false;
    D3D11_TEXTURE2D_DESC d{};
    c.real[0]->GetDesc(&d);
    d.MiscFlags = 0;
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    s.dev.game_context()->GetDevice(&dev);
    return SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &out.game));
}

}  // namespace

bool create_swapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain, XrResult& result) {
    const SessionPtr s = own(session);
    if (!s || !info || !chain) return false;
    const auto c = std::make_shared<Chain>();
    c->shared = !depth_format(info->format);
    result = XR_ERROR_FEATURE_UNSUPPORTED;
    if (c->shared && (info->faceCount != 1 || info->sampleCount != 1)) {
        logf("framegen paced: no stand-in for a swapchain of %u faces, %u samples", info->faceCount, info->sampleCount);
        return true;
    }
    XrSwapchainCreateInfo ci = *info;
    if (c->shared) {
        ci.usageFlags |= XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        ci.mipCount = 1;  // a stand-in has one
    }
    result = g.api.createSwapchain(session, &ci, chain);
    if (XR_FAILED(result)) return true;
    c->h = *chain;
    c->format = (DXGI_FORMAT)info->format;
    c->width = info->width;
    c->height = info->height;
    c->slices = info->arraySize;
    result = real_images(*c);
    c->images.resize(info->createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT ? 1 : kImages);
    const bool writes = (info->usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) != 0;
    uint64_t bytes = 0;
    for (Chain::Image& i : c->images) {
        if (XR_FAILED(result)) break;
        if (!(c->shared ? s->dev.make(c->width, c->height, c->slices, c->format, true, i.tex, writes)
                        : make_private(*s, *c, i.tex)))
            result = XR_ERROR_OUT_OF_MEMORY;
        bytes += i.tex.bytes;
    }
    logf("framegen paced: swapchain %p (%u x %u, %u slices, format %d, %zu images): %zu stand-ins%s, %.1f MB: %d",
         (void*)c->h, c->width, c->height, c->slices, (int)c->format, c->real.size(), c->images.size(),
         c->shared ? "" : " for the game alone (depth: never shown)", (double)bytes / 1048576.0, (int)result);
    if (XR_FAILED(result)) {
        g.api.destroySwapchain(c->h);
        *chain = XR_NULL_HANDLE;
        return true;
    }
    std::lock_guard lock(g.m);
    s->chains.push_back(c);
    return true;
}

bool destroy_swapchain(XrSwapchain chain, XrResult& result) {
    const SessionPtr s = own();
    if (!s) return false;
    {
        std::lock_guard lock(g.m);
        const ChainPtr c = s->of(chain);
        if (!c) return false;
        std::erase(s->chains, c);
        s->goneChains.push_back(c);
    }
    result = XR_SUCCESS;
    if (!s->thread.joinable()) bury(*s, g.api, true);
    return true;
}

bool destroy_space(XrSpace space) {
    const SessionPtr s = own();
    if (!s || !s->thread.joinable()) return false;
    std::lock_guard lock(g.m);
    if (!s->any_frame([&](const Frame& f) { return f.kept.uses(space); })) return false;
    s->goneSpaces.push_back(space);
    return true;
}

bool enumerate_images(XrSwapchain chain, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* images,
                      XrResult& result) {
    const SessionPtr s = own();
    if (!s || !count) return false;
    std::lock_guard lock(g.m);
    const ChainPtr c = s->of(chain);
    if (!c) return false;
    *count = (uint32_t)c->images.size();
    result = XR_SUCCESS;
    if (!capacity) return true;
    if (capacity < *count) {
        result = XR_ERROR_SIZE_INSUFFICIENT;
        return true;
    }
    auto* to = reinterpret_cast<XrSwapchainImageD3D11KHR*>(images);
    for (uint32_t i = 0; i < *count; ++i) to[i].texture = c->images[i].tex.game.Get();
    return true;
}

bool acquire_image(XrSwapchain chain, uint32_t* index, XrResult& result) {
    const SessionPtr s = own();
    if (!s || !index) return false;
    std::lock_guard lock(g.m);
    const ChainPtr c = s->of(chain);
    if (!c) return false;
    result = c->acquired >= 0 ? XR_ERROR_CALL_ORDER_INVALID : XR_SUCCESS;
    if (XR_FAILED(result)) return true;
    // Never the one in the game's last frame, which the presenter may keep for long.
    for (int i = 0; i < (int)c->images.size(); ++i)
        if (i != c->published && (c->acquired < 0 || !s->uses(c.get(), i))) c->acquired = i;
    if (c->acquired < 0) c->acquired = 0;
    *index = (uint32_t)c->acquired;
    return true;
}

bool wait_image(XrSwapchain chain, XrResult& result) {
    const SessionPtr s = own();
    if (!s) return false;
    std::unique_lock lock(g.m);
    const ChainPtr c = s->of(chain);
    if (!c) return false;
    result = c->acquired < 0 ? XR_ERROR_CALL_ORDER_INVALID : XR_SUCCESS;
    if (XR_FAILED(result)) return true;
    const int64_t from = clock_ns();
    const auto unused = [&] { return !s->running || !s->uses(c.get(), c->acquired); };
    if (!unused()) {
        // The graphics card goes on with the frame meanwhile. One that is done by then was held up, not slow.
        const uint64_t drawn = s->dev.game_signal();
        s->changed.wait_for(lock, std::chrono::milliseconds(kImageWaitMs), unused);
        if (!s->ready && s->dev.game_done() >= drawn) s->ready = s->pace.now().index;
    }
    const int64_t held = clock_ns() - from;
    g.heldNs += held;
    g.stats.imageWait.add(held);
    const uint64_t read = c->images[c->acquired].tex.read;
    lock.unlock();
    s->dev.game_waits(read);
    return true;
}

bool release_image(XrSwapchain chain, XrResult& result) {
    const SessionPtr s = own();
    if (!s) return false;
    std::lock_guard lock(g.m);
    const ChainPtr c = s->of(chain);
    if (!c) return false;
    result = c->acquired < 0 ? XR_ERROR_CALL_ORDER_INVALID : XR_SUCCESS;
    if (XR_FAILED(result)) return true;
    c->released = std::exchange(c->acquired, -1);
    c->images[c->released].content = ++c->contents;
    return true;
}

}  // namespace simqvfr::layer::framegen_paced
