// Assetto Corsa's mod: W0's draw path (mod_w0.cpp has the frame): the game's targets, clears and draws, the shaders'
// info, the dims check, the unseen readers and the mid-scene depth copy. Built with the SDK alone.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "mod.hpp"
#include "mod_multi_view.hpp"
#include "mod_w0_internal.h"

namespace acmod {

using namespace w0_impl;

namespace {

constexpr uint64_t kSelfCheckAt[] = {300, 900};  // the process's scene frames the depth copy is checked at
constexpr uint32_t kSampledFrames = 3;          // the first scene frames of a session sampled for the twins' census
constexpr uint32_t kPixelSlot = 9;              // the pixel twins' constant buffer (mod_main.cpp's kPixelRemapSlot)
constexpr size_t kCacheMax = 8192;

// A multisampled depth texture's shader-readable format (its depth plane).
DXGI_FORMAT depth_read_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

}  // namespace

namespace w0_impl {

double ms_since(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

}  // namespace w0_impl

void W0::on_targets(void* c, uint32_t count, void* const* rtvs, void* dsv) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    w1_views_off(context);
    void* rtv0 = count && rtvs ? rtvs[0] : nullptr;
    uint32_t colours = 0;
    for (uint32_t i = 0; i < count && i < 8 && rtvs; ++i)
        colours += rtvs[i] != nullptr;
    const Target colour = describe(rtv0, false), depth = describe(dsv, true);
    if (!copies_.empty())
        note_writes(count, rtvs, dsv);
    w2_note_targets(count, rtvs);  // (W2: a game eye image drawn after OpenComposite copied it)
    boundRtv_ = rtv0;
    singleColourOnly_ = colours == 1 && !dsv;
    boundResource_ = const_cast<void*>(colour.resource);
    boundFormat_ = colour.format;
    boundSamples_ = colour.samples;
    boundW_ = rtv0 ? colour.width : depth.width;
    boundH_ = rtv0 ? colour.height : depth.height;
    drawnSinceBind_ = false;
    const BindKind kind = bind_kind(rtv0 != nullptr, colour, dsv != nullptr, depth, tracker_.width(), tracker_.height());
    boundKind_ = kind;
    tracker_.bind(kind, {colour.format, colours, dsv != nullptr});
    w1_targets(count, rtvs, dsv, kind);
    if (kind == BindKind::Scene) {
        costEyeW_ = boundW_;  // (0.9.5: the eye size drawn, for the cost's lines)
        costEyeH_ = boundH_;
        if (boundResource_ != sceneResource_ || !sceneWide_.known) {
            sceneResource_ = boundResource_;
            sceneWide_ = widened_of(sceneResource_);
        }
        if (depth.resource != depthResource_ || !depthWide_.known) {
            depthResource_ = const_cast<void*>(depth.resource);
            depthWide_ = widened_of(depthResource_);
        }
        // Every widened texture the eyes' scene binds (all its render targets and the depth), said once each.
        for (uint32_t i = 0; i <= count && i < 9; ++i) {
            void* view = i < count && rtvs ? rtvs[i] : (i == count ? dsv : nullptr);
            if (!view)
                continue;
            ID3D11Resource* res = nullptr;
            static_cast<ID3D11View*>(view)->GetResource(&res);
            if (!res)
                continue;
            const Widened w = widened_of(res);
            res->Release();
            if (!w.widened)
                continue;
            const std::string id = printf_string("%u/%u/%u", w.format, w.samples, i);
            if (std::find(widenedSaid_.begin(), widenedSaid_.end(), id) == widenedSaid_.end() && widenedSaid_.size() < 16) {
                widenedSaid_.push_back(id);
                const uint64_t extra = (static_cast<uint64_t>(w.w) * w.h - static_cast<uint64_t>(w.askedW) * w.askedH);
                log(printf_string("session %u: the eyes' scene binds a widened %s: %s x%u, asked %ux%u, made %ux%u (%llu "
                                  "extra texels a sample)",
                                  sessions_, i == count ? "depth" : printf_string("render target %u", i).c_str(),
                                  format_name(w.format).c_str(), w.samples, w.askedW, w.askedH, w.w, w.h,
                                  static_cast<unsigned long long>(extra)));
            }
        }
        if (!sceneSaid_) {
            sceneSaid_ = true;
            if (sceneWide_.widened && depthWide_.widened)
                log(printf_string("session %u: the eye's scene target and depth are widened (%ux%u -> %ux%u): W0 runs; %s",
                                  sessions_, sceneWide_.askedW, sceneWide_.askedH, sceneWide_.w, sceneWide_.h,
                                  device_note().c_str()));
            else
                log(printf_string("session %u: the eye's scene target %s and its depth %s: this session runs stock (the "
                                  "textures were made before the rule was armed, or on a device that isn't hooked; "
                                  "ac_widen %d, the rule %s); %s%s",
                                  sessions_, sceneWide_.widened ? "is widened" : "is NOT widened",
                                  depthWide_.widened ? "is widened" : "is NOT widened", settings_.widen ? 1 : 0,
                                  armed_.load() ? "armed" : "not armed", device_note().c_str(),
                                  not_widened_note().c_str()));
        }
    }
    // Eye 0's final: the eye-size 8-bit target its post's LAST 8-bit pass drew into (taken at that pass's first draw).
    finalPending_ = tracker_.phase() == Phase::Post && tracker_.eye() == 0 && kind == BindKind::Final8;
    // W2: each eye's final (the last eye-size 8-bit target its post binds), to know it in OpenComposite's copies.
    if (tracker_.phase() == Phase::Post && kind == BindKind::Final8)
        w2_note_final(boundResource_);
    look_targets(kind, static_cast<DXGI_FORMAT>(colour.format));
    if (resolveOn_) resolve_bind(kind);  // (0.9.18: the eye's binds counted, its final known)
}

void W0::on_clear_depth(void* c, void* dsv, uint32_t flags) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    w1_views_off(context);
    if (!(flags & D3D11_CLEAR_DEPTH) || !dsv)
        return;
    const Target cleared = describe(dsv, true);
    if (resolveOn_) resolve_call(ResolveCallKind::ClearDepth, const_cast<void*>(cleared.resource), 0);
    copies_.written(cleared.resource);
    if (w1Settings_.on && widened_of(const_cast<void*>(cleared.resource)).widened) {
        ++w1c_.clearsDepth;
        ++w1Since_.clearsDepth;
    }
    const int before = tracker_.eye();
    if (!tracker_.depth_clear(cleared))
        return;
    if (before == 0 && tracker_.eye() == 1) {
        eye0_final_done(context);
        look_eye_end(context, 0);
        resolve_eye_end(context, 0);  // (0.9.18)
    }
    w1_eye_start(context);
    w2_eye_start(context);
    cost_eye_start(context);
    mask_eye_start(tracker_.eye());
    if (tracker_.eye() == 0) {
        // The self-check's frames (the process's scene frames, counted at the frame's end: this frame is the next), and
        // the mid-scene check tried again where its grid couldn't judge.
        selfCheckPending_ = false;
        for (uint64_t at : kSelfCheckAt)
            selfCheckPending_ = selfCheckPending_ || sceneFramesTotal_ + 1 == at;
        selfCheckPending_ = selfCheckPending_ || (midRetryAt_ && sceneFramesTotal_ + 1 == midRetryAt_);
        selfCheckPending_ = selfCheckPending_ && settings_.checks && !quiet_;  // (0.9.0: only with ac_checks)
        dustPending_ = settings_.save && is_dust_frame(sceneFramesTotal_ + 1);
        midDone_ = postDone_ = false;
        cameraWanted_ = settings_.checks && !quiet_ && cameraReads_.size() < 8 &&
                        (!cameraRead_ || (current_ % kSummaryEvery) == kSummaryEvery - 3);
    }
}

void W0::on_clear_target(void* c, void* rtv) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    w1_views_off(static_cast<ID3D11DeviceContext*>(c));
    if (resolveOn_ && rtv) {  // (0.9.18: the watch's window)
        ID3D11Resource* cleared = nullptr;
        static_cast<ID3D11View*>(rtv)->GetResource(&cleared);
        resolve_call(ResolveCallKind::ClearTarget, cleared, 0);
        release(cleared);
    }
    if (w1Settings_.on && rtv) {
        ID3D11Resource* cleared = nullptr;
        static_cast<ID3D11View*>(rtv)->GetResource(&cleared);
        if (widened_of(cleared).widened) {
            ++w1c_.clearsColour;
            ++w1Since_.clearsColour;
        }
        release(cleared);
    }
    if (rtv && w2_sources_open()) {
        ID3D11Resource* cleared = nullptr;
        static_cast<ID3D11View*>(rtv)->GetResource(&cleared);
        w2_note_written(cleared);
        release(cleared);
    }
    if (copies_.empty() || !rtv)
        return;
    ID3D11Resource* resource = nullptr;
    static_cast<ID3D11View*>(rtv)->GetResource(&resource);
    copies_.written(resource);
    release(resource);
}

// Targets bound (while copies exist): every multisampled one is about to be written, so a copy of it is stale (a
// read-only depth isn't written). Conservative: a bind that draws nothing only costs a copy made again.
void W0::note_writes(uint32_t count, void* const* rtvs, void* dsv) {
    for (uint32_t i = 0; rtvs && i < count && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        auto* rtv = static_cast<ID3D11RenderTargetView*>(rtvs[i]);
        if (!rtv)
            continue;
        D3D11_RENDER_TARGET_VIEW_DESC d = {};
        rtv->GetDesc(&d);
        if (d.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMS && d.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY)
            continue;
        ID3D11Resource* resource = nullptr;
        rtv->GetResource(&resource);
        copies_.written(resource);
        release(resource);
    }
    if (auto* view = static_cast<ID3D11DepthStencilView*>(dsv)) {
        D3D11_DEPTH_STENCIL_VIEW_DESC d = {};
        view->GetDesc(&d);
        if (!(d.Flags & D3D11_DSV_READ_ONLY_DEPTH)) {
            ID3D11Resource* resource = nullptr;
            view->GetResource(&resource);
            copies_.written(resource);
            release(resource);
        }
    }
}

void W0::on_draw(void* c, int32_t entry, uint32_t drawCount, uint32_t instances) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    // (0.9.7: timed only with ac_checks: a player's launch has no timers per draw)
    const bool timed = settings_.checks;
    LARGE_INTEGER start = {};
    if (timed)
        QueryPerformanceCounter(&start);
    unseenDraw_ = false;
    w1Draw_ = false;
    if (!drawnSinceBind_) {
        drawnSinceBind_ = true;
        if (finalPending_) {
            finalPending_ = false;
            finalResource_ = boundResource_;
        }
        tracker_.pass_drawn();
        // An eye's post starts: its scene part is over (W1's GPU stamp, room compares, ac_save; W2's snapshots).
        if (tracker_.phase() == Phase::Post && tracker_.eye() >= 0 && tracker_.eye() != w1PostEye_) {
            w1PostEye_ = tracker_.eye();
            w1_views_off(context);
            cost_scene_end(context);
            w1_scene_end(context);
            fence_scene_end(context, tracker_.eye());  // (0.9.17: before the upscaler's evaluation changes it)
            up_hw_resolve(context, tracker_.eye());  // (0.9.11: after a ResolveSubresource, the depth complete now)
            fence_post_start(context, tracker_.eye());  // (0.9.17: the cycle's marker after a ResolveSubresource)
            look_scene_end(context, tracker_.eye());
            resolve_post_start(tracker_.eye());  // (0.9.18: a ResolveSubresource after this is said so)
        }
        w2_pass_start();
        // The eyes' scene passes keep the game's own viewport: the whole eye at 0,0.
        if (boundKind_ == BindKind::Scene && tracker_.phase() == Phase::Scene) {
            ++counts_.sceneViewports;
            ++sinceSummary_.sceneViewports;
            const uint32_t W = tracker_.width(), H = tracker_.height();
            if (lastVpCount_ != 1 || lastVp_[0] != 0 || lastVp_[1] != 0 || lastVp_[2] != static_cast<float>(W) ||
                lastVp_[3] != static_cast<float>(H)) {
                ++counts_.sceneViewportsOther;
                ++sinceSummary_.sceneViewportsOther;
                sinceSummary_.lastOtherViewport = printf_string("%u viewport%s, the first %g,%g %gx%g", lastVpCount_,
                                                                lastVpCount_ == 1 ? "" : "s", lastVp_[0], lastVp_[1],
                                                                lastVp_[2], lastVp_[3]);
            }
        }
    }
    w2_census_draw();
    look_draw(context);
    if (resolveOn_) resolve_draw(context);  // (0.9.18: scene draws counted, the resolve's window, the post's shaders)
    if ((fgenLive_ || upLive_) && boundKind_ == BindKind::Scene)  // (0.9.8: cbCamera at each eye's first scene draw)
        fgen_scene_draw(context);
    if (cameraWanted_ && boundKind_ == BindKind::Scene && tracker_.eye() == 0) {  // cbCamera bound at eye 0's first draw
        cameraWanted_ = false;
        camera_copy(context);
    }
    // The twins' census of the eyes' scene draws, in the session's first frames and once per summary.
    if (!w1_candidate())
        w1_views_off(context);  // (W0's own draws below, and the game's draw, as stock)
    const bool sampled = boundKind_ == BindKind::Scene && tracker_.phase() == Phase::Scene &&
                         (counts_.sceneFrames < kSampledFrames || current_ % kSummaryEvery == kSummaryEvery - 2);
    if (sampled) {
        if (sampledLast_ != current_) {
            sampledLast_ = current_;
            ++counts_.sampledFrames;
        }
        ID3D11VertexShader* vs = nullptr;
        context->VSGetShader(&vs, nullptr, nullptr);
        ID3D11PixelShader* ps = nullptr;
        context->PSGetShader(&ps, nullptr, nullptr);
        const VsInfo vsi = vs ? vs_info(vs) : VsInfo();
        const PsInfo psi = ps ? ps_info(ps) : PsInfo();
        const bool vsTwin = vsi.twin, psTwin = psi.positionTwin;
        const bool vsUnseen = vs && marksSeen_ && !vsi.seen, psUnseen = ps && marksSeen_ && !psi.seen;
        ++counts_.sceneDraws;
        ++sinceSummary_.sceneDraws;
        counts_.sceneDrawsVsTwin += vsTwin ? 1 : 0;
        sinceSummary_.sceneDrawsVsTwin += vsTwin ? 1 : 0;
        counts_.sceneDrawsPsTwin += psTwin ? 1 : 0;
        sinceSummary_.sceneDrawsPsTwin += psTwin ? 1 : 0;
        counts_.sceneDrawsVsUnseen += vsUnseen ? 1 : 0;
        sinceSummary_.sceneDrawsVsUnseen += vsUnseen ? 1 : 0;
        counts_.sceneDrawsPsUnseen += psUnseen ? 1 : 0;
        sinceSummary_.sceneDrawsPsUnseen += psUnseen ? 1 : 0;
        release(vs);
        release(ps);
    }
    stretchDraw_ = stretchMeasured_ = scaleDraw_ = false;
    measureCandidate_ = -1;
    if (sceneWide_.widened || depthWide_.widened)
        dims_check(context);
    if (settings_.depthCopyFix && (sceneWide_.widened || depthWide_.widened) && !swapped_ && unseenSwaps_.empty()) {
        if (settings_.stretchMeasure)
            stretch_candidates(context, entry, drawCount, instances);
        else
            depth_copy_fix(context, entry, drawCount, instances);
        if (settings_.sampleScale && boundKind_ != BindKind::Scene)
            other_scale_reader(context, entry, drawCount, instances);
    }
    if ((selfCheckPending_ || dustPending_) && !midDone_ && check_ == Check::None)
        mid_check_before(context, entry, drawCount, instances);
    if (uiLive_)
        fgen_ui_draw(context);  // (0.9.9: the UI mask: is this the HUD's draw? Before W1 binds its twins)
    const double ms = (timed ? ms_since(start) : 0.0);
    counts_.checkMs += ms;
    sinceSummary_.checkMs += ms;
    if (fenceOn_)
        fence_draw_before(context);  // (0.9.17: before W1 reads fenceA2c_)
    else
        fenceA2c_ = false;
    w1_before(context, entry);  // (timed on its own)
    carsDoubled_ = w1Draw_;     // (0.9.11: the cars census: this draw doubled into the focus view)
    if (fenceOn_) fence_draw_after_w1(context);  // (0.9.17: the census's path, phase i's guard: right before the draw)
}

void W0::on_draw_after(void* c, int32_t entry, uint32_t count, uint32_t start) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    if (w1Draw_)
        w1_after(context);
    if (fenceOn_)
        fence_draw_after(context);  // (0.9.17: phase i's sample mask put back; the marker after a resolve draw)
    if (resolveOn_ || resolveRecord_)
        resolve_draw_after(context);  // (0.9.18: the resolve draw recorded; phase k's box after it; 0.9.19: the fix)
    look_draw_after(context);
    if (check_ == Check::None && !swapped_ && unseenSwaps_.empty() && measureCandidate_ < 0)
        return;
    if (check_ != Check::None)
        self_check(context);  // the pass's output as the draw left it
    if (check_ == Check::Mid)
        grid_read(context);
    if (check_ == Check::Mid && midSave_)
        save_mid(context);
    if (measureCandidate_ >= 0)
        measure_after(context);  // the stretch candidate's output as the draw left it
    if (swapped_)
        restore(context);
    if (!unseenSwaps_.empty())
        restore_unseen(context);
    if (check_ == Check::Mid && checkChanged_ && selfCheckPending_)
        negative_control(context, entry, count, start);  // the game's own state again: the draw as it was
    release(checkSrv_);
    check_ = Check::None;
}

const W0::PsInfo& W0::ps_info(ID3D11PixelShader* ps) {
    if (const PsInfo* last = psLast_.find(ps))
        return *last;
    if (const auto it = psInfo_.find(ps); it != psInfo_.end()) {
        psLast_.remember(ps, &it->second);  // (node-based map: the reference stays until the cache is cleared)
        return it->second;
    }
    PsInfo info;
    UINT seen = 0, seenSize = sizeof(seen);
    info.seen = SUCCEEDED(ps->GetPrivateData(sqvfr::kMultiViewShaderSeen, &seenSize, &seen)) && seen == 1;
    UINT size = sizeof(info.registers);
    info.marked = SUCCEEDED(ps->GetPrivateData(sqvfr::kMultiViewMsDimsRegisters, &size, info.registers)) &&
                  size == sizeof(info.registers);
    if (info.marked) {
        UINT ts = sizeof(info.twin);
        if (FAILED(ps->GetPrivateData(sqvfr::kMultiViewMsDimsTwin, &ts, &info.twin)))
            info.twin = nullptr;
    }
    sqvfr::MultiViewShaderIdentity id;
    UINT idSize = sizeof(id);
    if (SUCCEEDED(ps->GetPrivateData(sqvfr::kMultiViewShaderIdentity, &idSize, &id)) && idSize >= 16) {
        info.identified = true;
        info.hash = id.hash;
        info.facts = id.facts;
    }
    UINT ps2 = sizeof(info.posTwin);
    if (FAILED(ps->GetPrivateData(sqvfr::kMultiViewPixelPositionTwin, &ps2, &info.posTwin)))
        info.posTwin = nullptr;  // (held while cached: W1 binds it)
    info.positionTwin = info.posTwin != nullptr;
    // 0.3.7: the registers it declares, those it samples through a Texture2D declaration, its sample-scale twin.
    sqvfr::MultiViewShaderResources resources;
    UINT resourcesSize = sizeof(resources);
    if (SUCCEEDED(ps->GetPrivateData(sqvfr::kMultiViewShaderResources, &resourcesSize, &resources)) &&
        resourcesSize >= sizeof(resources)) {
        info.resourcesKnown = true;
        std::memcpy(info.declared, resources.declared, sizeof(info.declared));
    }
    UINT scaleSize = sizeof(info.scaleRegisters);
    if (SUCCEEDED(ps->GetPrivateData(sqvfr::kMultiViewSampleScaleRegisters, &scaleSize, info.scaleRegisters)) &&
        scaleSize == sizeof(info.scaleRegisters)) {
        UINT ts = sizeof(info.scaleTwin);
        if (FAILED(ps->GetPrivateData(sqvfr::kMultiViewSampleScaleTwin, &ts, &info.scaleTwin)))
            info.scaleTwin = nullptr;
    } else {
        std::memset(info.scaleRegisters, 0, sizeof(info.scaleRegisters));
    }
    if (psInfo_.size() >= kCacheMax)
        clear_ps_cache();
    const PsInfo& made = psInfo_.emplace(ps, info).first->second;
    psLast_.remember(ps, &made);
    return made;
}

const W0::VsInfo& W0::vs_info(ID3D11VertexShader* vs) {
    if (const VsInfo* last = vsLast_.find(vs))
        return *last;
    if (const auto it = vsInfo_.find(vs); it != vsInfo_.end()) {
        vsLast_.remember(vs, &it->second);
        return it->second;
    }
    const int32_t backend = host_ && host_->size >= offsetof(SqvfrHost, multi_view_shaders_backend) + sizeof(void*) &&
                                    host_->multi_view_shaders_backend
                                ? host_->multi_view_shaders_backend()
                                : SQVFR_MVS_BACKEND_NONE;
    // Both twins, held while cached (W1 binds them; W0 counts the backend's).
    VsInfo info;
    UINT size = sizeof(info.nvTwin);
    if (FAILED(vs->GetPrivateData(sqvfr::kMultiViewTwin, &size, &info.nvTwin)))
        info.nvTwin = nullptr;
    size = sizeof(info.instTwin);
    if (FAILED(vs->GetPrivateData(sqvfr::kMultiViewInstancedTwin, &size, &info.instTwin)))
        info.instTwin = nullptr;
    info.twin = (backend == SQVFR_MVS_BACKEND_INSTANCED ? info.instTwin : info.nvTwin) != nullptr;
    UINT seen = 0, seenSize = sizeof(seen);
    info.seen = SUCCEEDED(vs->GetPrivateData(sqvfr::kMultiViewShaderSeen, &seenSize, &seen)) && seen == 1;
    sqvfr::MultiViewShaderIdentity id;
    UINT idSize = sizeof(id);
    if (SUCCEEDED(vs->GetPrivateData(sqvfr::kMultiViewShaderIdentity, &idSize, &id)) && idSize >= 16) {
        info.identified = true;
        info.hash = id.hash;
        info.facts = id.facts;
    }
    if (vsInfo_.size() >= kCacheMax)
        clear_vs_cache();
    const VsInfo& made = vsInfo_.emplace(vs, info).first->second;
    vsLast_.remember(vs, &made);
    return made;
}

// The draw about to go on: a pixel shader that asks a widened multisampled texture its size draws with its MS-dims
// twin, the asked size in its row; put back in on_draw_after. A pixel shader the service never saw made (no seen mark,
// with a core that marks them) reads asked-size copies of the widened multisampled textures it reads (unseen_reader).
void W0::dims_check(ID3D11DeviceContext* context) {
    ID3D11PixelShader* ps = nullptr;
    ID3D11ClassInstance* instances[16] = {};
    UINT n = 16;
    context->PSGetShader(&ps, instances, &n);
    if (!ps) {
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    const PsInfo& info = ps_info(ps);
    if (marksSeen_ && !info.seen) {
        unseen_reader(context, ps);
        release(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    if (!info.marked) {
        release(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    // The registers it asks: each texture bound there, its size as the game asked for it.
    sqvfr::MultiViewPixelConstants k = {};
    bool anyWidened = false;
    uint32_t highest = 0, widenedRegister = 0;
    ID3D11ShaderResourceView* widenedSrv = nullptr;
    for (uint32_t reg = 0; reg < 128; ++reg) {
        if (!((info.registers[reg / 32] >> (reg % 32)) & 1))
            continue;
        ID3D11ShaderResourceView* srv = nullptr;
        context->PSGetShaderResources(reg, 1, &srv);
        if (!srv)
            continue;
        ID3D11Resource* res = nullptr;
        srv->GetResource(&res);
        const Widened w = res ? widened_of(res) : Widened();
        uint32_t aw = w.askedW, ah = w.askedH;
        if (!w.widened && res) {  // its own size (GetDesc of a texture not widened is its real one)
            ID3D11Texture2D* t = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
                D3D11_TEXTURE2D_DESC d = {};
                t->GetDesc(&d);
                aw = d.Width;
                ah = d.Height;
                t->Release();
            }
        }
        release(res);
        sqvfr::multi_view_ms_dims(k, reg, aw, ah);
        highest = std::max(highest, reg);
        if (w.widened && !anyWidened) {
            anyWidened = true;
            widenedRegister = reg;
            widenedSrv = srv;
            srv = nullptr;
        }
        release(srv);
    }
    if (!anyWidened) {
        release(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    if (!info.twin) {
        ++counts_.unhandled;
        ++sinceSummary_.unhandled;
        release(widenedSrv);
        release(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    // The constant buffer (the whole MultiViewPixelConstants, written when a row changed).
    if (!dimsCb_) {
        D3D11_BUFFER_DESC bd = {sizeof(sqvfr::MultiViewPixelConstants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0,
                                0, 0};
        if (FAILED(device_->CreateBuffer(&bd, nullptr, &dimsCb_)))
            dimsCb_ = nullptr;
    }
    if (!dimsCb_) {
        release(widenedSrv);
        release(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(&k);
    if (dimsUploaded_.size() != sizeof(k) || std::memcmp(dimsUploaded_.data(), bytes, sizeof(k)) != 0) {
        context->UpdateSubresource(dimsCb_, 0, nullptr, &k, 0, 0);
        dimsUploaded_.assign(bytes, bytes + sizeof(k));
    }
    (void)highest;
    // The game's pixel shader and slot 9 kept for draw_after; the twin and the sizes bound.
    prevPs_ = ps;
    std::memcpy(prevInstances_, instances, sizeof(instances));
    prevInstanceCount_ = n;
    save_pixel_slot(context);
    context->PSSetConstantBuffers(kPixelSlot, 1, &dimsCb_);
    context->PSSetShader(info.twin, instances, n);
    swapped_ = true;
    release(swapDepthSrv_);
    swapDepthSrv_ = widenedSrv;
    swapRegister_ = widenedRegister;
    ++counts_.dimsDraws;
    ++sinceSummary_.dimsDraws;
    const int e = tracker_.eye();
    const std::string where = e < 0 ? std::string("no eye")
                              : printf_string("eye %d %s, a %s x%u %s pass", e, phase_name(tracker_.phase()),
                                              format_name(boundFormat_).c_str(), boundSamples_,
                                              boundW_ == tracker_.width() && boundH_ == tracker_.height() ? "eye-size"
                                                                                                         : "other-size");
    if (sinceSummary_.dimsPasses.find(where) == std::string::npos && sinceSummary_.dimsPasses.size() < 400)
        sinceSummary_.dimsPasses += (sinceSummary_.dimsPasses.empty() ? "" : "; ") + where;
    check_before(context, nullptr);
}

bool W0::bind_scale_twin(ID3D11DeviceContext* context, ID3D11PixelShader* twin, const Candidate& c) {
    if (!twin || swapped_ || !device_)
        return false;
    // Each widened source's row: asked / real (ac_sample_scale_fail: every row 1, the twin repairing nothing).
    sqvfr::MultiViewPixelConstantsScaled k = {};
    if (!settings_.sampleScaleFail)
        for (uint32_t i = 0; i < c.nSources; ++i) {
            const StretchSource& s = c.sources[i];
            sqvfr::multi_view_sample_scale(k, s.slot, s.w.askedW, s.w.askedH, s.w.w, s.w.h);
        }
    if (!scaleCb_) {
        D3D11_BUFFER_DESC bd = {sizeof(k), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device_->CreateBuffer(&bd, nullptr, &scaleCb_)))
            scaleCb_ = nullptr;
    }
    if (!scaleCb_)
        return false;
    const auto* bytes = reinterpret_cast<const uint8_t*>(&k);
    if (scaleUploaded_.size() != sizeof(k) || std::memcmp(scaleUploaded_.data(), bytes, sizeof(k)) != 0) {
        context->UpdateSubresource(scaleCb_, 0, nullptr, &k, 0, 0);
        scaleUploaded_.assign(bytes, bytes + sizeof(k));
    }
    // The game's pixel shader (with its class instances) and pixel slot kept for draw_after (restore); the twin bound.
    ID3D11ClassInstance* instances[16] = {};
    UINT n = 16;
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, instances, &n);
    prevPs_ = ps;
    std::memcpy(prevInstances_, instances, sizeof(instances));
    prevInstanceCount_ = n;
    save_pixel_slot(context);
    context->PSSetConstantBuffers(kPixelSlot, 1, &scaleCb_);
    context->PSSetShader(twin, instances, n);
    swapped_ = true;
    return true;
}

std::string W0::pass_kind() const {
    const int e = tracker_.eye();
    if (e < 0)
        return "no eye";
    if (tracker_.phase() == Phase::Post)
        return printf_string("eye %d post", e);
    return printf_string(boundKind_ == BindKind::Scene ? "eye %d scene" : "eye %d side pass", e);
}

// A draw whose pixel shader the service never saw made: each widened multisampled texture it has bound is swapped for its
// asked-size copy (made or refreshed now, the game's state restored; ac_unseen_copy), the game's view put back in
// on_draw_after. The shader's bytecode isn't known, so every widened multisampled view bound counts as read.
void W0::unseen_reader(ID3D11DeviceContext* context, ID3D11PixelShader* ps) {
    constexpr UINT kSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    ID3D11ShaderResourceView* srvs[kSlots] = {};
    context->PSGetShaderResources(0, kSlots, srvs);
    ID3D11ShaderResourceView* midDepth = nullptr;
    bool any = false;
    const bool timed =
        settings_.checks && (counts_.sceneFrames < kSampledFrames || current_ % kSummaryEvery == kSummaryEvery - 2);
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        ID3D11ShaderResourceView* srv = srvs[slot];
        if (!srv)
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        srv->GetDesc(&sd);
        if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMS && sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY)
            continue;
        ID3D11Resource* res = nullptr;
        srv->GetResource(&res);
        const Widened w = widened_of(res);
        bool depth = false;
        if (w.widened) {
            ID3D11Texture2D* t = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
                D3D11_TEXTURE2D_DESC d = {};
                t->GetDesc(&d);
                depth = (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
                t->Release();
            }
        }
        release(res);
        if (!w.widened)
            continue;
        any = true;
        if (std::find(unseenShaders_.begin(), unseenShaders_.end(), ps) == unseenShaders_.end() &&
            unseenShaders_.size() < 256) {
            unseenShaders_.push_back(ps);
            const std::string kind = printf_string("%s reads the %s %s", pass_kind().c_str(), depth ? "depth" : "colour",
                                                   format_name(sd.Format).c_str());
            if (unseenKinds_.find(kind) == std::string::npos && unseenKinds_.size() < 400)
                unseenKinds_ += (unseenKinds_.empty() ? "" : "; ") + kind;
        }
        const bool said = std::any_of(unseenSaid_.begin(), unseenSaid_.end(),
                                      [&](const UnseenReader& r) { return r.ps == ps && r.slot == slot; });
        if (!said && unseenSaid_.size() < kSaidMax) {
            unseenSaid_.push_back({ps, slot});
            log(printf_string("session %u: unseen reader: pixel shader %p (no seen mark: made before the multi-view "
                              "service saw the device, so no twin) reads a widened multisampled %s, view %s x%u (asked "
                              "%ux%u, made %ux%u), at t%u in %s, drawing into %s x%u %ux%u: %s",
                              sessions_, static_cast<const void*>(ps), depth ? "depth" : "colour",
                              format_name(sd.Format).c_str(), w.samples, w.askedW, w.askedH, w.w, w.h, slot,
                              pass_kind().c_str(), boundRtv_ ? format_name(boundFormat_).c_str() : "no colour",
                              boundSamples_, boundW_, boundH_,
                              settings_.unseenCopy ? "its asked-size copy bound for its draws"
                                                   : "left as it is (ac_unseen_copy 0)"));
        }
        if (depth && !midDepth) {
            midDepth = srv;
            midDepth->AddRef();
        }
        if (!settings_.unseenCopy) {
            ++counts_.notCopied;
            ++sinceSummary_.notCopied;
            continue;
        }
        if (timed)
            copies_.time_next();
        LARGE_INTEGER t0;
        QueryPerformanceCounter(&t0);
        AskedCopies::Outcome outcome = AskedCopies::Outcome::Skipped;
        std::string why;
        w1_views_off(context);  // (the copy is drawn as stock)
        ID3D11ShaderResourceView* copy = copies_.get(context, srv, w.askedW, w.askedH, outcome, why);
        const double ms = ms_since(t0);
        counts_.copyIssueMs += ms;
        sinceSummary_.copyIssueMs += ms;
        if (!copy) {
            ++counts_.copiesSkipped;
            ++sinceSummary_.copiesSkipped;
            if (std::find(skippedSaid_.begin(), skippedSaid_.end(), why) == skippedSaid_.end() &&
                skippedSaid_.size() < kSaidMax) {
                skippedSaid_.push_back(why);
                log(printf_string("session %u: an unseen reader's widened view at t%u NOT copied (%s): the draw reads it "
                                  "as it is",
                                  sessions_, slot, why.c_str()));
            }
            continue;
        }
        if (outcome == AskedCopies::Outcome::Copied) {
            ++counts_.copies;
            ++sinceSummary_.copies;
        } else {
            ++counts_.copiesReused;
            ++sinceSummary_.copiesReused;
        }
        context->PSSetShaderResources(slot, 1, &copy);
        unseenSwaps_.push_back({slot, srv, copy});  // the game's view's reference kept until it goes back
        srvs[slot] = nullptr;
    }
    for (ID3D11ShaderResourceView*& srv : srvs)
        release(srv);
    unseenDraw_ = any;
    if (any) {
        ++counts_.unseenDraws;
        ++sinceSummary_.unseenDraws;
    }
    check_before(context, midDepth);
    release(midDepth);
}

void W0::restore_unseen(ID3D11DeviceContext* context) {
    for (UnseenSwap& s : unseenSwaps_) {
        context->PSSetShaderResources(s.slot, 1, &s.game);
        release(s.game);
        release(s.copy);
    }
    unseenSwaps_.clear();
}

// Whether the draw about to go on is one a self-check frame compares (eye 0's): the mid-scene depth copy (the first
// eye-size R32F side pass in its scene part reading the widened multisampled depth, `midDepth` from the unseen path or
// the twin's), or the post's (the first eye-size R32F post pass drawn by an MS-dims twin).
void W0::check_before(ID3D11DeviceContext* context, ID3D11ShaderResourceView* midDepth) {
    check_ = Check::None;
    checkChanged_ = false;
    if ((!selfCheckPending_ && !dustPending_) || tracker_.eye() != 0)
        return;
    if (!boundRtv_ || boundFormat_ != DXGI_FORMAT_R32_FLOAT || boundSamples_ > 1 || boundW_ != tracker_.width() ||
        boundH_ != tracker_.height())
        return;
    (void)midDepth;  // the mid-scene copy is found by what it writes (mid_check_before), whatever it reads
    if (tracker_.phase() == Phase::Post && swapped_ && swapDepthSrv_ && !postDone_) {
        postDone_ = true;
        cb_dump(context, prevPs_, "post depth copy", false);  // the game's shader's marks; its twin bound
        if (!selfCheckPending_)
            return;  // an ac_save frame alone: dumped, not compared
        check_ = Check::Post;
        checkSrv_ = swapDepthSrv_;
        checkSrv_->AddRef();
        checkChanged_ = true;
    }
}

ID3D11ShaderResourceView* W0::own_depth_view() {
    if (depthViewOf_ != depthResource_) {
        release(depthSrv_);
        depthViewOf_ = depthResource_;
        depthSrvTried_ = false;
    }
    if (depthSrv_ || depthSrvTried_ || !depthResource_)
        return depthSrv_;
    depthSrvTried_ = true;
    auto* res = static_cast<ID3D11Resource*>(depthResource_);
    ID3D11Texture2D* t = nullptr;
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t)
        return nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    t->GetDesc(&d);
    t->Release();
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = depth_read_format(d.Format);
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    if (sd.Format == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count < 2 || !(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
        FAILED(device_->CreateShaderResourceView(res, &sd, &depthSrv_))) {
        depthSrv_ = nullptr;
        log(printf_string("self-check: the eye's depth (format %u x%u, bind 0x%x) can't be read by a shader of W0's: A "
                          "is the mid-scene pass's own multisampled depth read",
                          static_cast<unsigned>(d.Format), d.SampleDesc.Count, d.BindFlags));
    }
    return depthSrv_;
}

// The mid-scene depth copy by what it writes (see mod_w0.h); its multisampled reads said in its line.
bool W0::mid_copy_shape(int32_t entry, uint32_t count, uint32_t instances) const {
    if (tracker_.eye() < 0 || tracker_.phase() != Phase::Scene || boundKind_ == BindKind::Scene || !boundRtv_ ||
        boundFormat_ != DXGI_FORMAT_R32_FLOAT || boundSamples_ > 1 || boundW_ != tracker_.width() ||
        boundH_ != tracker_.height())
        return false;
    const bool fullScreenCount = count == 3 || count == 4 || count == 6;
    const bool plain = entry == SQVFR_D3D11_DRAW || entry == SQVFR_D3D11_DRAW_INDEXED ||
                       ((entry == SQVFR_D3D11_DRAW_INSTANCED || entry == SQVFR_D3D11_DRAW_INDEXED_INSTANCED) &&
                        instances == 1);
    const bool covers = lastVpCount_ >= 1 && lastVp_[0] == 0 && lastVp_[1] == 0 &&
                        lastVp_[2] == static_cast<float>(tracker_.width()) &&
                        lastVp_[3] == static_cast<float>(tracker_.height());
    return plain && fullScreenCount && covers;
}

void W0::mid_check_before(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t instances) {
    // Either eye's (0.4.0): the first pass of the shape in the frame, eye 0's or, where eye 0 drew none, eye 1's.
    if (tracker_.eye() < 0 || !mid_copy_shape(entry, count, instances))
        return;
    midEye_ = tracker_.eye();
    // What it reads: its multisampled views (as bound now: W0's asked-size copy where it swapped one in).
    constexpr UINT kSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    ID3D11ShaderResourceView* srvs[kSlots] = {};
    context->PSGetShaderResources(0, kSlots, srvs);
    midReads_.clear();
    ID3D11ShaderResourceView* fallback = nullptr;
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        ID3D11ShaderResourceView* srv = srvs[slot];
        if (!srv)
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        srv->GetDesc(&sd);
        if (sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS) {
            ID3D11Resource* res = nullptr;
            srv->GetResource(&res);
            const CopySide s = side_of(res);
            if (midReads_.size() < 300)
                midReads_ += printf_string("%st%u %s view of %s", midReads_.empty() ? "" : ", ", slot,
                                           format_name(sd.Format).c_str(), side_text(s).c_str());
            if (!fallback && (sd.Format == DXGI_FORMAT_R32_FLOAT || sd.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS)) {
                fallback = srv;
                fallback->AddRef();
            }
            release(res);
        }
        release(srvs[slot]);
    }
    if (midReads_.empty())
        midReads_ = "no multisampled texture";
    ID3D11ShaderResourceView* a = own_depth_view();
    midOwnDepth_ = a != nullptr;
    if (!a)
        a = fallback;
    if (!a) {
        midDone_ = true;
        log(printf_string("self-check (scene frame %llu): the mid-scene depth copy found (eye %d, reads %s) but neither "
                          "W0's view of the eye's depth nor a multisampled depth it reads: not compared",
                          static_cast<unsigned long long>(sceneFramesTotal_ + 1), midEye_, midReads_.c_str()));
        return;
    }
    midDone_ = true;
    check_ = Check::Mid;
    release(checkSrv_);
    checkSrv_ = a;
    checkSrv_->AddRef();
    release(fallback);
    checkChanged_ = swapped_ || !unseenSwaps_.empty();
    midSave_ = dustPending_;
    // What its shader is fed (its constants; the game's shader's marks: the bound one may be its MS-dims twin).
    ID3D11PixelShader* ps = nullptr;
    if (!swapped_)
        context->PSGetShader(&ps, nullptr, nullptr);
    cb_dump(context, swapped_ ? prevPs_ : ps, "mid-scene depth copy", false);
    release(ps);
}

void W0::save_mid(ID3D11DeviceContext* context) {
    midSave_ = false;
    const uint32_t W = tracker_.width(), H = tracker_.height();
    const auto n = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    ID3D11Resource* copy = nullptr;
    if (boundRtv_)
        static_cast<ID3D11View*>(boundRtv_)->GetResource(&copy);
    if (!copy || !checkSrv_ || !make_check_tools() || !check_textures()) {
        release(copy);
        log(printf_string("ac_save (scene frame %llu): the mid-scene copy or the eye's depth couldn't be drawn for saving",
                          n));
        return;
    }
    if (!saveMs_) {
        ID3DBlob *ms = nullptr, *flat = nullptr;
        if (compile("SaveMs", "ps_4_1", &ms) && compile("SaveFlat", "ps_4_1", &flat)) {
            device_->CreatePixelShader(ms->GetBufferPointer(), ms->GetBufferSize(), nullptr, &saveMs_);
            device_->CreatePixelShader(flat->GetBufferPointer(), flat->GetBufferSize(), nullptr, &saveFlat_);
        }
        release(ms);
        release(flat);
    }
    ID3D11ShaderResourceView* flatSrv = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    const bool viewOk = SUCCEEDED(device_->CreateShaderResourceView(copy, &sd, &flatSrv));
    release(copy);
    if (!saveMs_ || !saveFlat_ || !viewOk) {
        release(flatSrv);
        log(printf_string("ac_save (scene frame %llu): the save's shaders or the copy's view couldn't be made", n));
        return;
    }
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
    deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred_->VSSetShader(checkVs_, nullptr, 0);
    deferred_->RSSetViewports(1, &vp);
    deferred_->OMSetRenderTargets(1, &checkArtv_, nullptr);
    deferred_->PSSetShader(saveMs_, nullptr, 0);
    deferred_->PSSetShaderResources(0, 1, &checkSrv_);
    deferred_->Draw(3, 0);
    deferred_->OMSetRenderTargets(1, &checkBrtv_, nullptr);
    deferred_->PSSetShader(saveFlat_, nullptr, 0);
    deferred_->PSSetShaderResources(0, 1, &flatSrv);
    deferred_->Draw(3, 0);
    ID3D11CommandList* list = nullptr;
    bool a = false, b = false;
    if (SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list) {
        context->ExecuteCommandList(list, TRUE);  // the game's state as it was
        list->Release();
        const int32_t rect[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
        const std::string ta = printf_string("ac-W0-eye-depth-sample0-eye%d-scene-frame%llu", midEye_, n);
        const std::string tb = printf_string("ac-W0-mid-scene-depth-copy-eye%d-scene-frame%llu", midEye_, n);
        a = sqvfr::save_region(host_, context, checkA_, rect, ta.c_str());
        b = sqvfr::save_region(host_, context, checkB_, rect, tb.c_str());
    }
    release(flatSrv);
    log(printf_string("ac_save (scene frame %llu, a dust frame): the eye's depth (%s, sample 0) %s, the mid-scene depth "
                      "copy's output (reads %s) %s; grey = the raw value (0 black, 1 white, sRGB-encoded; the \"save\" "
                      "lines name the files, in the captures folder)",
                      n, midOwnDepth_ ? "W0's own read" : "the pass's own multisampled read", a ? "queued" : "NOT queued",
                      midReads_.c_str(), b ? "queued" : "NOT queued"));
}

void W0::save_pixel_slot(ID3D11DeviceContext* context) {
    prevCb_ = nullptr;
    prevCbFirst_ = prevCbCount_ = 0;
    ID3D11DeviceContext1* c1 = nullptr;
    if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&c1))) && c1) {
        c1->PSGetConstantBuffers1(kPixelSlot, 1, &prevCb_, &prevCbFirst_, &prevCbCount_);
        c1->Release();
        if (prevCb_ && !prevCbFirst_ && prevCbCount_) {
            D3D11_BUFFER_DESC desc = {};
            prevCb_->GetDesc(&desc);
            if (prevCbCount_ * 16 >= desc.ByteWidth) prevCbCount_ = 0;  // whole buffer: the legacy bind suffices
        }
    } else {
        context->PSGetConstantBuffers(kPixelSlot, 1, &prevCb_);
    }
}

void W0::restore(ID3D11DeviceContext* context) {
    context->PSSetShader(prevPs_, prevInstances_, prevInstanceCount_);
    // A legacy bind here would make the next draw read the start of the game's constant ring.
    ID3D11DeviceContext1* c1 = nullptr;
    if (prevCb_ && prevCbCount_ && SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&c1))) && c1) {
        c1->PSSetConstantBuffers1(kPixelSlot, 1, &prevCb_, &prevCbFirst_, &prevCbCount_);
        c1->Release();
    } else {
        context->PSSetConstantBuffers(kPixelSlot, 1, &prevCb_);
    }
    release(prevPs_);
    for (uint32_t i = 0; i < prevInstanceCount_ && i < 16; ++i)
        release(prevInstances_[i]);
    prevInstanceCount_ = 0;
    release(prevCb_);
    swapped_ = false;
}

void W0::on_clear_state(void* c) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    w1_views_off(static_cast<ID3D11DeviceContext*>(c));
    finalPending_ = false;
    if (resolveOn_) resolve_call(ResolveCallKind::ClearState, nullptr, 0);
    boundRtv_ = boundResource_ = nullptr;
    boundW_ = boundH_ = 0;
    boundKind_ = BindKind::None;
    lastVpCount_ = 0;
}

void W0::on_viewports(void* c, uint32_t count, const void* in) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    tracker_.viewports_set(count);
    lastVpCount_ = count;
    if (count && in) {
        const auto* v = static_cast<const D3D11_VIEWPORT*>(in);
        lastVp_[0] = v->TopLeftX;
        lastVp_[1] = v->TopLeftY;
        lastVp_[2] = v->Width;
        lastVp_[3] = v->Height;
    }
}

void W0::on_resolve(void* c, void* dst, void* src) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    w1_views_off(static_cast<ID3D11DeviceContext*>(c));
    copies_.written(dst);
    w2_note_written(dst);
    if (widened_of(dst).widened || widened_of(src).widened) {
        ++counts_.resolvesWidened;
        ++sinceSummary_.resolvesWidened;
    }
}

}  // namespace acmod
