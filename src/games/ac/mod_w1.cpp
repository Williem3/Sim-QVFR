// Assetto Corsa's mod: W1 (mod_w1_logic.h), the second view drawn into the room beside each eye in the widened
// multisampled scene targets, with the eye's own camera. Built with the SDK alone: the twins are the multi-view
// service's (mod_multi_view.hpp), the draws the game's own as the core's D3D11 hooks hand them over.
//
// A scene draw (an eye's scene part, every bound target widened alike) is drawn with:
//  - its vertex shader's twin: NVIDIA's (kMultiViewTwin, with NVIDIA's two views on: NVAPI's single-pass stereo with
//    independent viewport masks) or the instanced one (kMultiViewInstancedTwin: the draw drawn by W1 in the game's place
//    with twice its instances, a per-instance input layout swapped for its twin), reading the identity remap at vertex
//    slot 8: the second view's clip position is the eye's own;
//  - two viewports: the game's, and the game's moved right by the eye's asked width (the room starts there), and the
//    game's scissor rects the same way (two of each; none when the game set none);
//  - its pixel shader's pixel-position twin when it reads SV_Position (kMultiViewPixelPositionTwin at pixel slot 9, the
//    room's pixels read as the eye's pixel askedW to their left: screen-space effects, soft particles, dithering
//    compute as the eye's would there);
// and everything put back right after the draw (on_draw_after). NVIDIA's two views stay on across a run of doubled
// draws and go off at the next other draw, target bind, clear, copy, resolve, ClearState, ExecuteCommandList or frame
// (ac_w1_views_per_draw=1: off after each doubled draw). The game's clears are of whole views: the room is cleared with
// the eye. Nothing the game reads from the eye's part changes (view 0 is the game's draw as it was).
//
// Self-checks: at each eye's post's first draw (its scene part over) on the compare frames (every 150th scene frame of a
// session, both eyes), the room against the eye's part (compare_regions: the scene colour resolved; the depth's sample 0
// as linear-depth grey drawn into two textures of W1's own) must match: same camera, same pixels. Counted per draw: the
// doubled draws, and why the others were drawn into the eye alone. GPU: the eyes' scene parts timed every 10th frame,
// every other one of those without the second view (ac_w1_ab); CPU: W1's own observer time. ac_save: eye 0's scene
// colour saved whole (its part and the room side by side) at the ac_probe_at frames.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <algorithm>
#include <cstring>

#include "mod.hpp"
#include "mod_multi_view.hpp"

namespace acmod {

namespace {

constexpr uint32_t kVertexSlot = 8, kPixelSlot = 9;  // mod_main.cpp's kVertexRemapSlot / kPixelRemapSlot
constexpr uint64_t kTimeEvery = 10;                  // a frame in 10 has its eyes' scene parts timed
constexpr size_t kTimingsMax = 8;
constexpr uint32_t kRefusedSaidMax = 16;
constexpr uint64_t kGpuGiveUp = 120;                 // frames a timing is waited for

// The compares' tags (compare_result takes them back by tag).
constexpr const char* kColourTag[2] = {"ac W1 room vs eye 0 scene colour", "ac W1 room vs eye 1 scene colour"};
constexpr const char* kDepthTag[2] = {"ac W1 room vs eye 0 depth", "ac W1 room vs eye 1 depth"};

template <class T> void drop(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

double since_ms(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

uint64_t service_count(const SqvfrHost* h, int32_t what) {
    return h && h->size >= offsetof(SqvfrHost, multi_view_shaders_count) + sizeof(void*) && h->multi_view_shaders_count
               ? h->multi_view_shaders_count(what)
               : 0;
}

bool has_two_views(const SqvfrHost* h) {
    return h && h->size >= offsetof(SqvfrHost, nvapi_set_two_views) + sizeof(void*) && h->nvapi_set_two_views;
}

// The depth as grey for the compare: sample 0 of the multisampled depth at the pixel, moved right by k.x (0: the eye's
// part, the asked width: the room), as linear depth z (near k.y, far k.z) mapped to z / (z + 4) (metres: the cockpit dark,
// the track light).
constexpr char kW1Shaders[] = R"(
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
Texture2DMS<float> ms : register(t0);
cbuffer K : register(b0) { float4 k; };
float4 DepthGrey(float4 p : SV_Position) : SV_Target {
    float d = ms.Load(int2(p.xy) + int2(int(k.x), 0), 0);
    float z = k.y * k.z / max(k.z - d * (k.z - k.y), 1e-6);
    float g = z / (z + 4);
    return float4(g, g, g, 1);
}
)";

}  // namespace

// ---- The session ----

void W0::w1_session_start() {
    w1c_ = w1Since_ = W1Counts();
    w1Colour_ = w1Depth_ = W1Compares();
    w1VerdictSaid_ = false;
    w1RefusedSaid_.clear();
    w1PostEye_ = -1;
    w1Draw_ = false;  // (w1ViewsOn_ kept: two views left on are turned off at the next call observed)
    w1Bindable_ = w1Widened_ = false;
    w1OffFrame_ = w1Timed_ = w1CompareFrame_ = w1SaveFrame_ = false;
    w1FellBack_ = w1NoBackendSaid_ = w1FirstSaid_ = false;
    w1Timing_ = nullptr;
    w1ComparesQueued_ = 0;
    if (!w1Settings_.on) {
        w1Nvidia_ = false;
        return;
    }
    const int32_t backend = host_ && host_->size >= offsetof(SqvfrHost, multi_view_shaders_backend) + sizeof(void*) &&
                                    host_->multi_view_shaders_backend
                                ? host_->multi_view_shaders_backend()
                                : SQVFR_MVS_BACKEND_NONE;
    w1Nvidia_ = !w1Settings_.instancing && backend == SQVFR_MVS_BACKEND_NVAPI && has_two_views(host_);
    const bool instancedTwins = service_count(host_, SQVFR_MVS_COUNT_INSTANCED) != 0;
    w1InstancedTwins_ = instancedTwins;
    log(printf_string(
        "W1 on (ac_w1 1, session %u): every scene draw into the widened targets also draws a second view into the room "
        "beside the eye (viewport 1 = the game's moved right by the eye's asked width, scissors alike), the EYE'S OWN "
        "camera (the twins' remap the identity: the room shows the eye from its left edge on, pixel for pixel); backend %s "
        "(the service's: %s; instanced twins %s; ac_w1_instancing %d); pixel shaders that read SV_Position drawn by their "
        "pixel-position twin (the room's pixels read as the eye's)%s; NVIDIA's two views %s; A/B frames without it %s "
        "(ac_w1_ab); the room compared with the eye's part every %u scene frames (both eyes, colour and depth)",
        sessions_,
        w1Nvidia_ ? "NVIDIA's multi-view rendering"
        : instancedTwins ? "instancing"
                         : "NONE (no twins on this device: the session runs as W0)",
        backend == SQVFR_MVS_BACKEND_NVAPI ? "NVIDIA" : backend == SQVFR_MVS_BACKEND_INSTANCED ? "instancing" : "none",
        instancedTwins ? "attached" : "not attached", w1Settings_.instancing ? 1 : 0,
        w1Settings_.pixelTwins ? "" : " - NOT: ac_w1_pixel_twins 0, the game's own (the compares must fail where they matter)",
        w1Settings_.viewsPerDraw ? "on and off around each doubled draw (ac_w1_views_per_draw 1)"
                                 : "kept on across a run of doubled draws",
        w1Settings_.ab ? "every 20th frame" : "none", w1Settings_.compareEvery));
    w5_session_start(instancedTwins, backend);
}

void W0::w1_release() {
    for (W1Timing& t : w1Timings_) {
        drop(t.disjoint);
        for (ID3D11Query*& q : t.ts)
            drop(q);
    }
    w1Timings_.clear();
    w1Timing_ = nullptr;
    drop(w1RemapCb_);
    drop(w1PixelCb_);
    std::memset(w1PixelFor_, 0, sizeof(w1PixelFor_));
    drop(w1DepthPs_);
    drop(w1DepthCb_);
    for (int i = 0; i < 2; ++i) {
        drop(w1GreyRtv_[i]);
        drop(w1Grey_[i]);
    }
    w1GreyW_ = w1GreyH_ = 0;
    w1ToolsTried_ = false;
}

void W0::w1_session_end() {
    // Off the render thread maybe: no D3D11 call here. A draw can't be in flight (the core waited the observers out).
    if (w1Draw_) {
        W1Saved& s = w1Saved_;
        drop(s.vs);
        for (uint32_t i = 0; i < s.vsInstanceCount && i < 16; ++i)
            drop(s.vsInstances[i]);
        drop(s.vsCb);
        drop(s.psShader);
        for (uint32_t i = 0; i < s.psInstanceCount && i < 16; ++i)
            drop(s.psInstances[i]);
        drop(s.psCb);
        drop(s.layout);
        s = W1Saved();
        w1Draw_ = false;
    }
    if (w1ViewsOn_)
        log("W1: NVIDIA's two views were on at the session's end (a scene part cut short): turned off at the next call "
            "observed");
    uint64_t skipped = 0;
    for (uint64_t k : w1c_.skips)
        skipped += k;
    if (settings_.checks && w5Settings_.on && w1Settings_.on && w1c_.frames) {
        bool w5Pass = false;
        log(w5_verdict(w5_tally(), w5Pass) + " [at the session's end]");
    }
    w5_release();
    layoutProbe_.release();  // (its counts were said in the verdict above)
    if (!settings_.checks) {
        // (0.9.0: the verdicts only with ac_checks; the health line says the session's end)
    } else if (w1Settings_.on && !w2Settings_.on && w1c_.frames && (w1c_.sceneDraws || skipped)) {
        bool pass = false;
        log(w1_verdict(w1_tally(), pass) + " [at the session's end]");
    } else if (w1Settings_.on && w1c_.frames) {
        log(printf_string("W1 (session %u): no scene draw into widened targets this session (%s): nothing to say",
                          sessions_, settings_.widen ? "nothing widened" : "ac_widen 0"));
    }
    w1_release();
}

// ---- Per frame ----

void W0::w1_frame_begin(ID3D11DeviceContext* context) {
    w1PostEye_ = -1;
    if (!w1Settings_.on)
        return;
    if (w1Timing_) {  // the frame before's: its disjoint query ended
        if (!w1Timing_->ended) {
            context->End(w1Timing_->disjoint);
            w1Timing_->ended = true;
        }
        w1Timing_ = nullptr;
    }
    if (!w1Timings_.empty())
        w1_read_timings(context);
    if (!quiet_)
        w1_collect(context);
    w5_frame(context);  // (W5: the frame's backend, the A/B's switch, the last frame's CPU per backend)
    if (w5Settings_.on) {
        layoutProbe_.poll(context);  // (0.8.1: the layout measures back on the GPU, never waited for)
        w5_layout_news();
    }
    const uint64_t sceneFrame = counts_.sceneFrames + 1;  // the session's scene frame this one is (when it has eyes)
    const uint32_t every = std::max(1u, w1Settings_.compareEvery);
    w1CompareFrame_ = settings_.checks && !quiet_ && sceneFrame % every == every / 2;  // (0.9.0: only with ac_checks)
    w1SaveFrame_ = settings_.save && !quiet_ &&
                   std::find(saveAt_.begin(), saveAt_.end(), sceneFramesTotal_ + 1) != saveAt_.end();
    w1Timed_ = settings_.checks && current_ % kTimeEvery == 0;  // (0.9.0: the GPU timings only with ac_checks)
    // W2 (the headset shows the focus view): a frame in 600 without the second view, its focus picture the frame
    // before's (ac_w2_ab); W1 alone: every 20th frame (ac_w1_ab).
    w1OffFrame_ = !quiet_ && w2Settings_.on ? w2Settings_.ab && w1Timed_ && (current_ / kTimeEvery) % 60 == 59 && !w1CompareFrame_ &&
                                       !w1SaveFrame_
                                 : w1Settings_.ab && w1Timed_ && (current_ / kTimeEvery) % 2 == 1 && !w1CompareFrame_ &&
                                       !w1SaveFrame_;
    ++w1c_.frames;
    ++w1Since_.frames;
    if (!w1Timed_ || !device_)
        return;
    // A free timing (or a new one).
    W1Timing* t = nullptr;
    for (W1Timing& x : w1Timings_)
        if (!x.busy) {
            t = &x;
            break;
        }
    if (!t && w1Timings_.size() < kTimingsMax) {
        W1Timing n;
        D3D11_QUERY_DESC dq = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, tq = {D3D11_QUERY_TIMESTAMP, 0};
        bool ok = SUCCEEDED(device_->CreateQuery(&dq, &n.disjoint));
        for (ID3D11Query*& q : n.ts)
            ok = ok && SUCCEEDED(device_->CreateQuery(&tq, &q));
        if (!ok) {
            drop(n.disjoint);
            for (ID3D11Query*& q : n.ts)
                drop(q);
            return;
        }
        w1Timings_.push_back(n);
        t = &w1Timings_.back();
    }
    if (!t)
        return;
    t->busy = true;
    t->ended = false;
    t->frame = current_;
    t->on = !w1OffFrame_;
    t->backend = w1Nvidia_ ? kW5Nvidia : kW5Instancing;
    std::memset(t->stamped, 0, sizeof(t->stamped));
    context->Begin(t->disjoint);
    w1Timing_ = t;
}

void W0::w1_stamp(ID3D11DeviceContext* context, int slot) {
    if (!w1Timing_ || slot < 0 || slot > 17 || w1Timing_->stamped[slot])
        return;
    context->End(w1Timing_->ts[slot]);
    w1Timing_->stamped[slot] = true;
}

void W0::w1_eye_start(ID3D11DeviceContext* context) {
    if (!w1Settings_.on)
        return;
    const int e = tracker_.eye();
    if (e == 0 || e == 1) {
        w1_stamp(context, e * 2);
        w5_scene_cpu(true);
    }
}

void W0::w1_read_timings(ID3D11DeviceContext* context) {
    for (W1Timing& t : w1Timings_) {
        if (!t.busy || !t.ended)
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        const HRESULT hr = context->GetData(t.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_FALSE && current_ < t.frame + kGpuGiveUp)
            continue;
        bool all = hr == S_OK && !dj.Disjoint && dj.Frequency;
        uint64_t ts[4] = {};
        for (int i = 0; i < 4 && all; ++i)
            all = t.stamped[i] &&
                  context->GetData(t.ts[i], &ts[i], sizeof(ts[i]), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        // W2: the snapshots (stamps 4-7) and the atlas's work (8-9), where stamped.
        if (hr == S_OK && !dj.Disjoint && dj.Frequency && t.stamped[8] && t.stamped[9]) {
            uint64_t w[10] = {};
            bool got = true;
            for (int i = 4; i < 10 && got; ++i)
                got = !t.stamped[i] ||
                      context->GetData(t.ts[i], &w[i], sizeof(w[i]), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
            if (got) {
                uint64_t sum = w[9] >= w[8] ? w[9] - w[8] : 0;
                for (int i = 4; i < 8; i += 2)
                    if (t.stamped[i] && t.stamped[i + 1] && w[i + 1] >= w[i])
                        sum += w[i + 1] - w[i];
                const double ms = static_cast<double>(sum) * 1000.0 / static_cast<double>(dj.Frequency);
                w2c_.gpuTransfer += ms;
                ++w2c_.gpuTransferFrames;
                w2Since_.gpuTransfer += ms;
                ++w2Since_.gpuTransferFrames;
            }
        }
        // W4: each eye's tone pass's probe and replays (10 + 4e, 11 + 4e) and its final's (12 + 4e, 13 + 4e), where stamped.
        if (hr == S_OK && !dj.Disjoint && dj.Frequency) {
            uint64_t sum = 0;
            bool any = false;
            for (int i = 10; i < 18; i += 2) {
                uint64_t a = 0, b = 0;
                if (t.stamped[i] && t.stamped[i + 1] &&
                    context->GetData(t.ts[i], &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    context->GetData(t.ts[i + 1], &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && b >= a) {
                    sum += b - a;
                    any = true;
                }
            }
            if (any) {
                const double ms = static_cast<double>(sum) * 1000.0 / static_cast<double>(dj.Frequency);
                w4c_.gpuMs += ms;
                ++w4c_.gpuFrames;
                w4Since_.gpuMs += ms;
                ++w4Since_.gpuFrames;
            }
        }
        if (all && ts[1] >= ts[0] && ts[3] >= ts[2]) {
            const double ms = static_cast<double>((ts[1] - ts[0]) + (ts[3] - ts[2])) * 1000.0 /
                              static_cast<double>(dj.Frequency);
            if (t.on && (t.backend == kW5Nvidia || t.backend == kW5Instancing)) {
                w5b_[t.backend].gpuMs += ms;
                ++w5b_[t.backend].gpuFrames;
            }
            for (W1Counts* c : {&w1c_, &w1Since_}) {
                if (t.on) {
                    c->gpuOn += ms;
                    ++c->gpuOnFrames;
                } else {
                    c->gpuOff += ms;
                    ++c->gpuOffFrames;
                }
            }
        }
        t.busy = false;
    }
}

// ---- The targets, the draws ----

void W0::w1_targets(uint32_t count, void* const* rtvs, void* dsv, BindKind kind) {
    w1Bindable_ = w1Widened_ = false;
    if (!w1Settings_.on || (kind != BindKind::Scene && kind != BindKind::SceneLike))
        return;
    bool any = false, alike = true;
    uint32_t askedW = 0, realW = 0, h = 0;
    for (uint32_t i = 0; i <= count && i < 9 && alike; ++i) {
        void* view = i < count && rtvs ? rtvs[i] : (i == count ? dsv : nullptr);
        if (!view)
            continue;
        ID3D11Resource* res = nullptr;
        static_cast<ID3D11View*>(view)->GetResource(&res);
        const Widened w = widened_of(res);
        drop(res);
        if (!w.widened) {
            alike = false;
            break;
        }
        if (!any) {
            any = true;
            askedW = w.askedW;
            realW = w.w;
            h = w.askedH;
        } else if (w.askedW != askedW || w.w != realW || w.askedH != h) {
            alike = false;
        }
    }
    w1Widened_ = any && alike && realW > askedW;
    w1Bindable_ = w1Widened_;
    if (w1Widened_) {
        w1AskedW_ = askedW;
        w1RealW_ = realW;
        w1H_ = h;
    }
}

bool W0::w1_candidate() const {
    return w1Settings_.on && w1Widened_ && !gaveUp_.load(std::memory_order_relaxed) && tracker_.phase() == Phase::Scene &&
           tracker_.eye() >= 0;  // (0.9.0: none once QVFR is given up for the session)
}

bool W0::w1_views_on(ID3D11DeviceContext* context) {
    if (w1ViewsOn_)
        return true;
    // W5's fallback test (ac_w5_refuse_after): NVIDIA's two views "refused" at the first doubled draw past that frame.
    if (w5Settings_.on && w5Settings_.refuseAfter && w1c_.frames > w5Settings_.refuseAfter && !quiet_) {
        w5RefusedTest_ = true;
        return false;
    }
    if (!has_two_views(host_) || host_->nvapi_set_two_views(context, 1, 1, 0) != 0)
        return false;
    w1ViewsOn_ = true;
    ++w1c_.toggles;
    ++w1Since_.toggles;
    return true;
}

void W0::w1_views_off(ID3D11DeviceContext* context) {
    if (!w1ViewsOn_ || !context)
        return;
    host_->nvapi_set_two_views(context, 0, 1, 0);
    w1ViewsOn_ = false;
    ++w1c_.toggles;
    ++w1Since_.toggles;
}

void W0::on_execute(void* c) { w1_views_off(static_cast<ID3D11DeviceContext*>(c)); }

bool W0::w1_buffers() {
    if (!device_)
        return false;
    if (!w1RemapCb_) {
        const sqvfr::MultiViewRemap identity;  // a 1, b 0, c 1, d 0: the eye's own clip position
        D3D11_BUFFER_DESC bd = {sizeof(identity), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA init = {&identity, 0, 0};
        if (FAILED(device_->CreateBuffer(&bd, &init, &w1RemapCb_)))
            w1RemapCb_ = nullptr;
    }
    if (!w1PixelCb_) {
        D3D11_BUFFER_DESC bd = {sizeof(sqvfr::MultiViewPixelRemap), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device_->CreateBuffer(&bd, nullptr, &w1PixelCb_)))
            w1PixelCb_ = nullptr;
        std::memset(w1PixelFor_, 0, sizeof(w1PixelFor_));
    }
    return w1RemapCb_ && w1PixelCb_;
}

W1Skip W0::w1_vertex(ID3D11DeviceContext*, ID3D11VertexShader* vs, ID3D11VertexShader*& twin, bool instanced) {
    const VsInfo& info = vs_info(vs);
    twin = instanced ? info.instTwin : info.nvTwin;
    if (twin)
        return W1Skip::None;
    const bool unseen = marksSeen_ && !info.seen;
    const uint64_t key = info.identified ? info.hash : reinterpret_cast<uintptr_t>(vs);
    if (std::find(w1RefusedSaid_.begin(), w1RefusedSaid_.end(), key) == w1RefusedSaid_.end() &&
        w1RefusedSaid_.size() < kRefusedSaidMax) {
        w1RefusedSaid_.push_back(key);
        char name[17] = "?";
        if (info.identified)
            sqvfr::multi_view_shader_name(info.hash, name);
        log(printf_string("W1 (session %u): eye %d's scene draws with vertex shader %s (%p) have no twin (%s): %s",
                          sessions_, tracker_.eye(), name, static_cast<const void*>(vs),
                          w5_redraw_wanted(unseen ? W1Skip::VsUnseen : W1Skip::VsRefused)
                              ? "W5 redraws them for the second view"
                              : "they go into the eye alone",
                          unseen ? "made before the service saw the device (no twin can exist)"
                          : instanced ? "no instanced twin (the service refused it: its \"lmu mvr probe: vertex shader "
                                        "<hash>\" line says why)"
                                      : "no NVIDIA twin (the service refused it: its \"lmu mvr probe: vertex shader "
                                        "<hash>\" line says why)"));
    }
    return unseen ? W1Skip::VsUnseen : W1Skip::VsRefused;
}

W1Skip W0::w1_layout(ID3D11DeviceContext* context, W1Saved& s) {
    ID3D11InputLayout* layout = nullptr;
    context->IAGetInputLayout(&layout);
    if (!layout)
        return W1Skip::None;
    UINT kind = 0, size = sizeof(kind);
    if (FAILED(layout->GetPrivateData(sqvfr::kMultiViewLayoutKind, &size, &kind)) || size != sizeof(kind))
        kind = 0;
    if (kind == sqvfr::kMultiViewLayoutPerVertex) {
        drop(layout);
        return W1Skip::None;
    }
    if (kind == sqvfr::kMultiViewLayoutPerInstance) {
        IUnknown* unknown = nullptr;
        size = sizeof(unknown);
        ID3D11InputLayout* twin = nullptr;
        if (SUCCEEDED(layout->GetPrivateData(sqvfr::kMultiViewInstancedLayout, &size, &unknown)) && unknown) {
            unknown->QueryInterface(__uuidof(ID3D11InputLayout), reinterpret_cast<void**>(&twin));
            unknown->Release();
        }
        if (twin) {
            twin->Release();  // raw: the game's layout holds it
            s.layout = layout;
            s.layoutTwin = twin;
            return W1Skip::None;
        }
    }
    if (kind == 0) {
        // 0.8.1: a layout made before the device was seen (no kind mark; D3D11 can't say what it holds): measured with
        // the vertex shader's input echo (mod_layout_probe.h). Per-vertex: doubled as it is; per-instance, or until
        // measured: redrawn.
        W1Skip why = W1Skip::LayoutUnknown;
        if (w5Settings_.on && w5Settings_.layoutProbe) {
            const VsInfo& info = vs_info(s.vs);
            const uint64_t key = info.identified ? info.hash : reinterpret_cast<uintptr_t>(s.vs);
            const LayoutProbe::Kind k = layoutProbe_.check(context, layout, s.vs, key);
            if (k == LayoutProbe::Kind::PerVertex) {
                drop(layout);
                return W1Skip::None;
            }
            if (k == LayoutProbe::Kind::PerInstance)
                why = W1Skip::Layout;
        }
        drop(layout);
        return why;
    }
    drop(layout);
    return W1Skip::Layout;
}

void W0::w1_pixel(ID3D11DeviceContext* context, W1Saved& s) {
    ID3D11PixelShader* ps = nullptr;
    ID3D11ClassInstance* instances[16] = {};
    UINT n = 16;
    context->PSGetShader(&ps, instances, &n);
    const auto let_go = [&] {
        drop(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            drop(instances[i]);
    };
    if (!ps) {
        let_go();
        return;
    }
    const PsInfo& info = ps_info(ps);
    // (0.9.17, the fence cycle's phase e: alpha-to-coverage draws without their twin)
    if (!info.posTwin || !w1Settings_.pixelTwins || (fenceVar_.noPosTwinA2c && fenceA2c_)) {
        if (info.identified && (info.facts & sqvfr::kMultiViewFactPosition)) {
            ++w1c_.positionNoTwin;
            ++w1Since_.positionNoTwin;
        } else if (!info.identified && marksSeen_ && !info.seen) {
            ++w1c_.pixelUnknown;
            ++w1Since_.pixelUnknown;
        }
        let_go();
        return;
    }
    // W2: the focus viewport's pixels read as the eye pixels they show (the eye's remap, written at its start).
    if (w2Settings_.on) {
        s.ps = true;
        s.psShader = ps;
        std::memcpy(s.psInstances, instances, sizeof(instances));
        s.psInstanceCount = n;
        s.psCb = nullptr;
        context->PSGetConstantBuffers(kPixelSlot, 1, &s.psCb);
        context->PSSetConstantBuffers(kPixelSlot, 1, &w2PixelCb_);
        context->PSSetShader(info.posTwin, instances, n);
        ++w1c_.positionTwins;
        ++w1Since_.positionTwins;
        return;
    }
    // The room's pixels read as the eye's (p.x - askedW) where the pixel lies in the room; the eye's as they are.
    if (w1PixelFor_[0] != w1AskedW_ || w1PixelFor_[1] != w1RealW_ || w1PixelFor_[2] != w1H_) {
        sqvfr::MultiViewPixelRemap r;
        const float room[4] = {static_cast<float>(w1AskedW_), 0, static_cast<float>(w1AskedW_), static_cast<float>(w1H_)};
        const float onEye[4] = {0, 0, static_cast<float>(w1AskedW_), static_cast<float>(w1H_)};
        sqvfr::multi_view_pixel_remap(r, 0, room, onEye);
        context->UpdateSubresource(w1PixelCb_, 0, nullptr, &r, 0, 0);
        w1PixelFor_[0] = w1AskedW_;
        w1PixelFor_[1] = w1RealW_;
        w1PixelFor_[2] = w1H_;
    }
    s.ps = true;
    s.psShader = ps;
    std::memcpy(s.psInstances, instances, sizeof(instances));
    s.psInstanceCount = n;
    s.psCb = nullptr;
    context->PSGetConstantBuffers(kPixelSlot, 1, &s.psCb);
    context->PSSetConstantBuffers(kPixelSlot, 1, &w1PixelCb_);
    context->PSSetShader(info.posTwin, instances, n);
    ++w1c_.positionTwins;
    ++w1Since_.positionTwins;
}

void W0::w1_before(ID3D11DeviceContext* context, int32_t entry) {
    w5Pending_ = W5Pending();
    if (!w1Settings_.on || !w1Widened_)
        return;
    if (!w1_candidate()) {
        ++w1c_.outside;
        ++w1Since_.outside;
        return;
    }
    mask_before_draw(context);  // (0.9.5: once per eye pass, at its first depth-tested scene draw; the state put back)
    // (0.9.7: timed only with ac_checks: a player's launch has no timers per draw)
    const bool timed = settings_.checks;
    LARGE_INTEGER t0 = {};
    if (timed)
        QueryPerformanceCounter(&t0);
    const auto skipped = [&](W1Skip why) {
        ++w1c_.skips[static_cast<uint32_t>(why)];
        ++w1Since_.skips[static_cast<uint32_t>(why)];
        w1_views_off(context);
        if (why != W1Skip::OffFrame)
            w5_count(context, entry, W5Way::EyeAlone, why);
        const double ms = (timed ? since_ms(t0) : 0.0);
        w1c_.cpuMs += ms;
        w1Since_.cpuMs += ms;
    };
    // W5: a draw the backend can't double, drawn again for the second view alone once the game's own went on
    // (draw_call_after: w5_redraw); NVIDIA's two views off for both. Counted there (redrawn, or eye alone if it can't).
    const auto redraw = [&](W1Skip why) {
        w1_views_off(context);
        w5Pending_.on = true;
        w5Pending_.entry = entry;
        w5Pending_.why = why;
        w5Pending_.vs = w5_vs_hash(context);
        w5Pending_.backend = w1Nvidia_ ? kW5Nvidia : kW5Instancing;
        const double ms = (timed ? since_ms(t0) : 0.0);
        w1c_.cpuMs += ms;
        w1Since_.cpuMs += ms;
    };
    if (w1OffFrame_)
        return skipped(W1Skip::OffFrame);
    ++w1c_.sceneDraws;
    ++w1Since_.sceneDraws;
    const bool instancedTwins = w1InstancedTwins_;
    if (!w1Nvidia_ && !instancedTwins) {
        if (!w1NoBackendSaid_) {
            w1NoBackendSaid_ = true;
            log(printf_string("W1 (session %u): no way to draw two views on this device (no NVIDIA two views, no "
                              "instanced twins): the scene draws go into the eye alone",
                              sessions_));
        }
        return skipped(W1Skip::NoBackend);
    }
    const bool instanced = !w1Nvidia_;
    // Instancing doubles the four direct draws only (an indirect draw's or DrawAuto's instance count isn't ours).
    const bool notDoubled = instanced && !w1_instancing_doubles(entry);
    if (notDoubled && !w5_redraw_wanted(W1Skip::Indirect))
        return skipped(W1Skip::Indirect);
    if (swapped_ || scaleDraw_ || stretchDraw_ || !unseenSwaps_.empty())
        return skipped(W1Skip::PixelSwapped);
    if (w2Settings_.on && (tracker_.eye() > 1 || !w2Frame_[tracker_.eye()].valid))
        return skipped(W1Skip::NoFocus);
    // 0.9.17, the fence cycle (ac_qvfr_ab): phase h leaves alpha-to-coverage draws to the eye; phase c redraws every
    // draw by W5 (the eye's draw the game's own: no twin, no NVIDIA two views).
    if (fenceVar_.a2cEyeOnly && fenceA2c_) return skipped(W1Skip::FenceEyeOnly);
    if (fenceVar_.redrawAll && w5Settings_.on) return redraw(W1Skip::FenceRedraw);
    {
        ID3D11GeometryShader* gs = nullptr;
        ID3D11HullShader* hs = nullptr;
        ID3D11DomainShader* ds = nullptr;
        context->GSGetShader(&gs, nullptr, nullptr);
        context->HSGetShader(&hs, nullptr, nullptr);
        context->DSGetShader(&ds, nullptr, nullptr);
        const bool stages = gs || hs || ds;
        drop(gs);
        drop(hs);
        drop(ds);
        if (stages) {
            if (w5_redraw_wanted(W1Skip::Stages))
                return redraw(W1Skip::Stages);
            return skipped(W1Skip::Stages);
        }
    }
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&nv, vps);
    if (nv != 1)
        return skipped(W1Skip::Viewports);
    if (notDoubled)
        return redraw(W1Skip::Indirect);
    // The service's shaders made since the caches were filled: an address may hold a new shader now.
    const uint64_t vsGen = service_count(host_, SQVFR_MVS_COUNT_SHADER_GENERATION),
                   psGen = service_count(host_, SQVFR_MVS_COUNT_PIXEL_SHADER_GENERATION);
    if (vsGen != vsGeneration_) {
        clear_vs_cache();
        vsGeneration_ = vsGen;
    }
    if (psGen != psGeneration_) {
        clear_ps_cache();
        psGeneration_ = psGen;
    }
    W1Saved& s = w1Saved_;
    s = W1Saved();
    UINT ni = 16;
    context->VSGetShader(&s.vs, s.vsInstances, &ni);
    s.vsInstanceCount = ni;
    const auto let_go = [&] {
        drop(s.vs);
        for (uint32_t i = 0; i < s.vsInstanceCount && i < 16; ++i)
            drop(s.vsInstances[i]);
        drop(s.layout);
        s = W1Saved();
    };
    if (!s.vs) {
        let_go();
        return skipped(W1Skip::NoVs);
    }
    ID3D11VertexShader* twin = nullptr;
    if (const W1Skip why = w1_vertex(context, s.vs, twin, instanced); why != W1Skip::None) {
        let_go();
        if (w5_redraw_wanted(why))
            return redraw(why);
        return skipped(why);
    }
    if (instanced) {
        if (const W1Skip why = w1_layout(context, s); why != W1Skip::None) {
            let_go();
            if (w5_redraw_wanted(why))
                return redraw(why);
            return skipped(why);
        }
    }
    if (!w1_buffers()) {
        let_go();
        return skipped(W1Skip::NoBackend);
    }
    // NVIDIA's two views first. A refusal leaves the game's state untouched: instancing from this draw on (W5: the same
    // draw by instancing, so no draw is lost to the eye alone; before W5, from the next draw on).
    if (!instanced && !w1_views_on(context)) {
        let_go();
        w1Nvidia_ = false;
        w1FellBack_ = true;
        w5FellBackFrame_ = current_;
        log(printf_string("W1 (session %u, frame %llu): NVIDIA's two views REFUSED at eye %d's scene draw%s: %s%s",
                          sessions_, static_cast<unsigned long long>(current_), tracker_.eye(),
                          w5RefusedTest_ ? " (on purpose: ac_w5_refuse_after)" : "",
                          instancedTwins ? (w5Settings_.on ? "instancing from this draw on (this draw too)"
                                                           : "instancing from the next draw on")
                                         : "the eye alone (no instanced twins either)",
                          w5Ab_ ? printf_string("; the A/B stops after %llu switches (instancing for the rest of the session)",
                                                static_cast<unsigned long long>(w5Switches_))
                                      .c_str()
                                : ""));
        if (instancedTwins && w5Settings_.on) {
            --w1c_.sceneDraws;
            --w1Since_.sceneDraws;
            const double ms = (timed ? since_ms(t0) : 0.0);
            w1c_.cpuMs += ms;
            w1Since_.cpuMs += ms;
            return w1_before(context, entry);  // (instancing now: no NVIDIA's again)
        }
        return skipped(W1Skip::NvapiFailed);
    }
    // The game's state kept; the twin, two viewports (and scissors), the remap and the pixel twin bound.
    std::memcpy(s.vp, &vps[0], sizeof(s.vp));
    D3D11_RECT rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nr = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&nr, rects);
    s.scissorCount = nr;
    static_assert(sizeof(D3D11_RECT) == sizeof(s.scissors[0]), "four LONGs");
    std::memcpy(s.scissors, rects, sizeof(D3D11_RECT) * std::min<UINT>(nr, 16));
    context->VSGetConstantBuffers(kVertexSlot, 1, &s.vsCb);
    const float in[4] = {vps[0].TopLeftX, vps[0].TopLeftY, vps[0].Width, vps[0].Height};
    float moved[4];
    w1_shift(in, w1AskedW_, moved);
    D3D11_VIEWPORT two[2] = {vps[0], vps[0]};
    two[1].TopLeftX = moved[0];
    const long r0[4] = {rects[0].left, rects[0].top, rects[0].right, rects[0].bottom};
    long r1[4] = {};
    if (w2Settings_.on) {
        // W2: the focus view: viewport 1 the focus viewport, the remap (the eye's whole viewport: the eye's, set at its
        // start; another: its own) bound at the vertex slot, the scissor mapped onto the focus viewport.
        if (!w2_draw(context, s.vp, two, nr, r0, r1)) {
            context->VSSetConstantBuffers(kVertexSlot, 1, &s.vsCb);
            drop(s.vsCb);
            let_go();
            return skipped(W1Skip::NoFocus);
        }
    } else {
        context->VSSetConstantBuffers(kVertexSlot, 1, &w1RemapCb_);
        if (nr >= 1)
            w1_shift_rect(r0, w1AskedW_, r1);
    }
    context->RSSetViewports(2, two);
    if (nr >= 1) {
        D3D11_RECT pair[2] = {rects[0], {r1[0], r1[1], r1[2], r1[3]}};
        context->RSSetScissorRects(2, pair);
    }
    context->VSSetShader(twin, s.vsInstances, s.vsInstanceCount);
    w1_pixel(context, s);
    s.instanced = instanced;
    w1Draw_ = true;
    ++w1c_.doubled;
    ++w1Since_.doubled;
    w5_count(context, entry, W5Way::Doubled, W1Skip::None);
    if (!w1FirstSaid_) {
        w1FirstSaid_ = true;
        log(printf_string("W1 (session %u): the first doubled draw: eye %d, entry %d, %s; viewport %g,%g %gx%g -> and %g,%g "
                          "%gx%g (the room: x %u..%u of the real %u); scissors %u%s; its pixel shader %s",
                          sessions_, tracker_.eye(), entry,
                          instanced ? "instancing (twice its instances, drawn by W1)" : "NVIDIA's two views",
                          vps[0].TopLeftX, vps[0].TopLeftY, vps[0].Width, vps[0].Height, two[1].TopLeftX,
                          two[1].TopLeftY, two[1].Width, two[1].Height, w1AskedW_, w1RealW_, w1RealW_, nr,
                          nr ? " (each moved alike)" : "", s.ps ? "drawn by its pixel-position twin" : "as it is"));
    }
    const double ms = (timed ? since_ms(t0) : 0.0);
    w1c_.cpuMs += ms;
    w1Since_.cpuMs += ms;
}

bool W0::on_draw_replace(void* c, int32_t entry, const SqvfrDrawCall* call) {
    if (!w1Draw_ || !w1Saved_.instanced || !call)
        return false;
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    // (0.9.7: timed only with ac_checks: a player's launch has no timers per draw)
    const bool timed = settings_.checks;
    LARGE_INTEGER t0 = {};
    if (timed)
        QueryPerformanceCounter(&t0);
    W1Saved& s = w1Saved_;
    if (s.layoutTwin)
        context->IASetInputLayout(s.layoutTwin);
    bool drawn = true;
    switch (entry) {
        case SQVFR_D3D11_DRAW: context->DrawInstanced(call->count, 2, call->start, 0); break;
        case SQVFR_D3D11_DRAW_INDEXED:
            context->DrawIndexedInstanced(call->count, 2, call->start, call->baseVertex, 0);
            break;
        case SQVFR_D3D11_DRAW_INSTANCED:
            context->DrawInstanced(call->count, call->instances * 2, call->start, call->startInstance);
            break;
        case SQVFR_D3D11_DRAW_INDEXED_INSTANCED:
            context->DrawIndexedInstanced(call->count, call->instances * 2, call->start, call->baseVertex,
                                          call->startInstance);
            break;
        default: drawn = false; break;
    }
    if (s.layoutTwin)
        context->IASetInputLayout(s.layout);
    const double ms = (timed ? since_ms(t0) : 0.0);
    w1c_.cpuMs += ms;
    w1Since_.cpuMs += ms;
    return drawn;
}

void W0::w1_after(ID3D11DeviceContext* context) {
    // (0.9.7: timed only with ac_checks: a player's launch has no timers per draw)
    const bool timed = settings_.checks;
    LARGE_INTEGER t0 = {};
    if (timed)
        QueryPerformanceCounter(&t0);
    W1Saved& s = w1Saved_;
    if (w1Settings_.viewsPerDraw)
        w1_views_off(context);
    context->VSSetShader(s.vs, s.vsInstances, s.vsInstanceCount);
    D3D11_VIEWPORT vp;
    std::memcpy(&vp, s.vp, sizeof(vp));
    context->RSSetViewports(1, &vp);
    if (s.scissorCount) {
        D3D11_RECT rects[16];
        std::memcpy(rects, s.scissors, sizeof(rects));
        context->RSSetScissorRects(std::min<uint32_t>(s.scissorCount, 16), rects);
    }
    context->VSSetConstantBuffers(kVertexSlot, 1, &s.vsCb);
    if (s.ps) {
        context->PSSetShader(s.psShader, s.psInstances, s.psInstanceCount);
        context->PSSetConstantBuffers(kPixelSlot, 1, &s.psCb);
    }
    drop(s.vs);
    for (uint32_t i = 0; i < s.vsInstanceCount && i < 16; ++i)
        drop(s.vsInstances[i]);
    drop(s.vsCb);
    drop(s.psShader);
    for (uint32_t i = 0; i < s.psInstanceCount && i < 16; ++i)
        drop(s.psInstances[i]);
    drop(s.psCb);
    drop(s.layout);
    s = W1Saved();
    w1Draw_ = false;
    const double ms = (timed ? since_ms(t0) : 0.0);
    w1c_.cpuMs += ms;
    w1Since_.cpuMs += ms;
}

// ---- An eye's scene part over: the GPU stamp, the compares, ac_save ----

void W0::w1_scene_end(ID3D11DeviceContext* context) {
    if (!w1Settings_.on)
        return;
    const int e = tracker_.eye();
    if (e == 0 || e == 1) {
        w1_stamp(context, e * 2 + 1);
        w5_scene_cpu(false);
    }
    mask_scene_end(context, e);
    if (!sceneWide_.widened || !sceneResource_ || w1OffFrame_)
        return;
    if (w2Settings_.on) {
        w2_snapshot(context, e);  // (W2: the room holds the focus view: W1's same-camera compare doesn't apply)
        fgen_scene_end(context, e);  // (0.9.8: frame generation's inputs, the depth complete)
    }
    else if (w1CompareFrame_ && (e == 0 || e == 1))
        w1_compare(context, e);
    if (w1SaveFrame_ && e == 0) {
        const int32_t rect[4] = {0, 0, static_cast<int32_t>(sceneWide_.w), static_cast<int32_t>(sceneWide_.h)};
        const auto n = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
        const std::string tag = printf_string("ac-W1-eye0-scene-and-room-scene-frame%llu", n);
        const bool ok = sqvfr::save_region(host_, context, sceneResource_, rect, tag.c_str());
        log(printf_string("ac_save (scene frame %llu): eye 0's scene colour, whole (%ux%u: the eye's part 0..%u, then the "
                          "room, which should repeat the eye's left %u columns) %s (the \"save\" line names the file)",
                          n, sceneWide_.w, sceneWide_.h, sceneWide_.askedW, sceneWide_.w - sceneWide_.askedW,
                          ok ? "queued" : "NOT queued"));
    }
}

bool W0::w1_compare(ID3D11DeviceContext* context, int eye) {
    const uint32_t askedW = sceneWide_.askedW, realW = sceneWide_.w, H = sceneWide_.askedH;
    const uint32_t cw = w1_compare_width(askedW, realW);
    const auto n = static_cast<unsigned long long>(counts_.sceneFrames + 1);
    if (!cw || !H)
        return false;
    const int32_t a[4] = {0, 0, static_cast<int32_t>(cw), static_cast<int32_t>(H)};
    const int32_t b[4] = {static_cast<int32_t>(askedW), 0, static_cast<int32_t>(cw), static_cast<int32_t>(H)};
    const bool colour = sqvfr::compare_regions(host_, context, sceneResource_, a, sceneResource_, b, kColourTag[eye]);
    // The depth: sample 0 of the eye's part and of the room as grey into W1's own two textures, then compared.
    bool depth = false;
    std::string why;
    ID3D11ShaderResourceView* depthView = depthWide_.widened ? own_depth_view() : nullptr;
    if (!depthView)
        why = "the eye's depth isn't widened or can't be read by a shader";
    else if (!make_check_tools())
        why = "W0's check tools couldn't be made";
    if (why.empty() && !w1ToolsTried_) {
        w1ToolsTried_ = true;
        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(D3DCompile(kW1Shaders, sizeof(kW1Shaders) - 1, "ac_w1", nullptr, nullptr, "DepthGrey", "ps_4_1", 0, 0,
                              &code, &errors)) ||
            !code ||
            FAILED(device_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &w1DepthPs_)) ||
            FAILED(device_->CreateBuffer(&bd, nullptr, &w1DepthCb_))) {
            drop(w1DepthPs_);
            drop(w1DepthCb_);
        }
        drop(code);
        drop(errors);
    }
    if (why.empty() && (!w1DepthPs_ || !w1DepthCb_))
        why = "its shader couldn't be made";
    if (why.empty() && (w1GreyW_ != cw || w1GreyH_ != H)) {
        for (int i = 0; i < 2; ++i) {
            drop(w1GreyRtv_[i]);
            drop(w1Grey_[i]);
        }
        D3D11_TEXTURE2D_DESC td = {cw, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        bool ok = true;
        for (int i = 0; i < 2 && ok; ++i)
            ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &w1Grey_[i])) &&
                 SUCCEEDED(device_->CreateRenderTargetView(w1Grey_[i], nullptr, &w1GreyRtv_[i]));
        if (ok) {
            w1GreyW_ = cw;
            w1GreyH_ = H;
        } else {
            for (int i = 0; i < 2; ++i) {
                drop(w1GreyRtv_[i]);
                drop(w1Grey_[i]);
            }
            w1GreyW_ = w1GreyH_ = 0;
            why = "its textures couldn't be made";
        }
    }
    if (why.empty()) {
        const float nearZ = cameraRead_ && cameraNearFar_[0] > 0 ? cameraNearFar_[0] : 0.05f;
        const float farZ = cameraRead_ && cameraNearFar_[1] > nearZ ? cameraNearFar_[1] : 15000.0f;
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(cw), static_cast<float>(H), 0, 1};
        deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        deferred_->VSSetShader(checkVs_, nullptr, 0);
        deferred_->RSSetViewports(1, &vp);
        deferred_->PSSetShader(w1DepthPs_, nullptr, 0);
        deferred_->PSSetShaderResources(0, 1, &depthView);
        deferred_->PSSetConstantBuffers(0, 1, &w1DepthCb_);
        for (int i = 0; i < 2; ++i) {
            const float k[4] = {i ? static_cast<float>(askedW) : 0.0f, nearZ, farZ, 0};
            deferred_->UpdateSubresource(w1DepthCb_, 0, nullptr, k, 0, 0);
            deferred_->OMSetRenderTargets(1, &w1GreyRtv_[i], nullptr);
            deferred_->Draw(3, 0);
        }
        ID3D11CommandList* list = nullptr;
        if (SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list) {
            context->ExecuteCommandList(list, TRUE);  // the game's state as it was
            list->Release();
            depth = sqvfr::compare_regions(host_, context, w1Grey_[0], a, w1Grey_[1], a, kDepthTag[eye]);
        } else {
            why = "its command list couldn't be made";
        }
    }
    w1ComparesQueued_ += (colour ? 1 : 0) + (depth ? 1 : 0);
    log(printf_string("W1 compare (session scene frame %llu, eye %d): the room (x %u..%u) against the eye's part (x 0..%u), "
                      "%ux%u: the scene colour (resolved) %s; the depth (sample 0 as linear-depth grey) %s%s%s (the "
                      "\"compare %s\" / \"compare %s\" lines follow; the same camera: expected brightness and cell "
                      "median 1.00 within %.2f, differing cells at most %.0f%%, alignment 0,0; what may differ: draws "
                      "left to the eye alone, counted in the summary)",
                      n, eye, askedW, askedW + cw, cw, cw, H, colour ? "queued" : "NOT queued",
                      depth ? "queued" : "NOT queued", why.empty() ? "" : ": ", why.c_str(), kColourTag[eye],
                      kDepthTag[eye], kW1Brightness, kW1Differing));
    return colour || depth;
}

void W0::w1_collect(ID3D11DeviceContext* context) {
    for (int eye = 0; eye < 2; ++eye)
        for (int kind = 0; kind < 2; ++kind) {
            const char* tag = kind ? kDepthTag[eye] : kColourTag[eye];
            SqvfrCompareResult r;
            while (sqvfr::compare_result(host_, context, tag, r)) {
                const bool ok = w1_compare_pass(r.brightness, r.cellMedian, r.differingPct, r.dx, r.dy);
                (kind ? w1Depth_ : w1Colour_).add(r.brightness, r.cellMedian, r.differingPct, ok);
                log(printf_string("W1 compare result (eye %d, %s): B (the room) / A (the eye's part): brightness %.5f, "
                                  "cell median %.5f, differing %.2f%% of the cells, best alignment %d,%d; luminance means "
                                  "A %.4f / B %.4f -> %s",
                                  eye, kind ? "depth" : "scene colour", r.brightness, r.cellMedian, r.differingPct, r.dx,
                                  r.dy, r.meanA, r.meanB,
                                  ok ? "PASS (the room is the eye's own picture)"
                                     : "FAIL (the room isn't the eye's picture: see the eye-alone reasons in the summary)"));
            }
        }
}

// ---- The summary and the verdict ----

W1Tally W0::w1_tally() const {
    W1Tally t;
    t.nvidia = w1Nvidia_ && !w1FellBack_;
    t.fellBack = w1FellBack_;
    t.sceneFrames = counts_.sceneFrames;
    t.sceneDraws = w1c_.sceneDraws;
    t.doubled = w1c_.doubled;
    std::memcpy(t.skips, w1c_.skips, sizeof(t.skips));
    t.positionTwins = w1c_.positionTwins;
    t.positionNoTwin = w1c_.positionNoTwin;
    t.pixelUnknown = w1c_.pixelUnknown;
    t.outside = w1c_.outside;
    t.colour = w1Colour_;
    t.depth = w1Depth_;
    const double frames = w1c_.frames ? static_cast<double>(w1c_.frames) : 1.0;
    t.cpuMs = w1c_.cpuMs / frames;
    t.toggles = static_cast<double>(w1c_.toggles) / frames;
    t.gpuOnFrames = w1c_.gpuOnFrames;
    t.gpuOffFrames = w1c_.gpuOffFrames;
    t.gpuOn = w1c_.gpuOnFrames ? w1c_.gpuOn / static_cast<double>(w1c_.gpuOnFrames) : 0;
    t.gpuOff = w1c_.gpuOffFrames ? w1c_.gpuOff / static_cast<double>(w1c_.gpuOffFrames) : 0;
    return t;
}

void W0::w1_summary(const W1Counts& s, uint64_t frames) {
    if (!w1Settings_.on)
        return;
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    const double f = frames ? static_cast<double>(frames) : 1.0;
    W1Tally t;
    std::memcpy(t.skips, s.skips, sizeof(t.skips));
    const double coverage = s.sceneDraws ? 100.0 * static_cast<double>(s.doubled) / static_cast<double>(s.sceneDraws) : 0;
    log(printf_string(
        "summary frame %llu: W1 (%s): scene draws into the widened targets %llu (%.1f a frame), doubled %.1f%%; eye alone: "
        "%s; pixel-position twins %llu, SV_Position without a twin %llu, pixel shaders never seen %llu; draws into widened "
        "targets outside the scene parts %llu; the game's clears of widened targets (whole views: the room too) colour "
        "%llu, depth %llu; NVIDIA two-view switches %.1f a frame; W1's own CPU time %.3f ms a frame; GPU (the eyes' scene "
        "parts) %s; compares so far: %s, %s",
        u(current_), w1Nvidia_ ? "NVIDIA's multi-view rendering" : "instancing", u(s.sceneDraws),
        static_cast<double>(s.sceneDraws) / f, coverage, w1_skips_text(t).c_str(), u(s.positionTwins),
        u(s.positionNoTwin), u(s.pixelUnknown), u(s.outside), u(s.clearsColour), u(s.clearsDepth),
        static_cast<double>(s.toggles) / f, s.cpuMs / f,
        s.gpuOnFrames || s.gpuOffFrames
            ? printf_string("%.3f ms with the second view (%llu frames), %.3f ms without (%llu frames)%s",
                            s.gpuOnFrames ? s.gpuOn / static_cast<double>(s.gpuOnFrames) : 0.0, u(s.gpuOnFrames),
                            s.gpuOffFrames ? s.gpuOff / static_cast<double>(s.gpuOffFrames) : 0.0, u(s.gpuOffFrames),
                            s.gpuOnFrames && s.gpuOffFrames
                                ? printf_string(": +%.3f ms",
                                                s.gpuOn / static_cast<double>(s.gpuOnFrames) -
                                                    s.gpuOff / static_cast<double>(s.gpuOffFrames))
                                      .c_str()
                                : "")
                  .c_str()
            : "not timed yet",
        w1Colour_.text("colour").c_str(), w1Depth_.text("depth").c_str()));
}

}  // namespace acmod
