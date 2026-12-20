// Assetto Corsa's mod, 0.9.8: frame generation's inputs (mod_fgen_logic.h says what they are and how cbCamera's
// convention was settled; mod_fgen_draw.h draws them). Built with the SDK alone: the vectors are the core's
// (sqvfr::vectors_make); a core without the helper, frame generation not wanting vectors, or ac_framegen 0 leave
// everything here off: nothing copied, drawn or asked.
//
// Per eye and frame: cbCamera copied on the GPU at the eye's first scene draw (fgen_scene_draw); at the eye's scene end
// (its post's first draw: the depth complete) sample 0 of the eye's multisampled depth copied into one R32_FLOAT texture
// of the widened target's size over the eye's rect and its focus view's in the room, then the helper called for the eye
// and right after for its focus view (the eye's camera, the twins' remap of this frame and the frame before as
// postProjection). framegen_view hands the results made for the frame being submitted.
//
// The check (ac_checks 1, the gate's fg-vectors): every kFgenCheckEvery frames outside the cost window, eye 0 asks the
// helper for the same vectors with the head's motion left in (purpose UPSCALER: the true motion of each texel, what the
// frame before's picture is fetched through) on two frames in a row; the first keeps the eye's luminance, the second
// fetches it through the vectors at a grid of texels, read back frames later and judged per class (0.9.9: only texels
// moving a pixel or more onto a different luminance, where zero vectors can't fit as well).
//
// 0.9.9, the UI mask (ac_fg_ui_mask, default 1 with ac_framegen; mod_fgen_logic.h "the UI mask"): the HUD's draw is
// recognised by its pixel shader (learned once: the eye's last scene draw whose shader reads a UI target) and drawn again
// right after the game's own (draw_call_after) into the eye's coverage target of the mod's, for the eye and its focus
// view; at qvfr_ui_mask the coverages go into one R8 mask laid out as the atlas. Per scene draw: one PSGetShader and a
// pointer compare; the HUD's draw (one an eye) also has its shader resources and blend and depth states read.
//
// 0.9.10, where the check's vectors miss (mod_fgen_logic.h, fgen_map_lines): the same grid read also fetches the frame
// before through the head-only vector (the check's upscaler vectors minus this frame's frame generation ones, which the
// core made with the head's motion taken out) and through the world's vector (the check's first frame's cbCamera, kept
// by a 320-byte GPU copy, against this frame's). No helper call more, no read waited for.
#include "mod_w0.h"

#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

#include "mod.hpp"

namespace acmod {

namespace {

constexpr uint32_t kFgenCheckEvery = 36;  // frames between checks (two a second at 72 Hz)
constexpr uint32_t kFgenGridX = 48, kFgenGridY = 32;
constexpr size_t kFgenReadsMax = 4;          // the check's reads waiting at once
constexpr uint64_t kFgenReadGiveUp = 30;     // frames a read may wait
constexpr uint64_t kFgenCameraEvery = 1800;  // frames between cbCamera read-backs once settled (near/far kept fresh)
constexpr uint32_t kNearAt = 208, kFarAt = 212;

template <class T>
void drop(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

uint32_t bits(uint32_t m) {
    uint32_t n = 0;
    for (; m; m &= m - 1)
        ++n;
    return n;
}

constexpr uint32_t kUiScansMax = 8;  // the candidate's draws looked at a frame while the HUD is being learned
constexpr uint32_t kUiGridX = 48, kUiGridY = 32;

}  // namespace

// (the gate's and frame generation's lines carry their own "ac framegen:" / "ac gate" names: no "ac mvr: " before them)
void W0::fgen_log(const std::string& line) const {
    if (host_ && host_->log)
        host_->log(SQVFR_LOG_INFO, line.c_str());
}

void W0::configure_fgen(const FgenSettings& s, bool wanted, bool offered) {
    fgenSettings_ = s;
    fgenWanted_ = wanted;
    fgenOffered_ = offered;
    fgenCaps_.store(s.on && wanted && offered && w2Settings_.on && !stock_.load());
}

std::string W0::fgen_off_why() const {
    if (!fgenSettings_.on)
        return fgenSettings_.key == 0    ? "ac_framegen 0 (a developer key: never)"
               : fgenSettings_.uncounted ? "the player's frame generation not counted yet (the launch's settings lack "
                                           "[launcher] switches_reset_ac=1: open Sim-QVFR's launcher once)"
                                         : "the player's frame generation off ([experiment] framegen 0 at the launch)";
    if (stock_.load())
        return "the off test: QVFR off this launch";
    if (!fgenWanted_)
        return "Sim-QVFR's frame generation doesn't want vectors this launch ([experiment] framegen 0, or "
               "framegen_mode "
               "copy)";
    if (!fgenOffered_)
        return "this core has no vector helper (SqvfrHost::vectors_make): a Sim-QVFR older than 2026-12-12";
    if (!w2Settings_.on)
        return "ac_w2 0: no focus views composed";
    return "?";
}

void W0::fgen_session_start() {
    fgenLive_ = fgenCaps_.load();
    fgenDraw_.release();
    fgenToolsTried_ = false;
    for (int e = 0; e < 2; ++e) {
        drop(fgenCam_[e]);
        fgenCamFrame_[e] = UINT64_MAX;
    }
    for (FgenCamRead& r : fgenCamReads_)
        drop(r.staging);
    fgenCamReads_.clear();
    fgenCamReadAt_ = 0;
    fgenConv_ = FgenConvention();
    fgenSettled_ = false;
    fgenNearFar_[0] = fgenNearFar_[1] = 0;
    drop(fgenDepthRtv_);
    drop(fgenDepth_);
    fgenDepthW_ = fgenDepthH_ = 0;
    drop(fgenLumaRtv_);
    drop(fgenLumaSrv_);
    drop(fgenLuma_);
    fgenLumaW_ = fgenLumaH_ = 0;
    for (int v = 0; v < 4; ++v) {
        fgenOut_[v] = SqvfrVectorsOut();
        fgenMade_[v] = UINT64_MAX;
    }
    for (int v = 0; v < 2; ++v)
        fgenRemapFrame_[v] = UINT64_MAX;
    fgenFrameMask_ = 0;
    fgenFrameSeen_ = false;
    fgenViewsEver_ = 0;
    fgenGate_ = FgenGate();
    fgenAsks_ = FgenAsks();
    fgenAskFrame_ = fgenRefusedFrame_ = fgenRefusedCounted_ = UINT64_MAX;
    fgenAskFresh0_ = false;
    fgenPrimed_ = UINT64_MAX;
    fgenJitteredChecks_ = 0;
    fgenJitterShiftMax_ = 0;
    for (FgenFitRead& r : fgenFitReads_)
        drop(r.staging);
    fgenFitReads_.clear();
    drop(fgenCamBefore_);
    fgenCamBeforeFrame_ = UINT64_MAX;
    fgenNoCameraSaid_ = fgenMadeSaid_ = fgenRefusedSaid_ = fgenNoDepthSaid_ = fgenReadFailSaid_ = false;
    fgen_ui_session_start();
    fgRefusal_ = FgRefusal::None;  // (0.9.22)
    fgenMadeFrames_ = 0;
    if (!fgenLive_) {
        // (0.9.22: a core without the vector helper is an older Sim-QVFR: no Frame generation card there, no notice)
        if (fgenSettings_.on && fgenWanted_ && !fgenOffered_) fgRefusal_ = FgRefusal::NoHelper;
        if (fgenSettings_.on || fgenWanted_)
            fgen_log(printf_string("ac framegen: off (session %u): %s", sessions_, fgen_off_why().c_str()));
        return;
    }
    fgen_log(printf_string(
        "ac framegen: on (%s): vectors through the core's helper (cameras on the GPU, "
        "cbCamera view +0 projection +64, column-major, forward -1: the census's, confirmed or replaced "
        "by the first read-back's own line), depth sample 0 of the eye's multisampled depth copied by "
        "the mod for each view (the eye's rect and its focus view's in the room, one R32_FLOAT texture of "
        "the widened target's size), head box %s%s, %s [session %u]",
        fgenSettings_.key == 1 ? "ac_framegen 1" : "the player's frame generation on",
        fgen_box_text(fgenSettings_.box).c_str(), fgenSettings_.boxGiven ? " (ac_fg_box)" : " (default)",
        fgenSettings_.uiMask ? "UI mask looked for (ac_fg_ui_mask 1): the eye's last scene draw reading a UI target, "
                               "drawn again into the mod's coverage target"
                             : "UI mask off (ac_fg_ui_mask 0): the HUD warped with the world behind it",
        sessions_));
    static bool carsSaid = false;
    if (!carsSaid && !carsSettings_.on) {  // (0.9.14: with ac_cars on, its own "ac cars:" lines say what they move)
        carsSaid = true;
        fgen_log("ac framegen: other cars move with the world's vectors (ac_cars 0: no volumes handed)");
    }
}

void W0::fgen_session_end() {
    // (detach may run off the render thread: references let go, nothing drawn)
    fgenDraw_.release();
    for (int e = 0; e < 2; ++e)
        drop(fgenCam_[e]);
    for (FgenCamRead& r : fgenCamReads_)
        drop(r.staging);
    fgenCamReads_.clear();
    for (FgenFitRead& r : fgenFitReads_)
        drop(r.staging);
    fgenFitReads_.clear();
    drop(fgenCamBefore_);
    drop(fgenDepthRtv_);
    drop(fgenDepth_);
    drop(fgenLumaRtv_);
    drop(fgenLumaSrv_);
    drop(fgenLuma_);
    fgen_ui_session_end();
    for (int v = 0; v < 4; ++v) {
        fgenOut_[v] = SqvfrVectorsOut();  // (the core's textures: invalid from the session's end)
        fgenMade_[v] = UINT64_MAX;
    }
    fgenLive_ = false;
}

void W0::fgen_frame_begin(ID3D11DeviceContext* context) {
    if (!fgenLive_ && !upLive_)  // (0.9.11: the upscaler shares the camera copies, the depth copy and the check)
        return;
    if (fgenFrameSeen_ && fgenLive_) {
        ++fgenGate_.frames;
        fgenGate_.framesAll += (fgenFrameMask_ & 0xFu) == 0xFu ? 1 : 0;
    }
    fgenFrameSeen_ = false;
    fgenFrameMask_ = 0;
    if (!fgenCamReads_.empty() && (!quiet_ || !fgenSettled_))
        fgen_read_cameras(context);
    if (!fgenFitReads_.empty() && !quiet_)
        fgen_read_checks(context);
    if (!uiReads_.empty() && !quiet_)
        fgen_ui_read(context);
}

// At a scene draw of an eye's pass: its cbCamera (VS slot 0, 320 bytes) copied on the GPU once a frame, at the first.
void W0::fgen_scene_draw(ID3D11DeviceContext* context) {
    const int e = tracker_.eye();
    if (e < 0 || e > 1 || fgenCamFrame_[e] == current_ || tracker_.phase() != Phase::Scene)
        return;
    ID3D11Buffer* cb = nullptr;
    context->VSGetConstantBuffers(0, 1, &cb);
    if (!cb)
        return;
    D3D11_BUFFER_DESC d = {};
    cb->GetDesc(&d);
    if (d.ByteWidth == kCameraBytes && (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
        if (!fgenCam_[e]) {
            const D3D11_BUFFER_DESC bd = {kCameraBytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &fgenCam_[e])))
                fgenCam_[e] = nullptr;
        }
        if (fgenCam_[e]) {
            const PredicateOff np(context);          // (0.9.14: a scene draw's predicate never skips the camera's copy)
            context->CopyResource(fgenCam_[e], cb);  // (never read on the CPU from the game's write-only memory)
            fgenCamFrame_[e] = current_;
            // Near, far and the projection's convention from a read-back of the copy: until settled, then now and then.
            if (e == 0 && current_ >= fgenCamReadAt_ && fgenCamReads_.size() < 2) {
                const D3D11_BUFFER_DESC sd = {kCameraBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
                FgenCamRead r;
                if (SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &r.staging)) && r.staging) {
                    context->CopyResource(r.staging, fgenCam_[e]);
                    r.frame = current_;
                    r.view = w2Frame_[e].view;
                    fgenCamReads_.push_back(r);
                    fgenCamReadAt_ = current_ + (fgenSettled_ ? kFgenCameraEvery : 3);
                }
            }
        }
    }
    cb->Release();
}

void W0::fgen_read_cameras(ID3D11DeviceContext* context) {
    for (auto it = fgenCamReads_.begin(); it != fgenCamReads_.end();) {
        if (current_ < it->frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(it->staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < it->frame + kFgenReadGiveUp) {
            ++it;
            continue;
        }
        if (hr == S_OK && m.pData) {
            const auto* b = static_cast<const uint8_t*>(m.pData);
            float proj[16];
            float nf[2];
            std::memcpy(proj, b + kProjectionOffset, sizeof(proj));
            std::memcpy(&nf[0], b + kNearAt, 4);
            std::memcpy(&nf[1], b + kFarAt, 4);
            context->Unmap(it->staging, 0);
            const FgenConvention c = fgen_convention(proj);
            double terms[2] = {};
            const bool termsOk = fgen_depth_terms(nf[0], nf[1], terms);
            const bool changed = c.known != fgenConv_.known || c.columnMajor != fgenConv_.columnMajor ||
                                 c.forward != fgenConv_.forward || nf[0] != fgenNearFar_[0] || nf[1] != fgenNearFar_[1];
            fgenConv_ = c;
            fgenNearFar_[0] = nf[0];
            fgenNearFar_[1] = nf[1];
            if (termsOk) {
                fgenTerms_[0] = terms[0];
                fgenTerms_[1] = terms[1];
            }
            const bool was = fgenSettled_;
            fgenSettled_ = c.known && termsOk;
            if (changed || was != fgenSettled_)
                fgen_log(printf_string(
                    "ac framegen: cbCamera read back (session %u, frame %llu, eye 0 = view %d): projection +64 %.5f "
                    "+72 %.5f "
                    "+84 %.5f +88 %.5f; the depth row +104 %.6g +108 %.6g; the w row +112..+124 %g %g %g %g (stored "
                    "transposed, the helper's [2][3] (w's z term) is +120 and [3][2] (z's constant) +108; stored as "
                    "the "
                    "helper's, the other way round); near (+208) %g, far (+212) %g -> %s; depth terms a=%.9g b=%.9g "
                    "(the "
                    "projection's own: a=%.9g "
                    "b=%.9g)%s",
                    sessions_, static_cast<unsigned long long>(it->frame), it->view, proj[0], proj[2], proj[5], proj[6],
                    proj[10], proj[11], proj[12], proj[13], proj[14], proj[15], nf[0], nf[1],
                    c.known ? printf_string("%s, forward %d (w = %sz)%s",
                                            c.columnMajor ? "column-major (stored transposed: "
                                                            "SQVFR_VECTORS_CAMERA_COLUMN_MAJOR)"
                                                          : "row-major (as the helper's)",
                                            c.forward, c.forward < 0 ? "-" : "",
                                            c.columnMajor && c.forward < 0 ? ", as the census showed"
                                                                           : ": NOT the census's (column-major, -1)")
                                  .c_str()
                            : ("the convention NOT settled (" + c.why + "): no vectors made").c_str(),
                    terms[0], terms[1], c.a, c.b, termsOk ? "" : "; near/far aren't a frustum: no vectors made"));
        }
        drop(it->staging);
        it = fgenCamReads_.erase(it);
    }
}

bool W0::fgen_tools() {
    if (fgenToolsTried_)
        return fgenDraw_.failed() ? false : fgenDraw_.tools(device_);
    fgenToolsTried_ = true;
    const bool ok = fgenDraw_.tools(device_);
    if (!ok)
        fgen_log(printf_string(
            "ac framegen (session %u): the depth copy's shaders couldn't be made: no vectors this session", sessions_));
    else if (!fgenDraw_.can_check())
        fgen_log(
            printf_string("ac framegen (session %u): no compute shaders on this device (feature level below 11): the "
                          "fg-vectors check can't run",
                          sessions_));
    return ok;
}

bool W0::fgen_texture(ID3D11Texture2D*& tex, ID3D11RenderTargetView*& rtv, ID3D11ShaderResourceView** srv, uint32_t& tw,
                      uint32_t& th, uint32_t w, uint32_t h, DXGI_FORMAT format) {
    if (tex && tw == w && th == h)
        return true;
    drop(rtv);
    if (srv)
        drop(*srv);
    drop(tex);
    tw = th = 0;
    const D3D11_TEXTURE2D_DESC td = {
        w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex)) ||
        FAILED(device_->CreateRenderTargetView(tex, nullptr, &rtv)) ||
        (srv && FAILED(device_->CreateShaderResourceView(tex, nullptr, srv)))) {
        drop(rtv);
        if (srv)
            drop(*srv);
        drop(tex);
        return false;
    }
    tw = w;
    th = h;
    return true;
}

// The helper's input for view `view` of tracker eye `e` over `rect` of the mod's depth.
SqvfrVectorsView W0::fgen_in(int e, int view, const int32_t (&rect)[4], int32_t purpose) const {
    SqvfrVectorsView in = sqvfr::sized<SqvfrVectorsView>();
    in.api = 0;
    in.view = view;
    in.purpose = purpose;
    in.depth = fgenDepth_;
    std::memcpy(in.rect, rect, sizeof(in.rect));
    in.depthTerms[0] = fgenTerms_[0];
    in.depthTerms[1] = fgenTerms_[1];
    in.headBoxOn = 1;
    std::memcpy(in.headBox, fgenSettings_.box, sizeof(in.headBox));
    in.removeHead = purpose == SQVFR_VECTORS_FRAMEGEN ? 1 : 0;
    in.cameraBuffer = fgenCam_[e];
    in.viewOffset = kViewOffset;
    in.projectionOffset = kProjectionOffset;
    in.cameraLayout = fgenConv_.columnMajor ? SQVFR_VECTORS_CAMERA_COLUMN_MAJOR : 0u;
    in.projectionForward = fgenConv_.forward;
    // (0.9.14: other cars' volumes, the same for every view and purpose of the frame; none: as before)
    cars_live_in(in);
    return in;
}

bool W0::fgen_make(ID3D11DeviceContext* context, const SqvfrVectorsView& in) {
    SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
    if (!sqvfr::vectors_make(host_, context, in, out)) {
        ++fgenGate_.refused;
        fgenRefusedFrame_ = current_;
        if (!fgenRefusedSaid_) {
            fgenRefusedSaid_ = true;
            fgen_log(printf_string(
                "ac framegen (session %u, frame %llu): the helper refused view %d (%s): framegen_view answers "
                "0 for it this frame, counted for the gate (the core's 'vectors: ac: view %d' line says why; "
                "said once)",
                sessions_, static_cast<unsigned long long>(current_), in.view,
                in.purpose == SQVFR_VECTORS_FRAMEGEN ? "frame generation" : "the check", in.view));
        }
        return false;
    }
    cars_live_out(in, out);
    if (in.purpose == SQVFR_VECTORS_FRAMEGEN) {
        fgenOut_[in.view] = out;
        fgenMade_[in.view] = current_;
        fgenFrameMask_ |= 1u << in.view;
        fgenViewsEver_ |= 1u << in.view;
    } else {
        fgenCheckOut_ = out;
    }
    return true;
}

// An eye's scene is over (its post's first draw): the depth copied, the eye's vectors and its focus view's made.
void W0::fgen_scene_end(ID3D11DeviceContext* context, int e) {
    const StallScope ss(stall_, "fgen_scene_end (the depth copy, the cars' volumes, the helper's vectors)");
    if (e == 0 || e == 1)
        fgen_ui_scene_end(e);
    if (e == 0) cars_live_scene_end();  // (0.9.14: this frame's volumes, before any helper call)
    if ((!fgenLive_ && !up_on()) || e < 0 || e > 1 || !fgenSettled_ || gaveUp_.load()) return;
    const W2Eye& g = w2Frame_[e];
    if (!w2OrderSeen_ || !g.valid || !sceneWide_.widened || !depthWide_.widened || g.view < 0 || g.view > 1)
        return;  // (the eye order is learned at the first atlas: until then the views aren't known)
    fgenFrameSeen_ = fgenLive_;
    if (fgenCamFrame_[e] != current_ || !fgenCam_[e]) {
        upIn_.cameraMissing += up_on() ? 1 : 0;
        if (!fgenNoCameraSaid_) {
            fgenNoCameraSaid_ = true;
            fgen_log(printf_string(
                "ac framegen (session %u, frame %llu): no cbCamera copy for eye %d this frame (no 320-byte "
                "buffer at vertex slot 0 in its scene draws): its views not made (said once)",
                sessions_, static_cast<unsigned long long>(current_), e));
        }
        return;
    }
    if (!fgen_tools())
        return;
    ID3D11ShaderResourceView* ms = own_depth_view();
    const uint32_t W = depthWide_.askedW, H = depthWide_.askedH;
    if (!ms || !fgen_texture(fgenDepth_, fgenDepthRtv_, nullptr, fgenDepthW_, fgenDepthH_, depthWide_.w, depthWide_.h,
                             DXGI_FORMAT_R32_FLOAT)) {
        if (!fgenNoDepthSaid_) {
            fgenNoDepthSaid_ = true;
            fgen_log(printf_string("ac framegen (session %u): the eye's depth can't be copied (%s): no vectors",
                                   sessions_,
                                   ms ? "the mod's R32_FLOAT texture couldn't be made" : "no shader view of it"));
        }
        return;
    }
    const int v = g.view;
    int32_t rects[2][4] = {{0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)},
                           {static_cast<int32_t>(g.fv.x), static_cast<int32_t>(g.fv.y), static_cast<int32_t>(g.fv.w),
                            static_cast<int32_t>(g.fv.h)}};
    const bool focus = !w1OffFrame_ && rects[1][2] > 0 && rects[1][3] > 0 &&
                       rects[1][0] + rects[1][2] <= static_cast<int32_t>(depthWide_.w) &&
                       rects[1][1] + rects[1][3] <= static_cast<int32_t>(depthWide_.h);
    if (up_on() && (upVar_.depth || upVar_.maskInputs)) {
        // 0.9.15: the upscaler's variant (the nearest sample, or of a 3x3) and the focus mask's hole given the eye's depth
        // at its place: the service and the helper (both purposes) read this same copy, so the vectors come from it.
        FgenDraw::DepthEx x;
        x.mode = upVar_.depth;
        x.reversed = fgenTerms_[1] > 0;  // (depth = a + b / distance: b > 0 when nearer is larger)
        x.repairHole = upVar_.maskInputs && focus && mask_active() && maskDrawnView_[v & 1] == current_;
        if (focus)
            for (int q = 0; q < 4; ++q) x.focus[q] = static_cast<float>(rects[1][q]);
        x.eye[0] = g.f.x;
        x.eye[1] = g.f.y;
        x.eye[2] = g.f.w;
        x.eye[3] = g.f.h;
        for (int q = 0; q < 4; ++q) x.eyeRect[q] = static_cast<float>(rects[0][q]);
        fgenDraw_.depth_copy_ex(context, ms, fgenDepthRtv_, rects, focus ? 2 : 1, x);
    } else {
        fgenDraw_.depth_copy(context, ms, fgenDepthRtv_, rects, focus ? 2 : 1);
    }
    // 0.9.15: the focus mask's hole as a map, for the colour's repair and the measure's zones (the eye's depth read here,
    // where the depth copy reads it)
    if (up_on() && focus && mask_active() && maskDrawnView_[v & 1] == current_) {
        if (upMeasure_.tools(device_) &&
            w4_image(upHole_[e], static_cast<uint32_t>(rects[1][2]), static_cast<uint32_t>(rects[1][3]),
                     DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM) &&
            fgenDraw_.hole_map(context, ms, upHole_[e].rtv, rects[1][0], rects[1][1], rects[1][2], rects[1][3]))
            upHoleFrame_[e] = current_;
    }
    // 0.9.16: the measure's see-through tiles: eye 0's mixed-sample map over the whole depth copy (the eye at 0, 0, its
    // focus view at its place), from the same multisampled depth
    if (up_on() && upSettings_.measure && e == 0 && !quiet_) {
        const bool made = upMeasure_.tools(device_) &&
                          w4_image(upMixed_, depthWide_.w, depthWide_.h, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM) &&
                          fgenDraw_.mixed_map(context, ms, upMixed_.rtv, static_cast<int32_t>(depthWide_.w),
                                              static_cast<int32_t>(depthWide_.h), static_cast<float>(fgenTerms_[0]),
                                              static_cast<float>(fgenTerms_[1]), kUmMixedRel);
        if (made) upMixedFrame_ = current_;
        if (!upMixedSaid_) {
            upMixedSaid_ = true;
            fgen_log(printf_string(
                "ac upscale: see-through tiles (session %u, frame %llu): %s; a pixel mixed when its samples' "
                "distances (depth terms %.9g %.9g) differ by more than %.0f%% of the nearest, a tile of %d px "
                "see-through when over %.0f%% of its pixels are",
                sessions_, static_cast<unsigned long long>(current_),
                made
                    ? "the mixed-sample map made from the eye's multisampled depth"
                    : "the mixed-sample map NOT made (the mod's texture or shader): every tile counted with the others",
                fgenTerms_[0], fgenTerms_[1], 100.0 * kUmMixedRel, kUmFlipTile, 100.0 * kUmSeeShare));
        }
    }
    bool eyeMade = false, focusMade = false;
    if (fgenLive_) {
        // (0.9.11: the jitter the views were drawn with, if the upscaler jitters them, taken out of cbCamera and handed
        // as the helper's `jitter`; none: the matrices as before)
        SqvfrVectorsView eyeIn = fgen_in(e, v, rects[0], SQVFR_VECTORS_FRAMEGEN);
        up_vectors_jitter(eyeIn, e, false);
        eyeMade = fgen_make(context, eyeIn);
        fgenMadeFrames_ += eyeMade ? 1 : 0;  // (0.9.22: the verdict's)
        up_vectors_done(eyeIn, e, false);
        if (focus) {
            SqvfrVectorsView in = fgen_in(e, 2 + v, rects[1], SQVFR_VECTORS_FRAMEGEN);
            up_vectors_jitter(in, e, true);
            focusMade = fgen_make(context, in);
            up_vectors_done(in, e, true);
        }
    }
    up_scene_end(context, e);  // (0.9.11: the upscaler's vectors, after the depth copy)
    if (!fgenMadeSaid_ && eyeMade && focusMade) {
        fgenMadeSaid_ = true;
        fgen_log(printf_string(
            "ac framegen (session %u, frame %llu): first vectors made: view %d (eye %d) over %d,%d %dx%d and "
            "view %d (its focus view) over %d,%d %dx%d of the depth copy %ux%u; the focus view's "
            "postProjection the twins' remap a %.5f b %.5f c %.5f d %.5f",
            sessions_, static_cast<unsigned long long>(current_), v, e, rects[0][0], rects[0][1], rects[0][2],
            rects[0][3], 2 + v, rects[1][0], rects[1][1], rects[1][2], rects[1][3], depthWide_.w, depthWide_.h,
            g.remap[0], g.remap[1], g.remap[2], g.remap[3]));
    }
    // The check: eye 0 only, outside the cost window, a pair of frames every kFgenCheckEvery.
    if (e != 0 || !settings_.checks || quiet_ || !fgenDraw_.can_check() || fgenFitReads_.size() >= kFgenReadsMax)
        return;
    const bool measure = fgenPrimed_ != UINT64_MAX && fgenPrimed_ + 1 == current_;
    if (!measure && current_ % kFgenCheckEvery != 0)
        return;
    ID3D11ShaderResourceView* colour = w2_scene_view();
    if (!colour ||
        !fgen_texture(fgenLuma_, fgenLumaRtv_, &fgenLumaSrv_, fgenLumaW_, fgenLumaH_, W, H, DXGI_FORMAT_R16_FLOAT))
        return;
    // (0.9.11: while upscaling, the upscaler's own vectors of this view and frame: a second call would replace them)
    if (up_on() && upView_[v].vectorsFrame == current_) {
        fgenCheckOut_ = upView_[v].out;
    } else if (!fgen_make(context, fgen_in(e, v, rects[0], SQVFR_VECTORS_UPSCALER))) {
        fgenPrimed_ = UINT64_MAX;
        return;
    }
    // 0.9.12: the jitter eye 0 was drawn with this frame (the upscaler's; 0, 0 without it).
    const bool jittered = up_on() && upView_[v].frame == current_;
    const float jitterNow[2] = {jittered ? upView_[v].j[0] : 0.0f, jittered ? upView_[v].j[1] : 0.0f};
    if (measure) {
        fgenPrimed_ = UINT64_MAX;
        // The two pictures' sub-pixel offsets differ by the jitters: every fetch of the frame before moves by it.
        const float shift[2] = {fgenPrimedJitter_[0] - jitterNow[0], fgenPrimedJitter_[1] - jitterNow[1]};
        if (shift[0] != 0 || shift[1] != 0) {
            ++fgenJitteredChecks_;
            fgenJitterShiftMax_ =
                std::max<double>(fgenJitterShiftMax_, std::max(std::fabs(shift[0]), std::fabs(shift[1])));
        }
        const uint32_t sx = std::max(1u, W / kFgenGridX), sy = std::max(1u, H / kFgenGridY);
        FgenFitRead r;
        r.gx = std::min(kFgenGridX, W);
        r.gy = std::min(kFgenGridY, H);
        r.x0 = sx / 2;
        r.y0 = sy / 2;
        r.sx = sx;
        r.sy = sy;
        r.frame = current_;
        r.geo.w = W;
        r.geo.h = H;
        r.geo.gx = r.gx;
        r.geo.gy = r.gy;
        r.geo.cam = fgenConv_;
        r.geo.terms[0] = fgenTerms_[0];
        r.geo.terms[1] = fgenTerms_[1];
        std::memcpy(r.geo.box, fgenSettings_.box, sizeof(r.geo.box));
        // (0.9.14: texels the helper moved with a volume, a class of their own; only when this frame handed volumes)
        r.geo.objects = carsLive_ && carsVolsFrame_ == current_ && !carsVols_.empty();
        // 0.9.10, the misses' alternatives: the head-only vector from this frame's frame generation vectors of the same
        // view (made above, before this call), the world's from the two cameras. No call of the helper's more.
        FgenDraw::FitAlt alt;
        alt.framegen = fgenMade_[v] == current_ ? static_cast<ID3D11ShaderResourceView*>(fgenOut_[v].motion) : nullptr;
        alt.camera = fgenCam_[e];
        alt.cameraBefore = fgenCamBeforeFrame_ + 1 == current_ ? fgenCamBefore_ : nullptr;
        alt.terms[0] = fgenTerms_[0];
        alt.terms[1] = fgenTerms_[1];
        alt.columnMajor = fgenConv_.columnMajor;
        r.head = alt.framegen != nullptr;
        r.headRemoved = r.head && fgenOut_[v].headRemoved;
        r.world = alt.camera && alt.cameraBefore;
        r.staging = fgenDraw_.fit(
            context, colour, fgenLumaSrv_, static_cast<ID3D11ShaderResourceView*>(fgenCheckOut_.motion),
            static_cast<ID3D11ShaderResourceView*>(fgenCheckOut_.depth), r.gx, r.gy, r.x0, r.y0, sx, sy, W, H,
            uiDrawnFrame_[e] == current_ ? uiCovSrv_[e] : nullptr, &alt,  // (0.9.9: texels under the HUD not judged)
            shift);
        if (r.staging) {
            fgenFitReads_.push_back(r);
            ++fgenGate_.fit.checks;
        }
    } else {
        // The frame before's luminance for the next frame's measure.
        const int32_t eye[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
        if (fgenDraw_.luma_copy(context, colour, fgenLumaRtv_, eye)) {
            fgenPrimed_ = current_;
            fgenPrimedJitter_[0] = jitterNow[0];
            fgenPrimedJitter_[1] = jitterNow[1];
            // 0.9.10: this frame's camera kept for the misses' world vector (the helper keeps its own the same way).
            if (!fgenCamBefore_) {
                const D3D11_BUFFER_DESC bd = {kCameraBytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
                if (FAILED(device_->CreateBuffer(&bd, nullptr, &fgenCamBefore_))) fgenCamBefore_ = nullptr;
            }
            if (fgenCamBefore_) {
                const PredicateOff np(context);
                context->CopyResource(fgenCamBefore_, fgenCam_[e]);
                fgenCamBeforeFrame_ = current_;
            }
        }
    }
}

void W0::fgen_read_checks(ID3D11DeviceContext* context) {
    for (auto it = fgenFitReads_.begin(); it != fgenFitReads_.end();) {
        if (current_ < it->frame + 2) {
            ++it;
            continue;
        }
        std::vector<FgenSample> samples;
        HRESULT hr = S_OK;
        const bool done =
            FgenDraw::read(context, it->staging, it->gx, it->gy, it->x0, it->y0, it->sx, it->sy, samples, false, &hr);
        if (!done && current_ < it->frame + kFgenReadGiveUp) {
            ++it;
            continue;
        }
        drop(it->staging);
        if ((!done || samples.empty()) && !fgenReadFailSaid_) {
            fgenReadFailSaid_ = true;
            fgen_log(printf_string(
                "ac framegen (session %u, frame %llu): a check's read back of frame %llu %s (Map 0x%08lx): "
                "not judged (said once)",
                sessions_, static_cast<unsigned long long>(current_), static_cast<unsigned long long>(it->frame),
                done ? "failed" : "still not done after its frames", static_cast<unsigned long>(hr)));
        }
        if (done && !samples.empty()) {
            ++fgenGate_.fit.reads;
            for (const FgenSample& s : samples)
                fgen_fit_add(fgenGate_.fit, it->geo, s);
            FgenMap& m = fgenGate_.map;  // (0.9.10: where they miss)
            ++m.reads;
            m.headReads += it->head;
            m.headRemovedReads += it->headRemoved;
            m.worldReads += it->world;
            for (const FgenSample& s : samples) fgen_map_add(m, it->geo, s);
        }
        it = fgenFitReads_.erase(it);
    }
}

// xrEndFrame (the core's framegen_view, on the game's thread): what was made for the frame being submitted.
bool W0::fgen_view(int32_t view, SqvfrFramegenView& out) {
    if (!fgenLive_ || view < 0 || view > 3 || !w2_on_render_thread())
        return false;
    const bool fresh = current_ != UINT64_MAX && fgenMade_[view] == current_;
    if (view == 0) {
        ++fgenAsks_.asked;
        fgenAskFrame_ = current_;
        fgenAskFresh0_ = fresh;
    } else if (view == 1 && fgenAskFrame_ == current_ && fgenAskFresh0_ && fresh) {
        ++fgenAsks_.generated;
    }
    if (view < 2 && !fresh && fgenRefusedFrame_ == current_ && fgenRefusedCounted_ != current_) {
        fgenRefusedCounted_ = current_;
        ++fgenAsks_.refusedFrames;
    }
    if (!fresh)
        return false;
    sqvfr::framegen_view_from(fgenOut_[view], out, true);
    return true;
}

void W0::fgen_gate_lines() {
    if (!settings_.checks || !fgenSettings_.on)
        return;
    if (fgenCaps_.load() && !fgenGate_.frames && !fgenFrameSeen_ && !fgenAsks_.asked)
        return;  // (a session that drew no eye: Assetto Corsa's first session of a launch is observed only)
    FgenGate g = fgenGate_;
    if (fgenFrameSeen_) {  // (the last frame's tally)
        ++g.frames;
        g.framesAll += (fgenFrameMask_ & 0xFu) == 0xFu ? 1 : 0;
    }
    g.views = bits(fgenViewsEver_ & 0xFu);
    g.live = fgenCaps_.load();
    g.off = g.live ? "" : fgen_off_why();
    bool pass = false;
    fgen_log(fgen_gate_vectors(g, pass) + printf_string(" [session %u]", sessions_));
    fgen_log(fgen_gate_vectors_control(g, pass));
    // 0.9.12: the check while jittering (the upscaler's): its two frames' jitters taken out of the comparison.
    fgen_log(printf_string(
        "ac framegen: fg-vectors check jitter (session %u): %llu of %llu checks had their two frames drawn with "
        "different jitters (the upscaler's); every fetch of the frame before moved by the difference (largest %.3f "
        "px): "
        "the vectors carry no jitter",
        sessions_, static_cast<unsigned long long>(fgenJitteredChecks_),
        static_cast<unsigned long long>(fgenGate_.fit.checks), fgenJitterShiftMax_));
    fgen_log(fgen_gate_on(fgenAsks_, g.live, pass));
    FgenUiGate ui = uiGate_;
    ui.on = g.live && fgenSettings_.uiMask;
    ui.off = !g.live ? g.off : "ac_fg_ui_mask 0 (ini only)";
    fgen_log(fgen_gate_masks(ui, pass) + printf_string(" [session %u]", sessions_));
    fgen_log(fgen_gate_masks_control(ui, pass));
    // 0.9.10: where the vectors miss, after the gate's lines (their names and order as before).
    if (g.live && g.fit.reads)
        for (const std::string& line : fgen_map_lines(g.map, fgenSettings_.box, fgenSettings_.boxGiven, sessions_))
            fgen_log(line);
}

// ---- 0.9.9: the UI mask ----

void W0::fgen_ui_session_start() {
    fgen_ui_session_end();
    uiLive_ = fgenLive_ && fgenSettings_.uiMask;
    uiGate_ = FgenUiGate();
    uiCandidate_ = nullptr;
    uiLastPs_[0] = uiLastPs_[1] = nullptr;
    uiScans_ = 0;
    uiScansFrame_ = UINT64_MAX;
    uiTexSeen_.clear();
    uiShaders_.clear();
    uiShadersSaid_ = 0;
    uiHudDraw_ = uiGridTaken_ = false;
    for (int e = 0; e < 2; ++e)
        uiDrawnFrame_[e] = uiClearedFrame_[e] = UINT64_MAX;
    uiAtlasAt_ = UINT64_MAX;
    uiStreak_ = 0;
    uiOnSaid_ = uiLostSaid_ = uiStateSaid_ = uiFailSaid_ = uiReadFailSaid_ = false;
}

void W0::fgen_ui_session_end() {
    // (detach may run off the render thread: references let go, nothing drawn)
    uiCaps_.store(false);
    uiLive_ = false;
    drop(uiPs_);
    drop(uiTex_);
    for (int e = 0; e < 2; ++e) {
        drop(uiCovSrv_[e]);
        drop(uiCovRtv_[e]);
        drop(uiCov_[e]);
    }
    uiCovW_ = uiCovH_ = 0;
    drop(uiMaskRtv_);
    drop(uiMask_);
    uiMaskW_ = uiMaskH_ = 0;
    for (FgenUiRead& r : uiReads_)
        drop(r.staging);
    uiReads_.clear();
    fgenDraw_.ui_release();
}

// Whether the bound pixel shader resources hold the UI target (once learned: that texture; learning: any texture of its
// kind, fg_ui_target, which is then kept with `ps`).
bool W0::fgen_ui_reads_target(ID3D11DeviceContext* context, ID3D11PixelShader* ps, bool learn) {
    ID3D11ShaderResourceView* srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
    context->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srvs);
    bool found = false;
    for (ID3D11ShaderResourceView*& v : srvs) {
        if (v && !found) {
            ID3D11Resource* res = nullptr;
            v->GetResource(&res);
            if (res && uiTex_) {
                found = res == uiTex_;
            } else if (res && learn) {
                if (uiTexSeen_.size() > 4096)
                    uiTexSeen_.clear();
                auto it = uiTexSeen_.find(res);
                D3D11_TEXTURE2D_DESC d = {};
                bool ui = false;
                D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
                res->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                    static_cast<ID3D11Texture2D*>(res)->GetDesc(&d);
                    ui = it != uiTexSeen_.end()
                             ? it->second
                             : fg_ui_target(d.Format, d.SampleDesc.Count, (d.BindFlags & D3D11_BIND_RENDER_TARGET) != 0,
                                            d.Width, d.Height, offeredW_.load(), offeredH_.load());
                }
                uiTexSeen_[res] = ui;
                if (ui) {
                    found = true;
                    uiTex_ = res;
                    uiTex_->AddRef();
                    uiTexW_ = d.Width;
                    uiTexH_ = d.Height;
                    uiTexFormat_ = d.Format;
                    uiPs_ = ps;
                    uiPs_->AddRef();
                    uiGate_.learned = true;
                    uiTexSeen_.clear();
                }
            }
            drop(res);
        }
        drop(v);
    }
    return found;
}

// At an eye's scene end: until the HUD is known, its last scene draw's pixel shader is the next frames' candidate.
void W0::fgen_ui_scene_end(int e) {
    if (uiLive_ && !uiTex_) uiCandidate_ = uiLastPs_[e];
}

// Before a scene draw (on_draw, before W1 binds its twins): the HUD's draw marked for its redraw. One PSGetShader and a
// compare per scene draw; the HUD's own draw (and, while learning, at most kUiScansMax of the candidate's a frame) has
// its shader resources looked at.
void W0::fgen_ui_draw(ID3D11DeviceContext* context) {
    uiHudDraw_ = uiGridTaken_ = false;
    if (!uiLive_ || boundKind_ != BindKind::Scene || tracker_.phase() != Phase::Scene || gaveUp_.load())
        return;
    const int e = tracker_.eye();
    if (e < 0 || e > 1)
        return;
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    uiLastPs_[e] = ps;
    bool hud = false;
    if (ps && uiTex_) {
        // 0.9.11: any number of HUD shaders: a shader's first draw here decides whether it reads the learned UI target
        // (one PSGetShaderResources a shader), a HUD shader's every draw checks it does (its draws only).
        const int known = uiShaders_.find(ps);
        if (known != 0) {
            hud = fgen_ui_reads_target(context, ps, false);
            if (known < 0) {
                uiShaders_.learn(ps, hud);
                if (hud && uiShaders_.huds > uiShadersSaid_ && uiShadersSaid_ < 8) {
                    uiShadersSaid_ = uiShaders_.huds;
                    const PsInfo& info = ps_info(ps);
                    fgen_log(printf_string(
                        "ac framegen (session %u, frame %llu): UI mask: HUD shader %llu found (%s, eye %d): its draws "
                        "reading the UI target drawn into the mask too",
                        sessions_, static_cast<unsigned long long>(current_),
                        static_cast<unsigned long long>(uiShaders_.huds),
                        info.identified
                            ? printf_string("hash:%016llx", static_cast<unsigned long long>(info.hash)).c_str()
                            : "no hash",
                        e));
                }
            }
        }
    } else if (ps && ps == uiCandidate_) {
        if (uiScansFrame_ != current_) {
            uiScansFrame_ = current_;
            uiScans_ = 0;
        }
        if (uiScans_ < kUiScansMax) {
            ++uiScans_;
            hud = fgen_ui_reads_target(context, ps, true);
            if (hud) uiShaders_.learn(ps, true);
            if (hud && !fgenDraw_.ui_tools(device_)) {
                uiLive_ = false;
                hud = false;
                fgen_log(printf_string("ac framegen (session %u): the UI mask's shaders couldn't be made: no UI mask "
                                       "this session",
                                       sessions_));
            }
        }
    }
    drop(ps);
    if (!hud)
        return;
    // Its states: the alpha its coverage, no depth or stencil test, no UAV (fgen_ui_state_ok).
    FgenUiState st;
    {
        ID3D11BlendState* blend = nullptr;
        float factor[4] = {};
        UINT mask = 0;
        context->OMGetBlendState(&blend, factor, &mask);
        if (blend) {
            D3D11_BLEND_DESC bd = {};
            blend->GetDesc(&bd);
            st.blendSet = true;
            st.blendEnable = bd.RenderTarget[0].BlendEnable != FALSE;
            st.src = bd.RenderTarget[0].SrcBlend;
            st.dst = bd.RenderTarget[0].DestBlend;
        }
        drop(blend);
        ID3D11DepthStencilState* depth = nullptr;
        UINT ref = 0;
        context->OMGetDepthStencilState(&depth, &ref);
        if (depth) {
            D3D11_DEPTH_STENCIL_DESC dd = {};
            depth->GetDesc(&dd);
            st.depthSet = true;
            st.depthEnable = dd.DepthEnable != FALSE;
            st.stencilEnable = dd.StencilEnable != FALSE;
        }
        drop(depth);
        ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
        context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs);
        for (ID3D11UnorderedAccessView*& u : uavs) {
            st.uav = st.uav || u;
            drop(u);
        }
    }
    std::string why;
    if (!fgen_ui_state_ok(st, why)) {
        if (!uiStateSaid_) {
            uiStateSaid_ = true;
            fgen_log(printf_string("ac framegen (session %u, frame %llu): UI mask: the HUD's draw (eye %d) recognised but "
                                   "not drawn again: %s (said once; its frames count as ui_missed)",
                                   sessions_, static_cast<unsigned long long>(current_), e, why.c_str()));
        }
        return;
    }
    uiHudDraw_ = true;
    // The cross-check's "before": eye 0 on the check frames, outside the cost window, its reads never waited for.
    if (e != 0 || !settings_.checks || quiet_ || current_ % kFgenCheckEvery != 0 || uiReads_.size() >= kFgenReadsMax ||
        !fgenDraw_.ui_can_check() || !w2Frame_[e].valid)
        return;
    ID3D11ShaderResourceView* scene = w2_scene_view();
    const W2Eye& g = w2Frame_[e];
    uiGrid_ = FgenDraw::UiGrid();
    uiGrid_.gx = kUiGridX;
    uiGrid_.gy = kUiGridY;
    const float eye[4] = {0, 0, static_cast<float>(offeredW_.load()), static_cast<float>(offeredH_.load())},
                f[4] = {g.f.x, g.f.y, g.f.w, g.f.h}, fv[4] = {g.fv.x, g.fv.y, g.fv.w, g.fv.h};
    std::memcpy(uiGrid_.eye, eye, sizeof(eye));
    std::memcpy(uiGrid_.f, f, sizeof(f));
    std::memcpy(uiGrid_.fv, fv, sizeof(fv));
    uiGridTaken_ = scene && fgenDraw_.ui_grid_before(context, scene, uiGrid_);
}

bool W0::fgen_ui_targets() {
    const uint32_t w = sceneWide_.w, h = sceneWide_.h;
    if (uiCov_[0] && uiCov_[1] && uiCovW_ == w && uiCovH_ == h)
        return true;
    const DXGI_FORMAT format = FgenDraw::ui_coverage_format(device_);
    for (int e = 0; e < 2; ++e) {
        drop(uiCovSrv_[e]);
        drop(uiCovRtv_[e]);
        drop(uiCov_[e]);
    }
    uiCovW_ = uiCovH_ = 0;
    const D3D11_TEXTURE2D_DESC td = {
        w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    for (int e = 0; e < 2; ++e)
        if (!w || !h || FAILED(device_->CreateTexture2D(&td, nullptr, &uiCov_[e])) ||
            FAILED(device_->CreateRenderTargetView(uiCov_[e], nullptr, &uiCovRtv_[e])) ||
            FAILED(device_->CreateShaderResourceView(uiCov_[e], nullptr, &uiCovSrv_[e]))) {
            for (int k = 0; k < 2; ++k) {
                drop(uiCovSrv_[k]);
                drop(uiCovRtv_[k]);
                drop(uiCov_[k]);
            }
            return false;
        }
    uiCovW_ = w;
    uiCovH_ = h;
    return true;
}

// After the HUD's draw went on (draw_call_after; W1's state already put back): the same call into the eye's coverage,
// the eye's viewport as the game's, then the focus view's as W5 redraws a scene draw (the viewport mapped onto it, a
// scissor on it, the pixel-position twin). No draw of the game's is changed or skipped.
void W0::fgen_ui_redraw(ID3D11DeviceContext* context, const SqvfrDrawCall* call) {
    uiHudDraw_ = false;
    const bool grid = uiGridTaken_;
    uiGridTaken_ = false;
    const int e = tracker_.eye();
    const auto fail = [&](const char* why) {
        if (!uiFailSaid_) {
            uiFailSaid_ = true;
            fgen_log(printf_string("ac framegen (session %u, frame %llu): UI mask: the HUD's draw (eye %d) couldn't be "
                                   "drawn again: %s (said once; its frames count as ui_missed)",
                                   sessions_, static_cast<unsigned long long>(current_), e, why));
        }
    };
    if (e < 0 || e > 1)
        return;
    if (!call || call->size < offsetof(SqvfrDrawCall, indirectOffset) + sizeof(call->indirectOffset))
        return fail("the draw's arguments weren't handed over");
    if (!fgen_ui_targets())
        return fail("the coverage targets couldn't be made");
    FgenDraw::UiFocus focus;
    bool haveFocus = false;
    if (w2Frame_[e].valid && !w1OffFrame_) {
        D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetViewports(&nv, vps);
        const W2Eye& g = w2Frame_[e];
        const float vp[4] = {vps[0].TopLeftX, vps[0].TopLeftY, vps[0].Width, vps[0].Height};
        const float from[4] = {g.f.x, g.f.y, g.f.w, g.f.h}, to[4] = {g.fv.x, g.fv.y, g.fv.w, g.fv.h};
        float v1[4];
        if (nv == 1 && w5_view1_viewport(vp, from, to, v1)) {
            long clip[4] = {static_cast<long>(std::floor(g.fv.x)), static_cast<long>(std::floor(g.fv.y)),
                            static_cast<long>(std::ceil(g.fv.x + g.fv.w)), static_cast<long>(std::ceil(g.fv.y + g.fv.h))};
            ID3D11RasterizerState* game = nullptr;
            context->RSGetState(&game);
            D3D11_RASTERIZER_DESC rd = {};
            if (game)
                game->GetDesc(&rd);
            D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
            UINT ns = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            context->RSGetScissorRects(&ns, sc);
            bool visible = true;
            if (rd.ScissorEnable && ns >= 1) {
                const long r0[4] = {sc[0].left, sc[0].top, sc[0].right, sc[0].bottom};
                long r1[4] = {};
                w2_scissor(r0, g.f, g.fv, r1);
                visible = w5_clip_rect(r1, clip);
                std::memcpy(clip, r1, sizeof(clip));
            }
            focus.raster = w5_scissor_state(game);
            drop(game);
            if (visible && focus.raster) {
                focus.viewport = {v1[0], v1[1], v1[2], v1[3], vps[0].MinDepth, vps[0].MaxDepth};
                focus.scissor = {clip[0], clip[1], clip[2], clip[3]};
                ID3D11PixelShader* ps = nullptr;
                context->PSGetShader(&ps, nullptr, nullptr);
                if (ps) {
                    const PsInfo& info = ps_info(ps);
                    if (info.posTwin && w1Settings_.pixelTwins && w2_buffers()) {
                        focus.ps = info.posTwin;  // (the focus view's pixels read as the eye pixels they show)
                        focus.psCb = w2PixelCb_;
                        focus.psCbSlot = 9;  // (mod_main.cpp's kPixelRemapSlot)
                    }
                    drop(ps);
                }
                haveFocus = true;
            }
        }
    }
    w1_views_off(context);  // (NVIDIA's two views may still be on from the doubled draw)
    const bool clear = uiClearedFrame_[e] != current_;
    if (!fgenDraw_.ui_redraw(context, *call, uiCovRtv_[e], clear, haveFocus ? &focus : nullptr))
        return fail("a draw kind that can't be issued again");
    uiClearedFrame_[e] = current_;
    uiDrawnFrame_[e] = current_;
    uiCaps_.store(true);
    if (!uiOnSaid_) {
        uiOnSaid_ = true;
        fgen_log(printf_string(
            "ac framegen: UI mask on: the HUD draw (the eye's last scene draw, reading the %ux%u UI target, format %u) "
            "drawn again into the mod's coverage target (%ux%u %s, the room's layout: the eye at 0,0 %ux%u, its focus "
            "view at %.0f,%.0f %.0fx%.0f%s), cleared to 0, alpha max; 1 - coverage handed over as an R8 mask laid out as "
            "the atlas [session %u, frame %llu, eye %d]",
            uiTexW_, uiTexH_, uiTexFormat_, uiCovW_, uiCovH_,
            FgenDraw::ui_coverage_format(device_) == DXGI_FORMAT_A8_UNORM ? "A8" : "R8G8B8A8", offeredW_.load(),
            offeredH_.load(), w2Frame_[e].fv.x, w2Frame_[e].fv.y, w2Frame_[e].fv.w, w2Frame_[e].fv.h,
            haveFocus ? (focus.ps ? ", by its pixel-position twin" : ", by its own pixel shader") : ": NOT drawn this time",
            sessions_, static_cast<unsigned long long>(current_), e));
    }
    if (!grid || e != 0)
        return;
    FgenUiRead r;
    r.staging = fgenDraw_.ui_grid_after(context, w2_scene_view(), uiCovSrv_[e], uiGrid_);
    r.frame = current_;
    r.gx = uiGrid_.gx;
    r.gy = uiGrid_.gy;
    if (r.staging) {
        uiReads_.push_back(r);
        ++uiGate_.t.checks;
    }
}

void W0::fgen_ui_read(ID3D11DeviceContext* context) {
    for (auto it = uiReads_.begin(); it != uiReads_.end();) {
        if (current_ < it->frame + 2) {
            ++it;
            continue;
        }
        std::vector<FgenUiSample> samples;
        HRESULT hr = S_OK;
        const bool done = FgenDraw::ui_read(context, it->staging, it->gx, it->gy, samples, false, &hr);
        if (!done && current_ < it->frame + kFgenReadGiveUp) {
            ++it;
            continue;
        }
        drop(it->staging);
        if ((!done || samples.empty()) && !uiReadFailSaid_) {
            uiReadFailSaid_ = true;
            fgen_log(printf_string("ac framegen (session %u, frame %llu): UI mask: a cross-check's read back of frame "
                                   "%llu %s (Map 0x%08lx): not judged (said once)",
                                   sessions_, static_cast<unsigned long long>(current_),
                                   static_cast<unsigned long long>(it->frame),
                                   done ? "failed" : "still not done after its frames", static_cast<unsigned long>(hr)));
        }
        if (done && !samples.empty()) {
            ++uiGate_.t.reads;
            for (const FgenUiSample& x : samples)
                fgen_ui_add(uiGate_.t, x);
        }
        it = uiReads_.erase(it);
    }
}

// qvfr_ui_mask, right after w2_atlas on the same thread: each eye's coverage of this frame into the mask's regions of its
// views (its eye and its focus view), 1 - coverage; an eye whose HUD wasn't drawn this frame left at 1 (no UI), counted.
void* W0::fgen_ui_mask() {
    if (!uiLive_ || !uiTex_ || uiAtlasAt_ != current_ || !deferred_ || !w2_on_render_thread()) return nullptr;
    bool have[2];
    int missing = -1;
    for (int v = 0; v < 2; ++v) {
        const int e = uiAtlasEyeOf_[v];
        have[v] = e >= 0 && e < 2 && uiCovSrv_[e] && uiDrawnFrame_[e] == w2Snap_[e].frame;
        if (!have[v] && missing < 0)
            missing = e;
    }
    if (have[0] && have[1]) {
        ++uiGate_.frames;
        ++uiGate_.made;
        ++uiStreak_;
    } else if (uiGate_.made) {  // (until a first whole frame: still learning, an eye may have it a frame early)
        ++uiGate_.frames;
        ++uiGate_.missed;
        if (uiStreak_ && !uiLostSaid_) {
            uiLostSaid_ = true;
            fgen_log(printf_string("ac framegen (session %u, frame %llu): UI mask: the HUD draw not recognised in this "
                                   "frame (eye %d) after %llu frames with it: the mask holds no UI for that eye's views "
                                   "until it is again (said once; counted as ui_missed)",
                                   sessions_, static_cast<unsigned long long>(current_), missing,
                                   static_cast<unsigned long long>(uiStreak_)));
        }
        uiStreak_ = 0;
    }
    const uint32_t w = uiAtlas_.w, h = uiAtlas_.h;
    if (!uiMask_ || uiMaskW_ != w || uiMaskH_ != h) {
        drop(uiMaskRtv_);
        drop(uiMask_);
        uiMaskW_ = uiMaskH_ = 0;
        const D3D11_TEXTURE2D_DESC td = {w,      h, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (!w || !h || FAILED(device_->CreateTexture2D(&td, nullptr, &uiMask_)) ||
            FAILED(device_->CreateRenderTargetView(uiMask_, nullptr, &uiMaskRtv_))) {
            drop(uiMaskRtv_);
            drop(uiMask_);
            if (!uiFailSaid_) {
                uiFailSaid_ = true;
                fgen_log(printf_string("ac framegen (session %u): UI mask: its %ux%u R8 texture couldn't be made: none "
                                       "handed over",
                                       sessions_, w, h));
            }
            return nullptr;
        }
        uiMaskW_ = w;
        uiMaskH_ = h;
    }
    FgenDraw::UiRegion regions[4];
    const float aw = static_cast<float>(w), ah = static_cast<float>(h);
    for (int v = 0; v < 2; ++v) {
        const int e = uiAtlasEyeOf_[v];
        if (!have[v])
            continue;
        const W2Rect& fv = w2Snap_[e].g.fv;
        const float* ue = uiAtlas_.uv[v];
        const float* uf = uiAtlas_.uv[v + 2];
        FgenDraw::UiRegion& re = regions[v];
        FgenDraw::UiRegion& rf = regions[v + 2];
        re.coverage = rf.coverage = uiCovSrv_[e];
        const float de[4] = {ue[0] * aw, ue[1] * ah, ue[2] * aw, ue[3] * ah},
                    se[4] = {0, 0, static_cast<float>(offeredW_.load()), static_cast<float>(offeredH_.load())},
                    df[4] = {uf[0] * aw, uf[1] * ah, uf[2] * aw, uf[3] * ah}, sf[4] = {fv.x, fv.y, fv.w, fv.h};
        std::memcpy(re.dst, de, sizeof(de));
        std::memcpy(re.src, se, sizeof(se));
        std::memcpy(rf.dst, df, sizeof(df));
        std::memcpy(rf.src, sf, sizeof(sf));
    }
    ID3D11DeviceContext* d = deferred_;
    fgenDraw_.ui_compose(d, uiMaskRtv_, regions, 4);
    ID3D11CommandList* list = nullptr;
    if (FAILED(d->FinishCommandList(FALSE, &list)) || !list)
        return nullptr;
    context_->ExecuteCommandList(list, TRUE);
    list->Release();
    return uiMask_;
}

}  // namespace acmod
