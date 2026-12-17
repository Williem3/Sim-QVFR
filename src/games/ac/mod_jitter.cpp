// Assetto Corsa's mod, 0.9.6: the jitter-follow probe (mod_jitter_logic.h says what it answers). Log only: inside its
// window the located FOV moves by a sub-pixel offset (the picture with it, if the game follows); its GPU work is a copy of
// cbCamera per eye into a staging buffer of its own. Built with the SDK alone.
#include "mod_w0.h"

#include <windows.h>

#include <d3d11.h>

#include <cmath>
#include <cstring>

#include "mod.hpp"

namespace acmod {

namespace {

constexpr uint64_t kJitterAfterCost = 300;  // scene frames after the cost window's end
constexpr uint64_t kJitterFromDefault = 600;
constexpr uint64_t kJitterReadMargin = 12;  // frames past the window the reads are waited for
constexpr size_t kJitterReadsMax = 24;

template <class T> void drop(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

}  // namespace

void W0::jitter_session_start() {
    jitterSaid_ = jitterDone_ = false;
    jitterActive_.store(false);
    jitterTaken_[0] = jitterTaken_[1] = false;
    {
        std::lock_guard<std::mutex> guard(jitterMutex_);
        jitterSamples_.clear();
    }
    jitterFrom_ = costWindow_.set() ? costWindow_.first + costWindow_.frames + kJitterAfterCost : kJitterFromDefault;
    if (upSettings_.jitterAlways)
        log(printf_string(
            "ac jitter: always (ac_jitter_always 1, session %u): the views are jittered every frame while nothing is "
            "evaluated (%s): the service's sequence where it answers for a view, else the mod's own (Halton 2, 3 of %d "
            "phases, less 0.5, at the eye's size); the game's picture with jitter and no upscaler (a sub-pixel shimmer "
            "is "
            "expected; flicker beyond it, in shadows or lighting, is the jitter's)%s",
            sessions_,
            upSettings_.on ? "ac_upscale 1: where the service answers off, as with [dlss] on=0" : "ac_upscale 0",
            kUpOwnPhases, jitterOn_ ? "; the jitter-follow probe (ac_jitter_probe) doesn't run" : ""));
    if (jitterOn_)
        log(printf_string("ac probe: jitter: on (ac_jitter_probe 1, session %u): scene frames %llu..%llu, the located FOV "
                          "moved by %d sub-pixel phases (Halton 2, 3, less 0.5; the clip shift 2 jx / W, -2 jy / H) and the "
                          "game's projection read back from cbCamera (+72, +88); outside them the FOV untouched",
                          sessions_, static_cast<unsigned long long>(jitterFrom_),
                          static_cast<unsigned long long>(jitterFrom_ + kJitterFrames - 1), kJitterPhases));
}

void W0::jitter_session_end() {
    jitterActive_.store(false);
    for (JitterRead& r : jitterReads_)
        drop(r.staging);
    jitterReads_.clear();
}

void W0::jitter_views(SqvfrView* views, uint32_t count) {
    if (!views || count < 2) return;
    // 0.9.11: the upscaler's jitter (the service's for views 0 and 1 at the eye's size), the same for every locate of a
    // frame (OpenComposite locates twice); the probe stays out of it while the upscaler jitters. 0.9.15: none while the
    // variant says so (ac_upscale_jitter 0, the eyes not evaluated, the cycle's phases): the located FOV untouched and 0, 0
    // handed; with ac_jitter_always 1 a view the service doesn't evaluate is jittered by the mod's own sequence.
    const bool always = upSettings_.jitterAlways;
    if (upJitterLive_.load(std::memory_order_acquire)) {
        const uint64_t frame = frame_.load(std::memory_order_acquire);
        const uint32_t w = offeredW_.load(), h = offeredH_.load();
        const bool jitterEyes = upVarJitterEyes_.load(std::memory_order_acquire);
        const float scale = upVarJitterScale_.load(std::memory_order_acquire);  // (phase M: half the amplitude)
        std::lock_guard<std::mutex> guard(upMutex_);
        if (upLocate_.frame != frame || upLocate_.w != w || upLocate_.h != h) {
            upLocate_.frame = frame;
            upLocate_.w = w;
            upLocate_.h = h;
            for (int v = 0; v < 2; ++v) {
                SqvfrUpscaleJitter j = sqvfr::sized<SqvfrUpscaleJitter>();
                j.view = v;
                j.renderWidth = j.outputWidth = w;
                j.renderHeight = j.outputHeight = h;
                upLocate_.on[v] = sqvfr::upscale_jitter(host_, j);
                const bool use = upLocate_.on[v] && jitterEyes;
                upLocate_.j[v][0] = use ? j.jitter[0] * scale : 0.0f;
                upLocate_.j[v][1] = use ? j.jitter[1] * scale : 0.0f;
                upLocate_.phase[v] = j.phase;
                upLocate_.own[v] = always && !upLocate_.on[v];
                if (upLocate_.own[v]) up_own_jitter(frame, upLocate_.j[v][0], upLocate_.j[v][1]);
            }
        }
        for (uint32_t v = 0; v < 2; ++v) {
            if (!((upLocate_.on[v] && jitterEyes) || upLocate_.own[v]) || !w || !h) continue;
            const float t[4] = {std::tan(views[v].fov[0]), std::tan(views[v].fov[1]), std::tan(views[v].fov[2]),
                                std::tan(views[v].fov[3])};
            double moved[4];
            up_tangents(t, upLocate_.j[v][0], upLocate_.j[v][1], w, h, moved);
            for (int i = 0; i < 4; ++i) views[v].fov[i] = static_cast<float>(std::atan(moved[i]));
        }
        return;
    }
    if (always) {  // (the upscaler not running: the mod's own sequence at the eye's size, nothing evaluated)
        const uint64_t frame = frame_.load(std::memory_order_acquire);
        const uint32_t w = offeredW_.load(), h = offeredH_.load();
        if (!w || !h) return;
        float jx = 0, jy = 0;
        up_own_jitter(frame, jx, jy);
        for (uint32_t v = 0; v < 2; ++v) {
            const float t[4] = {std::tan(views[v].fov[0]), std::tan(views[v].fov[1]), std::tan(views[v].fov[2]),
                                std::tan(views[v].fov[3])};
            double moved[4];
            up_tangents(t, jx, jy, w, h, moved);
            for (int i = 0; i < 4; ++i) views[v].fov[i] = static_cast<float>(std::atan(moved[i]));
        }
        return;
    }
    if (!jitterOn_) return;
    const uint64_t frame = frame_.load(std::memory_order_acquire);
    const bool active = jitterActive_.load(std::memory_order_acquire);
    const uint32_t w = offeredW_.load(), h = offeredH_.load();
    const int phase = static_cast<int>(frame % kJitterPhases);
    double jx = 0, jy = 0;
    jitter_phase(phase, jx, jy);
    std::lock_guard<std::mutex> guard(jitterMutex_);
    for (uint32_t v = 0; v < 2; ++v) {
        const double t[4] = {std::tan(views[v].fov[0]), std::tan(views[v].fov[1]), std::tan(views[v].fov[2]),
                             std::tan(views[v].fov[3])};
        JitterSample s;
        s.frame = frame;
        s.eye = static_cast<int>(v);
        s.located = true;
        jitter_off_axis(t, s.unX, s.unY);
        s.jitX = s.unX;
        s.jitY = s.unY;
        if (active && w && h) {
            double moved[4];
            jitter_tangents(t, jx, jy, w, h, moved);
            for (int i = 0; i < 4; ++i)
                views[v].fov[i] = static_cast<float>(std::atan(moved[i]));
            jitter_off_axis(moved, s.jitX, s.jitY);
            s.phase = phase;
        }
        // One sample per frame and view (OpenComposite locates twice a frame: the last kept).
        bool replaced = false;
        for (JitterSample& x : jitterSamples_)
            if (x.frame == frame && x.eye == s.eye) {
                const bool measured = x.measured;
                const double mx = x.mX, my = x.mY;
                s.calls = x.calls + 1;
                x = s;
                x.measured = measured;
                x.mX = mx;
                x.mY = my;
                replaced = true;
            }
        if (!replaced && (active || jitterSamples_.size() < 4096) && jitterSamples_.size() < 8192) {
            s.calls = 1;
            jitterSamples_.push_back(s);
        }
    }
}

void W0::jitter_frame_begin(ID3D11DeviceContext* context) {
    if (!jitterOn_)
        return;
    if (upJitterLive_.load() && !upProbeSaid_) {
        upProbeSaid_ = true;
        log(printf_string(
            "ac probe: jitter: not run this session (session %u): the upscaler jitters the views (ac_upscale "
            "1); its dlss-inputs gate measures the same thing",
            sessions_));
    }
    if (upJitterLive_.load()) {
        jitterActive_.store(false);
        jitterDone_ = true;
        return;
    }
    jitterTaken_[0] = jitterTaken_[1] = false;
    const uint64_t scene = counts_.sceneFrames + 1;
    const bool in = !jitterDone_ && scene >= jitterFrom_ && scene < jitterFrom_ + kJitterFrames && !quiet_;
    if (in && !jitterSaid_) {
        jitterSaid_ = true;
        log(printf_string("ac probe: jitter: the window opens (session %u, frame %llu, scene frame %llu)", sessions_,
                          static_cast<unsigned long long>(current_), static_cast<unsigned long long>(scene)));
    }
    jitterActive_.store(in, std::memory_order_release);
    // The cameras back (two frames on, never waited for): each a measured sample.
    for (auto it = jitterReads_.begin(); it != jitterReads_.end();) {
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
            float ox = 0, oy = 0;
            std::memcpy(&ox, static_cast<const uint8_t*>(m.pData) + 72, 4);
            std::memcpy(&oy, static_cast<const uint8_t*>(m.pData) + 88, 4);
            context->Unmap(it->staging, 0);
            std::lock_guard<std::mutex> guard(jitterMutex_);
            bool found = false;
            for (JitterSample& x : jitterSamples_)
                if (x.frame == it->frame && x.eye == it->view) {
                    x.measured = true;
                    x.mX = ox;
                    x.mY = oy;
                    found = true;
                }
            if (!found && jitterSamples_.size() < 8192) {
                JitterSample s;
                s.frame = it->frame;
                s.eye = it->view;
                s.measured = true;
                s.mX = ox;
                s.mY = oy;
                jitterSamples_.push_back(s);
            }
        }
        drop(it->staging);
        it = jitterReads_.erase(it);
    }
    // The window over and its reads back: the summary, once a session.
    if (!jitterDone_ && jitterSaid_ && scene >= jitterFrom_ + kJitterFrames + kJitterReadMargin) {
        jitterDone_ = true;
        jitterActive_.store(false);
        std::vector<JitterSample> copy;
        {
            std::lock_guard<std::mutex> guard(jitterMutex_);
            copy = jitterSamples_;
        }
        const uint32_t w = offeredW_.load(), h = offeredH_.load();
        const double tol = w ? 0.1 / w : 1e-4;  // a twentieth of a pixel's clip shift
        const JitterResult r = jitter_judge(copy, tol);
        if (host_ && host_->log) {
            host_->log(SQVFR_LOG_INFO, jitter_text(r, kJitterFrames).c_str());
            // 0.9.9: the window's samples, once, so the log answers the question whatever the summary says.
            for (const std::string& line : jitter_dump(copy, r, tol, w, h))
                host_->log(SQVFR_LOG_INFO, line.c_str());
        }
    }
}

// An eye's scene draw (after it went on): inside the window and a few frames after, the eye's cbCamera (VS slot 0, 320
// bytes) copied once a pass.
void W0::jitter_draw(ID3D11DeviceContext* context) {
    if (!jitterOn_ || jitterDone_ || tracker_.phase() != Phase::Scene || boundKind_ != BindKind::Scene || !device_)
        return;
    const uint64_t scene = counts_.sceneFrames + 1;
    if (scene < jitterFrom_ || scene >= jitterFrom_ + kJitterFrames + kJitterMaxLag + 1)
        return;
    const int e = tracker_.eye();
    if (e < 0 || e > 1 || jitterTaken_[e] || jitterReads_.size() >= kJitterReadsMax)
        return;
    ID3D11Buffer* cb = nullptr;
    context->VSGetConstantBuffers(0, 1, &cb);
    if (!cb)
        return;
    D3D11_BUFFER_DESC d = {};
    cb->GetDesc(&d);
    if (d.ByteWidth == kCameraBytes) {
        jitterTaken_[e] = true;
        D3D11_BUFFER_DESC sd = {};
        sd.ByteWidth = kCameraBytes;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        JitterRead r;
        if (SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &r.staging)) && r.staging) {
            context->CopyResource(r.staging, cb);
            r.frame = current_;
            r.view = w2ViewOfEye_[e];
            jitterReads_.push_back(r);
        }
    }
    cb->Release();
}

}  // namespace acmod
