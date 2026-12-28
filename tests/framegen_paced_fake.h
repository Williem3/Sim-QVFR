// A fake OpenXR runtime for the paced frame generator's test (tests/framegen_paced_presenter_test.cpp), in real time:
// its frame loop keeps OpenXR's rules and counts every call out of order (xrWaitFrame holds until the next slot's
// wake-up and until the frame before is begun; a late caller gets the next slot it can still make), its swapchains' images
// are on the device the session was made with, and every frame it takes is read back. Any thread.
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_fake.h, framegen_fake_d3d.h),
// PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "xr.h"

#include <wrl/client.h>

namespace {

// Sleep() rounds up to 15.6 ms in a process without a window: the last part is a spin.
void hold_until(std::chrono::steady_clock::time_point until) {
    while (until - std::chrono::steady_clock::now() > std::chrono::milliseconds(17)) Sleep(1);
    while (std::chrono::steady_clock::now() < until) SwitchToThread();
}

class FakeFrames {
  public:
    static constexpr int64_t kPeriod = 10'000'000;  // 100 Hz
    explicit FakeFrames(int64_t period = kPeriod) : period_(period) {}

    std::string order;  // W, B, E: the calls as they returned
    int violations = 0, discarded = 0;
    bool hang = false;  // xrWaitFrame does not return
    DWORD lastWaitThread = 0;

    XrResult wait(XrFrameState* st) {
        std::unique_lock lock(m_);
        if (inFlight_++) ++violations;  // two waits at once
        lastWaitThread = GetCurrentThreadId();
        cv_.wait(lock, [&] { return !waited_ && !hang; });
        int64_t j = lastSlot_ + 1;
        while (now() > time_of(j) + period_ / 2) ++j;
        lastSlot_ = j;
        const int64_t at = time_of(j);
        lock.unlock();
        hold_until(start_ + std::chrono::nanoseconds(at));
        lock.lock();
        waited_ = true;
        --inFlight_;
        order += 'W';
        st->predictedDisplayTime = time_of(j + 2);
        st->predictedDisplayPeriod = period_;
        st->shouldRender = XR_TRUE;
        return XR_SUCCESS;
    }
    XrResult begin() {
        std::lock_guard lock(m_);
        if (!waited_) {
            ++violations;
            return XR_ERROR_CALL_ORDER_INVALID;
        }
        waited_ = false;
        cv_.notify_all();
        order += 'B';
        if (begun_) {
            ++discarded;
            return XR_FRAME_DISCARDED;
        }
        begun_ = true;
        return XR_SUCCESS;
    }
    XrResult end() {
        std::lock_guard lock(m_);
        if (!begun_) {
            ++violations;
            return XR_ERROR_CALL_ORDER_INVALID;
        }
        begun_ = false;
        order += 'E';
        return XR_SUCCESS;
    }
    // xrEndSession or xrDestroySession: no wait may be in the runtime; the frame order starts over.
    void end_session() {
        std::lock_guard lock(m_);
        if (inFlight_) ++violations;
        waited_ = begun_ = false;
    }
    void release() {  // the end of `hang`
        std::lock_guard lock(m_);
        hang = false;
        cv_.notify_all();
    }

    // The headset's refresh changed: the slots after the next one come every `period` (a runtime's display rate change).
    void set_period(int64_t period) {
        std::lock_guard lock(m_);
        const int64_t j = lastSlot_ + 1;
        baseNs_ = time_of(j);
        baseSlot_ = j;
        period_ = period;
    }
    int64_t period_now() {
        std::lock_guard lock(m_);
        return period_;
    }

  private:
    int64_t now() const {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start_).count();
    }
    int64_t time_of(int64_t slot) const { return baseNs_ + (slot - baseSlot_) * period_; }
    int64_t period_;
    int64_t baseNs_ = 0, baseSlot_ = 0;  // the slots from baseSlot_ on are period_ apart from baseNs_
    const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    std::mutex m_;
    std::condition_variable cv_;
    int64_t lastSlot_ = 0;
    int inFlight_ = 0;
    bool waited_ = false, begun_ = false;
};

struct FakeXr {
    template <class T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;
    struct Chain {
        XrSwapchain h = XR_NULL_HANDLE;
        std::vector<ComPtr<ID3D11Texture2D>> images;
        uint32_t next = 0;
        int acquired = -1, last = -1;  // last: the most recently released image
        bool waited = false;
    };
    struct Frame {
        XrTime time = 0;
        uint32_t layers = 0;
        XrPosef pose[2] = {};
        std::vector<uint8_t> eye[2];  // the red channel
    };

    explicit FakeXr(int64_t period) : frames(period) {}
    FakeFrames frames;
    std::mutex m;  // everything below
    std::vector<Chain> chains;
    std::vector<Frame> shown;
    std::vector<XrSpace> goneSpaces;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    uint64_t nextHandle = 0x1000;
    int chainErrors = 0;  // swapchain calls out of order, or a frame with an image that is not there
    int sessions = 0, made = 0, destroyed = 0, acquires = 0;
    ULONG leftRefs = 0;  // the most references left on an image of a destroyed swapchain
    int timeouts = 0, failEnds = 0, failWaits = 0;

    Chain* of(XrSwapchain h) {
        for (Chain& c : chains)
            if (c.h == h) return &c;
        ++chainErrors;
        return nullptr;
    }
    size_t shown_count() {
        std::lock_guard lock(m);
        return shown.size();
    }
    XrResult create_session(const XrSessionCreateInfo* info, XrSession* s) {
        std::lock_guard lock(m);
        auto* b = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(info->next);
        if (!b || b->type != XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
        dev = b->device;
        dev->GetImmediateContext(&ctx);
        *s = (XrSession)(uintptr_t)nextHandle++;
        ++sessions;
        return XR_SUCCESS;
    }
    void destroy_session() {
        std::lock_guard lock(m);
        chains.clear();
        if (ctx) ctx->ClearState(), ctx->Flush();
        ctx.Reset();
        dev.Reset();
    }
    XrResult wait(XrFrameState* st) {
        {
            std::lock_guard lock(m);
            if (failWaits > 0) {
                --failWaits;
                return XR_ERROR_SESSION_LOST;
            }
        }
        return frames.wait(st);
    }
    XrResult end(const XrFrameEndInfo* info) {
        const XrResult r = frames.end();
        std::lock_guard lock(m);
        if (XR_SUCCEEDED(r) && failEnds > 0) {
            --failEnds;
            return XR_ERROR_LAYER_INVALID;
        }
        if (XR_FAILED(r)) return r;
        Frame f;
        f.time = info->displayTime;
        f.layers = info->layerCount;
        for (uint32_t i = 0; i < info->layerCount; ++i) {
            if (info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD)
                image_of(reinterpret_cast<const XrCompositionLayerQuad*>(info->layers[i])->subImage.swapchain);
            if (info->layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
            auto p = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
            if (p->viewCount != 2 || !p->views) {
                ++chainErrors;
                continue;
            }
            for (int e = 0; e < 2; ++e) {
                f.pose[e] = p->views[e].pose;
                if (ID3D11Texture2D* t = image_of(p->views[e].subImage.swapchain))
                    read_back(t, p->views[e].subImage, f.eye[e]);
            }
        }
        shown.push_back(std::move(f));
        return r;
    }
    XrResult create_swapchain(const XrSwapchainCreateInfo* info, XrSwapchain* h) {
        std::lock_guard lock(m);
        Chain c;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = info->width;
        d.Height = info->height;
        d.MipLevels = 1;
        d.ArraySize = info->arraySize;
        d.Format =
            info->format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_TYPELESS : (DXGI_FORMAT)info->format;
        d.SampleDesc.Count = 1;
        d.BindFlags = info->format == DXGI_FORMAT_D32_FLOAT ? D3D11_BIND_DEPTH_STENCIL
                                                            : D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        for (int i = 0; i < 3; ++i) {
            ComPtr<ID3D11Texture2D> t;
            if (FAILED(dev->CreateTexture2D(&d, nullptr, &t))) return XR_ERROR_RUNTIME_FAILURE;
            c.images.push_back(t);
        }
        c.h = *h = (XrSwapchain)(uintptr_t)nextHandle++;
        chains.push_back(std::move(c));
        ++made;
        return XR_SUCCESS;
    }
    XrResult destroy_swapchain(XrSwapchain h) {
        std::lock_guard lock(m);
        Chain* c = of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        ctx->ClearState();
        ctx->Flush();
        for (auto& t : c->images) {
            t->AddRef();
            leftRefs = std::max(leftRefs, t->Release() - 1);
        }
        std::erase_if(chains, [&](const Chain& x) { return x.h == h; });
        ++destroyed;
        return XR_SUCCESS;
    }
    XrResult list_images(XrSwapchain h, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* to) {
        std::lock_guard lock(m);
        Chain* c = of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        *count = (uint32_t)c->images.size();
        if (!capacity) return XR_SUCCESS;
        auto* im = reinterpret_cast<XrSwapchainImageD3D11KHR*>(to);
        for (uint32_t i = 0; i < *count; ++i) im[i].texture = c->images[i].Get();
        return XR_SUCCESS;
    }
    XrResult acquire(XrSwapchain h, uint32_t* index) {
        std::lock_guard lock(m);
        Chain* c = of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        ++acquires;
        if (c->acquired >= 0) ++chainErrors;
        *index = c->next;
        c->acquired = (int)c->next;
        c->next = (c->next + 1) % (uint32_t)c->images.size();
        c->waited = false;
        return XR_SUCCESS;
    }
    XrResult wait_image(XrSwapchain h) {
        std::lock_guard lock(m);
        Chain* c = of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        if (c->acquired < 0 || c->waited) ++chainErrors;
        if (timeouts > 0) {
            --timeouts;
            return XR_TIMEOUT_EXPIRED;
        }
        c->waited = true;
        return XR_SUCCESS;
    }
    XrResult release(XrSwapchain h) {
        std::lock_guard lock(m);
        Chain* c = of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        if (c->acquired < 0 || !c->waited) ++chainErrors;
        c->last = c->acquired;
        c->acquired = -1;
        return XR_SUCCESS;
    }

  private:
    ID3D11Texture2D* image_of(XrSwapchain h) {
        Chain* c = of(h);
        if (!c) return nullptr;
        if (c->acquired >= 0 || c->last < 0) {
            ++chainErrors;
            return nullptr;
        }
        return c->images[c->last].Get();
    }
    // The eye's part of the image.
    void read_back(ID3D11Texture2D* t, const XrSwapchainSubImage& part, std::vector<uint8_t>& to) {
        const UINT w = (UINT)part.imageRect.extent.width, h = (UINT)part.imageRect.extent.height;
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        const UINT from = D3D11CalcSubresource(0, part.imageArrayIndex, d.MipLevels);
        const D3D11_BOX box{(UINT)part.imageRect.offset.x,     (UINT)part.imageRect.offset.y,     0,
                            (UINT)part.imageRect.offset.x + w, (UINT)part.imageRect.offset.y + h, 1};
        d.Width = w;
        d.Height = h;
        d.ArraySize = d.MipLevels = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = d.MiscFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> s;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &s)) || !s) return;
        ctx->CopySubresourceRegion(s.Get(), 0, 0, 0, 0, t, from, &box);
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &map))) return;
        to.resize((size_t)w * h);
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
                to[(size_t)y * w + x] = ((const uint8_t*)map.pData)[(size_t)y * map.RowPitch + 4 * x];
        ctx->Unmap(s.Get(), 0);
    }
};

// The runtime's functions, over one at a time.
FakeXr* fakeXr = nullptr;
XrResult XRAPI_CALL fake_create_session(XrInstance, const XrSessionCreateInfo* i, XrSession* s) {
    return fakeXr->create_session(i, s);
}
XrResult XRAPI_CALL fake_wait(XrSession, const XrFrameWaitInfo*, XrFrameState* s) {
    return fakeXr->wait(s);
}
XrResult XRAPI_CALL fake_begin(XrSession, const XrFrameBeginInfo*) {
    return fakeXr->frames.begin();
}
XrResult XRAPI_CALL fake_end(XrSession, const XrFrameEndInfo* i) {
    return fakeXr->end(i);
}
XrResult XRAPI_CALL fake_create_swapchain(XrSession, const XrSwapchainCreateInfo* i, XrSwapchain* h) {
    return fakeXr->create_swapchain(i, h);
}
XrResult XRAPI_CALL fake_destroy_swapchain(XrSwapchain h) {
    return fakeXr->destroy_swapchain(h);
}
XrResult XRAPI_CALL fake_images(XrSwapchain h, uint32_t n, uint32_t* c, XrSwapchainImageBaseHeader* i) {
    return fakeXr->list_images(h, n, c, i);
}
XrResult XRAPI_CALL fake_acquire(XrSwapchain h, const XrSwapchainImageAcquireInfo*, uint32_t* i) {
    return fakeXr->acquire(h, i);
}
XrResult XRAPI_CALL fake_wait_image(XrSwapchain h, const XrSwapchainImageWaitInfo*) {
    return fakeXr->wait_image(h);
}
XrResult XRAPI_CALL fake_release(XrSwapchain h, const XrSwapchainImageReleaseInfo*) {
    return fakeXr->release(h);
}
// The head moves right at an even pace.
constexpr float kFakeHeadMps = 0.025f;
XrResult XRAPI_CALL fake_locate_views(XrSession, const XrViewLocateInfo* i, XrViewState* st, uint32_t, uint32_t* n,
                                      XrView* v) {
    *n = 2;
    st->viewStateFlags = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
    for (int e = 0; e < 2; ++e)
        v[e].pose = {{0, 0, 0, 1}, {kFakeHeadMps * (float)((double)(i->displayTime % 1'000'000'000) / 1e9), 0, 0}};
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_destroy_space(XrSpace h) {
    std::lock_guard lock(fakeXr->m);
    fakeXr->goneSpaces.push_back(h);
    return XR_SUCCESS;
}

}  // namespace
