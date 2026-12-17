// Separate eyes on D3D12 (eye_join_d3d12.h): the game's two eye swapchains joined into one double-wide swapchain of the
// layer's own, which the quad pipeline adopts in place of a double-wide game's eye chain. The pure rules (which chain is
// an eye, the halves, the release order) are quad/eye_join.h, tested offline.
#include "layer/eye_join_d3d12.h"

#include <mutex>
#include <utility>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "log.h"
#include "quad/eye_join.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace {

using Microsoft::WRL::ComPtr;

constexpr int kRecordSlots = 3;                // command allocators in flight (one per frame)
constexpr uint64_t kJoinLogEveryFrames = 900;  // the running counts, every this many joins

struct EyeChain {
    XrSwapchain chain = XR_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    int64_t format = 0;
    std::vector<ID3D12Resource*> images;
    uint32_t acquired = 0;
};

struct EyeJoin {
    std::mutex mutex;
    bool asked = false, wanted = false;  // whether the game's mod asked for it (read once per session)
    XrSession session = XR_NULL_HANDLE;
    EyeChain eyes[2];  // by EyePair order (left, right)
    EyePair pair;
    EyeReleases releases;
    XrSwapchain joinChain = XR_NULL_HANDLE;
    std::vector<ID3D12Resource*> joinImages;
    uint32_t joinAcquired = 0;
    bool joinHeld = false;  // the join image is acquired, waiting for eye_join_finish
    int passedEye = -1;     // an eye given back unjoined at this release
    bool joinedThisFrame = false;
    bool failed = false;  // the join chain or the copy failed: the game's eyes go out as they are
    uint64_t joins = 0, unjoined = 0;
    // The copy's command recording, on the game's queue (Quad::queue).
    ComPtr<ID3D12CommandAllocator> allocators[kRecordSlots];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0, slotValue[kRecordSlots] = {};
    int slot = 0;
    HANDLE fenceEvent = nullptr;
};

EyeJoin join;

uint64_t handle(XrSwapchain c) {
    return reinterpret_cast<uint64_t>(c);
}

// Under join.mutex: whether the game's mod asked for separate eyes (its focus images' separate_eyes), once a session.
bool wanted_locked() {
    if (!join.asked) {
        join.asked = true;
        FocusImages* images = focus_images();
        join.wanted = (experiment.views4Compose || experiment.replayCompose) && images && images->separate_eyes();
        if (join.wanted)
            log_line(
                "eye join: the game's mod submits each eye in a swapchain of its own (separate_eyes): its two eye "
                "chains are joined into one double-wide chain for the compositor");
    }
    return join.wanted;
}

bool make_recorder_locked(ID3D12Device* device) {
    if (join.list) return true;
    for (auto& a : join.allocators)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, join.allocators[0].Get(), nullptr,
                                         IID_PPV_ARGS(&join.list))) ||
        FAILED(join.list->Close()) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&join.fence))))
        return false;
    join.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return join.fenceEvent != nullptr;
}

// Under join.mutex, once both eye chains exist: the join chain (both eyes side by side, the eyes' format and usage),
// adopted as the quad pipeline's eye chain.
void make_join_chain_locked(const XrSwapchainCreateInfo& eyeInfo) {
    const EyeChain& l = join.eyes[0];
    const EyeChain& r = join.eyes[1];
    if (!eye_chains_match(l.width, l.height, l.format, r.width, r.height, r.format)) {
        logf(
            "eye join: the eye chains differ (%ux%u format %lld, %ux%u format %lld); not joined, the game runs "
            "unchanged",
            l.width, l.height, static_cast<long long>(l.format), r.width, r.height, static_cast<long long>(r.format));
        join.failed = true;
        return;
    }
    ID3D12Device* device = nullptr;
    {
        std::lock_guard guard(quad.mutex);
        device = quad.device;
    }
    if (!device || !make_recorder_locked(device)) {
        log_line("eye join: no D3D12 device or command list for the copy; not joined, the game runs unchanged");
        join.failed = true;
        return;
    }
    XrSwapchainCreateInfo info = eyeInfo;
    info.next = nullptr;
    info.width = 2 * l.width;
    info.height = l.height;
    info.arraySize = 1;
    info.mipCount = 1;
    info.sampleCount = 1;
    info.usageFlags |=
        XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    XrSwapchain chain = XR_NULL_HANDLE;
    XrResult r2 = next.CreateSwapchain(join.session, &info, &chain);
    uint32_t count = 0;
    if (XR_SUCCEEDED(r2)) r2 = next.EnumerateSwapchainImages(chain, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D12KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    if (XR_SUCCEEDED(r2) && count)
        r2 = next.EnumerateSwapchainImages(chain, count, &count,
                                           reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(r2) || !count) {
        logf("eye join: the join chain %ux%u failed (%d); not joined, the game runs unchanged", info.width, info.height,
             r2);
        if (chain) next.DestroySwapchain(chain);
        join.failed = true;
        return;
    }
    join.joinChain = chain;
    join.joinImages.clear();
    for (const auto& image : images) join.joinImages.push_back(image.texture);
    logf(
        "eye join: eye chains %p (left) and %p (right), %ux%u format %lld, one slice, one sample -> join chain %p "
        "%ux%u "
        "(%u images), adopted as the eye chain",
        static_cast<void*>(l.chain), static_cast<void*>(r.chain), l.width, l.height, static_cast<long long>(l.format),
        static_cast<void*>(chain), info.width, info.height, count);
    quad_adopt_joined_chain(join.session, &info, chain);
    std::lock_guard guard(quad.mutex);
    if (quad.appChain == chain) {
        quad.appImages = join.joinImages;
    } else {
        log_line(
            "eye join: the quad pipeline did not adopt the join chain (its log line above says why); the eyes still "
            "go out joined");
    }
}

// Under join.mutex: both eye images (held and just released) copied into an acquired join image, each eye its half,
// on the game's queue, ahead of the compositor's work there. False: not joined (logged once).
bool copy_eyes_locked() {
    ID3D12CommandQueue* queue = nullptr;
    {
        std::lock_guard guard(quad.mutex);
        queue = quad.queue;
    }
    if (!queue || !join.joinChain) return false;
    for (const EyeChain& e : join.eyes)
        if (e.acquired >= e.images.size() || !e.images[e.acquired]) return false;
    XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t index = 0;
    XrResult r = next.AcquireSwapchainImage(join.joinChain, &acquireInfo, &index);
    XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    waitInfo.timeout = XR_INFINITE_DURATION;
    if (XR_SUCCEEDED(r)) r = next.WaitSwapchainImage(join.joinChain, &waitInfo);
    if (XR_FAILED(r) || index >= join.joinImages.size()) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            logf("eye join: the join chain's image could not be acquired (%d); this frame's eyes go out unjoined", r);
        }
        return false;
    }
    join.joinAcquired = index;
    join.joinHeld = true;
    // Wait for the slot's last use before resetting its allocator (three frames back: normally long done).
    const int slot = join.slot;
    join.slot = (join.slot + 1) % kRecordSlots;
    if (join.fence->GetCompletedValue() < join.slotValue[slot]) {
        join.fence->SetEventOnCompletion(join.slotValue[slot], join.fenceEvent);
        WaitForSingleObject(join.fenceEvent, INFINITE);
    }
    ID3D12CommandAllocator* allocator = join.allocators[slot].Get();
    allocator->Reset();
    join.list->Reset(allocator, nullptr);
    ID3D12Resource* target = join.joinImages[index];
    // Swapchain images rest in RENDER_TARGET between acquire and release (XR_KHR_D3D12_enable).
    D3D12_RESOURCE_BARRIER to[3] = {};
    ID3D12Resource* sources[2] = {join.eyes[0].images[join.eyes[0].acquired],
                                  join.eyes[1].images[join.eyes[1].acquired]};
    for (int i = 0; i < 3; ++i) {
        to[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to[i].Transition.pResource = i < 2 ? sources[i] : target;
        to[i].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        to[i].Transition.StateAfter = i < 2 ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
    }
    join.list->ResourceBarrier(3, to);
    for (int e = 0; e < 2; ++e) {
        D3D12_TEXTURE_COPY_LOCATION dst{target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{sources[e], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        const JoinRect at = joined_rect(e, {}, join.eyes[e].width);
        join.list->CopyTextureRegion(&dst, static_cast<UINT>(at.x), 0, 0, &src, nullptr);
    }
    for (auto& b : to) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    join.list->ResourceBarrier(3, to);
    join.list->Close();
    ID3D12CommandList* lists[] = {join.list.Get()};
    queue->ExecuteCommandLists(1, lists);
    join.slotValue[slot] = ++join.fenceValue;
    queue->Signal(join.fence.Get(), join.fenceValue);
    return true;
}

void release_image(XrSwapchain chain, const XrSwapchainImageReleaseInfo* info) {
    XrSwapchainImageReleaseInfo plain{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const XrResult r = next.ReleaseSwapchainImage(chain, info ? info : &plain);
    if (XR_FAILED(r)) logf("eye join: releasing swapchain %p failed (%d)", static_cast<void*>(chain), r);
}

void count_unjoined_locked(const char* why) {
    if (join.unjoined++ % kJoinLogEveryFrames == 0)
        logf("eye join: an eye went out unjoined (%s); %llu so far, %llu joined", why,
             static_cast<unsigned long long>(join.unjoined), static_cast<unsigned long long>(join.joins));
}

}  // namespace

bool eye_join_created(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain chain) {
    std::lock_guard guard(join.mutex);
    if (!wanted_locked() || join.failed || join.joinChain) return false;
    uint32_t offeredW = 0, offeredH = 0;
    {
        std::lock_guard q(quad.mutex);
        if (!quad.device) return false;  // not a D3D12 session (OpenComposite's first, D3D11 one): nothing to join
        offeredW = quad.reportedW;
        offeredH = quad.reportedH;
    }
    const bool colour = (info->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) != 0;
    switch (eye_chain_fit(info->width, info->height, info->arraySize, info->sampleCount, offeredW, offeredH, colour)) {
        case EyeChainFit::NotEye:
            return false;
        case EyeChainFit::Refused:
            logf(
                "eye join: eye chain %ux%u has array=%u samples=%u, which the compositor cannot read; not joined, the "
                "game "
                "runs unchanged",
                info->width, info->height, info->arraySize, info->sampleCount);
            join.failed = true;
            return false;
        case EyeChainFit::Eye:
            break;
    }
    const int eye = join.pair.chain[0] ? 1 : 0;  // creation order until a frame names them
    join.pair.chain[eye] = handle(chain);
    join.eyes[eye] = {chain, info->width, info->height, info->format, {}, 0};
    join.session = session;
    logf("eye join: eye chain %p %ux%u format %lld (offered %ux%u per eye), taken as the %s eye until a frame says",
         static_cast<void*>(chain), info->width, info->height, static_cast<long long>(info->format), offeredW, offeredH,
         eye == 0 ? "left" : "right");
    if (eye == 1) make_join_chain_locked(*info);
    return true;
}

void eye_join_images(XrSwapchain chain, const XrSwapchainImageD3D12KHR* images, uint32_t count) {
    std::lock_guard guard(join.mutex);
    for (EyeChain& e : join.eyes)
        if (e.chain && e.chain == chain) {
            e.images.clear();
            for (uint32_t i = 0; i < count; ++i) e.images.push_back(images[i].texture);
        }
}

void eye_join_acquired(XrSwapchain chain, uint32_t index) {
    std::lock_guard guard(join.mutex);
    for (EyeChain& e : join.eyes)
        if (e.chain && e.chain == chain) e.acquired = index;
}

EyeJoinStep eye_join_release(XrSwapchain chain) {
    std::lock_guard guard(join.mutex);
    if (!join.wanted || !join.joinChain) return EyeJoinStep::NotEye;
    const int eye = join.pair.eye_of(handle(chain));
    if (eye < 0) return EyeJoinStep::NotEye;
    join.passedEye = -1;
    switch (join.releases.on_release(eye)) {
        case EyeRelease::Hold:
            return EyeJoinStep::Held;
        case EyeRelease::ReleaseHeld:
            join.passedEye = eye;  // its previous image goes back now (eye_join_finish), the new one is held
            count_unjoined_locked("the same eye released twice before the other");
            return EyeJoinStep::Passed;
        case EyeRelease::Join:
            break;
    }
    if (join.failed || !copy_eyes_locked()) {
        join.passedEye = 1 - eye;  // the held one goes back with this one, unjoined
        count_unjoined_locked(join.failed ? "the join is off" : "the copy failed");
        return EyeJoinStep::Passed;
    }
    {
        std::lock_guard q(quad.mutex);
        quad.appAcquired = join.joinAcquired;
    }
    join.joinedThisFrame = true;
    if (join.joins++ % kJoinLogEveryFrames == 0)
        logf("eye join: frame joined (%llu joined, %llu unjoined so far)", static_cast<unsigned long long>(join.joins),
             static_cast<unsigned long long>(join.unjoined));
    return EyeJoinStep::Joined;
}

XrResult eye_join_finish(XrSwapchain chain, const XrSwapchainImageReleaseInfo* info) {
    XrSwapchain joinChain = XR_NULL_HANDLE, other = XR_NULL_HANDLE;
    {
        std::lock_guard guard(join.mutex);
        if (join.joinHeld) {
            joinChain = join.joinChain;
            join.joinHeld = false;
        }
        const int eye = join.pair.eye_of(handle(chain));
        if (join.passedEye >= 0 && join.passedEye != eye)
            other = join.eyes[join.passedEye].chain;  // the held eye, given back unjoined with this one
        else if (joinChain && eye >= 0)
            other = join.eyes[1 - eye].chain;  // joined: the held eye goes back too
        join.passedEye = -1;
    }
    if (joinChain) release_image(joinChain, nullptr);
    if (other && other != chain) release_image(other, nullptr);
    return next.ReleaseSwapchainImage(chain, info);
}

const XrFrameEndInfo* eye_join_frame_end(const XrFrameEndInfo* info) {
    thread_local XrFrameEndInfo rewritten;
    thread_local std::vector<const XrCompositionLayerBaseHeader*> layers;
    thread_local std::vector<XrCompositionLayerProjection> projections;
    thread_local std::vector<std::vector<XrCompositionLayerProjectionView>> views;
    XrSwapchain heldChain = XR_NULL_HANDLE;
    XrSwapchain joinChain = XR_NULL_HANDLE;
    uint32_t eyeW = 0;
    bool joined = false;
    {
        std::lock_guard guard(join.mutex);
        if (!join.wanted || !join.joinChain) return info;
        if (join.releases.held >= 0) {  // the other eye never came this frame
            heldChain = join.eyes[join.releases.held].chain;
            join.releases.held = -1;
            count_unjoined_locked("the other eye was not released before xrEndFrame");
        }
        joined = join.joinedThisFrame;
        join.joinedThisFrame = false;
        joinChain = join.joinChain;
        eyeW = join.eyes[0].width;
    }
    if (heldChain) release_image(heldChain, nullptr);
    if (!joined || !info) return info;
    layers.assign(info->layers, info->layers + info->layerCount);
    projections.clear();
    views.clear();
    projections.reserve(info->layerCount);
    views.reserve(info->layerCount);
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        if (!layers[i] || layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layers[i]);
        if (proj->viewCount != 2) continue;
        bool swapped = false;
        int half[2] = {0, 1};  // the half each view's eye was copied into this frame (the pair's order at the copy)
        {
            std::lock_guard guard(join.mutex);
            half[0] = join.pair.eye_of(handle(proj->views[0].subImage.swapchain));
            half[1] = join.pair.eye_of(handle(proj->views[1].subImage.swapchain));
            if (!join.pair.match_views(handle(proj->views[0].subImage.swapchain),
                                       handle(proj->views[1].subImage.swapchain), swapped))
                continue;
            if (swapped) {
                std::swap(join.eyes[0], join.eyes[1]);
                log_line(
                    "eye join: the frame's views name the eye chains the other way round: left and right swapped "
                    "from the next frame");
            }
        }
        auto& copy = views.emplace_back(proj->views, proj->views + 2);
        for (int v = 0; v < 2; ++v) {
            const XrRect2Di& r = copy[v].subImage.imageRect;
            const JoinRect at = joined_rect(half[v], {r.offset.x, r.offset.y, r.extent.width, r.extent.height}, eyeW);
            copy[v].subImage.swapchain = joinChain;
            copy[v].subImage.imageRect = {{at.x, at.y}, {at.width, at.height}};
            copy[v].subImage.imageArrayIndex = 0;
        }
        projections.push_back(*proj);
        projections.back().views = copy.data();
        layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
    }
    rewritten = *info;
    rewritten.layers = layers.data();
    return &rewritten;
}

XrSwapchain eye_join_destroyed(XrSwapchain chain) {
    std::lock_guard guard(join.mutex);
    if (join.pair.eye_of(handle(chain)) < 0) return XR_NULL_HANDLE;
    const XrSwapchain joinChain = join.joinChain;
    log_line("eye join: the game destroyed an eye chain: the join chain goes with it, the next pair is joined afresh");
    for (EyeChain& e : join.eyes) e = {};
    join.pair = {};
    join.releases = {};
    join.joinChain = XR_NULL_HANDLE;
    join.joinImages.clear();
    join.joinHeld = join.joinedThisFrame = false;
    join.passedEye = -1;
    return joinChain;
}

void eye_join_session_ended() {
    std::lock_guard guard(join.mutex);
    if (join.wanted)
        logf("eye join: session ended (%llu frames joined, %llu eyes unjoined)",
             static_cast<unsigned long long>(join.joins), static_cast<unsigned long long>(join.unjoined));
    if (join.fence && join.fenceEvent && join.fence->GetCompletedValue() < join.fenceValue) {
        join.fence->SetEventOnCompletion(join.fenceValue, join.fenceEvent);
        WaitForSingleObject(join.fenceEvent, 1000);
    }
    for (EyeChain& e : join.eyes) e = {};
    join.pair = {};
    join.releases = {};
    join.joinChain = XR_NULL_HANDLE;  // (the runtime's: gone with the session)
    join.joinImages.clear();
    join.joinHeld = join.joinedThisFrame = join.failed = join.asked = join.wanted = false;
    join.passedEye = -1;
    join.joins = join.unjoined = 0;
    for (auto& a : join.allocators) a.Reset();
    join.list.Reset();
    join.fence.Reset();
    join.fenceValue = 0;
    for (auto& v : join.slotValue) v = 0;
    join.slot = 0;
    if (join.fenceEvent) CloseHandle(join.fenceEvent);
    join.fenceEvent = nullptr;
}

}  // namespace simqvfr::layer
