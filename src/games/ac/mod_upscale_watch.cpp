// Assetto Corsa's mod, 0.9.21: the upscaler watch (ac_upscale_watch) and the tone-map trial (ac_upscale_tonemap), their
// D3D11 side (mod_upscale_watch_logic.h has what they judge and why). Built with the SDK alone.
#include "mod_w0.h"

#include <windows.h>

#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "mod.hpp"

namespace acmod {

namespace {

template <class T>
void drop(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

constexpr uint64_t kUwGiveUp = 30;  // frames a read-back is waited for
constexpr size_t kUwPending = 16;   // takes in flight at most (more: the frame not watched, counted)
constexpr size_t kUwFreeKept = 8;
constexpr uint64_t kUtLineEvery = 600;  // the trial's L line

bool uw_colour_format(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT;
}

}  // namespace

void W0::up_watch_drop(UpWatchTake& t) {
    drop(t.cam);
    drop(t.vec);
    drop(t.depth);
    drop(t.colour);
    t = UpWatchTake();
}

void W0::up_watch_mark(const char* token, int e) {
    if (!upSettings_.watch || !upStarted_) return;
    if (upWatchOrderFrame_ != current_) {
        upWatchOrderFrame_ = current_;
        upWatchOrder_.clear();
    }
    upWatchOrder_ += printf_string("%s%s%d", upWatchOrder_.empty() ? "" : " ", token, e);
}

// Eye 0's scene is over and its vectors made: its camera, and the vectors and depth at the focus view's road points.
void W0::up_watch_take(ID3D11DeviceContext* context, int e) {
    if (!upSettings_.watch || e != 0 || !up_on() || upWatchNow_.frame == current_) return;
    if (quiet_) {
        ++upWatchQuiet_;
        return;
    }
    if (upWatchReads_.size() >= kUwPending) {
        ++upWatchLost_;
        return;
    }
    const W2Eye& g = w2Frame_[e];
    const int v = g.view & 1;
    const UpView &eye = upView_[v], &foc = upView_[2 + v];
    if (!g.valid || g.fv.w < 1 || g.fv.h < 1 || g.f.w <= 0 || g.f.h <= 0) return;
    UpWatchTake t;
    if (!upWatchFree_.empty()) {
        t = upWatchFree_.back();
        upWatchFree_.pop_back();
    }
    t.frame = current_;
    t.camTaken = t.pointsTaken = t.colourTaken = false;
    t.s = UwSample();
    UwSample& s = t.s;
    s.frame = current_;
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    s.seconds = static_cast<double>(now.QuadPart - sessionQpc_) / static_cast<double>(freq.QuadPart);
    s.columnMajor = fgenConv_.columnMajor;
    s.terms[0] = fgenTerms_[0];
    s.terms[1] = fgenTerms_[1];
    s.w = offeredW_.load();
    s.h = offeredH_.load();
    s.f[0] = g.f.x, s.f[1] = g.f.y, s.f[2] = g.f.w, s.f[3] = g.f.h;
    const UpMotionPrev& mp = upMotionPrev_[e];  // (up_motion_take moves it on after this)
    s.fBeforeOk = mp.frame != UINT64_MAX && mp.frame + 1 == current_;
    std::memcpy(s.fBefore, mp.f, sizeof(s.fBefore));
    s.rw = static_cast<float>(static_cast<uint32_t>(g.fv.w));
    s.rh = static_cast<float>(static_cast<uint32_t>(g.fv.h));
    s.clip[0] = eye.frame == current_ ? eye.clip[0] : 0;
    s.clip[1] = eye.frame == current_ ? eye.clip[1] : 0;
    s.vectorsEye = eye.vectorsFrame == current_;
    s.vectorsFocus = foc.vectorsFrame == current_;
    s.volumesFocus = s.vectorsFocus ? foc.out.volumesTaken : -1;
    s.prevCall = upWatchPrevCall_;
    const PredicateOff np(context);
    if (fgenCam_[e] && fgenCamFrame_[e] == current_) {
        if (!t.cam) {
            const D3D11_BUFFER_DESC sd = {kCameraBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
            if (FAILED(device_->CreateBuffer(&sd, nullptr, &t.cam))) t.cam = nullptr;
        }
        if (t.cam) {
            context->CopyResource(t.cam, fgenCam_[e]);
            t.camTaken = true;
        }
    }
    auto* em = static_cast<ID3D11Texture2D*>(eye.out.motionTexture);
    auto* fm = static_cast<ID3D11Texture2D*>(foc.out.motionTexture);
    D3D11_TEXTURE2D_DESC ed = {}, fd = {}, dd = {};
    if (em) em->GetDesc(&ed);
    if (fm) fm->GetDesc(&fd);
    if (fgenDepth_) fgenDepth_->GetDesc(&dd);
    const uint32_t rw = static_cast<uint32_t>(s.rw), rh = static_cast<uint32_t>(s.rh);
    if (s.vectorsEye && s.vectorsFocus && em && fm && fgenDepth_ && ed.Format == DXGI_FORMAT_R16G16_FLOAT &&
        fd.Format == DXGI_FORMAT_R16G16_FLOAT && dd.Format == DXGI_FORMAT_R32_FLOAT && fd.Width >= rw &&
        fd.Height >= rh && ed.Width && ed.Height) {
        if (!t.vec) {
            const D3D11_TEXTURE2D_DESC sd = {
                2 * kUwPoints,         1, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0,
                D3D11_CPU_ACCESS_READ, 0};
            if (FAILED(device_->CreateTexture2D(&sd, nullptr, &t.vec))) t.vec = nullptr;
        }
        if (!t.depth) {
            const D3D11_TEXTURE2D_DESC sd = {
                2 * kUwPoints,         1, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0,
                D3D11_CPU_ACCESS_READ, 0};
            if (FAILED(device_->CreateTexture2D(&sd, nullptr, &t.depth))) t.depth = nullptr;
        }
        if (t.vec && t.depth) {
            for (int k = 0; k < kUwPoints; ++k) {
                const uint32_t qx = (std::min)(rw - 1, static_cast<uint32_t>(kUwAt[k][0] * rw)),
                               qy = (std::min)(rh - 1, static_cast<uint32_t>(kUwAt[k][1] * rh));
                const double px = g.f.x + (qx + 0.5) * g.f.w / rw, py = g.f.y + (qy + 0.5) * g.f.h / rh;
                const uint32_t ex = static_cast<uint32_t>(std::clamp(px, 0.0, static_cast<double>(ed.Width - 1))),
                               ey = static_cast<uint32_t>(std::clamp(py, 0.0, static_cast<double>(ed.Height - 1)));
                const uint32_t dx = static_cast<uint32_t>(g.fv.x) + qx, dy = static_cast<uint32_t>(g.fv.y) + qy;
                const D3D11_BOX eb = {ex, ey, 0, ex + 1, ey + 1, 1}, fb = {qx, qy, 0, qx + 1, qy + 1, 1};
                context->CopySubresourceRegion(t.vec, 0, k, 0, 0, em, 0, &eb);
                context->CopySubresourceRegion(t.vec, 0, kUwPoints + k, 0, 0, fm, 0, &fb);
                if (ex < dd.Width && ey < dd.Height)
                    context->CopySubresourceRegion(t.depth, 0, k, 0, 0, fgenDepth_, 0, &eb);
                if (dx < dd.Width && dy < dd.Height) {
                    const D3D11_BOX db = {dx, dy, 0, dx + 1, dy + 1, 1};
                    context->CopySubresourceRegion(t.depth, 0, kUwPoints + k, 0, 0, fgenDepth_, 0, &db);
                }
            }
            t.pointsTaken = true;
        }
    }
    if (!upWatchSaid_) {
        upWatchSaid_ = true;
        up_log(printf_string(
            "ac upscale watch: on (ac_upscale_watch 1, session %u, frame %llu): eye 0 = view %d and its focus view, "
            "every frame outside the cost window: its cbCamera copy, the helper's vectors and the depth copy at %d "
            "road points of the focus view (its lower middle; judged where %.0f to %.0f m away), the focus colour "
            "handed there and on an %dx%d grid, reset, the jitter handed and drawn, the evaluation and the order of "
            "the mod's work; read back frames later. A line per event frame (at most %llu), a summary per %llu "
            "frames, the standstill line and 'ac gate dlss-road-motion' at the session's end%s",
            sessions_, static_cast<unsigned long long>(current_), v, kUwPoints, kUwNearM, kUwFarM, kUwGrid, kUwGrid,
            static_cast<unsigned long long>(kUwEventLines), static_cast<unsigned long long>(kUwLineEvery),
            t.pointsTaken ? "" : "; the points NOT taken this frame (no vectors, or not R16G16_FLOAT / R32_FLOAT)"));
    }
    upWatchNow_ = t;
}

void W0::up_watch_eye(int e, bool reset, bool ok, bool hw) {
    if (!upSettings_.watch || e != 0 || upWatchNow_.frame != current_) return;
    upWatchNow_.s.evalEye = ok;
    upWatchNow_.s.resetEye = reset;
    upWatchNow_.s.hwResolve = hw;
}

// Eye 0's focus view's evaluation (or its refusal): its state, the colour handed at the points and on the grid.
void W0::up_watch_focus(ID3D11DeviceContext* context, int e, ID3D11Texture2D* colour, DXGI_FORMAT format, bool reset,
                        bool ok) {
    if (!upSettings_.watch || e != 0 || upWatchNow_.frame != current_) return;
    UpWatchTake& t = upWatchNow_;
    UwSample& s = t.s;
    const W2Eye& g = w2Frame_[e];
    const int v = g.view & 1;
    const UpView &eye = upView_[v], &foc = upView_[2 + v];
    s.evalFocus = ok;
    s.resetFocus = reset;
    s.coreHistory = foc.jitterOn;
    s.handed[0] = foc.handed[0];
    s.handed[1] = foc.handed[1];
    double px = 0, py = 0;
    up_focus_drawn(g.remap, g.remap0, eye.clip[0], eye.clip[1], foc.rw, foc.rh, px, py);
    s.drawn[0] = static_cast<float>(px);
    s.drawn[1] = static_cast<float>(py);
    D3D11_TEXTURE2D_DESC cd = {};
    if (colour) colour->GetDesc(&cd);
    const uint32_t rw = static_cast<uint32_t>(s.rw), rh = static_cast<uint32_t>(s.rh);
    const DXGI_FORMAT f = uw_colour_format(cd.Format) ? cd.Format : format;
    if (!colour || !uw_colour_format(f) || cd.Width < rw || cd.Height < rh || !rw || !rh) return;
    if (t.colour && t.colourFormat != f) drop(t.colour);
    if (!t.colour) {
        const D3D11_TEXTURE2D_DESC sd = {kUwPoints + kUwGrid * kUwGrid, 1, 1, 1, f, {1, 0}, D3D11_USAGE_STAGING, 0,
                                         D3D11_CPU_ACCESS_READ,         0};
        if (FAILED(device_->CreateTexture2D(&sd, nullptr, &t.colour))) t.colour = nullptr;
        t.colourFormat = f;
    }
    if (!t.colour) return;
    const PredicateOff np(context);
    for (int k = 0; k < kUwPoints + kUwGrid * kUwGrid; ++k) {
        uint32_t qx, qy;
        if (k < kUwPoints) {
            qx = (std::min)(rw - 1, static_cast<uint32_t>(kUwAt[k][0] * rw));
            qy = (std::min)(rh - 1, static_cast<uint32_t>(kUwAt[k][1] * rh));
        } else {
            const int i = k - kUwPoints;
            qx = (std::min)(rw - 1, static_cast<uint32_t>((i % kUwGrid + 0.5) * rw / kUwGrid));
            qy = (std::min)(rh - 1, static_cast<uint32_t>((i / kUwGrid + 0.5) * rh / kUwGrid));
        }
        const D3D11_BOX b = {qx, qy, 0, qx + 1, qy + 1, 1};
        context->CopySubresourceRegion(t.colour, 0, k, 0, 0, colour, 0, &b);
    }
    t.colourTaken = true;
}

// The frame's start: the frame before's take (its order now complete) queued for its read-back.
void W0::up_watch_frame() {
    if (upWatchNow_.frame == UINT64_MAX) return;
    upWatchNow_.s.order = upWatchOrderFrame_ == upWatchNow_.frame ? upWatchOrder_ : std::string();
    upWatchReads_.push_back(upWatchNow_);
    upWatchNow_ = UpWatchTake();
}

// The read-backs, in frame order (never waited for, but at the session's end on the drawing thread).
void W0::up_watch_read(ID3D11DeviceContext* context, bool wait) {
    while (!upWatchReads_.empty()) {
        UpWatchTake& t = upWatchReads_.front();
        if (!wait && current_ < t.frame + 2) break;
        const UINT flag = wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT;
        bool pending = false, failed = false;
        UwSample& s = t.s;
        const auto map = [&](ID3D11Resource* r, const auto& use) {
            D3D11_MAPPED_SUBRESOURCE m = {};
            const HRESULT hr = context->Map(r, 0, D3D11_MAP_READ, flag, &m);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                pending = true;
                return;
            }
            if (hr != S_OK || !m.pData) {
                failed = true;
                return;
            }
            use(static_cast<const uint8_t*>(m.pData));
            context->Unmap(r, 0);
        };
        if (t.camTaken)
            map(t.cam, [&](const uint8_t* p) {
                std::memcpy(s.cam, p, sizeof(s.cam));
                s.camOk = true;
            });
        if (!pending && t.pointsTaken) {
            map(t.vec, [&](const uint8_t* p) {
                uint16_t h[4 * kUwPoints];
                std::memcpy(h, p, sizeof(h));
                for (int k = 0; k < kUwPoints; ++k) {
                    s.pts[k].vEye[0] = up_half(h[2 * k]);
                    s.pts[k].vEye[1] = up_half(h[2 * k + 1]);
                    s.pts[k].vFocus[0] = up_half(h[2 * (kUwPoints + k)]);
                    s.pts[k].vFocus[1] = up_half(h[2 * (kUwPoints + k) + 1]);
                }
            });
            if (!pending)
                map(t.depth, [&](const uint8_t* p) {
                    float d[2 * kUwPoints];
                    std::memcpy(d, p, sizeof(d));
                    for (int k = 0; k < kUwPoints; ++k) {
                        s.pts[k].dEye = d[k];
                        s.pts[k].dFocus = d[kUwPoints + k];
                    }
                });
        }
        if (!pending && t.colourTaken)
            map(t.colour, [&](const uint8_t* p) {
                const bool half = t.colourFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;
                const auto texel = [&](int k, float (&c)[3]) {
                    if (half) {
                        uint16_t h[4];
                        std::memcpy(h, p + 8 * k, sizeof(h));
                        for (int i = 0; i < 3; ++i) c[i] = up_half(h[i]);
                    } else {
                        float x[4];
                        std::memcpy(x, p + 16 * k, sizeof(x));
                        for (int i = 0; i < 3; ++i) c[i] = x[i];
                    }
                };
                for (int k = 0; k < kUwPoints; ++k) {
                    texel(k, s.pts[k].colour);
                    s.pts[k].colourOk = true;
                }
                double sum = 0;
                for (int i = 0; i < kUwGrid * kUwGrid; ++i) {
                    float c[3];
                    texel(kUwPoints + i, c);
                    sum += uw_luma(c);
                }
                s.viewMean = sum / (kUwGrid * kUwGrid);
                s.viewMeanOk = true;
            });
        if (pending && !wait && current_ < t.frame + kUwGiveUp) break;
        if (pending || failed) {
            ++upWatchLost_;
        } else {
            const UwFrameResult r = uw_add(upWatch_, s);
            if (!r.events.empty() || (r.still && r.judged && r.vMax > kUwStillVector)) {
                if (upWatch_.eventLines < kUwEventLines) {
                    UwFrameResult shown = r;
                    if (shown.events.empty())
                        shown.events.push_back(printf_string("standstill: road vectors up to %.3f px", r.vMax));
                    up_log(uw_event_line(sessions_, s, shown, 2 + (w2Frame_[0].view & 1)));
                }
                ++upWatch_.eventLines;
            }
            if (upWatch_.winFrames >= kUwLineEvery) {
                up_log(uw_summary_line(sessions_, upWatch_, true));
                uw_window_clear(upWatch_);
            }
        }
        UpWatchTake keep = t;
        upWatchReads_.erase(upWatchReads_.begin());
        if (upWatchFree_.size() < kUwFreeKept) {
            keep.frame = UINT64_MAX;
            upWatchFree_.push_back(keep);
        } else {
            up_watch_drop(keep);
        }
    }
}

// The session's end: the last reads (on the drawing thread), the summary, the standstill line, the verdict and its
// control; the resources released.
void W0::up_watch_end(ID3D11DeviceContext* context) {
    if (upSettings_.watch && upWatchSaid_) {
        up_watch_frame();
        if (context) up_watch_read(context, true);
        if (upWatch_.winFrames) up_log(uw_summary_line(sessions_, upWatch_, true));
        up_log(uw_summary_line(sessions_, upWatch_, false) +
               printf_string(
                   "; event lines %llu (at most %llu written); frames not watched: the cost window %llu, "
                   "read-backs lost %llu",
                   static_cast<unsigned long long>(upWatch_.eventLines), static_cast<unsigned long long>(kUwEventLines),
                   static_cast<unsigned long long>(upWatchQuiet_), static_cast<unsigned long long>(upWatchLost_)));
        up_log(uw_still_line(sessions_, upWatch_));
        bool pass = false;
        up_log(uw_gate_line(upWatch_, pass) + printf_string(" [session %u]", sessions_));
        up_log(uw_gate_control_line(upWatch_, pass) + printf_string(" [session %u]", sessions_));
    }
    up_watch_drop(upWatchNow_);
    for (UpWatchTake& t : upWatchReads_) up_watch_drop(t);
    for (UpWatchTake& t : upWatchFree_) up_watch_drop(t);
    upWatchReads_.clear();
    upWatchFree_.clear();
    upWatch_ = UwWatch();
    upWatchSaid_ = false;
    upWatchQuiet_ = upWatchLost_ = 0;
    upWatchOrder_.clear();
    upWatchOrderFrame_ = UINT64_MAX;
    upWatchPrevCall_ = UINT64_MAX;
}

// ---- The tone-map trial ----

// `src` (w x h) mapped into `in` (FP16): the frame's level measured first at its first view, so every view of a frame
// maps with one L.
bool W0::up_tm_forward(ID3D11DeviceContext* context, ID3D11ShaderResourceView* src, uint32_t w, uint32_t h, W4Img& in) {
    if (!src || !upMeasure_.tools(device_) ||
        !w4_image(in, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT) || !in.rtv)
        return false;
    if (upTmLevelFrame_ != current_) {
        const int32_t rect[4] = {0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h)};
        upMeasure_.tm_level(context, src, rect);
        upTmLevelFrame_ = current_;
        ++upTmFrames_;
        // (L per kUtLineEvery frames: the level buffer copied for a read-back, never waited for)
        if (upTmFrames_ % kUtLineEvery == 1 && !quiet_ && upTmReads_.size() < 4) {
            UpTmRead r;
            const D3D11_BUFFER_DESC sd = {8, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
            if (SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &r.staging)) && r.staging) {
                context->CopyResource(r.staging, upMeasure_.tm_level_buffer());
                r.frame = current_;
                upTmReads_.push_back(r);
            }
        }
    }
    ++upTmSame_;
    return upMeasure_.tm_map(context, false, src, in.rtv, w, h, static_cast<float>(kUtScale),
                             static_cast<float>(kUtCeiling), static_cast<float>(kUtFallback));
}

// The service's output `out` (w x h, in 0..1) mapped back into `target`, with the frame's L.
bool W0::up_tm_inverse(ID3D11DeviceContext* context, W4Img& out, ID3D11RenderTargetView* target, uint32_t w,
                       uint32_t h) {
    ID3D11ShaderResourceView* src = w4_view(out, DXGI_FORMAT_R16G16B16A16_FLOAT);
    const bool ok = src && target &&
                    upMeasure_.tm_map(context, true, src, target, w, h, static_cast<float>(kUtScale),
                                      static_cast<float>(kUtCeiling), static_cast<float>(kUtFallback));
    upTmInverses_ += ok ? 1 : 0;
    return ok;
}

void W0::up_tm_read(ID3D11DeviceContext* context, bool wait) {
    for (auto it = upTmReads_.begin(); it != upTmReads_.end();) {
        if (!wait && current_ < it->frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(it->staging, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && !wait && current_ < it->frame + kUwGiveUp) {
            ++it;
            continue;
        }
        if (hr == S_OK && m.pData) {
            float lv[2] = {};
            std::memcpy(lv, m.pData, sizeof(lv));
            context->Unmap(it->staging, 0);
            const double level = lv[1] > 0 ? (std::max)(static_cast<double>(lv[0]), 1e-4) : kUtFallback;
            up_log(printf_string(
                "ac upscale tonemap: session %u, frame %llu: L %.4f (the scene's slow log-average %.4f x %.2f); views "
                "mapped %llu, mapped back %llu, not mapped (shown as drawn) %llu; the level measured once in each of "
                "%llu frames, at the frame's first view (one L for every view of a frame)",
                sessions_, static_cast<unsigned long long>(it->frame), level * kUtScale, level, kUtScale,
                static_cast<unsigned long long>(upTmSame_), static_cast<unsigned long long>(upTmInverses_),
                static_cast<unsigned long long>(upTmFailed_), static_cast<unsigned long long>(upTmFrames_)));
        }
        drop(it->staging);
        it = upTmReads_.erase(it);
    }
}

}  // namespace acmod
