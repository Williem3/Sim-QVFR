// Frame generation on a D3D12 session: the D3D11On12 side (the game's and the layer's D3D12 images wrapped for the
// D3D11 warp, its slots and flushes), the composited check, the stats line and session end.
#include "layer/framegen_d3d12.h"

#include <algorithm>
#include <cstring>
#include <string>

#include "log.h"
#include "layer/layer.h"
#include "layer/framegen_d3d12/state.h"
#include "quad/dxgi_formats.h"

namespace simqvfr::layer {

namespace framegen_d3d12_impl {

namespace {

// An input wrapper unused for this many slots is let go (the mod has moved to other textures).
constexpr uint64_t kIdleSlots = 300;

std::atomic<uint64_t> ownSites[kFg12OwnSites] = {};  // Fg12Own's scopes by site, since the stats line

const char* state_name(D3D12_RESOURCE_STATES s) {
    switch (static_cast<unsigned>(s)) {
    case D3D12_RESOURCE_STATE_RENDER_TARGET: return "RENDER_TARGET";
    case D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE: return "NON_PIXEL_SHADER_RESOURCE";
    case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE: return "PIXEL_SHADER_RESOURCE";
    case 0xc0: return "ALL_SHADER_RESOURCE";  // NON_PIXEL_SHADER_RESOURCE | PIXEL_SHADER_RESOURCE
    case D3D12_RESOURCE_STATE_COPY_SOURCE: return "COPY_SOURCE";
    case D3D12_RESOURCE_STATE_COMMON: return "COMMON";
    default: return "other";
    }
}

void acquire(Wrapped& w) {
    if (w.acquired || !fg12.slotOpen)
        return;
    ID3D11Resource* r = w.resource11.Get();
    fg12.on12->AcquireWrappedResources(&r, 1);
    w.acquired = true;
}

// Every acquired wrapper released, the context's work sent to the game's queue.
void release_all_and_flush() {
    std::vector<ID3D11Resource*> out;
    for (Wrapped& w : fg12.wraps)
        if (w.acquired) {
            out.push_back(w.resource11.Get());
            w.acquired = false;
        }
    if (!out.empty())
        fg12.on12->ReleaseWrappedResources(out.data(), static_cast<UINT>(out.size()));
    fg12.context->Flush();
}

// The wrapper of `r` (made at its first use). Null: refused (11on12 checks the flags and state against the resource).
Wrapped* wrap(ID3D12Resource* r, D3D12_RESOURCE_STATES state, bool output, UINT bind) {
    for (Wrapped& w : fg12.wraps)
        if (w.resource == r && w.state == state && w.output == output) {
            w.used = fg12.slots;
            acquire(w);
            return &w;
        }
    Wrapped w;
    w.resource = r;
    w.state = state;
    w.output = output;
    w.used = fg12.slots;
    D3D11_RESOURCE_FLAGS flags{};
    flags.BindFlags = bind;
    const HRESULT hr = fg12.on12->CreateWrappedResource(r, &flags, state, state, IID_PPV_ARGS(&w.texture));
    if (FAILED(hr) || !w.texture) {
        logf("framegen: D3D12: wrapping resource %p (state %s 0x%x, bind 0x%x) failed (0x%08x)", static_cast<void*>(r),
             state_name(state), static_cast<unsigned>(state), bind, static_cast<unsigned>(hr));
        return nullptr;
    }
    w.texture.As(&w.resource11);
    fg12.wraps.push_back(std::move(w));
    Wrapped& made = fg12.wraps.back();
    acquire(made);
    return &made;
}

// The output wrappers let go (the chain changed or goes). An acquired one stays to its release.
void drop_outputs() {
    fg12.wraps.erase(std::remove_if(fg12.wraps.begin(), fg12.wraps.end(),
                                    [](const Wrapped& w) { return w.output && !w.acquired; }),
                     fg12.wraps.end());
}

// The output chain's image `index` wrapped (quad.mutex held by the caller), the wrappers made again for a new chain.
Wrapped* wrap_output(XrSwapchain chain, uint32_t index) {
    if (chain != fg12.outChain) {
        drop_outputs();
        fg12.outChain = chain;
    }
    if (index >= quad.outImages.size())
        return nullptr;
    Wrapped* w = wrap(quad.outImages[index], D3D12_RESOURCE_STATE_RENDER_TARGET, true,
                      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    if (w)
        w->outIndex = static_cast<int>(index);
    if (w && !fg12.loggedImage) {
        fg12.loggedImage = true;
        const D3D12_RESOURCE_DESC d = quad.outImages[index]->GetDesc();
        logf("framegen: D3D12: first output image wrapped: %llux%u, format %d (its views %d), %u images in the chain, "
             "in and out state %s (as the compositor leaves it)",
             static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format), static_cast<int>(quad.format),
             static_cast<unsigned>(quad.outImages.size()), state_name(D3D12_RESOURCE_STATE_RENDER_TARGET));
    }
    return w;
}

}  // namespace

}  // namespace framegen_d3d12_impl

using namespace framegen_d3d12_impl;

bool framegen_d3d12_composited() {
    if (!experiment.replayCompose)
        return false;
    if (fg12.ready.load(std::memory_order_acquire))
        return true;
    if (fg12.tried.load(std::memory_order_acquire))
        return false;
    std::lock_guard guard(fg12.create);
    if (fg12.tried.load())
        return fg12.ready.load();
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    {
        std::lock_guard q(quad.mutex);
        device = quad.device;
        queue = quad.queue;
    }
    if (!device || !queue)
        return false;  // not a D3D12 session (yet): asked again at the next wait
    fg12.tried = true;
    if (fg12.wantNative.load(std::memory_order_acquire)) {
        if (native_init(fg12.native, device, queue)) {
            fg12.nativeReady = true;
            fg12.ready = true;
            logf("framegen: D3D12 backend: native D3D12 warp on a dedicated DIRECT queue %p (device %p, fence-synced "
                 "with game queue %p; no D3D11On12)",
                 static_cast<void*>(fg12.native.warpQueue.Get()), static_cast<void*>(device),
                 static_cast<void*>(queue));
            return true;
        }
        native_shutdown(fg12.native);
        log_line("framegen: D3D12 backend: native D3D12 init failed: falling back to D3D11On12");
    }
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    const auto create = d3d11 ? reinterpret_cast<PFN_D3D11ON12_CREATE_DEVICE>(GetProcAddress(d3d11, "D3D11On12CreateDevice"))
                              : nullptr;
    if (!create) {
        log_line("framegen: D3D12 backend: no D3D11On12CreateDevice in d3d11.dll: frame generation stays off on this D3D12 "
                 "session");
        return false;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    IUnknown* queues[] = {queue};
    D3D_FEATURE_LEVEL got{};
    const OwnScope own;
    const HRESULT hr = create(device, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, queues, 1, 0, &fg12.device11,
                              &fg12.context, &got);
    if (FAILED(hr) || !fg12.device11 || FAILED(fg12.device11.As(&fg12.on12))) {
        logf("framegen: D3D12 backend: D3D11On12CreateDevice on the game's device %p failed (0x%08x): frame generation "
             "stays off on this D3D12 session",
             static_cast<void*>(device), static_cast<unsigned>(hr));
        fg12.device11.Reset();
        fg12.context.Reset();
        return false;
    }
    fg12.device = fg12.device11.Get();
    fg12.ready = true;
    logf("framegen: D3D12 backend: a D3D11On12 device (feature level 0x%x) on the game's device %p and its queue %p: the "
         "warp runs on the game's queue, after the frame it reads",
         static_cast<unsigned>(got), static_cast<void*>(device), static_cast<void*>(queue));
    return true;
}

const char* framegen_d3d12_log_line() {
    return fg12.nativeReady.load(std::memory_order_acquire)
               ? "framegen: on, a D3D12 session (ACE's replay compose): native D3D12 warp on a dedicated DIRECT queue "
                 "(fence-synced with the game's queue), the generated eyes into the layer's D3D12 output chain"
               : "framegen: on, a D3D12 session (ACE's replay compose): the warp through D3D11On12 on the game's queue, "
                 "the generated eyes into the layer's D3D12 output chain";
}

ID3D11Device* framegen_d3d12_device() { return fg12.device.load(std::memory_order_acquire); }

bool framegen_d3d12_active() { return fg12.ready.load(std::memory_order_acquire); }

bool framegen_d3d12_submitted_image(XrSwapchain chain, ID3D11Texture2D** image, int64_t* format) {
    if (!framegen_d3d12_active() || framegen_d3d12_native_active() || !fg12.on12 || chain == XR_NULL_HANDLE)
        return false;
    const OwnScope own;
    std::lock_guard guard(quad.mutex);
    if (chain != quad.outChain || quad.fgSubmitted >= quad.outImages.size() || quad.fgSubmittedFrame != endFrames)
        return false;
    Wrapped* w = wrap_output(chain, quad.fgSubmitted);
    if (!w)
        return false;
    *image = w->texture.Get();
    const DXGI_FORMAT f = quad.outImages[quad.fgSubmitted]->GetDesc().Format;
    // A typeless image's views take the chain's format (the compositor's view format).
    *format = static_cast<int64_t>(is_typeless_colour(f) ? quad.format : f);
    return true;
}

bool framegen_d3d12_composed_eyes(XrSwapchain chain, ComposedEyes& eyes) {
    if (!framegen_d3d12_active() || chain == XR_NULL_HANDLE)
        return false;
    std::lock_guard guard(quad.mutex);
    if (chain != quad.outChain || quad.fgSubmittedFrame != endFrames || quad.fgSubmitted >= quad.fgEyes.size())
        return false;
    const Quad::FgEyes& r = quad.fgEyes[quad.fgSubmitted];
    std::memcpy(eyes.outerTan, r.outerTan, sizeof(eyes.outerTan));
    std::memcpy(eyes.focusTan, r.focusTan, sizeof(eyes.focusTan));
    std::memcpy(eyes.rotation, r.rotation, sizeof(eyes.rotation));
    eyes.feather = r.feather;
    eyes.focus = r.focus;
    eyes.uiMask = nullptr;  // (ACE: no UI mask)
    return true;
}

ID3D11Texture2D* framegen_d3d12_acquire(XrSwapchain chain) {
    if (!framegen_d3d12_active() || framegen_d3d12_native_active() || !fg12.on12 || chain == XR_NULL_HANDLE ||
        fg12.quadHold.owns_lock())
        return nullptr;
    const OwnScope own;
    std::unique_lock lock(quad.mutex);
    if (chain != quad.outChain)
        return nullptr;
    fg12.acquireFailed = nullptr;
    if (quad.outPending.acquired || quad.outImages.size() < 2) {
        fg12.acquireFailed = quad.outPending.acquired ? "the output's image left out by a timed-out wait"
                                                      : "an output chain of one image";
        return nullptr;
    }
    uint32_t index = 0;
    if (acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, index,
                     "framegen: D3D12 output image wait") != XR_SUCCESS) {
        fg12.acquireFailed = "the output's next image not to be had (its wait timed out or failed)";
        return nullptr;
    }
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (index >= quad.outImages.size() || index == quad.fgSubmitted) {  // (frame N's own: never in a round robin)
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "the output's next image was frame N's";
        return nullptr;
    }
    Wrapped* w = wrap_output(chain, index);
    if (!w) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "the output's next image couldn't be wrapped";
        return nullptr;
    }
    fg12.quadHold = std::move(lock);
    return w->texture.Get();
}

void framegen_d3d12_release(XrSwapchain chain) {
    if (!fg12.quadHold.owns_lock() || chain != quad.outChain)
        return;
    const OwnScope own;
    release_all_and_flush();  // the warp on the game's queue before the runtime may read the image
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    next.ReleaseSwapchainImage(quad.outChain, &release);
    fg12.quadHold.unlock();
    ++fg12.inPlaceSlots;
    fg12.releasedThisSlot = fg12.slotOpen;
}

Fg12Own::Fg12Own(Fg12OwnSite site) {
    if (!framegen_d3d12_active())
        return;
    mv12::own_begin();
    on_ = true;
    ownSites[site].fetch_add(1, std::memory_order_relaxed);
}

Fg12Own::~Fg12Own() {
    if (on_)
        mv12::own_end();
}

int framegen_d3d12_out_index(ID3D11Texture2D* image) {
    for (const Wrapped& w : fg12.wraps)
        if (w.output && w.texture.Get() == image)
            return w.outIndex;
    return -1;
}

bool framegen_d3d12_inputs(int view, games::FramegenView& fv, ComPtr<ID3D11ShaderResourceView>& motion,
                           ComPtr<ID3D11ShaderResourceView>& depth, ComPtr<ID3D11ShaderResourceView>* reactive,
                           ComPtr<ID3D11ShaderResourceView>* glassOpaque, ComPtr<ID3D11ShaderResourceView>* glassComposed) {
    if (!framegen_d3d12_active() || framegen_d3d12_native_active() || !fg12.on12 || !fg12.device11 || !fv.motion12)
        return false;
    const OwnScope own;
    const auto view_of = [](ID3D12Resource* r, int state, ComPtr<ID3D11ShaderResourceView>& out) {
        Wrapped* w = wrap(r, static_cast<D3D12_RESOURCE_STATES>(state), false, D3D11_BIND_SHADER_RESOURCE);
        if (!w)
            return false;
        if (!w->srv) {
            D3D11_TEXTURE2D_DESC d{};
            w->texture->GetDesc(&d);
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = srv_format(d.Format);
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D.MipLevels = 1;
            if (FAILED(fg12.device11->CreateShaderResourceView(w->texture.Get(), &sv, &w->srv)))
                return false;
        }
        out = w->srv;
        return true;
    };
    const bool ok = view_of(fv.motion12, fv.motionState, motion) && (!fv.depth12 || view_of(fv.depth12, fv.depthState, depth));
    if (!ok) {
        if (!fg12.loggedInputFail) {
            fg12.loggedInputFail = true;
            logf("framegen: D3D12: view %d's vectors couldn't be wrapped: its slots copy frame N", view);
        }
        return false;
    }
    fv.motion = motion.Get();
    fv.depth = depth.Get();
    // The reactive mask, if the game gave one: wrapped the same way; one that can't be is left out (logged once), the
    // vectors used without it.
    fv.reactive = nullptr;
    if (fv.reactive12 && reactive) {
        if (view_of(fv.reactive12, fv.reactiveState, *reactive)) {
            fv.reactive = reactive->Get();
            if (view >= 0 && view < 4 && !fg12.loggedReactive[view]) {
                fg12.loggedReactive[view] = true;
                const D3D12_RESOURCE_DESC r = fv.reactive12->GetDesc();
                D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
                fv.reactive->GetDesc(&sv);
                logf("framegen: D3D12: view %d's reactive mask wrapped: %llux%u format %d (read as %d), %s", view,
                     static_cast<unsigned long long>(r.Width), r.Height, static_cast<int>(r.Format),
                     static_cast<int>(sv.Format), state_name(static_cast<D3D12_RESOURCE_STATES>(fv.reactiveState)));
            }
        } else if (!fg12.loggedReactiveFail) {
            fg12.loggedReactiveFail = true;
            logf("framegen: D3D12: view %d's reactive mask couldn't be wrapped: warped without it", view);
        }
    }
    // The glass inputs (the scene before and after its translucent layers), if given: wrapped the same way; a pair that
    // can't be is left out (logged once), the view warped without its glass mask.
    fv.glassOpaque = fv.glassComposed = nullptr;
    if (fv.glassOpaque12 && fv.glassComposed12 && glassOpaque && glassComposed) {
        if (view_of(fv.glassOpaque12, fv.glassState, *glassOpaque) && view_of(fv.glassComposed12, fv.glassState, *glassComposed)) {
            fv.glassOpaque = glassOpaque->Get();
            fv.glassComposed = glassComposed->Get();
            if (view >= 0 && view < 4 && !fg12.loggedGlass[view]) {
                fg12.loggedGlass[view] = true;
                const D3D12_RESOURCE_DESC o = fv.glassOpaque12->GetDesc(), c = fv.glassComposed12->GetDesc();
                D3D11_SHADER_RESOURCE_VIEW_DESC so{}, sc{};
                fv.glassOpaque->GetDesc(&so);
                fv.glassComposed->GetDesc(&sc);
                logf("framegen: D3D12: view %d's glass inputs wrapped: before its translucent layers %llux%u format %d (read "
                     "as %d), after them %llux%u format %d (read as %d), %s",
                     view, static_cast<unsigned long long>(o.Width), o.Height, static_cast<int>(o.Format),
                     static_cast<int>(so.Format), static_cast<unsigned long long>(c.Width), c.Height,
                     static_cast<int>(c.Format), static_cast<int>(sc.Format),
                     state_name(static_cast<D3D12_RESOURCE_STATES>(fv.glassState)));
            }
        } else if (!fg12.loggedGlassFail) {
            fg12.loggedGlassFail = true;
            logf("framegen: D3D12: view %d's glass inputs couldn't be wrapped: warped without its glass mask", view);
        }
    }
    if (view >= 0 && view < 4 && !fg12.loggedInput[view]) {
        fg12.loggedInput[view] = true;
        const D3D12_RESOURCE_DESC m = fv.motion12->GetDesc();
        const D3D12_RESOURCE_DESC d = fv.depth12 ? fv.depth12->GetDesc() : D3D12_RESOURCE_DESC{};
        logf("framegen: D3D12: view %d's inputs wrapped: vectors %llux%u format %d (%s), depth %s %llux%u format %d (%s); "
             "over a %ux%u render, jitter %.3f,%.3f texels, depth terms %.6g + %.6g / distance, head %s",
             view, static_cast<unsigned long long>(m.Width), m.Height, static_cast<int>(m.Format),
             state_name(static_cast<D3D12_RESOURCE_STATES>(fv.motionState)), fv.depth12 ? "" : "(none)",
             static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
             state_name(static_cast<D3D12_RESOURCE_STATES>(fv.depthState)), fv.viewWidth, fv.viewHeight, fv.jitter[0],
             fv.jitter[1], fv.depthTerms[0], fv.depthTerms[1],
             fv.headRemoved ? "removed by the game's mod" : "in the vectors (the warp takes it out)");
    }
    return true;
}

void framegen_d3d12_slot_begin(const std::vector<ID3D11Resource*>& used) {
    if (!framegen_d3d12_active() || framegen_d3d12_native_active() || !fg12.on12)
        return;
    if (!fg12.slotOwnThread) {  // (the slot's D3D11 work, up to slot_end on this thread, is ours)
        mv12::own_begin();
        fg12.slotOwnThread = GetCurrentThreadId();
    }
    ++fg12.slots;
    ++fg12.ranSlots;
    fg12.slotOpen = true;
    for (Wrapped& w : fg12.wraps)
        if (std::find(used.begin(), used.end(), w.resource11.Get()) != used.end()) {
            w.used = fg12.slots;
            acquire(w);
        }
}

void framegen_d3d12_slot_end(bool skipEmptyFlush) {
    if (!framegen_d3d12_active() || framegen_d3d12_native_active() || !fg12.on12 || !fg12.slotOpen)
        return;
    const OwnScope own;
    bool anyAcquired = false;
    for (const Wrapped& w : fg12.wraps)
        anyAcquired |= w.acquired;
    if (skipEmptyFlush && !anyAcquired && fg12.releasedThisSlot)
        ++fg12.flushesSkipped;  // framegen_trim_flush: the release's flush carried the slot's last commands
    else
        release_all_and_flush();
    fg12.slotOpen = false;
    fg12.releasedThisSlot = false;
    fg12.wraps.erase(std::remove_if(fg12.wraps.begin(), fg12.wraps.end(),
                                    [](const Wrapped& w) {
                                        return !w.output && !w.acquired && w.used + kIdleSlots < fg12.slots;
                                    }),
                     fg12.wraps.end());
    if (fg12.slotOwnThread == GetCurrentThreadId()) {
        mv12::own_end();
        fg12.slotOwnThread = 0;
    }
}

void framegen_d3d12_flush() {
    if (framegen_d3d12_active() && !framegen_d3d12_native_active() && fg12.context && !fg12.slotOpen) {
        const OwnScope own;
        fg12.context->Flush();
    }
}

void framegen_d3d12_skipped(const char* why, uint64_t views) {
    if (!why)
        why = fg12.acquireFailed ? fg12.acquireFailed : "the output's next image not acquired";
    for (Skip& s : fg12.skips)
        if (s.why == why) {
            s.count += views;
            return;
        }
    fg12.skips.push_back({why, views, true});
    logf("framegen: D3D12: %llu views of a slot skipped, first time for this reason (%s): the runtime shows frame N's "
         "image again there",
         static_cast<unsigned long long>(views), why);
}

void framegen_d3d12_in_place(bool warped) { ++(warped ? fg12.warped : fg12.copied); }

void framegen_d3d12_log_stats() {
    if (!fg12.ranSlots)
        return;
    std::string skipped;
    uint64_t skippedViews = 0;
    for (Skip& s : fg12.skips) {
        if (!s.count)
            continue;
        skippedViews += s.count;
        skipped += (skipped.empty() ? "" : "; ") + std::to_string(s.count) + " " + s.why;
        s.count = 0;
    }
    if (fg12.nativeReady.load(std::memory_order_acquire)) {
        const double avgGpu = fg12.native.gpuSamples ? fg12.native.gpuSumMs / static_cast<double>(fg12.native.gpuSamples) : 0.0;
        logf("framegen: D3D12 native: %llu slots, %llu drawn into the output chain's next image (%llu eyes warped); %llu "
             "views skipped (frame N shown again)%s%s; dedicated DIRECT queue GPU %.3f ms/slot (%llu samples)",
             static_cast<unsigned long long>(fg12.ranSlots), static_cast<unsigned long long>(fg12.inPlaceSlots),
             static_cast<unsigned long long>(fg12.warped), static_cast<unsigned long long>(skippedViews),
             skipped.empty() ? "" : ": ", skipped.c_str(), avgGpu,
             static_cast<unsigned long long>(fg12.native.gpuSamples));
        fg12.native.gpuSumMs = 0;
        fg12.native.gpuSamples = 0;
    } else {
        logf("framegen: D3D12: %llu slots, %llu drawn into the output chain's next image (%llu eyes warped, %llu copied); %llu "
             "views skipped (frame N shown again)%s%s; D3D11On12 flushes: %llu slots with one (the release's), %llu with a "
             "second at the slot's end",
             static_cast<unsigned long long>(fg12.ranSlots), static_cast<unsigned long long>(fg12.inPlaceSlots),
             static_cast<unsigned long long>(fg12.warped), static_cast<unsigned long long>(fg12.copied),
             static_cast<unsigned long long>(skippedViews), skipped.empty() ? "" : ": ", skipped.c_str(),
             static_cast<unsigned long long>(fg12.flushesSkipped),
             static_cast<unsigned long long>(fg12.ranSlots - std::min(fg12.ranSlots, fg12.flushesSkipped)));
        logf("framegen: D3D12: outside slots, inside the multi-view service's own scope: %llu frame GPU marks, %llu cost "
             "timer starts, %llu dumps",
             static_cast<unsigned long long>(ownSites[kFg12OwnGpuMark].exchange(0)),
             static_cast<unsigned long long>(ownSites[kFg12OwnCost].exchange(0)),
             static_cast<unsigned long long>(ownSites[kFg12OwnDump].exchange(0)));
    }
    fg12.ranSlots = fg12.inPlaceSlots = fg12.warped = fg12.copied = 0;
    fg12.flushesSkipped = 0;
}

XrSwapchain framegen_d3d12_output_of(XrSwapchain chain) {
    std::lock_guard guard(quad.mutex);
    return chain != XR_NULL_HANDLE && chain == quad.appChain ? quad.outChain : XR_NULL_HANDLE;
}

void framegen_d3d12_chain_destroyed(XrSwapchain chain) {
    if (framegen_d3d12_native_active() && chain != XR_NULL_HANDLE) {
        NativeD3D12& n = fg12.native;
        if (n.fence && n.fenceValue > 0)
            wait_native_fence(n, n.fenceValue, 500);
        if (const size_t kept = native_release_slot_refs(n))
            logf(
                "framegen: D3D12 native: chain %p destroyed with the warp queue's work not done after 500 ms (fence "
                "%llu of %llu): %zu input references kept until it is, not freed",
                static_cast<void*>(chain), static_cast<unsigned long long>(n.fence->GetCompletedValue()),
                static_cast<unsigned long long>(n.fenceValue), kept);
        n.hist.valid = false;
        native_retire_collect(n);
    }
    if (chain != XR_NULL_HANDLE && chain == fg12.outChain) {
        drop_outputs();
        fg12.outChain = XR_NULL_HANDLE;
    }
}

void framegen_d3d12_session_destroyed() {
    const OwnScope own;
    if (fg12.slotOwnThread == GetCurrentThreadId()) {  // (a slot left open: its scope closed on its own thread)
        mv12::own_end();
        fg12.slotOwnThread = 0;
    }
    if (fg12.quadHold.owns_lock())
        fg12.quadHold.unlock();
    if (fg12.context && fg12.slotOpen)
        release_all_and_flush();
    fg12.slotOpen = false;
    fg12.wraps.clear();
    fg12.outChain = XR_NULL_HANDLE;
    fg12.skips.clear();
    fg12.ranSlots = fg12.inPlaceSlots = fg12.warped = fg12.copied = 0;
    fg12.loggedImage = fg12.loggedInputFail = false;
    std::memset(fg12.loggedInput, 0, sizeof(fg12.loggedInput));
    std::lock_guard guard(fg12.create);
    fg12.nativeReady.store(false, std::memory_order_release);
    fg12.ready.store(false, std::memory_order_release);
    fg12.device.store(nullptr, std::memory_order_release);
    fg12.tried.store(false, std::memory_order_release);
    native_shutdown(fg12.native);
    if (fg12.context) {
        fg12.context->ClearState();
        fg12.context->Flush();
    }
    fg12.on12.Reset();
    fg12.context.Reset();
    fg12.device11.Reset();
}

}  // namespace simqvfr::layer
