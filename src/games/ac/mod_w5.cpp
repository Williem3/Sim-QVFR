// Assetto Corsa's mod: W5 (mod_w5_logic.h), Sim-QVFR's own multi-view by instancing made ready for the headset beside
// NVIDIA's: the redraw of what instancing can't double, the census of the scene draws, the backend line, the A/B and the
// same-session fallback's test. Built with the SDK alone.
//
// On the game's render thread:
//  - each frame's start (w1_frame_begin -> w5_frame): the last frame's CPU time to its backend; with the A/B, the
//    backend of this frame's block (NVIDIA's two views off at a switch);
//  - before a scene draw (w1_before): doubled by the backend (counted), or, for a draw it can't double, marked for the
//    redraw (w5Pending_);
//  - after the draw went on (draw_call_after -> w5_redraw): the game's own call again with the game's state, for the
//    second view alone: one viewport mapping the eye onto the focus view (or the room, W1), a scissor on it (the game's
//    rasterizer state with the scissor on), its pixel shader's pixel-position twin; everything put back after.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "mod.hpp"
#include "mod_multi_view.hpp"

namespace acmod {

namespace {

template <class T> void drop(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

double w5_ms_since(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

bool w5_two_views(const SqvfrHost* h) {
    return h && h->size >= offsetof(SqvfrHost, nvapi_set_two_views) + sizeof(void*) && h->nvapi_set_two_views;
}

constexpr size_t kW5RasterMax = 64;
constexpr uint32_t kW5PixelSlot = 9;  // the pixel twins' constant buffer (mod_main.cpp's kPixelRemapSlot)

}  // namespace

// ---- The session ----

void W0::w5_session_start(bool instancedTwins, int32_t serviceBackend) {
    w5b_[0] = w5b_[1] = W5Backend();
    w5Census_ = w5CensusSince_ = W5Census();
    w5Left_ = W5LeftOut();
    w5Pending_ = W5Pending();
    w5Why_.clear();
    w5NvidiaThere_ = w5Ab_ = w5RefusedTest_ = w5FirstRedrawSaid_ = w5SwitchSaid_ = w5FailSaid_ = false;
    w5Switches_ = w5FellBackFrame_ = w5AfterFallBack_ = 0;
    w5LayoutSaid_ = 0;
    w5CpuMark_ = 0;
    w5SceneStart_ = 0;
    w5SceneCpuFrame_ = 0;
    std::memset(w5FrameNo_, 0xff, sizeof(w5FrameNo_));
    if (!w5Settings_.on || !w1Settings_.on)
        return;
    w5NvidiaThere_ = serviceBackend == SQVFR_MVS_BACKEND_NVAPI && w5_two_views(host_);
    w5Ab_ = w5Settings_.abFrames && w5NvidiaThere_ && instancedTwins;
    if (w5Ab_)
        w1Nvidia_ = true;  // (the first block: NVIDIA's)
    const char* service = serviceBackend == SQVFR_MVS_BACKEND_NVAPI       ? "NVIDIA's"
                          : serviceBackend == SQVFR_MVS_BACKEND_INSTANCED ? "instancing"
                                                                          : "none";
    if (w5Ab_)
        w5Why_ = printf_string("the A/B: ac_w5_ab_frames %u, NVIDIA's and instancing in turn", w5Settings_.abFrames);
    else if (w1Nvidia_)
        w5Why_ = "NVIDIA's two views and twins on this device, ac_w1_instancing 0";
    else if (instancedTwins && w1Settings_.instancing)
        w5Why_ = printf_string("ac_w1_instancing 1: instancing forced (NVIDIA's %s on this device)",
                               w5NvidiaThere_ ? "is there" : "isn't there either");
    else if (instancedTwins)
        w5Why_ = printf_string("NVIDIA's multi-view rendering isn't on this GPU or driver (the service's backend: %s)",
                               service);
    else
        w5Why_ = "no backend: no NVIDIA two views, no instanced twins (the device can't write the viewport index from a "
                 "vertex shader?)";
    if (w5Settings_.abFrames && !w5Ab_)
        w5Why_ += printf_string("; ac_w5_ab_frames %u ignored: %s", w5Settings_.abFrames,
                                !w5NvidiaThere_ ? "no NVIDIA's here" : "no instanced twins");
    log(printf_string(
        "W5 on (ac_w5 1, session %u): the backend %s because %s; instanced twins %s; the draws instancing can't double "
        "(indirect draws, DrawAuto, a geometry/hull/domain shader, a vertex shader without a twin, a per-instance layout "
        "without its twin) %s; every scene draw counted by kind and way, the ones left to the eye alone named (vertex "
        "shader, kind, why) and CHECKed; %s; %s",
        sessions_, w1Nvidia_ ? w5_backend_name(kW5Nvidia) : instancedTwins ? w5_backend_name(kW5Instancing) : "none",
        w5Why_.c_str(), instancedTwins ? "attached" : "NOT attached",
        w5Settings_.redraw ? "drawn again for the second view by the game's own call (ac_w5_redraw 1: one viewport mapping "
                             "the eye onto the focus view, a scissor on it, the pixel-position twin)"
                           : "left to the eye alone (ac_w5_redraw 0)",
        w5Ab_ ? printf_string("A/B: blocks of %u frames, NVIDIA's first (GPU, CPU and compares per backend)",
                              w5Settings_.abFrames)
                    .c_str()
              : "no A/B",
        w5Settings_.refuseAfter
            ? printf_string("the fallback test: NVIDIA's two views refused on purpose after %llu frames (ac_w5_refuse_after%s; "
                            "then instancing for the rest of the session%s)",
                            static_cast<unsigned long long>(w5Settings_.refuseAfter),
                            w5Ab_ ? printf_string(": in the session's frame %llu as the A/B counts them, the first NVIDIA's draws from then",
                                                  static_cast<unsigned long long>(w5_refusal_frame(
                                                      w5Settings_.refuseAfter, w5Settings_.abFrames)))
                                        .c_str()
                                  : "",
                            w5Ab_ ? ", the A/B stopped" : "")
                  .c_str()
            : "no fallback test"));
}

void W0::w5_release() {
    for (auto& [game, ours] : w5Raster_) {
        if (game)
            static_cast<ID3D11RasterizerState*>(game)->Release();
        drop(ours);
    }
    w5Raster_.clear();
    w5Pending_ = W5Pending();
}

int W0::w5_backend_of(uint64_t frame) const {
    const size_t i = static_cast<size_t>(frame % 1024);
    return w5FrameNo_[i] == frame ? static_cast<int>(w5FrameBk_[i]) : -1;
}

// ---- Per frame ----

void W0::w5_frame(ID3D11DeviceContext* context) {
    if (!w5Settings_.on || !w1Settings_.on)
        return;
    // The frame before: its CPU (W1's and W5's own, the scene parts' wall time) to its backend.
    if (w1c_.frames) {
        W5Backend& b = w5b_[w5FrameBackend_];
        b.cpuMs += w1c_.cpuMs - w5CpuMark_;
        ++b.frames;
        if (w5SceneCpuFrame_ > 0) {
            b.sceneCpuMs += w5SceneCpuFrame_;
            ++b.sceneCpuFrames;
        }
    }
    w5CpuMark_ = w1c_.cpuMs;
    w5SceneCpuFrame_ = 0;
    w5SceneStart_ = 0;
    // The A/B: this frame's block's backend (stops at a fallback).
    if (w5Ab_ && !w1FellBack_ && !quiet_) {  // (0.9.5: no switch in the quiet window)
        const bool nvidia = w5_ab_backend(w1c_.frames, w5Settings_.abFrames) == kW5Nvidia;
        if (nvidia != w1Nvidia_) {
            w1_views_off(context);
            w1Nvidia_ = nvidia;
            ++w5Switches_;
            if (!w5SwitchSaid_) {
                w5SwitchSaid_ = true;
                log(printf_string("W5 A/B (session %u, frame %llu): the first switch, to %s (then every %u frames; each "
                                  "switch counted)",
                                  sessions_, static_cast<unsigned long long>(current_), w5_backend_name(nvidia ? 0 : 1),
                                  w5Settings_.abFrames));
            }
        }
    }
    w5FrameBackend_ = w1Nvidia_ ? kW5Nvidia : kW5Instancing;
    const size_t i = static_cast<size_t>(current_ % 1024);
    w5FrameNo_[i] = current_;
    w5FrameBk_[i] = static_cast<uint8_t>(w5FrameBackend_);
}

void W0::w5_scene_cpu(bool start) {
    if (!w5Settings_.on)
        return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (start) {
        w5SceneStart_ = now.QuadPart;
        return;
    }
    if (!w5SceneStart_)
        return;
    LARGE_INTEGER from;
    from.QuadPart = w5SceneStart_;
    w5SceneCpuFrame_ += w5_ms_since(from);
    w5SceneStart_ = 0;
}

// ---- The draws ----

uint64_t W0::w5_vs_hash(ID3D11DeviceContext* context) {
    if (!w5Settings_.on)
        return 0;
    ID3D11VertexShader* vs = nullptr;
    context->VSGetShader(&vs, nullptr, nullptr);
    if (!vs)
        return 0;
    const VsInfo& info = vs_info(vs);
    const uint64_t h = info.identified ? info.hash : 0;
    vs->Release();
    return h;
}

void W0::w5_count(ID3D11DeviceContext* context, int32_t entry, W5Way way, W1Skip why) {
    if (!w5Settings_.on)
        return;
    W5Backend& b = w5b_[w1Nvidia_ ? kW5Nvidia : kW5Instancing];
    ++b.sceneDraws;
    if (way == W5Way::Doubled)
        ++b.doubled;
    else if (way == W5Way::Redrawn) {
        ++b.redrawn;
        if (static_cast<uint32_t>(why) < static_cast<uint32_t>(W1Skip::Count))
            ++b.redrawnWhy[static_cast<uint32_t>(why)];
    } else
        ++b.eyeAlone;
    w5Census_.add(entry, way);
    w5CensusSince_.add(entry, way);
    if (way == W5Way::EyeAlone) {
        w5Left_.add(w5Pending_.on ? w5Pending_.vs : w5_vs_hash(context), entry, why);
        if (w1FellBack_ && w5EyeAloneFrame_ != current_) {  // (0.9.5: the refusal's gate: frames with a hole after it)
            w5EyeAloneFrame_ = current_;
            ++w5EyeAloneAfter_;
        }
    }
    else if (w1FellBack_)
        ++w5AfterFallBack_;
}

bool W0::w5_redraw_wanted(W1Skip why) const {
    return w5Settings_.on && w5Settings_.redraw && w5_redrawable(why);
}

ID3D11RasterizerState* W0::w5_scissor_state(ID3D11RasterizerState* game) {
    for (auto& [g, ours] : w5Raster_)
        if (g == game)
            return ours;
    if (w5Raster_.size() >= kW5RasterMax || !device_)
        return nullptr;
    ID3D11RasterizerState* ours = nullptr;
    ID3D11RasterizerState1* game1 = nullptr;
    ID3D11Device1* device1 = nullptr;
    if (game && SUCCEEDED(game->QueryInterface(__uuidof(ID3D11RasterizerState1), reinterpret_cast<void**>(&game1))) &&
        game1 && SUCCEEDED(device_->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&device1))) &&
        device1) {
        D3D11_RASTERIZER_DESC1 d = {};
        game1->GetDesc1(&d);
        d.ScissorEnable = TRUE;
        ID3D11RasterizerState1* made = nullptr;
        if (SUCCEEDED(device1->CreateRasterizerState1(&d, &made)) && made)
            ours = made;
    }
    drop(game1);
    drop(device1);
    if (!ours) {
        D3D11_RASTERIZER_DESC d = {};
        if (game) {
            game->GetDesc(&d);
        } else {
            d.FillMode = D3D11_FILL_SOLID;
            d.CullMode = D3D11_CULL_BACK;
            d.DepthClipEnable = TRUE;
        }
        d.ScissorEnable = TRUE;
        if (FAILED(device_->CreateRasterizerState(&d, &ours)))
            ours = nullptr;
    }
    if (!ours)
        return nullptr;
    if (game)
        game->AddRef();  // (held: its address can't name another state while cached)
    w5Raster_.emplace_back(game, ours);
    return ours;
}

void W0::w5_redraw(ID3D11DeviceContext* context, const SqvfrDrawCall* call) {
    const W5Pending p = w5Pending_;
    w5Pending_ = W5Pending();
    if (!p.on)
        return;
    // (0.9.7: timed only with ac_checks: a player's launch has no timers per draw)
    const bool timed = settings_.checks;
    LARGE_INTEGER t0 = {};
    if (timed)
        QueryPerformanceCounter(&t0);
    const auto done = [&](W5Way way, const char* failure) {
        if (way == W5Way::Redrawn) {
            ++w1c_.doubled;
            ++w1Since_.doubled;
        } else {
            ++w1c_.skips[static_cast<uint32_t>(p.why)];
            ++w1Since_.skips[static_cast<uint32_t>(p.why)];
        }
        // (counted against the backend that saw the draw)
        const bool nvidia = w1Nvidia_;
        w1Nvidia_ = p.backend == kW5Nvidia;
        w5Pending_ = p;  // (w5_count names its vertex shader)
        w5_count(context, p.entry, way, p.why);
        w5Pending_ = W5Pending();
        w1Nvidia_ = nvidia;
        if (failure && !w5FailSaid_) {
            w5FailSaid_ = true;
            log(printf_string("W5 (session %u, frame %llu): a scene draw (%s, %s) couldn't be redrawn for the second view: "
                              "%s; the eye alone (counted in the verdict; said once)",
                              sessions_, static_cast<unsigned long long>(current_), w5_kind_name(w5_kind(p.entry)),
                              w1_skip_name(p.why), failure));
        }
        const double ms = (timed ? w5_ms_since(t0) : 0.0);
        w1c_.cpuMs += ms;
        w1Since_.cpuMs += ms;
    };
    if (!call || call->size < offsetof(SqvfrDrawCall, indirectOffset) + sizeof(call->indirectOffset) ||
        call->entry != p.entry)
        return done(W5Way::EyeAlone, "the draw's arguments weren't handed over");
    const int e = tracker_.eye();
    {
        // A second call would write a stream-output buffer or a UAV twice (appending, counting): left alone.
        ID3D11Buffer* so = nullptr;
        context->SOGetTargets(1, &so);
        ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
        context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs);
        bool uav = false;
        for (ID3D11UnorderedAccessView*& u : uavs) {
            uav = uav || u;
            drop(u);
        }
        const bool streamOut = so != nullptr;
        drop(so);
        if (streamOut || uav)
            return done(W5Way::EyeAlone, streamOut ? "a stream-output target bound (a second call would write it twice)"
                                                   : "a UAV bound to the pixel shader (a second call would write it twice)");
    }
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&nv, vps);
    if (nv != 1)
        return done(W5Way::EyeAlone, "not one viewport");
    const float vp[4] = {vps[0].TopLeftX, vps[0].TopLeftY, vps[0].Width, vps[0].Height};
    float from[4], to[4];
    long clip[4];
    if (w2Settings_.on) {
        if (e < 0 || e > 1 || !w2Frame_[e].valid)
            return done(W5Way::EyeAlone, "no focus view geometry for this eye");
        const W2Eye& g = w2Frame_[e];
        const float f[4] = {g.f.x, g.f.y, g.f.w, g.f.h}, fv[4] = {g.fv.x, g.fv.y, g.fv.w, g.fv.h};
        std::memcpy(from, f, sizeof(from));
        std::memcpy(to, fv, sizeof(to));
        clip[0] = static_cast<long>(std::floor(g.fv.x));
        clip[1] = static_cast<long>(std::floor(g.fv.y));
        clip[2] = static_cast<long>(std::ceil(g.fv.x + g.fv.w));
        clip[3] = static_cast<long>(std::ceil(g.fv.y + g.fv.h));
    } else {
        const float a = static_cast<float>(w1AskedW_), h = static_cast<float>(w1H_);
        const float f[4] = {0, 0, a, h}, r[4] = {a, 0, a, h};
        std::memcpy(from, f, sizeof(from));
        std::memcpy(to, r, sizeof(to));
        clip[0] = static_cast<long>(w1AskedW_);
        clip[1] = 0;
        clip[2] = static_cast<long>(w1RealW_);
        clip[3] = static_cast<long>(w1H_);
    }
    float v1[4];
    if (!w5_view1_viewport(vp, from, to, v1))
        return done(W5Way::EyeAlone, "the second view's viewport is outside Direct3D 11's bounds");
    ID3D11RasterizerState* game = nullptr;
    context->RSGetState(&game);
    D3D11_RASTERIZER_DESC rd = {};
    if (game)
        game->GetDesc(&rd);
    D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT ns = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&ns, sc);
    long rect[4] = {clip[0], clip[1], clip[2], clip[3]};
    bool visible = true;
    if (rd.ScissorEnable && ns >= 1) {
        // The game's own scissor, moved onto the second view, then cut to it.
        const long r0[4] = {sc[0].left, sc[0].top, sc[0].right, sc[0].bottom};
        long r1[4] = {};
        if (w2Settings_.on)
            w2_scissor(r0, w2Frame_[e].f, w2Frame_[e].fv, r1);
        else
            w1_shift_rect(r0, w1AskedW_, r1);
        visible = w5_clip_rect(r1, clip);
        std::memcpy(rect, r1, sizeof(rect));
    }
    if (!visible) {  // (its scissor keeps it off the second view: nothing to draw there)
        drop(game);
        return done(W5Way::Redrawn, nullptr);
    }
    ID3D11RasterizerState* ours = w5_scissor_state(game);
    if (!ours || (!w2Settings_.on && !w1_buffers())) {
        drop(game);
        return done(W5Way::EyeAlone, "W5's rasterizer state (the game's with the scissor on) couldn't be made");
    }
    W1Saved s;
    w1_pixel(context, s);  // its pixel-position twin, the second view's pixels read as the eye's
    const D3D11_VIEWPORT one = {v1[0], v1[1], v1[2], v1[3], vps[0].MinDepth, vps[0].MaxDepth};
    const D3D11_RECT r = {rect[0], rect[1], rect[2], rect[3]};
    context->RSSetState(ours);
    context->RSSetViewports(1, &one);
    context->RSSetScissorRects(1, &r);
    bool drawn = true;
    switch (p.entry) {
        case SQVFR_D3D11_DRAW_INDEXED: context->DrawIndexed(call->count, call->start, call->baseVertex); break;
        case SQVFR_D3D11_DRAW: context->Draw(call->count, call->start); break;
        case SQVFR_D3D11_DRAW_INDEXED_INSTANCED:
            context->DrawIndexedInstanced(call->count, call->instances, call->start, call->baseVertex, call->startInstance);
            break;
        case SQVFR_D3D11_DRAW_INSTANCED:
            context->DrawInstanced(call->count, call->instances, call->start, call->startInstance);
            break;
        case SQVFR_D3D11_DRAW_INDEXED_INSTANCED_INDIRECT:
            if (call->indirect)
                context->DrawIndexedInstancedIndirect(static_cast<ID3D11Buffer*>(call->indirect), call->indirectOffset);
            else
                drawn = false;
            break;
        case SQVFR_D3D11_DRAW_INSTANCED_INDIRECT:
            if (call->indirect)
                context->DrawInstancedIndirect(static_cast<ID3D11Buffer*>(call->indirect), call->indirectOffset);
            else
                drawn = false;
            break;
        case SQVFR_D3D11_DRAW_AUTO: context->DrawAuto(); break;
        default: drawn = false; break;
    }
    // The game's state as it was.
    context->RSSetState(game);
    context->RSSetViewports(nv, vps);
    context->RSSetScissorRects(ns, ns ? sc : nullptr);
    if (s.ps) {
        context->PSSetShader(s.psShader, s.psInstances, s.psInstanceCount);
        context->PSSetConstantBuffers(kW5PixelSlot, 1, &s.psCb);
    }
    drop(s.psShader);
    for (uint32_t i = 0; i < s.psInstanceCount && i < 16; ++i)
        drop(s.psInstances[i]);
    drop(s.psCb);
    drop(game);
    if (!drawn)
        return done(W5Way::EyeAlone, "a draw kind W5 can't issue again");
    if (!w5FirstRedrawSaid_) {
        w5FirstRedrawSaid_ = true;
        log(printf_string("W5 (session %u, frame %llu): the first redrawn draw: eye %d, %s (%s, vertex shader %s), the "
                          "second view drawn by the game's own call again: viewport %g,%g %gx%g (the game's %g,%g %gx%g "
                          "mapped onto %s), scissor %ld,%ld..%ld,%ld, its pixel shader %s",
                          sessions_, static_cast<unsigned long long>(current_), e, w5_kind_name(w5_kind(p.entry)),
                          w1_skip_name(p.why), p.vs ? w4_name_of(p.vs).c_str() : "?", v1[0], v1[1], v1[2], v1[3], vp[0],
                          vp[1], vp[2], vp[3], w2Settings_.on ? "the focus view" : "the room", rect[0], rect[1], rect[2],
                          rect[3], s.ps ? "by its pixel-position twin" : "as it is"));
    }
    done(W5Way::Redrawn, nullptr);
}

// ---- The compares, the summary, the verdict ----

void W0::w5_compare(uint64_t frame, bool ok) {
    if (!w5Settings_.on)
        return;
    const int b = w5_backend_of(frame);
    if (b != kW5Nvidia && b != kW5Instancing)
        return;
    (ok ? w5b_[b].comparePass : w5b_[b].compareFail) += 1;
}

W5Tally W0::w5_tally() const {
    W5Tally t;
    t.backend = w1Nvidia_ ? kW5Nvidia : kW5Instancing;
    t.why = w5Why_;
    t.nvidiaThere = w5NvidiaThere_;
    t.instancedThere = w1InstancedTwins_;
    t.ab = w5Ab_;
    t.abFrames = w5Settings_.abFrames;
    t.switches = w5Switches_;
    t.refuseTest = w5Settings_.refuseAfter != 0;
    t.refuseAfter = w5Settings_.refuseAfter;
    t.fellBack = w1FellBack_;
    t.fellBackFrame = w5FellBackFrame_;
    t.afterFallBack = w5AfterFallBack_;
    t.redraw = w5Settings_.redraw;
    t.b[0] = w5b_[0];
    t.b[1] = w5b_[1];
    t.census = w5Census_;
    t.left = w5Left_;
    t.frames = w1c_.frames;
    t.comparesWanted = w2Settings_.on && w3Settings_.on;
    const LayoutProbe::Counts& c = layoutProbe_.counts();
    t.layouts = w5_layouts_text(c.probes, c.perVertex, c.perInstance, c.readsNothing, c.noEcho, c.failed,
                                layoutProbe_.known());
    return t;
}

// 0.8.1: each layout measure that came back (the first 24 a session said one by one).
void W0::w5_layout_news() {
    std::vector<LayoutProbe::News>& news = layoutProbe_.news();
    for (const LayoutProbe::News& n : news) {
        if (w5LayoutSaid_++ >= 24)
            break;
        char name[17] = "?";
        if (n.vs)
            sqvfr::multi_view_shader_name(n.vs, name);
        const char* what = "";
        switch (n.kind) {
            case LayoutProbe::Kind::PerVertex:
                what = n.stride ? "per-vertex (its input echo the same at instances 0, 1 and 65537): doubled as it is"
                                : "the shader reads nothing from its layout: doubled as it is";
                break;
            case LayoutProbe::Kind::PerInstance:
                what = "PER-INSTANCE data read (its input echo differs between instances): redrawn (no twin can be made "
                       "without the layout's description)";
                break;
            case LayoutProbe::Kind::NoEcho:
                what = "the shader carries no input echo (made before the device was seen, or no echo could be made): "
                       "redrawn";
                break;
            case LayoutProbe::Kind::Failed: what = "the probe drew nothing (3 vertices streamed out wanted): redrawn"; break;
            default: what = "?"; break;
        }
        log(printf_string("W5 layout (session %u, frame %llu): input layout %p (made before the device was seen) with "
                          "vertex shader %s: %s",
                          sessions_, static_cast<unsigned long long>(current_), n.layout, name, what));
    }
    news.clear();
}

void W0::w5_summary(uint64_t frames) {
    if (!w5Settings_.on || !w1Settings_.on)
        return;
    log(printf_string("summary frame %llu: W5: the backend now %s%s; since the last summary, scene draws by kind: %s; "
                      "so far: %s; %s; eye alone so far: %s",
                      static_cast<unsigned long long>(current_), w5_backend_name(w1Nvidia_ ? kW5Nvidia : kW5Instancing),
                      w1FellBack_ ? " (NVIDIA's refused: fell back)" : "", w5CensusSince_.text(frames).c_str(),
                      w5_backend_text(w5b_[0], "NVIDIA's").c_str(), w5_backend_text(w5b_[1], "instancing").c_str(),
                      w5Left_.text(w1c_.frames).c_str()));
    w5CensusSince_ = W5Census();
    // The verdict so far at each summary (the session's end may never be logged when the game is closed hard).
    if (w1c_.frames > 600) {
        bool pass = false;
        log(w5_verdict(w5_tally(), pass) + " [so far]");
    }
}

}  // namespace acmod
