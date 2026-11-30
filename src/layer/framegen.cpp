// Frame generation 2x, phase 1 (layer/framegen.h): the layer's side. What the game's xrEndFrame submitted is kept
// (framegen_keep, views4_submit), and at the game's next xrWaitFrame the slot between is filled with it
// (framegen_wait, layerWaitFrame): each projection view's image copied into a swapchain of the layer's own, the
// other layers (helmet, overlay, menu quads) submitted again as they were.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include "engine/context_hooks.h"
#include "games/adapter.h"
#include "log.h"
#include "xr.h"
#include "layer/framegen.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace {

int64_t fg_qpc_ns() {
    static const double nsPerTick = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1e9 / static_cast<double>(f.QuadPart);
    }();
    return static_cast<int64_t>(static_cast<double>(qpc_now()) * nsPerTick);
}

// The frame the game's xrEndFrame submitted, deep-copied: its layers, each projection's views, and for each
// projection view the image it showed (copied into the layer's own chain at the slot between).
struct KeptFrame {
    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    std::vector<std::unique_ptr<std::byte[]>> storage;  // each layer's struct
    std::vector<std::vector<XrCompositionLayerProjectionView>> views;
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    struct Source {
        size_t layer = 0;  // index in `layers`
        uint32_t view = 0;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> image;
        int64_t format = 0;
        XrSwapchainSubImage original{};
    };
    std::vector<Source> sources;
    std::vector<XrSwapchain> chains;  // every swapchain the frame shows (dropped if one of them goes)
};

// A swapchain of the layer's own per format, the kept views side by side in it.
struct OwnChain {
    int64_t format = 0;
    XrSwapchain chain = XR_NULL_HANDLE;
    std::vector<ID3D11Texture2D*> images;
    uint32_t width = 0, height = 0;
    PendingImage pending;
};

struct Retired {
    XrSwapchain chain = XR_NULL_HANDLE;
    int frames = 0;  // generated frames left before it goes
};

// D3D11 timestamps around a slot's copies, read a few slots later without waiting.
struct GpuTiming {
    static constexpr int kRing = 4;
    Microsoft::WRL::ComPtr<ID3D11Query> disjoint[kRing], begin[kRing], end[kRing];
    bool issued[kRing] = {};
    int next = 0;
    bool failed = false;
    double sumMs = 0;
    uint64_t count = 0;
};

struct Framegen {
    std::mutex mutex;  // the game's thread only, in practice; held against xrDestroySwapchain from elsewhere
    FramegenPacer pacer{fg_qpc_ns};
    KeptFrame candidate;  // made in views4_submit, kept once the runtime took it
    bool candidateReady = false;
    KeptFrame kept;
    std::vector<OwnChain> own;
    std::vector<Retired> retired;
    GpuTiming gpu;
    std::atomic<DWORD> endThread{0};
    FramegenBlock shown = FramegenBlock::Off;
    uint64_t slotsSinceLog = 0;
    uint64_t copied = 0, copyFallbacks = 0;  // projection views copied, and shown from their own chains instead
    int64_t copyNs = 0;                      // the CPU's part of the copies (acquire, copy, release)
    uint64_t copySlots = 0;
    bool loggedFirst = false;
} fg;

bool lmu_game() { return game && game->info() && std::strcmp(game->info()->id, "lmu") == 0; }

size_t layer_size(XrStructureType type) {
    switch (type) {
    case XR_TYPE_COMPOSITION_LAYER_PROJECTION: return sizeof(XrCompositionLayerProjection);
    case XR_TYPE_COMPOSITION_LAYER_QUAD: return sizeof(XrCompositionLayerQuad);
    case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR: return sizeof(XrCompositionLayerCylinderKHR);
    case XR_TYPE_COMPOSITION_LAYER_CUBE_KHR: return sizeof(XrCompositionLayerCubeKHR);
    case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR: return sizeof(XrCompositionLayerEquirect2KHR);
    default: return 0;
    }
}

// The swapchains a non-projection layer shows (for dropping the kept frame when one of them goes).
void layer_chains(const XrCompositionLayerBaseHeader* layer, std::vector<XrSwapchain>& out) {
    switch (layer->type) {
    case XR_TYPE_COMPOSITION_LAYER_QUAD:
        out.push_back(reinterpret_cast<const XrCompositionLayerQuad*>(layer)->subImage.swapchain);
        break;
    case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR:
        out.push_back(reinterpret_cast<const XrCompositionLayerCylinderKHR*>(layer)->subImage.swapchain);
        break;
    case XR_TYPE_COMPOSITION_LAYER_CUBE_KHR:
        out.push_back(reinterpret_cast<const XrCompositionLayerCubeKHR*>(layer)->swapchain);
        break;
    case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR:
        out.push_back(reinterpret_cast<const XrCompositionLayerEquirect2KHR*>(layer)->subImage.swapchain);
        break;
    default: break;
    }
}

// `info` deep-copied into `k`; false: a layer of a type it can't copy (the frame isn't shown again).
bool deep_copy(const XrFrameEndInfo* info, KeptFrame& k) {
    k = KeptFrame{};
    k.info = *info;
    k.info.next = nullptr;
    k.views.reserve(info->layerCount);
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* layer = info->layers[i];
        const size_t size = layer ? layer_size(layer->type) : 0;
        if (!size)
            return false;
        auto bytes = std::make_unique<std::byte[]>(size);
        std::memcpy(bytes.get(), layer, size);
        auto* copy = reinterpret_cast<XrCompositionLayerBaseHeader*>(bytes.get());
        copy->next = nullptr;  // chained structures (depth, settings) describe the real frame; not carried
        if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(copy);
            auto& views = k.views.emplace_back(proj->views, proj->views + proj->viewCount);
            for (uint32_t v = 0; v < proj->viewCount; ++v) {
                views[v].next = nullptr;
                k.chains.push_back(views[v].subImage.swapchain);
                KeptFrame::Source s;
                s.layer = i;
                s.view = v;
                s.original = views[v].subImage;
                ID3D11Texture2D* image = nullptr;
                if (v4d3d11_submitted_image(views[v].subImage.swapchain, &image, &s.format) && image) {
                    s.image = image;
                    k.sources.push_back(std::move(s));
                }
            }
            proj->views = views.data();
        } else {
            layer_chains(copy, k.chains);
        }
        k.layers.push_back(copy);
        k.storage.push_back(std::move(bytes));
    }
    k.info.layers = k.layers.data();
    k.info.layerCount = static_cast<uint32_t>(k.layers.size());
    return true;
}

ID3D11Device* session_device() {
    std::lock_guard guard(quad.mutex);
    return sessionGraphics.d3d11;
}

// The layer's own chain for `format`, at least `w` x `h` (made, or made again larger: the old one retired).
OwnChain* own_chain(XrSession session, int64_t format, uint32_t w, uint32_t h) {
    OwnChain* c = nullptr;
    for (OwnChain& o : fg.own)
        if (o.format == format)
            c = &o;
    if (c && c->chain && c->width >= w && c->height >= h)
        return c;
    if (c && c->pending.acquired)
        return nullptr;  // a timed-out image of the old chain still out
    const uint32_t width = std::max(w, c ? c->width : 0u), height = std::max(h, c ? c->height : 0u);
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                      XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    info.format = format;
    info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
    info.width = width;
    info.height = height;
    XrSwapchain chain = XR_NULL_HANDLE;
    XrResult r = next.CreateSwapchain(session, &info, &chain);
    uint32_t count = 0;
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(chain, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_SUCCEEDED(r) && count)
        r = next.EnumerateSwapchainImages(chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(r) || !count) {
        logf("framegen: its swapchain %ux%u (format %lld) failed (%d); the slots between show the real frame's own images",
             width, height, static_cast<long long>(format), r);
        if (chain)
            next.DestroySwapchain(chain);
        return nullptr;
    }
    if (!c)
        c = &fg.own.emplace_back();
    if (c->chain)
        fg.retired.push_back({c->chain, 8});  // the runtime may still read its last image for a few frames
    c->format = format;
    c->chain = chain;
    c->width = width;
    c->height = height;
    c->pending = {};
    c->images.clear();
    for (const auto& image : images)
        c->images.push_back(image.texture);
    logf("framegen: swapchain %p %ux%u (%u images, format %lld) for the slots between", static_cast<void*>(chain), width,
         height, count, static_cast<long long>(format));
    return c;
}

void gpu_timing_read(ID3D11DeviceContext* context) {
    GpuTiming& g = fg.gpu;
    for (int i = 0; i < GpuTiming::kRing; ++i) {
        if (!g.issued[i])
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
        UINT64 t0 = 0, t1 = 0;
        if (context->GetData(g.disjoint[i].Get(), &d, sizeof(d), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context->GetData(g.begin[i].Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context->GetData(g.end[i].Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            continue;
        g.issued[i] = false;
        if (!d.Disjoint && d.Frequency && t1 >= t0) {
            g.sumMs += static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(d.Frequency);
            ++g.count;
        }
    }
}

// The queries of the ring's next slot (made at first use), or -1: none free or none to be had.
int gpu_timing_start(ID3D11Device* device, ID3D11DeviceContext* context) {
    GpuTiming& g = fg.gpu;
    if (g.failed)
        return -1;
    gpu_timing_read(context);
    const int i = g.next;
    if (g.issued[i])
        return -1;  // still in flight
    if (!g.disjoint[i]) {
        D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC t{D3D11_QUERY_TIMESTAMP, 0};
        if (FAILED(device->CreateQuery(&q, &g.disjoint[i])) || FAILED(device->CreateQuery(&t, &g.begin[i])) ||
            FAILED(device->CreateQuery(&t, &g.end[i]))) {
            g.failed = true;
            return -1;
        }
    }
    g.next = (i + 1) % GpuTiming::kRing;
    context->Begin(g.disjoint[i].Get());
    context->End(g.begin[i].Get());
    return i;
}

void gpu_timing_end(ID3D11DeviceContext* context, int i) {
    if (i < 0)
        return;
    context->End(fg.gpu.end[i].Get());
    context->End(fg.gpu.disjoint[i].Get());
    fg.gpu.issued[i] = true;
}

// The kept frame's projection views copied into the layer's own chains, pointed at them (a view that can't be:
// left on its own chain's last image). Under fg.mutex, on the game's thread.
void copy_kept(XrSession session) {
    KeptFrame& k = fg.kept;
    if (k.sources.empty())
        return;
    ID3D11Device* device = session_device();
    if (!device) {
        fg.copyFallbacks += k.sources.size();
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const context_hooks::Bypass ours;  // the game adapter's context hooks don't take the layer's copies for the game's
    const int64_t t0 = fg_qpc_ns();
    const int timing = gpu_timing_start(device, context.Get());
    // Per format: the views side by side.
    std::vector<int64_t> formats;
    for (const KeptFrame::Source& s : k.sources)
        if (std::find(formats.begin(), formats.end(), s.format) == formats.end())
            formats.push_back(s.format);
    for (const int64_t format : formats) {
        uint32_t w = 0, h = 0;
        std::vector<KeptFrame::Source*> group;
        for (KeptFrame::Source& s : k.sources) {
            if (s.format != format)
                continue;
            D3D11_TEXTURE2D_DESC desc;
            s.image->GetDesc(&desc);
            const XrRect2Di& r = s.original.imageRect;
            const bool fits = desc.SampleDesc.Count == 1 && r.offset.x >= 0 && r.offset.y >= 0 && r.extent.width > 0 &&
                              r.extent.height > 0 && static_cast<UINT>(r.offset.x + r.extent.width) <= desc.Width &&
                              static_cast<UINT>(r.offset.y + r.extent.height) <= desc.Height &&
                              s.original.imageArrayIndex < desc.ArraySize;
            if (!fits) {
                ++fg.copyFallbacks;
                continue;
            }
            group.push_back(&s);
            w += static_cast<uint32_t>(r.extent.width);
            h = std::max(h, static_cast<uint32_t>(r.extent.height));
        }
        if (group.empty())
            continue;
        OwnChain* c = own_chain(session, format, w, h);
        uint32_t index = 0;
        if (!c || acquire_wait(c->chain, c->pending, kImageWaitNs, kImageWaitTries, index, "framegen: image wait") !=
                      XR_SUCCESS) {
            fg.copyFallbacks += group.size();
            continue;
        }
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (index >= c->images.size()) {
            next.ReleaseSwapchainImage(c->chain, &release);
            fg.copyFallbacks += group.size();
            continue;
        }
        int32_t x = 0;
        for (KeptFrame::Source* s : group) {
            D3D11_TEXTURE2D_DESC desc;
            s->image->GetDesc(&desc);
            const XrRect2Di& r = s->original.imageRect;
            const D3D11_BOX box{static_cast<UINT>(r.offset.x), static_cast<UINT>(r.offset.y), 0,
                                static_cast<UINT>(r.offset.x + r.extent.width),
                                static_cast<UINT>(r.offset.y + r.extent.height), 1};
            context->CopySubresourceRegion(c->images[index], 0, static_cast<UINT>(x), 0, 0, s->image.Get(),
                                           D3D11CalcSubresource(0, s->original.imageArrayIndex, desc.MipLevels), &box);
            auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(const_cast<XrCompositionLayerBaseHeader*>(k.layers[s->layer]));
            XrSwapchainSubImage& sub = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s->view].subImage;
            sub.swapchain = c->chain;
            sub.imageRect = {{x, 0}, r.extent};
            sub.imageArrayIndex = 0;
            x += r.extent.width;
            ++fg.copied;
        }
        next.ReleaseSwapchainImage(c->chain, &release);
    }
    gpu_timing_end(context.Get(), timing);
    fg.copyNs += fg_qpc_ns() - t0;
    ++fg.copySlots;
}

// The slot between: the kept frame copied and submitted at `displayTime`. Under fg.mutex.
XrResult end_generated(XrSession session, XrTime displayTime) {
    copy_kept(session);
    XrFrameEndInfo info = fg.kept.info;
    info.displayTime = displayTime;
    const XrResult r = next.EndFrame(session, &info);
    // Retired chains go once the runtime is surely done with them.
    for (auto it = fg.retired.begin(); it != fg.retired.end();) {
        if (--it->frames <= 0) {
            next.DestroySwapchain(it->chain);
            it = fg.retired.erase(it);
        } else {
            ++it;
        }
    }
    if (XR_FAILED(r))
        logf("framegen: the runtime refused the generated frame (%d)", r);
    else if (!fg.loggedFirst) {
        fg.loggedFirst = true;
        logf("framegen: first generated frame (%u layers, %zu projection views copied into the layer's own chains)",
             info.layerCount, fg.kept.sources.size());
    }
    return r;
}

void log_stats() {
    const FramegenPacer::Stats s = fg.pacer.take_stats();
    const auto ms = [](int64_t ns, uint64_t n) { return n ? static_cast<double>(ns) / 1e6 / static_cast<double>(n) : 0.0; };
    const double gpuMs = fg.gpu.count ? fg.gpu.sumMs / static_cast<double>(fg.gpu.count) : 0.0;
    logf("framegen: real %llu, generated %llu, missed %llu, pass-through %llu, failed %llu, not kept %llu; the game's frame "
         "interval %.2f ms (longest %.2f); slot between: runtime wait %.2f ms, begin+copy+end %.2f ms, then the game's "
         "wait %.2f ms; copy CPU %.3f ms, GPU %.3f ms (%llu views copied, %llu shown from their own chain)",
         static_cast<unsigned long long>(s.real), static_cast<unsigned long long>(s.generated),
         static_cast<unsigned long long>(s.missed), static_cast<unsigned long long>(s.passThrough),
         static_cast<unsigned long long>(s.failed), static_cast<unsigned long long>(s.unkept),
         ms(s.intervalNs, s.intervals), static_cast<double>(s.intervalMaxNs) / 1e6, ms(s.firstWaitNs, s.generated + s.failed),
         ms(s.submitNs, s.generated + s.failed), ms(s.secondWaitNs, s.generated + s.failed), ms(fg.copyNs, fg.copySlots),
         gpuMs, static_cast<unsigned long long>(fg.copied), static_cast<unsigned long long>(fg.copyFallbacks));
    fg.copyNs = 0;
    fg.copySlots = 0;
    fg.copied = fg.copyFallbacks = 0;
    fg.gpu.sumMs = 0;
    fg.gpu.count = 0;
}

}  // namespace

bool framegen_keep(const XrFrameEndInfo* submitted) {
    if (!experiment.framegen)
        return false;
    std::lock_guard guard(fg.mutex);
    fg.candidateReady = deep_copy(submitted, fg.candidate);
    return fg.candidateReady;
}

void framegen_real_ended(XrResult result, XrTime displayTime, bool kept) {
    if (!experiment.framegen)
        return;
    std::lock_guard guard(fg.mutex);
    fg.endThread = GetCurrentThreadId();
    kept = kept && fg.candidateReady && XR_SUCCEEDED(result);
    if (kept) {
        std::swap(fg.kept, fg.candidate);
        fg.candidate = KeptFrame{};
    }
    fg.candidateReady = false;
    fg.pacer.real_ended(result, displayTime, kept);
}

bool framegen_wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state, bool vectorXr,
                   XrResult& result, double& waitMs) {
    if (!experiment.framegen || !state)
        return false;
    FramegenGuards g;
    g.wanted = true;
    g.cpuSettings = experiment.cpuSettings;
    g.lmu = lmu_game();
    g.composited = experiment.views4 && experiment.views4ComposeD3D11 && game->qvfr_separate_views();
    g.nativeQuad = nativeQuad.active;
    g.turbo = experiment.turbo.load(std::memory_order_relaxed);
    g.frameGeneration = frame_generation_set();
    g.vectorXr = vectorXr;
    g.chained = (info && info->next) || state->next;
    const DWORD endThread = fg.endThread.load();
    g.otherThread = endThread && endThread != GetCurrentThreadId();
    std::lock_guard guard(fg.mutex);
    g.failed = fg.pacer.gave_up();
    const FramegenBlock b = framegen_block(g);
    if (b != fg.shown) {
        log_line(framegen_log_line(b));
        fg.shown = b;
    }
    const bool armed = b == FramegenBlock::None;
    if (!armed) {
        if (fg.pacer.kept()) {
            fg.pacer.drop();
            fg.kept = KeptFrame{};
        }
        return false;
    }
    FramegenPacer::Runtime rt;
    rt.wait = [session](XrFrameState& s) {
        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
        return next.WaitFrame(session, &waitInfo, &s);
    };
    rt.begin = [session] {
        XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
        return next.BeginFrame(session, &beginInfo);
    };
    rt.endGenerated = [session](XrTime displayTime) { return end_generated(session, displayTime); };
    const int64_t t0 = qpc_now();
    FramegenPacer::Waited w;
    result = fg.pacer.wait(true, rt, *state, w);
    waitMs = (qpc_now() - t0) * cpu.msPerTick;
    if (w.kind == FramegenPacer::Kind::Generated || w.kind == FramegenPacer::Kind::Missed ||
        w.kind == FramegenPacer::Kind::PassThrough)
        fg.kept = KeptFrame{};  // shown (or skipped): the textures it holds let go
    const FramegenPacer::Stats& s = fg.pacer.stats();
    if (s.real + s.generated + s.missed + s.passThrough >= 900)
        log_stats();
    return true;
}

void framegen_session_ended() {
    std::lock_guard guard(fg.mutex);
    fg.pacer.drop();
    fg.kept = KeptFrame{};
    fg.candidate = KeptFrame{};
    fg.candidateReady = false;
}

void framegen_session_destroyed() {
    std::lock_guard guard(fg.mutex);
    const FramegenPacer::Stats& s = fg.pacer.stats();
    if (s.real + s.generated + s.missed + s.passThrough > 0)
        log_stats();
    fg.pacer.drop();
    fg.pacer.reset();
    fg.kept = KeptFrame{};
    fg.candidate = KeptFrame{};
    fg.candidateReady = false;
    for (OwnChain& c : fg.own)
        if (c.chain)
            next.DestroySwapchain(c.chain);
    fg.own.clear();
    for (Retired& r : fg.retired)
        next.DestroySwapchain(r.chain);
    fg.retired.clear();
    fg.gpu = GpuTiming{};
    fg.endThread = 0;
    fg.loggedFirst = false;
}

void framegen_swapchain_destroyed(XrSwapchain chain) {
    std::lock_guard guard(fg.mutex);
    const auto drop_if = [chain](KeptFrame& k) {
        if (std::find(k.chains.begin(), k.chains.end(), chain) != k.chains.end())
            k = KeptFrame{};
        else
            return false;
        return true;
    };
    if (drop_if(fg.kept))
        fg.pacer.drop();
    if (drop_if(fg.candidate))
        fg.candidateReady = false;
}

}  // namespace simqvfr::layer
