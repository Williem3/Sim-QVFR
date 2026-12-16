// Assetto Corsa's mod, 0.9.5: the frame generation probe (mod_fg_probe_logic.h says what it answers). Log only: it draws
// nothing and changes nothing the game draws; its only GPU work is a copy of cbCamera per eye into a staging buffer of its
// own. Built with the SDK alone. On with [mod_ac] ac_fg_probe=1 (ini only), over the session's scene frames
// kFgFrom..kFgTo.
#include "mod_w0.h"

#include <windows.h>

#include <d3d11.h>

#include <cstring>

#include "mod.hpp"

namespace acmod {

namespace {

constexpr uint64_t kFgFrom = 300, kFgTo = 900;  // the window, in the session's scene frames (past the race's start)
constexpr uint64_t kFgEvery = 150;              // a line of each answer every this many window frames
constexpr uint32_t kObjectBytes = 80;           // cbPerObject's size (ksWorld @0 .. its pad @76)
constexpr size_t kFgCamReadsMax = 16;

template <class T> void drop(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

double fg_ms_since(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

}  // namespace

void W0::fg_thread(int which) {
    if (!fgOn_)
        return;
    (which == 0 ? fgEndThread_ : fgLocateThread_).store(GetCurrentThreadId(), std::memory_order_relaxed);
}

void W0::fg_session_start() {
    fgWindow_ = fgWindowSaid_ = fgDoneSaid_ = false;
    for (FgCamRead& r : fgCamReads_)
        drop(r.staging);
    fgCamReads_.clear();
    for (auto& f : fgCams_)
        for (FgCamera& c : f)
            c = FgCamera();
    fgCam_ = FgCameraStats();
    fgCamTaken_[0] = fgCamTaken_[1] = false;
    fgBufs_.clear();
    fgTex_.clear();
    fgObj_ = FgObjects();
    fgKeys_ = FgKeys();
    fgHud_[0] = fgHud_[1] = FgHud();
    fgHudStates_[0].clear();
    fgHudStates_[1].clear();
    fgHudNow_[0] = fgHudNow_[1] = false;
    fgEyeDraws_[0] = fgEyeDraws_[1] = 0;
    fgWindowFrames_ = 0;
    if (fgOn_)
        log(printf_string("ac probe: framegen: on (ac_fg_probe 1, session %u): scene frames %llu..%llu of the session "
                          "watched, a line every %llu; nothing drawn, nothing of the game's changed",
                          sessions_, static_cast<unsigned long long>(kFgFrom), static_cast<unsigned long long>(kFgTo),
                          static_cast<unsigned long long>(kFgEvery)));
}

void W0::fg_session_end() {
    if (fgOn_ && fgWindowFrames_ && !fgDoneSaid_)
        fg_lines("at the session's end, the window cut short");
    for (FgCamRead& r : fgCamReads_)
        drop(r.staging);
    fgCamReads_.clear();
    fgBufs_.clear();
    fgTex_.clear();
}

// The lines of each answer, and the summary (`when` says which).
void W0::fg_lines(const char* when) {
    const auto line = [&](const std::string& s) {
        if (host_ && host_->log)
            host_->log(SQVFR_LOG_INFO, s.c_str());
    };
    line(fg_camera_text(fgCam_) + " [" + when + "]");
    line(fg_objects_text(fgObj_, fgKeys_) + " [" + when + "]");
    for (int e = 0; e < 2; ++e) {
        const FgHud& h = fgHud_[e];
        line(printf_string("ac probe: framegen: hud: eye=%d found=%llu frames=%llu target=%ux%u format=%u index=%llu "
                           "scene_draws=%llu (the eye's scene draw reading the UI target: a single-sampled 8-bit render "
                           "target of another size than the eye; index: its place among the eye's scene draws, from 0, in "
                           "the last frame it was found); states: %s [%s]",
                           e, static_cast<unsigned long long>(h.found), static_cast<unsigned long long>(h.frames), h.w, h.h,
                           h.format, static_cast<unsigned long long>(h.index), static_cast<unsigned long long>(h.draws),
                           fgHudStates_[e].empty() ? "none seen" : fgHudStates_[e].c_str(), when));
    }
    const unsigned long end = fgEndThread_.load(), locate = fgLocateThread_.load(), draw = renderThread_.load();
    line(printf_string("ac probe: framegen: threads: end=%lu locate=%lu draw=%lu end_is_draw=%d locate_is_draw=%d wait "
                       "thread: not visible to a mod (no entry of the mod's table comes at xrWaitFrame; the core's "
                       "\"framegen: the game's xrWaitFrame on thread <n>, its xrEndFrame on thread <n>\" line names both "
                       "with [experiment] framegen=1) [%s]",
                       end, locate, draw, end && end == draw ? 1 : 0, locate && locate == draw ? 1 : 0, when));
    const auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0; };
    const bool vp = fgCam_.sameVP >= fgCam_.samePV;
    line(printf_string("ac probe: framegen: summary: window_frames=%llu prev_camera_filled=%.1f same_eye_prev=%.1f "
                       "order=%s objects_readable=%.1f keys=%.1f stable=%.1f moved=%.1f hud_eye0=%llu hud_eye1=%llu "
                       "end_thread=%lu draw_thread=%lu wait thread: not visible to a mod [%s]",
                       static_cast<unsigned long long>(fgWindowFrames_), pct(fgCam_.filled, fgCam_.reads),
                       pct(vp ? fgCam_.sameVP : fgCam_.samePV, fgCam_.pairs),
                       fgCam_.pairs ? (vp ? "view_x_projection" : "projection_x_view") : "none",
                       fgObj_.frames ? static_cast<double>(fgObj_.readable) / fgObj_.frames : 0.0,
                       fgKeys_.frames ? static_cast<double>(fgKeys_.keys) / fgKeys_.frames : 0.0,
                       pct(fgKeys_.stable, fgKeys_.keys), pct(fgKeys_.moved, fgKeys_.stable),
                       static_cast<unsigned long long>(fgHud_[0].found), static_cast<unsigned long long>(fgHud_[1].found),
                       end, draw, when));
}

void W0::fg_frame_begin(ID3D11DeviceContext* context) {
    if (!fgOn_)
        return;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    // The frame before's: its keys rolled over, its HUD.
    if (fgWindow_) {
        fgKeys_.frame_end();
        bool any = false;
        for (int e = 0; e < 2; ++e) {
            if (!fgEyeDraws_[e])
                continue;
            any = true;
            FgHud& h = fgHud_[e];
            ++h.frames;
            if (fgHudNow_[e]) {
                ++h.found;
                h.w = fgHudW_[e];
                h.h = fgHudH_[e];
                h.format = fgHudFormat_[e];
                h.index = fgHudIndex_[e];
                h.draws = fgEyeDraws_[e];
            }
        }
        if (any) {
            ++fgObj_.frames;
            ++fgWindowFrames_;
            if (fgWindowFrames_ % kFgEvery == 0)
                fg_lines(printf_string("window frame %llu", static_cast<unsigned long long>(fgWindowFrames_)).c_str());
        }
    }
    fgHudNow_[0] = fgHudNow_[1] = false;
    fgEyeDraws_[0] = fgEyeDraws_[1] = 0;
    fgCamTaken_[0] = fgCamTaken_[1] = false;
    fgTex_.clear();
    // The cameras back (two frames on, never waited for), in the order copied: each against the frame before's.
    for (auto it = fgCamReads_.begin(); it != fgCamReads_.end();) {
        if (current_ < it->frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(it->staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < it->frame + 120) {
            ++it;
            continue;
        }
        if (hr == S_OK && m.pData) {
            FgCamera c;
            c.valid = true;
            c.frame = it->frame;
            const auto* b = static_cast<const uint8_t*>(m.pData);
            std::memcpy(c.view, b, sizeof(c.view));
            std::memcpy(c.proj, b + 64, sizeof(c.proj));
            std::memcpy(c.prev, b + 240, sizeof(c.prev));
            context->Unmap(it->staging, 0);
            const int e = it->eye;
            const FgCamera& before = fgCams_[(c.frame + 1) & 1][e];
            const FgCamera& other = fgCams_[(c.frame + 1) & 1][1 - e];
            fg_camera_add(fgCam_, c, before, other);
            fgCams_[c.frame & 1][e] = c;
        }
        drop(it->staging);
        it = fgCamReads_.erase(it);
    }
    // The window: the session's scene frames kFgFrom..kFgTo.
    const bool in = counts_.sceneFrames >= kFgFrom && counts_.sceneFrames < kFgTo && !quiet_;
    if (in && !fgWindowSaid_) {
        fgWindowSaid_ = true;
        log(printf_string("ac probe: framegen: the window opens (session %u, frame %llu, scene frame %llu)", sessions_,
                          static_cast<unsigned long long>(current_), static_cast<unsigned long long>(counts_.sceneFrames)));
    }
    if (!in && fgWindow_ && !fgDoneSaid_) {
        fgDoneSaid_ = true;
        fg_lines("the window's end");
    }
    fgWindow_ = in;
    if (fgWindow_)
        fgObj_.cpuMs += fg_ms_since(t0);
}

void W0::on_update(void* resource, const void* box, const void* data) {
    if (!fgOn_ || !resource)
        return;
    auto it = fgBufs_.find(resource);
    if (it == fgBufs_.end()) {
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        static_cast<ID3D11Resource*>(resource)->GetType(&dim);
        FgBuf b;
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
            D3D11_BUFFER_DESC d = {};
            static_cast<ID3D11Buffer*>(static_cast<ID3D11Resource*>(resource))->GetDesc(&d);
            b.bytes = d.ByteWidth;
        }
        if (fgBufs_.size() > 65536)
            fgBufs_.clear();
        it = fgBufs_.emplace(resource, b).first;
    }
    FgBuf& b = it->second;
    if (b.bytes != kObjectBytes)
        return;
    // The data the game handed UpdateSubresource is its own CPU memory: readable. A box not starting at 0 or shorter
    // than ksWorld doesn't hold the matrix.
    const auto* bx = static_cast<const D3D11_BOX*>(box);
    if (data && (!bx || (bx->left == 0 && bx->right >= 64))) {
        b.write = 1;
        b.world = fg_world_hash(data);
    } else {
        b.write = 0;
    }
}

void W0::on_unmap(void* resource) {
    if (!fgOn_ || !resource)
        return;
    const auto it = fgBufs_.find(resource);
    if (it != fgBufs_.end()) {
        if (it->second.bytes == kObjectBytes)
            it->second.write = 2;
        return;
    }
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    static_cast<ID3D11Resource*>(resource)->GetType(&dim);
    FgBuf b;
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d = {};
        static_cast<ID3D11Buffer*>(static_cast<ID3D11Resource*>(resource))->GetDesc(&d);
        b.bytes = d.ByteWidth;
        b.write = d.ByteWidth == kObjectBytes ? 2 : 0;
    }
    if (fgBufs_.size() > 65536)
        fgBufs_.clear();
    fgBufs_.emplace(resource, b);
}

// A scene draw of an eye's pass, after it went on (the game's state still bound).
void W0::fg_draw(ID3D11DeviceContext* context, const SqvfrDrawCall* call) {
    if (!fgOn_ || !fgWindow_ || !call || tracker_.phase() != Phase::Scene || boundKind_ != BindKind::Scene)
        return;
    const int e = tracker_.eye();
    if (e < 0 || e > 1)
        return;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    const uint64_t index = fgEyeDraws_[e]++;
    ++fgObj_.sceneDraws;
    ID3D11Buffer* cbs[14] = {};
    context->VSGetConstantBuffers(0, 14, cbs);
    // 1. The eye's cbCamera (VS slot 0, 320 bytes), once a pass: a GPU copy into a staging buffer of the probe's.
    if (!fgCamTaken_[e] && cbs[0] && fgCamReads_.size() < kFgCamReadsMax && device_) {
        D3D11_BUFFER_DESC d = {};
        cbs[0]->GetDesc(&d);
        if (d.ByteWidth == kCameraBytes) {
            fgCamTaken_[e] = true;
            D3D11_BUFFER_DESC sd = {};
            sd.ByteWidth = kCameraBytes;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            FgCamRead r;
            if (SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &r.staging)) && r.staging) {
                context->CopyResource(r.staging, cbs[0]);
                r.frame = current_;
                r.eye = e;
                fgCamReads_.push_back(r);
            }
        }
    }
    // 3. The draw's cbPerObject (an 80-byte VS constant buffer) and how its last write came.
    for (uint32_t slot = 0; slot < 14; ++slot) {
        if (!cbs[slot])
            continue;
        auto it = fgBufs_.find(cbs[slot]);
        if (it == fgBufs_.end()) {
            D3D11_BUFFER_DESC d = {};
            cbs[slot]->GetDesc(&d);
            FgBuf b;
            b.bytes = d.ByteWidth;
            if (fgBufs_.size() > 65536)
                fgBufs_.clear();
            it = fgBufs_.emplace(cbs[slot], b).first;
        }
        if (it->second.bytes != kObjectBytes)
            continue;
        ++fgObj_.withObject;
        ++fgObj_.slotCount[slot];
        if (it->second.write == 1) {
            ++fgObj_.readable;
            FgDrawKey k;
            ID3D11Buffer* vb = nullptr;
            UINT stride = 0, vbOffset = 0;
            context->IAGetVertexBuffers(0, 1, &vb, &stride, &vbOffset);
            ID3D11Buffer* ib = nullptr;
            DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
            UINT ibOffset = 0;
            context->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
            k.vb = reinterpret_cast<uintptr_t>(vb);
            k.ib = reinterpret_cast<uintptr_t>(ib);
            k.vbOffset = vbOffset;
            k.ibOffset = ibOffset;
            k.start = call->start;
            k.count = call->count;
            k.baseVertex = call->baseVertex;
            k.eye = e;
            fgKeys_.draw(k, it->second.world);
            drop(vb);
            drop(ib);
        } else if (it->second.write == 2) {
            ++fgObj_.mapped;
        } else {
            ++fgObj_.unseen;
        }
        break;
    }
    for (ID3D11Buffer*& b : cbs)
        drop(b);
    // 4. The HUD: a pixel shader resource that is the UI target (the last such draw of the pass is the one kept).
    ID3D11ShaderResourceView* srvs[16] = {};
    context->PSGetShaderResources(0, 16, srvs);
    for (ID3D11ShaderResourceView*& v : srvs) {
        if (!v)
            continue;
        ID3D11Resource* res = nullptr;
        v->GetResource(&res);
        if (res) {
            auto it = fgTex_.find(res);
            if (it == fgTex_.end()) {
                FgTex t;
                D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
                res->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                    D3D11_TEXTURE2D_DESC d = {};
                    static_cast<ID3D11Texture2D*>(res)->GetDesc(&d);
                    t.tex2d = true;
                    t.rt = (d.BindFlags & D3D11_BIND_RENDER_TARGET) != 0;
                    t.format = d.Format;
                    t.samples = d.SampleDesc.Count;
                    t.w = d.Width;
                    t.h = d.Height;
                }
                it = fgTex_.emplace(res, t).first;
            }
            const FgTex& t = it->second;
            if (t.tex2d && fg_ui_target(t.format, t.samples, t.rt, t.w, t.h, offeredW_.load(), offeredH_.load())) {
                fgHudNow_[e] = true;
                fgHudW_[e] = t.w;
                fgHudH_[e] = t.h;
                fgHudFormat_[e] = t.format;
                fgHudIndex_[e] = index;
                // 0.9.8: what a UI mask would need of it: its blend (is its alpha the coverage?) and depth states.
                ID3D11BlendState* blend = nullptr;
                float factor[4] = {};
                UINT mask = 0;
                context->OMGetBlendState(&blend, factor, &mask);
                D3D11_BLEND_DESC bd = {};
                if (blend)
                    blend->GetDesc(&bd);
                ID3D11DepthStencilState* depth = nullptr;
                UINT ref = 0;
                context->OMGetDepthStencilState(&depth, &ref);
                D3D11_DEPTH_STENCIL_DESC dd = {};
                if (depth)
                    depth->GetDesc(&dd);
                const D3D11_RENDER_TARGET_BLEND_DESC& b = bd.RenderTarget[0];
                fgHudStates_[e] = printf_string(
                    "blend=%s enable=%d src=%d dst=%d op=%d src_alpha=%d dst_alpha=%d op_alpha=%d write=0x%x depth=%s "
                    "depth_enable=%d depth_write=%d depth_func=%d",
                    blend ? "set" : "default", b.BlendEnable, b.SrcBlend, b.DestBlend, b.BlendOp, b.SrcBlendAlpha,
                    b.DestBlendAlpha, b.BlendOpAlpha, b.RenderTargetWriteMask, depth ? "set" : "default",
                    dd.DepthEnable, static_cast<int>(dd.DepthWriteMask), static_cast<int>(dd.DepthFunc));
                drop(blend);
                drop(depth);
            }
            res->Release();
        }
        drop(v);
    }
    fgObj_.cpuMs += fg_ms_since(t0);
}

}  // namespace acmod
