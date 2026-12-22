// The clean mirror's wrappers (layer/mirror.h): the five OpenXR calls it wraps below the layer, and the entry points
// the layer calls at dispatch and session create and destroy.
#include "layer/mirror.h"

#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#include "log.h"
#include "quad/mirror_focus.h"
#include "layer/layer.h"
#include "layer/mirror/shared.h"

namespace simqvfr::layer {

namespace mirror_impl {

namespace {

bool focusPresent = false;  // the last xrEndFrame had a focus layer (mirror_focus_presence)
std::atomic<bool> focusEver{false};  // a focus layer was seen this session (until then releases skip its half)

// Outside this namespace `game` also names layer::game (state.h, the game adapter): code there uses this instead.
GameSide& game_side() { return game; }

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

}  // namespace

}  // namespace mirror_impl

// The entry points (layer/mirror.h) were outside the single file's anonymous namespace and used its parts as before.
using namespace mirror_impl;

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
