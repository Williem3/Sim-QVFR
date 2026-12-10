// Frame generation on a D3D12 session through D3D11On12 (layer/framegen_d3d12.h).
#include "layer/framegen_d3d12.h"

#include <d3d11on12.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

#include "log.h"
#include "layer/layer.h"
#include "quad/dxgi_formats.h"

namespace simqvfr::layer {

namespace {

using Microsoft::WRL::ComPtr;

// An input wrapper unused for this many slots is let go (the mod has moved to other textures).
constexpr uint64_t kIdleSlots = 300;

struct Wrapped {
    ID3D12Resource* resource = nullptr;  // (a reference held by the wrapper)
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11Resource> resource11;
    ComPtr<ID3D11ShaderResourceView> srv;  // inputs: their view
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    bool output = false;  // one of the layer's own chains' images (the output, or focus_layer's focus or periphery chain)
    XrSwapchain chain = XR_NULL_HANDLE;  // ... which chain
    int outIndex = -1;
    bool acquired = false;
    uint64_t used = 0;  // the slot it was last read in
};

struct Skip {
    const char* why = nullptr;
    uint64_t count = 0;
    bool logged = false;
};

struct Fg12 {
    std::mutex create;
    std::atomic<bool> tried{false}, ready{false};
    std::atomic<ID3D11Device*> device{nullptr};
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11On12Device> on12;
    // Under fg.mutex (framegen.cpp):
    std::vector<Wrapped> wraps;
    XrSwapchain outChain = XR_NULL_HANDLE;  // the chain the output wrappers are of
    std::unique_lock<std::mutex> quadHold;  // quad.mutex from the acquire of the output's next image to its release
    // The chains whose next image is acquired in this slot (focus_layer: the periphery's and the focus layer's, both
    // under the one quadHold), released one by one; quadHold let go with the last.
    std::vector<XrSwapchain> held;
    uint64_t slots = 0;
    bool slotOpen = false;
    bool releasedThisSlot = false;  // the output released (and flushed) in the open slot
    uint64_t flushesSkipped = 0;    // since the stats line: slots whose end needed no second flush (framegen_trim_flush)
    bool loggedImage = false, loggedInput[4] = {}, loggedInputFail = false;
    bool loggedReactive[4] = {}, loggedReactiveFail = false;
    bool loggedGlass[4] = {}, loggedGlassFail = false;
    // Since the stats line.
    uint64_t ranSlots = 0, inPlaceSlots = 0, warped = 0, copied = 0;
    std::vector<Skip> skips;
    const char* acquireFailed = nullptr;  // why framegen_d3d12_acquire gave nothing (framegen_d3d12_skipped(nullptr))
} fg12;

// A typeless or depth format as its shader resource view reads it.
DXGI_FORMAT srv_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    default: return f;
    }
}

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

// The output wrappers let go (the chain changed or goes; `chain` null: every chain's). An acquired one stays to its
// release.
void drop_outputs(XrSwapchain chain = XR_NULL_HANDLE) {
    fg12.wraps.erase(std::remove_if(fg12.wraps.begin(), fg12.wraps.end(),
                                    [chain](const Wrapped& w) {
                                        return w.output && !w.acquired && (!chain || w.chain == chain);
                                    }),
                     fg12.wraps.end());
}

// A chain of the layer's own that frame generation draws into in place (quad.mutex held by the caller): the composed
// output, or focus_layer's focus chain or the periphery's own chain (upChain). Its images, its timed-out image's record,
// and its image frame N showed. False: none of them.
struct OwnChain12 {
    std::vector<ID3D12Resource*>* images = nullptr;
    PendingImage* pending = nullptr;
    uint32_t last = UINT32_MAX;
    const char* what = nullptr;
};
bool own_chain12(XrSwapchain chain, OwnChain12& c) {
    if (chain == XR_NULL_HANDLE)
        return false;
    if (chain == quad.outChain)
        c = {&quad.outImages, &quad.outPending, quad.fgSubmitted, "framegen: D3D12 output image wait"};
    else if (chain == quad.focusChain)
        c = {&quad.focusImages, &quad.focusPending, quad.focusLast, "framegen: D3D12 focus layer image wait"};
    else if (chain == quad.upChain)
        c = {&quad.upImages, &quad.upPending, quad.upLast, "framegen: D3D12 periphery image wait"};
    else
        return false;
    return true;
}

// Image `index` of the layer's chain `chain` wrapped (quad.mutex held by the caller), the output chain's wrappers made
// again for a new output chain.
Wrapped* wrap_output(XrSwapchain chain, uint32_t index) {
    if (chain == quad.outChain && chain != fg12.outChain) {
        drop_outputs(fg12.outChain);
        fg12.outChain = chain;
    }
    OwnChain12 c;
    if (!own_chain12(chain, c) || index >= c.images->size())
        return nullptr;
    Wrapped* w = wrap((*c.images)[index], D3D12_RESOURCE_STATE_RENDER_TARGET, true,
                      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    if (w) {
        w->outIndex = static_cast<int>(index);
        w->chain = chain;
    }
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
    return "framegen: on, a D3D12 session (ACE's replay compose): the warp through D3D11On12 on the game's queue, the "
           "generated eyes into the layer's D3D12 output chain";
}

ID3D11Device* framegen_d3d12_device() { return fg12.device.load(std::memory_order_acquire); }

bool framegen_d3d12_active() { return fg12.ready.load(std::memory_order_acquire); }

bool framegen_d3d12_submitted_image(XrSwapchain chain, ID3D11Texture2D** image, int64_t* format) {
    if (!framegen_d3d12_active() || chain == XR_NULL_HANDLE)
        return false;
    std::lock_guard guard(quad.mutex);
    if (chain == quad.focusChain || chain == quad.upChain) {  // focus_layer: one of this frame's two layers
        OwnChain12 c;
        if (quad.fgLayerFrame != endFrames || !own_chain12(chain, c) || c.last >= c.images->size())
            return false;
        Wrapped* w = wrap_output(chain, c.last);
        if (!w)
            return false;
        *image = w->texture.Get();
        *format = static_cast<int64_t>(kHelmetLayerFormat);  // both made in it (views4.cpp)
        return true;
    }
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

bool framegen_d3d12_layer_view(XrSwapchain chain, uint32_t view, FgLayerView& out) {
    if (!framegen_d3d12_active() || chain == XR_NULL_HANDLE || view > 1)
        return false;
    std::lock_guard guard(quad.mutex);
    if (quad.fgLayerFrame != endFrames)
        return false;
    if (chain == quad.focusChain)
        out.role = FgLayerRole::Focus;
    else if (chain == quad.upChain)
        out.role = FgLayerRole::Periphery;
    else
        return false;
    const Quad::FgEyes& r = quad.fgLayerEyes;
    std::memcpy(out.eyes.outerTan, r.outerTan, sizeof(out.eyes.outerTan));
    std::memcpy(out.eyes.focusTan, r.focusTan, sizeof(out.eyes.focusTan));
    std::memcpy(out.eyes.rotation, r.rotation, sizeof(out.eyes.rotation));
    out.eyes.feather = r.feather;
    out.eyes.focus = r.focus;
    out.eyes.uiMask = nullptr;  // (ACE: no UI mask)
    out.turn[0] = out.turn[1] = out.turn[2] = 0;  // ACE's focus layer: the eye's own pose (focus_layer_turned: no layers
    out.turn[3] = 1;                              // for frame generation, views4.cpp)
    out.alphaMode = quad.fgLayerAlpha;
    return true;
}

ID3D11Texture2D* framegen_d3d12_acquire(XrSwapchain chain) {
    if (!framegen_d3d12_active() || chain == XR_NULL_HANDLE ||
        std::find(fg12.held.begin(), fg12.held.end(), chain) != fg12.held.end())
        return nullptr;
    // A second chain in the same slot (focus_layer) under the quad.mutex the first one's acquire holds.
    std::unique_lock<std::mutex> lock;
    if (!fg12.quadHold.owns_lock())
        lock = std::unique_lock<std::mutex>(quad.mutex);
    OwnChain12 c;
    if (!own_chain12(chain, c))
        return nullptr;
    const bool output = chain == quad.outChain;
    fg12.acquireFailed = nullptr;
    if (c.pending->acquired || c.images->size() < 2) {
        fg12.acquireFailed = c.pending->acquired ? (output ? "the output's image left out by a timed-out wait"
                                                           : "a focus layer chain's image left out by a timed-out wait")
                                                 : (output ? "an output chain of one image"
                                                           : "a focus layer chain of one image");
        return nullptr;
    }
    uint32_t index = 0;
    if (acquire_wait(chain, *c.pending, kImageWaitNs, kImageWaitTries, index, c.what) != XR_SUCCESS) {
        fg12.acquireFailed = output ? "the output's next image not to be had (its wait timed out or failed)"
                                    : "a focus layer chain's next image not to be had (its wait timed out or failed)";
        return nullptr;
    }
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (index >= c.images->size() || index == c.last) {  // (frame N's own: never in a round robin)
        next.ReleaseSwapchainImage(chain, &release);
        fg12.acquireFailed = output ? "the output's next image was frame N's" : "a focus layer chain's next image was frame N's";
        return nullptr;
    }
    Wrapped* w = wrap_output(chain, index);
    if (!w) {
        next.ReleaseSwapchainImage(chain, &release);
        fg12.acquireFailed = output ? "the output's next image couldn't be wrapped"
                                    : "a focus layer chain's next image couldn't be wrapped";
        return nullptr;
    }
    if (lock.owns_lock())
        fg12.quadHold = std::move(lock);
    fg12.held.push_back(chain);
    return w->texture.Get();
}

void framegen_d3d12_release(XrSwapchain chain) {
    const auto it = std::find(fg12.held.begin(), fg12.held.end(), chain);
    if (!fg12.quadHold.owns_lock() || it == fg12.held.end())
        return;
    release_all_and_flush();  // the warp on the game's queue before the runtime may read the image (both chains' work)
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    next.ReleaseSwapchainImage(chain, &release);
    fg12.held.erase(it);
    if (!fg12.held.empty())
        return;
    fg12.quadHold.unlock();
    ++fg12.inPlaceSlots;
    fg12.releasedThisSlot = fg12.slotOpen;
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
    if (!framegen_d3d12_active() || !fv.motion12)
        return false;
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
    if (!framegen_d3d12_active())
        return;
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
    if (!framegen_d3d12_active() || !fg12.slotOpen)
        return;
    bool anyAcquired = false;
    for (const Wrapped& w : fg12.wraps)
        anyAcquired |= w.acquired;
    if (skipEmptyFlush && !anyAcquired && fg12.releasedThisSlot)
        ++fg12.flushesSkipped;  // framegen_trim_flush: the release's flush carried the slot's last commands
    else
        release_all_and_flush();
    fg12.slotOpen = false;
    fg12.releasedThisSlot = false;
    // Inputs unused a while, and the images of a chain of the layer's own that's gone (focus_layer's focus or periphery
    // chain made again larger: views4.cpp retires the old one a few frames on).
    XrSwapchain liveChains[3];
    {
        std::lock_guard guard(quad.mutex);
        liveChains[0] = quad.outChain, liveChains[1] = quad.focusChain, liveChains[2] = quad.upChain;
    }
    fg12.wraps.erase(std::remove_if(fg12.wraps.begin(), fg12.wraps.end(),
                                    [&liveChains](const Wrapped& w) {
                                        if (w.acquired)
                                            return false;
                                        if (w.output)
                                            return w.chain != liveChains[0] && w.chain != liveChains[1] && w.chain != liveChains[2];
                                        return w.used + kIdleSlots < fg12.slots;
                                    }),
                     fg12.wraps.end());
}

void framegen_d3d12_flush() {
    if (framegen_d3d12_active() && !fg12.slotOpen)
        fg12.context->Flush();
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
    logf("framegen: D3D12: %llu slots, %llu drawn into the output chain's next image (%llu eyes warped, %llu copied); %llu "
         "views skipped (frame N shown again)%s%s; D3D11On12 flushes: %llu slots with one (the release's), %llu with a "
         "second at the slot's end",
         static_cast<unsigned long long>(fg12.ranSlots), static_cast<unsigned long long>(fg12.inPlaceSlots),
         static_cast<unsigned long long>(fg12.warped), static_cast<unsigned long long>(fg12.copied),
         static_cast<unsigned long long>(skippedViews), skipped.empty() ? "" : ": ", skipped.c_str(),
         static_cast<unsigned long long>(fg12.flushesSkipped),
         static_cast<unsigned long long>(fg12.ranSlots - std::min(fg12.ranSlots, fg12.flushesSkipped)));
    fg12.ranSlots = fg12.inPlaceSlots = fg12.warped = fg12.copied = 0;
    fg12.flushesSkipped = 0;
}

void framegen_d3d12_own_chains_of(XrSwapchain chain, std::vector<XrSwapchain>& out) {
    std::lock_guard guard(quad.mutex);
    if (chain == XR_NULL_HANDLE || chain != quad.appChain)
        return;
    for (const XrSwapchain c : {quad.outChain, quad.focusChain, quad.upChain})
        if (c != XR_NULL_HANDLE)
            out.push_back(c);
}

void framegen_d3d12_chain_destroyed(XrSwapchain chain) {
    if (chain == XR_NULL_HANDLE)
        return;
    drop_outputs(chain);
    if (chain == fg12.outChain)
        fg12.outChain = XR_NULL_HANDLE;
}

void framegen_d3d12_session_destroyed() {
    fg12.held.clear();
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
    fg12.device = nullptr;
    fg12.ready = false;
    fg12.tried = false;
    if (fg12.context) {
        fg12.context->ClearState();
        fg12.context->Flush();
    }
    fg12.on12.Reset();
    fg12.context.Reset();
    fg12.device11.Reset();
}

}  // namespace simqvfr::layer
