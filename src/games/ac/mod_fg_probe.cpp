// Assetto Corsa's mod, 0.9.5: the frame generation probe (mod_fg_probe_logic.h says what it answers). Log only: it draws
// nothing and changes nothing the game draws; its only GPU work is a copy of cbCamera per eye into a staging buffer of its
// own. Built with the SDK alone. On with [mod_ac] ac_fg_probe=1 (ini only), over the session's scene frames
// kFgFrom..kFgTo. 0.9.10: the HUD draw watched over the whole session (outside that window only each eye pass's last
// kFgHudTail scene draws are looked at), and up to kFgCensusMax census frames (state reads only, on those frames).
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
constexpr uint64_t kFgHudTail =
    32;  // 0.9.10: outside the window, the scene draws looked at for the HUD (the pass's last)
constexpr uint64_t kFgCensusTail = 24;  // ... and recorded on a census frame (the ring keeps the last kFgCensusLast)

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
    fgWatch_ = FgHudWatch();
    fgCensus_ = FgCensus();
    fgCensusNow_ = false;
    fgCensusPick_ = FgCensusPick();
    fgCensusFrameDraws_ = 0;
    fgEyeDrawsPrev_[0] = fgEyeDrawsPrev_[1] = 0;
    fgHudPs_[0] = fgHudPs_[1] = 0;
    fgHudPsHash_[0] = fgHudPsHash_[1] = false;
    if (fgOn_) {
        log(printf_string("ac probe: framegen: on (ac_fg_probe 1, session %u): scene frames %llu..%llu of the session "
                          "watched, a line every %llu; nothing drawn, nothing of the game's changed",
                          sessions_, static_cast<unsigned long long>(kFgFrom), static_cast<unsigned long long>(kFgTo),
                          static_cast<unsigned long long>(kFgEvery)));
        log(printf_string(
            "ac probe: framegen: hud watch on (session %u): the HUD draw (eye 0's scene draw reading a UI-like target) "
            "over the whole session (outside the window above, each eye pass's last %llu scene draws looked at), a "
            "line at each change, a summary every %llu scene frames and at the session's end; census frames (eye 0's last "
            "%zu scene draws, every blended draw after an eye's scene, every render target drawn with the later draws "
            "reading it, the draws into the UI target) at scene frames %llu and %llu of steady driving, and when the "
            "HUD draw goes, %llu scene frames after that, or with none by scene frame %llu (%u of those), at most %u",
            sessions_, static_cast<unsigned long long>(kFgHudTail), static_cast<unsigned long long>(kFgHudEvery),
            kFgCensusLast, static_cast<unsigned long long>(kFgCensusFixed[0]),
            static_cast<unsigned long long>(kFgCensusFixed[1]), static_cast<unsigned long long>(kFgCensusAgain),
            static_cast<unsigned long long>(kFgCensusNoHud), kFgCensusEventMax, kFgCensusMax));
    }
}

void W0::fg_session_end() {
    if (fgOn_ && fgWindowFrames_ && !fgDoneSaid_)
        fg_lines("at the session's end, the window cut short");
    if (fgOn_ && fgWatch_.sceneFrames)
        log(fg_hud_summary(fgWatch_, fg_mask_text(), sessions_, fgLastFrame_, "at the session's end"));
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
    fg_hud_frame();  // (0.9.10: the frame before's HUD draw over the whole session; a census's lines)
    fgLastFrame_ = current_;
    fgEyeDrawsPrev_[0] = fgEyeDraws_[0];
    fgEyeDrawsPrev_[1] = fgEyeDraws_[1];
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
    if (carsFrame_) cars_map(resource);  // (0.9.11: the cars census counts each buffer's Maps on its frames)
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

// A scene draw of an eye's pass, after it went on (the game's state still bound). 0.9.10: every draw of a census frame.
void W0::fg_draw(ID3D11DeviceContext* context, const SqvfrDrawCall* call) {
    if (!fgOn_ || !call) return;
    if (fgCensusNow_) fg_census_draw(context, call);
    if (tracker_.phase() != Phase::Scene || boundKind_ != BindKind::Scene) return;
    const int e = tracker_.eye();
    if (e < 0 || e > 1)
        return;
    const uint64_t index = fgEyeDraws_[e]++;
    // Outside the window only the HUD is looked for, among the pass's last draws (by the frame before's count).
    if (!fgWindow_ && index + kFgHudTail < fgEyeDrawsPrev_[e]) return;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    ID3D11Buffer* cbs[14] = {};
    if (fgWindow_) {
        ++fgObj_.sceneDraws;
        context->VSGetConstantBuffers(0, 14, cbs);
    }
    // 1. The eye's cbCamera (VS slot 0, 320 bytes), once a pass: a GPU copy into a staging buffer of the probe's.
    if (fgWindow_ && !fgCamTaken_[e] && cbs[0] && fgCamReads_.size() < kFgCamReadsMax && device_) {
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
    // 3. The draw's cbPerObject (an 80-byte VS constant buffer) and how its last write came (cbs empty outside it).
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
                ID3D11PixelShader* ps = nullptr;  // (0.9.10: its identity, for the watch's lines)
                context->PSGetShader(&ps, nullptr, nullptr);
                fgHudPs_[e] = 0;
                fgHudPsHash_[e] = false;
                if (ps) {
                    const PsInfo& info = ps_info(ps);
                    fgHudPsHash_[e] = info.identified;
                    fgHudPs_[e] = info.identified ? info.hash : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps));
                    drop(ps);
                }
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
    if (fgWindow_) fgObj_.cpuMs += fg_ms_since(t0);
}

// ---- 0.9.10: the HUD over the whole session, the census ----

void W0::fg_hud_frame() {
    FgHudSeen f;
    f.scene = fgEyeDraws_[0] > 0;
    f.found = fgHudNow_[0];
    if (f.found) {
        f.ps = fgHudPs_[0];
        f.psHash = fgHudPsHash_[0];
        f.w = fgHudW_[0];
        f.h = fgHudH_[0];
        f.format = fgHudFormat_[0];
        f.index = fgHudIndex_[0];
    }
    f.draws = fgEyeDraws_[0];
    f.eye1 = fgHudNow_[1];
    const FgHudStep step = fg_hud_step(fgWatch_, f, sessions_, fgLastFrame_);
    if (!step.line.empty()) log(step.line);
    if (step.summary) log(fg_hud_summary(fgWatch_, fg_mask_text(), sessions_, fgLastFrame_, "every 600 scene frames"));
    // A census frame over: its lines (one with no scene draw of eye 0 waits for the next).
    if (fgCensusNow_ && f.scene) {
        const uint32_t eyeW = offeredW_.load(), eyeH = offeredH_.load();
        fgCensus_.frameDraws = fgCensusFrameDraws_;
        for (const std::string& line : fg_census_lines(fgCensus_, fgWatch_.censuses + 1, fgCensusPick_.why, sessions_,
                                                       fgLastFrame_, fgWatch_.sceneFrames - 1, eyeW, eyeH))
            log(line);
        fg_census_taken(fgWatch_, fgCensusPick_);
    }
    fgCensusPick_ = fg_census_pick(fgWatch_);
    fgCensusNow_ = fgCensusPick_.due;
    if (fgCensusNow_) {
        fgCensus_ = FgCensus();
        fgCensusFrameDraws_ = 0;
        // The UI target's size and format: the HUD draw's when it was seen, else the UI mask's, else the UI-like rule.
        if (fgWatch_.ever) {
            fgCensus_.uiLearned = true;
            fgCensus_.uiW = fgWatch_.last.w;
            fgCensus_.uiH = fgWatch_.last.h;
            fgCensus_.uiFormat = fgWatch_.last.format;
        } else if (uiTex_) {
            fgCensus_.uiLearned = true;
            fgCensus_.uiW = uiTexW_;
            fgCensus_.uiH = uiTexH_;
            fgCensus_.uiFormat = uiTexFormat_;
        }
    }
}

FgTexInfo W0::fg_tex_info(ID3D11View* view, const void** resource) {
    FgTexInfo t;
    if (resource) *resource = nullptr;
    if (!view) return t;
    t.bound = true;
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    if (!res) return t;
    if (resource) *resource = res;  // (an address only, compared: the reference is let go below)
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d = {};
        static_cast<ID3D11Texture2D*>(res)->GetDesc(&d);
        t.tex2d = true;
        t.rt = (d.BindFlags & D3D11_BIND_RENDER_TARGET) != 0;
        t.w = d.Width;
        t.h = d.Height;
        t.format = d.Format;
        t.samples = d.SampleDesc.Count;
    }
    res->Release();
    return t;
}

bool W0::fg_eye_size(uint32_t w, uint32_t h) const {
    return (w == offeredW_.load() && h == offeredH_.load()) || (w == tracker_.width() && h == tracker_.height()) ||
           (sceneWide_.known &&
            ((w == sceneWide_.w && h == sceneWide_.h) || (w == sceneWide_.askedW && h == sceneWide_.askedH)));
}

// A draw's state as the census logs it (state reads only).
void W0::fg_record(ID3D11DeviceContext* context, uint64_t index, const SqvfrDrawCall* call, FgDrawRecord& r) {
    r.index = index;
    r.eye = tracker_.eye();
    r.phase = phase_name(tracker_.phase());
    r.count = call ? call->count : 0;
    r.instances = call ? call->instances : 0;
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (ps) {
        const PsInfo& info = ps_info(ps);
        r.psBound = true;
        r.psHash = info.identified;
        r.ps = info.identified ? info.hash : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps));
        drop(ps);
    }
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    r.rt = fg_tex_info(rtv);
    drop(rtv);
    ID3D11BlendState* blend = nullptr;
    float factor[4] = {};
    UINT mask = 0;
    context->OMGetBlendState(&blend, factor, &mask);
    if (blend) {
        D3D11_BLEND_DESC bd = {};
        blend->GetDesc(&bd);
        const D3D11_RENDER_TARGET_BLEND_DESC& b = bd.RenderTarget[0];
        r.blendSet = true;
        r.blendEnable = b.BlendEnable != FALSE;
        r.src = b.SrcBlend;
        r.dst = b.DestBlend;
        r.op = b.BlendOp;
        r.srcA = b.SrcBlendAlpha;
        r.dstA = b.DestBlendAlpha;
        r.opA = b.BlendOpAlpha;
        r.writeMask = b.RenderTargetWriteMask;
        drop(blend);
    } else {
        r.writeMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    }
    ID3D11DepthStencilState* depth = nullptr;
    UINT ref = 0;
    context->OMGetDepthStencilState(&depth, &ref);
    if (depth) {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        depth->GetDesc(&dd);
        r.depthSet = true;
        r.depthEnable = dd.DepthEnable != FALSE;
        r.depthWrite = dd.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO;
        drop(depth);
    } else {
        r.depthEnable = r.depthWrite = true;  // (the default state: depth tested and written)
    }
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&nv, vps);
    r.vpCount = nv;
    if (nv) {
        r.vp[0] = vps[0].TopLeftX;
        r.vp[1] = vps[0].TopLeftY;
        r.vp[2] = vps[0].Width;
        r.vp[3] = vps[0].Height;
    }
    ID3D11ShaderResourceView* srvs[8] = {};
    context->PSGetShaderResources(0, 8, srvs);
    for (int i = 0; i < 8; ++i) {
        r.srv[i] = fg_tex_info(srvs[i]);
        drop(srvs[i]);
    }
}

// A census frame's draw (all of them, after they went on): its target and the targets it reads (drawn earlier this
// frame) counted; into the UI target counted; eye 0's scene draws near the pass's end recorded; after an eye's scene, a
// blended one recorded. State reads only.
void W0::fg_census_draw(ID3D11DeviceContext* context, const SqvfrDrawCall* call) {
    const uint64_t n = fgCensusFrameDraws_++;
    const int e = tracker_.eye();
    const Phase ph = tracker_.phase();
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    const void* rtRes = nullptr;
    const FgTexInfo rt = fg_tex_info(rtv, &rtRes);
    drop(rtv);
    const bool eyeSize = rt.tex2d && fg_eye_size(rt.w, rt.h);
    ID3D11BlendState* blend = nullptr;
    float factor[4] = {};
    UINT mask = 0;
    context->OMGetBlendState(&blend, factor, &mask);
    bool blends = false;
    if (blend) {
        D3D11_BLEND_DESC bd = {};
        blend->GetDesc(&bd);
        blends = bd.RenderTarget[0].BlendEnable != FALSE;
        drop(blend);
    }
    ID3D11ShaderResourceView* srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
    context->PSGetShaderResources(0, 16, srvs);
    for (int i = 0; i < 16; ++i) {
        if (!srvs[i]) continue;
        ID3D11Resource* res = nullptr;
        srvs[i]->GetResource(&res);
        if (res) {
            fgCensus_.targets.read(res, n, rt, eyeSize);
            res->Release();
        }
        drop(srvs[i]);
    }
    const uint32_t phase = ph == Phase::Scene ? kFgPhaseScene : ph == Phase::Post ? kFgPhasePost : kFgPhaseNone;
    fgCensus_.targets.drawn(rtRes, rt, eyeSize, n, phase, blends);
    const bool ui =
        rt.tex2d && (fgCensus_.uiLearned
                         ? rt.w == fgCensus_.uiW && rt.h == fgCensus_.uiH && rt.format == fgCensus_.uiFormat
                         : fg_ui_target(rt.format, rt.samples, rt.rt, rt.w, rt.h, offeredW_.load(), offeredH_.load()));
    if (ui) {
        ++fgCensus_.uiTargetDraws;
        fgCensus_.uiTargetInEyes += e >= 0 ? 1 : 0;
    }
    if (ph == Phase::Scene && boundKind_ == BindKind::Scene) {
        if (e != 0) return;
        ++fgCensus_.sceneDraws;
        const uint64_t index = fgEyeDraws_[0];  // (fg_draw counts it after this)
        if (index + kFgCensusTail >= fgEyeDrawsPrev_[0]) {
            FgDrawRecord r;
            fg_record(context, index, call, r);
            fgCensus_.scene(r);
        }
        return;
    }
    // After an eye's scene (its post, and what follows up to the frame's end): every blended draw, any target.
    if (ph == Phase::Scene || !blends) return;
    FgDrawRecord r;
    if (fgCensus_.after.size() < kFgCensusAfter) {
        fg_record(context, n, call, r);
    } else {  // (counted only: its depth state for the depth-off count)
        ID3D11DepthStencilState* depth = nullptr;
        UINT ref = 0;
        context->OMGetDepthStencilState(&depth, &ref);
        r.depthEnable = true;
        if (depth) {
            D3D11_DEPTH_STENCIL_DESC dd = {};
            depth->GetDesc(&dd);
            r.depthEnable = dd.DepthEnable != FALSE;
            drop(depth);
        }
    }
    fgCensus_.after_scene(r, eyeSize);
}

std::string W0::fg_mask_text() const {
    if (!uiLive_ && !uiPs_)
        return fgenLive_ ? "ui_mask: off (ac_fg_ui_mask 0)"
                         : "ui_mask: not running (it needs ac_framegen 1 with the core's frame generation on)";
    const FgenUiTally& t = uiGate_.t;
    return printf_string(
        "ui_mask: %s, frames made=%llu missed=%llu, coverage %s",
        uiPs_ ? "the HUD draw learned" : "looking for the HUD draw", static_cast<unsigned long long>(uiGate_.made),
        static_cast<unsigned long long>(uiGate_.missed),
        t.texels ? printf_string("%.2f%% mean over %llu grid texels of %llu cross-checks",
                                 100.0 * t.coverSum / static_cast<double>(t.texels),
                                 static_cast<unsigned long long>(t.texels), static_cast<unsigned long long>(t.reads))
                       .c_str()
                 : "not measured (its cross-check runs with ac_checks 1)");
}

}  // namespace acmod
