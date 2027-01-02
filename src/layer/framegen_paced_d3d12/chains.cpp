// The D3D12 paced frame generator's swapchains: the runtime's images stay with the presenter, everything above draws into
// stand-ins, committed textures on the game's device that rest in the state OpenXR promises after xrWaitSwapchainImage
// (RENDER_TARGET for colour, DEPTH_WRITE for depth). A stand-in is handed out only once no frame uses it and our copy out
// of it is done: the game's queue never waits for ours.
//
// Ported from AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include <dxgi1_4.h>

#include <chrono>
#include <optional>
#include <utility>

#include "engine/d3d12_multiview.h"
#include "layer/framegen_paced_d3d12/memory.h"
#include "layer/framegen_paced_d3d12/state.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

namespace {

constexpr DWORD kReadWaitMs = 100;        // xrWaitSwapchainImage for our copy out of a stand-in, logged past it
constexpr DWORD kReadWaitLimitMs = 2000;  // ... at most
constexpr int kOldHoldMs = 2000;          // the planted defect's hold inside xrWaitSwapchainImage (as on D3D11)
constexpr int64_t kInFrameLimitNs = 1'000'000'000;  // the game's wait for a stand-in a frame uses, at most
constexpr double kMemoryShare = 0.85;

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

XrResult real_images(Chain& c) {
    uint32_t n = 0;
    XrResult r = g.api.images(c.h, 0, &n, nullptr);
    if (XR_FAILED(r)) return r;
    std::vector<XrSwapchainImageD3D12KHR> im(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    r = g.api.images(c.h, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data()));
    if (XR_SUCCEEDED(r))
        for (const auto& i : im) c.real.push_back(i.texture);
    return r;
}

// A stand-in like the runtime's images, with one mip, resting in the state the game expects after its image wait.
bool make_stand_in(ID3D12Device* device, const Chain& c, bool writes, ComPtr<ID3D12Resource>& out, uint64_t& bytes) {
    if (c.real.empty() || !c.real[0]) return false;
    // Ours, not the game's: the multi-view service must never take a stand-in for one of the game's targets (a room
    // with a second slice for the focus views), or the final pass into it is never seen as the submitted image's.
    std::optional<mv12::OwnScope> own;
    {
        std::lock_guard lock(g.m);
        if (!g.faults.standInsUnowned) own.emplace();  // (the planted defect: made as the game's would be)
    }
    D3D12_RESOURCE_DESC d = c.real[0]->GetDesc();
    d.MipLevels = 1;
    d.Flags = c.shared ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (writes && c.shared) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, c.rest, nullptr, IID_PPV_ARGS(&out))))
        return false;
    out->SetName(L"Sim-QVFR paced frame generation: a stand-in image");  // (named in the debug layer's and PIX's lines)
    bytes += device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
    return true;
}

// Whether this swapchain's stand-ins still fit, decided before they are made. Past the limit (once a session): frame
// generation off for the session, a message, and this and later swapchains get one stand-in each (memory.h); nothing a
// generated picture alone would need is made. Never OUT_OF_MEMORY to the game, never a lower density.
bool fits(Session& s, uint64_t bytes) {
    double usedMb = 0, budgetMb = 0;
    if (!card_memory(s.device.Get(), usedMb, budgetMb)) return true;
    return usedMb + (double)bytes / 1e6 <= kMemoryShare * budgetMb;
}

void go_short(Session& s, const Chain& c, uint64_t bytes) {
    {
        std::lock_guard lock(g.m);
        if (!g.memory) return;
        g.memory = false;
    }
    double usedMb = 0, budgetMb = 0;
    card_memory(s.device.Get(), usedMb, budgetMb);
    logf(
        "framegen paced d3d12: memory: the stand-ins of %ux%u (%.1f MB) would pass %.0f%% of the budget %.0f MB "
        "(%.0f used): frame generation off for this session, the density stays as it is; this and later swapchains one "
        "stand-in each; still used by ours: %.1f MB",
        c.width, c.height, (double)bytes / 1e6, 100 * kMemoryShare, budgetMb, usedMb, (double)s.memoryBytes / 1e6);
}

// Each swapchain's line: what ours take now, against the start's plan.
void book(Session& s, const Chain& c) {
    s.memoryBytes += c.bytes;
    double usedMb = 0, budgetMb = 0;
    const bool known = card_memory(s.device.Get(), usedMb, budgetMb);
    const double off = s.plannedBytes ? 100.0 * ((double)s.memoryBytes / (double)s.plannedBytes - 1) : 0;
    const uint32_t texel = bytes_per_texel(c.format);
    logf(
        "framegen paced d3d12: memory: %ux%u, %zu stand-ins %.1f MB (format %d, %u bytes a texel%s; the start's guess "
        "4); ours %.1f MB against %.1f MB planned at the start (%+.0f%%)%s",
        c.width, c.height, c.images.size(), (double)c.bytes / 1e6, (int)c.format, texel ? texel : 4,
        texel ? "" : ", not known: 4", (double)s.memoryBytes / 1e6, (double)s.plannedBytes / 1e6, off,
        known ? "" : "; the driver gives no budget");
}

}  // namespace

bool create_swapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain, XrResult& result) {
    const SessionPtr s = own(session);
    if (!s || !info || !chain) return false;
    const auto c = std::make_shared<Chain>();
    c->shared = !depth_format(info->format);
    c->rest = c->shared ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE;
    result = XR_ERROR_FEATURE_UNSUPPORTED;
    if (c->shared && (info->faceCount != 1 || info->sampleCount != 1)) {
        logf("framegen paced d3d12: no stand-in for a swapchain of %u faces, %u samples", info->faceCount,
             info->sampleCount);
        return true;
    }
    XrSwapchainCreateInfo ci = *info;
    if (c->shared) {
        ci.usageFlags |= XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        ci.mipCount = 1;  // a stand-in has one
    }
    {
        const mv12::OwnScope own;  // (the runtime's images on the game's device: never the game's textures)
        result = g.api.createSwapchain(session, &ci, chain);
    }
    if (XR_FAILED(result)) return true;
    c->h = *chain;
    c->format = (DXGI_FORMAT)info->format;
    c->width = info->width;
    c->height = info->height;
    c->slices = info->arraySize;
    {
        const mv12::OwnScope own;
        result = real_images(*c);
    }
    if (XR_SUCCEEDED(result) && !c->real.empty() && c->real[0]) c->realMips = c->real[0]->GetDesc().MipLevels;
    // Decided before any stand-in is made: two, or one where memory is short (memory.h stand_ins_for).
    const bool staticImage = (info->createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT) != 0;
    bool memoryShort = false;
    {
        std::lock_guard lock(g.m);
        memoryShort = !g.memory;
    }
    uint64_t one = 0;
    if (XR_SUCCEEDED(result) && !c->real.empty() && c->real[0]) {
        D3D12_RESOURCE_DESC d = c->real[0]->GetDesc();
        d.MipLevels = 1;
        one = s->device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
    }
    if (!memoryShort && !fits(*s, one * stand_ins_for(staticImage, false))) {
        go_short(*s, *c, one * stand_ins_for(staticImage, false));
        memoryShort = true;
    }
    c->images.resize(stand_ins_for(staticImage, memoryShort));
    const bool writes = (info->usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) != 0;
    for (Chain::Image& i : c->images) {
        if (XR_FAILED(result)) break;
        if (!make_stand_in(s->device.Get(), *c, writes, i.res, c->bytes)) result = XR_ERROR_RUNTIME_FAILURE;
    }
    if (XR_FAILED(result) && c->images.size() > 1 && !c->real.empty()) {  // the card said no: one stand-in, as short
        go_short(*s, *c, c->bytes);
        c->images.assign(1, {});
        c->bytes = 0;
        result = make_stand_in(s->device.Get(), *c, writes, c->images[0].res, c->bytes) ? XR_SUCCESS
                                                                                        : XR_ERROR_RUNTIME_FAILURE;
    }
    logf("framegen paced d3d12: swapchain %p (%u x %u, %u slices, format %d, %zu images): %zu stand-ins%s, %.1f MB: %d",
         (void*)c->h, c->width, c->height, c->slices, (int)c->format, c->real.size(), c->images.size(),
         c->shared ? "" : " for the game alone (depth: never shown)", (double)c->bytes / 1e6, (int)result);
    if (XR_FAILED(result)) {
        if (result == XR_ERROR_RUNTIME_FAILURE)
            logf(
                "framegen paced d3d12: memory: not even one stand-in of %ux%u could be made: the game's xrCreateSwapchain "
                "gets XR_ERROR_RUNTIME_FAILURE; the session runs on our queue and can't go back to the core engine",
                c->width, c->height);
        g.api.destroySwapchain(c->h);
        *chain = XR_NULL_HANDLE;
        return true;
    }
    book(*s, *c);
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
        s->memoryBytes -= std::min(s->memoryBytes, c->bytes);
        s->changed.notify_all();
        if (s->abandoned) {
            result = XR_SUCCESS;  // the detached presenter may still use this chain
            return true;
        }
    }
    result = XR_SUCCESS;
    bool now = false;
    {
        std::lock_guard lock(g.m);
        now = g.faults.buryAtOnce;  // the planted defect: destroyed below while a frame may still show it
    }
    if (!s->thread.joinable()) {
        // Once the session's end has begun (xrEndSession), within its one limit; a chain still copied into is kept.
        if (s->endUntilNs) {
            if (!s->ours.close_within(end_left(*s, 2000))) s->endKeep = true;
            bury(*s, g.api, true, true);
        } else {
            s->ours.close();
            bury(*s, g.api, true);
        }
    } else if (now) {
        bury(*s, g.api, true);
    }
    return true;
}

bool destroy_space(XrSpace space) {
    const SessionPtr s = own();
    if (!s || !s->thread.joinable()) return false;
    std::lock_guard lock(g.m);
    if (!s->any_frame([&](const Frame& f) { return f.kept.uses(space); }) && !s->onShow.uses(space)) return false;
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
    auto* to = reinterpret_cast<XrSwapchainImageD3D12KHR*>(images);
    for (uint32_t i = 0; i < *count; ++i) to[i].texture = c->images[i].res.Get();
    return true;
}

bool acquire_image(XrSwapchain chain, uint32_t* index, XrResult& result) {
    const SessionPtr s = own();
    if (!s || !index) return false;
    std::lock_guard lock(g.m);
    const ChainPtr c = s->of(chain);
    if (!c) return false;
    s->imageThread = GetCurrentThreadId();
    result = s->lost ? XR_ERROR_SESSION_LOST : c->acquired >= 0 ? XR_ERROR_CALL_ORDER_INVALID : XR_SUCCESS;
    if (XR_FAILED(result)) return true;
    const std::vector<StandIn> stands = s->stand_ins(*c, !g.memory && !g.faults.holdCopied);
    int pick = free_stand_in(stands, s->ours.done(), g.faults.noReadCheck);
    if (pick < 0) {
        // None free yet (acquired before xrBeginFrame's hold, or a hold that ran out): never the one in the last frame
        // handed over, which only a newer frame frees, but the other, which frees once the presenter takes that frame;
        // xrWaitSwapchainImage waits for it.
        for (int i = 0; i < (int)stands.size() && pick < 0; ++i)
            if (!stands[i].published) pick = i;
        if (pick < 0) pick = 0;
    }
    c->acquired = pick;
    c->inFrameSinceNs = 0;
    *index = (uint32_t)pick;
    return true;
}

bool wait_image(XrSwapchain chain, XrDuration timeout, XrResult& result) {
    const int64_t from = clock_ns();
    const SessionPtr s = own();
    if (!s) return false;
    std::unique_lock lock(g.m);
    const ChainPtr c = s->of(chain);
    if (!c) return false;
    const int image = c->acquired;
    if (image < 0 || c->waiting || c->images[image].writing) {
        result = XR_ERROR_CALL_ORDER_INVALID;
        return true;
    }
    c->waiting = true;
    c->guardRead = 0;
    c->guardReserved = false;
    Chain::Image& src = c->images[image];
    const uint64_t content = src.content;
    const auto finish = [&](XrResult r) {
        c->waiting = false;
        const int64_t elapsed = clock_ns() - from;
        image_held(elapsed);
        g.stats.imageWait.add(elapsed);
        result = r;
        return true;
    };
    const auto failure = [&](const char* why) {
        static std::atomic<int> logs{0};
        if (logs++ < 5)
            logf(
                "framegen paced d3d12: xrWaitSwapchainImage %p[%d]: %s, read %llu reserved %d after %.1f ms: "
                "XR_ERROR_RUNTIME_FAILURE, image not handed out",
                (void*)chain, image, why, (unsigned long long)src.read, (int)src.reserved, ms_of(clock_ns() - from));
        return finish(XR_ERROR_RUNTIME_FAILURE);
    };
    const Faults faults = g.faults;
    const bool finite = timeout != XR_INFINITE_DURATION && timeout >= 0;
    const int64_t guard = faults.holdInImageWait ? (int64_t)kOldHoldMs * 1'000'000 : kInFrameLimitNs;
    const int64_t limit = (int64_t)kReadWaitLimitMs * 1'000'000;
    const bool callerFirst = finite && timeout <= limit;
    const int64_t budget = callerFirst ? timeout : limit;
    bool waited = false, warned = false, injected = false;
    for (;;) {
        if (g.s != s || s->of(chain) != c || c->acquired != image || src.writing || src.content != content)
            return finish(XR_ERROR_HANDLE_INVALID);
        if (s->lost) return finish(XR_ERROR_SESSION_LOST);
        if (s->ours.failed()) return failure("queue signal failed or device lost");
        const int64_t now = clock_ns();
        const int64_t elapsed = now - from;
        const bool inFrame = !faults.handOutInFrame && s->stand_ins(*c, !g.memory && !faults.holdCopied)[image].inFrame;
        // Each wait has its own budget, but polling cannot restart the guard for an unchanged frame.
        if (!inFrame)
            c->inFrameSinceNs = 0;
        else if (!c->inFrameSinceNs)
            c->inFrameSinceNs = now;
        const bool ending =
            s->ending && std::any_of(s->ending->uses.begin(), s->ending->uses.end(),
                                     [&](const Frame::Use& u) { return u.chain == c && u.image == image; });
        const bool stale = inFrame && !ending && !faults.imageWaitForever && now - c->inFrameSinceNs >= guard;
        const bool pending = !faults.noReadCheck && s->ours.done() < src.read;
        const bool blocked = src.reserved || pending || (inFrame && !stale);
        // The planted infinite frame hold never bypasses a GPU dependency.
        const bool forever = faults.imageWaitForever && !finite && inFrame && !pending && !src.reserved;
        if (!forever && (blocked || (waited && callerFirst)) && elapsed >= budget) {
            if (callerFirst) return finish(XR_TIMEOUT_EXPIRED);
            c->guardRead = pending ? src.read : 0;
            c->guardReserved = src.reserved;
            return failure("local safety limit reached");
        }
        if (!blocked) {
            if (!injected && timeout != 0) {
                injected = true;
                const int ms = image_hold_for_tests();
                if (ms || faults.gameWaits) {
                    const uint64_t value = src.read;
                    if (faults.gameWaits) ++g.stats.gameWaits;
                    lock.unlock();
                    if (faults.gameWaits) s->gameQueue->Wait(s->ours.fence(), value);  // planted control only
                    if (ms) Sleep((DWORD)ms);
                    lock.lock();
                    waited = true;
                    continue;
                }
            }
            // Only unsent work may be invalidated. No recording or submitted read remains at this point.
            if (stale) {
                src.content = ++c->contents;
                ++g.stats.handedOut;
                static std::atomic<int> handed{0};
                if (handed++ < 5)
                    logf(
                        "framegen paced d3d12: xrWaitSwapchainImage waited %.0f ms for a stand-in a frame uses: "
                        "handed out (XR_SUCCESS); that frame is no longer copied from it",
                        ms_of(now - c->inFrameSinceNs));
            }
            src.writing = true;
            if (c->released == image) c->released = -1;
            return finish(XR_SUCCESS);
        }
        waited = true;
        const int64_t left = forever ? 1'000'000 : budget - elapsed;
        if (!pending || left < 1'000'000) {
            s->changed.wait_for(lock, std::chrono::nanoseconds(std::min<int64_t>(1'000'000, left)));
            continue;
        }
        const uint64_t value = src.read;
        const DWORD ms = std::min<DWORD>(warned ? kReadWaitLimitMs : kReadWaitMs, (DWORD)(left / 1'000'000));
        lock.unlock();
        const auto status = s->ours.wait_status(value, ms);
        lock.lock();
        if (status == FenceStatus::Failed) return failure("copy fence wait failed");
        if (status == FenceStatus::Pending && !warned && ms == kReadWaitMs) {
            warned = true;
            static std::atomic<int> logs{0};
            if (logs++ < 5) logf("framegen paced d3d12: a stand-in's copy out of it took over %lu ms", kReadWaitMs);
        }
        // Another read can have been reserved and submitted while waiting. Recheck under the same lock as grant.
    }
}

bool release_image(XrSwapchain chain, XrResult& result) {
    const SessionPtr s = own();
    if (!s) return false;
    std::lock_guard lock(g.m);
    const ChainPtr c = s->of(chain);
    if (!c) return false;
    result = c->acquired < 0 || !c->images[c->acquired].writing ? XR_ERROR_CALL_ORDER_INVALID : XR_SUCCESS;
    if (XR_FAILED(result)) return true;
    c->released = std::exchange(c->acquired, -1);
    c->images[c->released].writing = false;
    c->images[c->released].content = ++c->contents;
    return true;
}

bool stand_in_in_frame(XrSwapchain chain, uint32_t index) {
    const SessionPtr s = own();
    if (!s) return false;
    std::lock_guard lock(g.m);
    const ChainPtr c = s->of(chain);
    return c && s->uses(c.get(), (int)index);
}

bool stand_in_read_done(XrSwapchain chain, uint32_t index) {
    const SessionPtr s = own();
    if (!s) return true;
    std::lock_guard lock(g.m);
    const ChainPtr c = s->of(chain);
    return c && index < c->images.size() && !s->ours.failed() && c->images[index].retired(s->ours.done());
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
