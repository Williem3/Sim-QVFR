// Assetto Corsa's mod: W2 (mod_w2_logic.h), the focus view drawn into the room beside each eye by W1's doubling with the
// focus view's camera, its final picture made by a colour transfer of the eye's own post, and the four views handed to
// the core's compositor (qvfr_views_atlas_rects + qvfr_take_frame). Built with the SDK alone.
//
// The frame, on the game's render thread:
//  - the frame's start (w2_frame_begin): each tracker eye's geometry: the view it is (the eye order seen in
//    OpenComposite's copies of the eyes' finals into its swapchain images), that view's edges (qvfr_note_views), the
//    focus box's (fixed on the view axis, or the core's centre with ac_w2_follow), the focus picture's rectangle on the
//    eye, the focus viewport in the room, the twins' remap and the pixel-position remap;
//  - each eye's start (its depth clear): the remap and the pixel remap written to W2's constant buffers, bound by W1's
//    doubled draws (w1_before) with the focus viewport as viewport 1 and the game's scissor mapped onto it;
//  - each eye's scene end (its post's first draw): the room's scene colour resolved into a texture of the focus view's
//    size, and the eye's own scene colour over the focus rectangle into one of its size (the transfer's "before"); the
//    self-check of the room against the eye before any post on the check frames;
//  - xrEndFrame (the core's compose, on the same thread): the record (qvfr_take_frame), then the atlas
//    (qvfr_views_atlas_rects): each eye's submitted image copied in, the transfer fitted between the eye's "before" and its
//    final over the focus rectangle (a compute pass of 64 log2 bins a channel, the curve, a 16 x 16 residual), applied to
//    the room's resolved colour into the focus picture, copied in; the self-check of the focus picture against the eye's
//    final on the check frames; ac_save's pictures on the ac_probe_at frames.
// All of W2's own GPU work is recorded on W0's deferred context and executed with the game's state restored.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "mod.hpp"
#include "mod_multi_view.hpp"
#include "mod_w2_internal.h"
#include "mod_w2_shaders.h"

namespace acmod {

using namespace w2_impl;

namespace {

// The fit's words: the mean fit's sums (3 x 64) and counts (3 x 64) at the start; the low-quantile fit's
// (mod_w2_logic.h w2_accumulate's layout) over the whole buffer.
constexpr uint32_t kAccWords = kW2QAccWords;
static_assert(kAccWords >= 384, "the mean fit's words");

bool w2_compile(const char* entry, const char* profile, ID3DBlob** out) {
    ID3DBlob* errors = nullptr;
    static const std::string source = std::string(kW2IsotonicHlsl) + kW2Shaders;  // (Curve's and CurveQ's Isotonic)
    const HRESULT hr =
        D3DCompile(source.data(), source.size(), "ac_w2", nullptr, nullptr, entry, profile, 0, 0, out, &errors);
    drop(errors);
    return SUCCEEDED(hr) && *out;
}

// A colour texture's shader-readable format (a typeless one's float or UNORM view).
DXGI_FORMAT colour_read_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        default: return f;
    }
}

}  // namespace

namespace w2_impl {

double w2_ms_since(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

}  // namespace w2_impl

// ---- From the core's threads ----

void W0::w2_start(double fx, double fy) {
    std::lock_guard<std::mutex> guard(w2Mutex_);
    w2Fx_ = fx > 0 ? fx : 0;
    w2Fy_ = fy > 0 ? fy : w2Fx_;
}

void W0::w2_note_views(const SqvfrView* views, uint32_t count) {
    if (!w2Settings_.on || !views || count < 2)
        return;
    std::lock_guard<std::mutex> guard(w2Mutex_);
    for (uint32_t v = 0; v < 2; ++v) {
        const float* a = views[v].fov;
        const float tan[4] = {std::tan(a[0]), std::tan(a[1]), std::tan(a[2]), std::tan(a[3])};
        std::memcpy(w2ViewTan_[v], tan, sizeof(tan));
    }
    w2ViewsKnown_ = true;
}

void W0::w2_set_gaze(const float (&tan)[2][2], const int32_t (&valid)[2], bool sample) {
    if (!w2Settings_.on)
        return;
    std::lock_guard<std::mutex> guard(w2Mutex_);
    for (int e = 0; e < 2; ++e)
        if (valid[e] && std::isfinite(tan[e][0]) && std::isfinite(tan[e][1])) {
            w2Gaze_[e][0] = tan[e][0];
            w2Gaze_[e][1] = tan[e][1];
            w2GazeValid_[e] = true;
        }
    w2GazeSample_ = sample;
    ++w3GazeSeq_;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    w3LocateQpc_ = now.QuadPart;  // (0.8.1: the box's latency)
}

void W0::w3_set_box(double fx, double fy) {
    if (!w2Settings_.on || !w3Settings_.on || !(fx > 0))
        return;
    std::lock_guard<std::mutex> guard(w2Mutex_);
    w2Fx_ = fx;
    w2Fy_ = fy > 0 ? fy : fx;
}

void W0::w3_set_focus_scales(double focus, double focusHeight) {
    if (!w2Settings_.on || !w3Settings_.on || !(focus > 0))
        return;
    std::lock_guard<std::mutex> guard(w2Mutex_);
    w3Focus_ = focus;
    w3FocusH_ = focusHeight > 0 ? focusHeight : focus;
}

void W0::w3_set_live_switches(int follow, long long residualPercent) {
    std::lock_guard<std::mutex> guard(w2Mutex_);
    if (follow >= 0)
        w3Follow_ = follow != 0;
    if (residualPercent >= 0)
        w3Residual_ = static_cast<uint32_t>(std::min<long long>(residualPercent, W2Settings::kMaxResidualPercent));
}

void W0::w2_set_aim(const float (&tan)[2], bool valid) {
    if (!w2Settings_.on)
        return;
    std::lock_guard<std::mutex> guard(w2Mutex_);
    w2Aim_[0] = tan[0];
    w2Aim_[1] = tan[1];
    w2AimValid_ = valid;
}

double W0::w2_fixation_m() {
    if (!w2Settings_.on)
        return 0.0;
    bool follow = w2Settings_.follow;
    if (w3Settings_.on) {
        std::lock_guard<std::mutex> guard(w2Mutex_);
        follow = w3Follow_;
    }
    return follow ? w2Fixation_.metres() : 0.0;
}

int32_t W0::w2_multi_view() const {
    if (!w2Settings_.on || !w2c_.composed)
        return SQVFR_MULTI_VIEW_NONE;
    return w1Nvidia_ ? SQVFR_MULTI_VIEW_NVIDIA : SQVFR_MULTI_VIEW_SOFTWARE;
}

// ---- The session ----

void W0::w2_session_start() {
    w2c_ = W2Counts();
    w2Focus_ = w2Scene_ = W2Compares();
    w2VerdictSaid_ = w2ThreadSaid_ = w2OrderSaid_ = w2FormatSaid_ = w2FitSaid_ = w2GeometrySaid_ = false;
    w2ProjectionSaid_ = false;
    w2ProjectionMatch_ = 0;
    w2CropKept_ = w2CropApart_ = 0;
    w2CropKeepSaid_ = false;
    w2CropCheck_ = 0;
    w2CropCheckW_ = w2CropCheckH_ = w2CropCheckOx_ = w2CropCheckOy_ = 0;
    w2ViewOfEye_[0] = 0;
    w2ViewOfEye_[1] = 1;
    w2OrderSeen_ = false;
    w2Known_.clear();
    w2FinalOf_[0] = w2FinalOf_[1] = nullptr;
    w2_sources_clear();
    w2HeldMode_ = w2Settings_.eyeSource == 2;
    w2EyeSourceSaid_ = 0;
    for (W2Snap& s : w2Snap_)
        s = W2Snap();
    for (W2Eye& g : w2Frame_)
        g = W2Eye();
    w2Pending_ = w2Reuse_ = w2HaveRecord_ = false;
    w2ComposedFrame_ = UINT64_MAX;
    w2Refused_.clear();
    w2Census_ = W2Census();
    w2CensusSince_ = W2Census();
    w2Pass_ = W2Pass();
    w2PassesSaid_.clear();
    if (!w2Settings_.on)
        w4_session_start();  // (says nothing with ac_w4 off; with it on, that W2 is off)
    w3c_ = W3Counts();
    w3FocusC_ = w3SceneC_ = W3Compares();
    w3HavePrev_ = w3HavePrevFrame_ = false;
    w3GazeSeqAtFrame_ = UINT64_MAX;
    w3Latency_ = W3Latency();
    w3SeqAtTake_ = 0;
    w3SeqAtEye0_ = w3SeqAtEye1_ = w3EyeFrame_ = UINT64_MAX;
    w3TakeQpc_ = w3BoxLocateQpc_ = 0;
    w3Size_ = W3Focus();
    w3LastW_ = w3LastH_ = 0;
    w3ClampSaid_.clear();
    w3LiveSaid_ = false;
    w3DrawnValid_[0] = w3DrawnValid_[1] = false;
    if (!w2Settings_.on)
        return;
    if (w3Settings_.on) {
        std::lock_guard<std::mutex> guard(w2Mutex_);
        if (!(w3Focus_ > 0) && layoutKnown_) {  // the launch's until the menu changes it
            w3Focus_ = layout_.focus;
            w3FocusH_ = layout_.focusHeight > 0 ? layout_.focusHeight : layout_.focus;
        }
    }
    D3D_FEATURE_LEVEL level = device_ ? device_->GetFeatureLevel() : D3D_FEATURE_LEVEL_10_0;
    w2Capable_ = level >= D3D_FEATURE_LEVEL_11_0;
    const W2Rect fv = w2_focus_viewport(offeredW_.load(), room_.focusW, room_.focusH);
    log(printf_string(
        "W2 on (ac_w2 1, session %u): W1's second view of every scene draw now draws the FOCUS VIEW (the eye's camera, its "
        "projection narrowed to the focus box by the twins' remap) into the room: viewport %g,%g %gx%g (the focus view "
        "%ux%u: ceil(the native eye x focus_percent x focus_density), from the launch's layout; the room %u wide, %u taller; "
        "the box %.3f x %.3f of each eye's tangents, %s); its final picture a colour transfer of the eye's own post (64 "
        "log2 bins a channel fitted on the focus rectangle each frame, %s, a 16 x 16 residual at %u%%); the four views "
        "handed "
        "to the core's compositor (an atlas of the mod's own and the record of the tangents drawn with); %s; A/B frames "
        "without the focus view %s",
        sessions_, fv.x, fv.y, fv.w, fv.h, room_.focusW, room_.focusH, room_.width, room_.height, w2Fx_, w2Fy_,
        w2Settings_.follow ? "where the core puts it (ac_w2_follow 1: converged by the scene depth; on the gaze with eye "
                             "tracking)"
                           : "centred on each eye's view axis (fixed, parallel: ac_w2_follow 0)",
        (std::string(w2Settings_.lowQuantile ? "the curve each bin's 25th percentile (ac_w2_fit 1: glow-robust)"
                                             : "the curve each bin's mean (ac_w2_fit 0)") +
         (w2Settings_.monotone ? ", each channel's curve made non-decreasing (ac_w2_monotone 1: a brighter colour never "
                                 "comes out darker)"
                               : ", the curves as fitted (ac_w2_monotone 0)"))
            .c_str(),
        w2Settings_.residualPercent,
        w2Capable_ ? "compute shaders available (feature level 11+)"
                   : "NO compute shaders (feature level under 11): nothing composed, the eyes as stock",
        w2Settings_.ab ? "every 600th frame (its focus picture the frame before's)" : "none (ac_w2_ab 0)"));
    if ((w2Settings_.follow || w3Settings_.on) && device_)
        w2Fixation_.start(host_, device_, "ac fixation");
    if (w3Settings_.on) {
        bool follow;
        uint32_t residual;
        double focus, focusH;
        {
            std::lock_guard<std::mutex> guard(w2Mutex_);
            follow = w3Follow_;
            residual = w3Residual_;
            focus = w3Focus_;
            focusH = w3FocusH_;
        }
        log(printf_string(
            "W3 on (ac_w3 1, session %u): the box taken once a frame before the first eye's scene part (the core's latest "
            "xrLocateViews: the gaze with eye tracking, else its centre; converged by the scene depth through the SDK's "
            "fixation reader) and used for both eyes and the frame's record; ac_w3_follow %d (live), ac_w2_residual %u%% "
            "(live); the focus view's size live from the headset menu (now %.3f x %.3f of the native eye) inside the room "
            "%ux%u (up to %ux%u); W3's compares every %u scene frames (%ux%u-pixel cells at the eye's density, 8-bit "
            "steps; focus picture mean <= %.1f and 95th percentile <= %.1f beyond detail, seam <= %.1f, rim offset <= %.1f; scene "
            "colour mean <= %.1f, 95th percentile <= %.1f), W2's numbers kept for reference",
            sessions_, follow ? 1 : 0, residual, focus, focusH, room_.width, room_.height, w3Room_.maxFocusW,
            w3Room_.maxFocusH, w2Settings_.compareEvery, kW3Cell, kW3Cell, kW3FocusMean, kW3FocusP95, kW3Seam,
            kW3RimOffset, kW3SceneMean, kW3SceneP95));
    }
    w4_session_start();
}

void W0::w2_release() {
    w2Fixation_.stop();
    drop(w2RemapCb_);
    drop(w2RemapDrawCb_);
    drop(w2PixelCb_);
    drop(w2Vs_);
    drop(w2ResolvePs_);
    drop(w2ApplyPs_);
    drop(w2UpscalePs_);
    drop(w2FitCs_);
    drop(w2CurveCs_);
    drop(w2FitQCs_);
    drop(w2CurveQCs_);
    drop(w2ResidualCs_);
    drop(w2K_);
    drop(w2Sampler_);
    drop(w2Acc_);
    drop(w2AccUav_);
    drop(w2AccSrv_);
    drop(w2Curve_);
    drop(w2CurveUav_);
    drop(w2CurveSrv_);
    drop(w2Resid_);
    drop(w2ResidUav_);
    drop(w2ResidSrv_);
    drop(w2SceneSrv_);
    w2SceneSrvOf_ = nullptr;
    for (int i = 0; i < 2; ++i) {
        for (W2Tex* t : {&w2FocusPre_[i], &w2EyePre_[i], &w2FocusFinal_[i], &w2EyeCrop_[i]}) {
            drop(t->srv);
            drop(t->rtv);
            drop(t->tex);
            *t = W2Tex();
        }
    }
    for (W2Tex* t : {&w2Composite_, &w2EyeFull_}) {
        drop(t->srv);
        drop(t->rtv);
        drop(t->tex);
        *t = W2Tex();
    }
    drop(w2AtlasPostSrv_);
    drop(w2Atlas_);
    w2_sources_clear();
    w2AtlasDesc_ = W2Atlas();
    w2AtlasCell_[0] = w2AtlasCell_[1] = 0;
    w2AtlasFormat_ = 0;
    w2ToolsTried_ = w2ToolsOk_ = false;
    w2Pending_ = w2Reuse_ = false;
    drop(w3MeasureCs_);
    drop(w3K_);
    w4_release();  // (before W3's reads: it drops their saves' copies)
    for (W3Read& r : w3Reads_) {
        drop(r.out);
        drop(r.staging);
    }
    w3Reads_.clear();
    w3ToolsTried_ = w3ToolsOk_ = false;
}

void W0::w2_session_end() {
    if (!w2Settings_.on)
        return;
    w2_pass_done();
    if (w2c_.frames && settings_.checks)
        log(w2_census_text(w2Census_, w2c_.frames, "the session"));
    if (settings_.checks && w2c_.frames && (w2c_.composed || w2c_.notComposed)) {
        bool pass = false;
        log((w3Settings_.on ? w3_verdict(w3_tally(), pass) : w2_verdict(w2_tally(), pass)) + " [at the session's end]");
    }
    if (w3Settings_.on && w2c_.frames)
        log("W3: " + w3_latency_text(w3Latency_) + " [at the session's end]");
    if (w2c_.frames && w2_crop_on())
        log(printf_string("crop (session %u): the launch's crop keeping %.3f x %.3f of the eye; focus boxes kept inside "
                          "the cropped view in %llu of %llu frames (%llu with the eyes moved apart); the last crop check "
                          "%s [at the session's end]",
                          sessions_, layout_.cropWidth, layout_.cropHeight, static_cast<unsigned long long>(w2CropKept_),
                          static_cast<unsigned long long>(w2c_.frames), static_cast<unsigned long long>(w2CropApart_),
                          w2CropCheck_ == 1 ? "PASS" : w2CropCheck_ == 2 ? "FAIL" : "not made (ac_checks 0, or no cbCamera read)"));
    w4_session_end();
    w2_release();
}

// ---- The frame ----

void W0::w2_frame_begin(ID3D11DeviceContext* context) {
    if (!w2Settings_.on)
        return;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    w2_pass_done();
    if (!quiet_)
        w2_collect(context);
    w4_frame_begin();
    if (w2Settings_.follow || w3Settings_.on)
        w2Fixation_.frame_end();
    ++w2c_.frames;
    ++w2Since_.frames;
    if (w3Settings_.on)
        if (!quiet_)
            w3_read(context, false);
    w2_take_box(false);
    w2_projection_check();
    w2_crop_check();
    const double ms = w2_ms_since(t0);
    w2c_.cpuMs += ms;
    w2Since_.cpuMs += ms;
}

// The frame's box (W3: the core's latest locate) and each tracker eye's geometry from it: at the frame's start, and with
// ac_w3_box_at_eye again at the first eye's scene start when a newer locate came (`again`: the frame's counters as at
// the first take; nothing drawn with the first take yet).
void W0::w2_take_box(bool again) {
    float tan[2][4] = {}, centre[2][2] = {};
    int64_t locateQpc = 0;
    bool known, follow = w2Settings_.follow, sample = false, centred = false;
    double fx, fy, focus = 0, focusH = 0;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> guard(w2Mutex_);
        if (w3Settings_.on)
            follow = w3Follow_;
        known = w2ViewsKnown_;
        std::memcpy(tan, w2ViewTan_, sizeof(tan));
        for (int e = 0; e < 2; ++e)
            if (follow && w2GazeValid_[e]) {
                centre[e][0] = w2Gaze_[e][0];
                centre[e][1] = w2Gaze_[e][1];
                centred = true;
            }
        sample = w2GazeSample_;
        fx = w2Fx_;
        fy = w2Fy_;
        focus = w3Focus_;
        focusH = w3FocusH_;
        seq = w3GazeSeq_;
        locateQpc = w3LocateQpc_;
    }
    const uint32_t W = offeredW_.load(), H = offeredH_.load();
    uint32_t fw = room_.focusW, fh = room_.focusH;
    if (w3Settings_.on && w3RoomSet_ && focus > 0) {
        // The focus view's size live: the native eye x the menu's focus scales, inside the room.
        const W3Focus s = w3_focus_size(w3Room_.nativeW, w3Room_.nativeH, focus, focusH, w3Room_.maxFocusW,
                                        w3Room_.maxFocusH);
        fw = s.w;
        fh = s.h;
        if (s.w != w3LastW_ || s.h != w3LastH_) {
            if (w3LastW_)
                ++w3c_.sizeChanges;
            log(printf_string("W3 (session %u, frame %llu): the focus view %ux%u%s (asked %ux%u: %.3f x %.3f of the native "
                              "eye %.0fx%.0f)",
                              sessions_, static_cast<unsigned long long>(current_), s.w, s.h,
                              w3LastW_ ? printf_string(", was %ux%u (a live size change)", w3LastW_, w3LastH_).c_str() : "",
                              s.wantW, s.wantH, focus, focusH, w3Room_.nativeW, w3Room_.nativeH));
            w3LastW_ = s.w;
            w3LastH_ = s.h;
        }
        if (s.clamped) {
            ++w3c_.clamps;
            const std::string key = printf_string("%ux%u", s.wantW, s.wantH);
            if (std::find(w3ClampSaid_.begin(), w3ClampSaid_.end(), key) == w3ClampSaid_.end() && w3ClampSaid_.size() < 16) {
                w3ClampSaid_.push_back(key);
                log(printf_string(
                    "W3 clamp (session %u): the focus view asked %ux%u doesn't fit the room (it holds %ux%u): drawn %ux%u, "
                    "the box kept, the density %.0f%% of the asked; for more: %s",
                    sessions_, s.wantW, s.wantH, w3Room_.maxFocusW, w3Room_.maxFocusH, s.w, s.h, s.scale * 100,
                    s.wantH > w3Room_.maxFocusH
                        ? printf_string("a focus view %u high needs a taller room: start the next race with these "
                                        "settings (the room is then sized for them)%s",
                                        s.wantH, s.wantW > w3Room_.maxFocusW ? ", and a wider one (a larger ac_w3_room_mb)" : "")
                              .c_str()
                        : printf_string("a room %u wider: a larger VRAM cap (ac_w3_room_mb, now %.0f MiB) at the next "
                                        "race start, or a lower focus density or box",
                                        s.wantW - w3Room_.maxFocusW, w3Room_.capMiB)
                              .c_str()));
            }
        }
        w3Size_ = s;
        // The gaze: a new xrLocateViews since the frame before, or the box of the frame before's.
        if (!again) {
            if (seq == w3GazeSeqAtFrame_)
                ++w3c_.staleGaze;
            if (centred) {
                ++w3c_.followFrames;
                w3c_.gazeFrames += sample ? 1 : 0;
            }
        }
        w3GazeSeqAtFrame_ = seq;
    }
    // 0.9.2, the FOV crop on: each box kept inside its cropped eye (nothing moves without a crop: as before).
    if (known && fx > 0 && w2_crop_on()) {
        const W2BoxKeep k = w2_keep_boxes_inside(tan, fx, fy, centre);
        if (k.moved && !again) {
            ++w2CropKept_;
            w2CropApart_ += k.together ? 0 : 1;
            if (!w2CropKeepSaid_) {
                w2CropKeepSaid_ = true;
                log(printf_string("crop (session %u, frame %llu): the focus boxes kept inside the cropped view, moved by "
                                  "%.4f, %.4f (view 0) and %.4f, %.4f (view 1) tangents%s (said once; counted at the "
                                  "session's end)",
                                  sessions_, static_cast<unsigned long long>(current_), k.dx[0], k.dy[0], k.dx[1], k.dy[1],
                                  k.together ? ", both by the same shift (the convergence kept)"
                                             : ", each on its own (no one shift fits both)"));
            }
        }
    }
    const W2Rect fv = w2_focus_viewport(W, fw, fh);
    const uint32_t realW = sceneWide_.widened ? sceneWide_.w : W + room_.width,
                   realH = sceneWide_.widened ? sceneWide_.h : H + room_.height;
    w2Fits_ = w2_fits(fv, realW, realH);
    for (int e = 0; e < 2; ++e) {
        W2Eye& g = w2Frame_[e];
        g = W2Eye();
        g.view = w2ViewOfEye_[e];
        if (!known || !(fx > 0) || !w2Fits_ || !W || !H || !w2Capable_)
            continue;
        std::memcpy(g.eyeTan, tan[g.view], sizeof(g.eyeTan));
        g.fw = fw;
        g.fh = fh;
        g.centre[0] = centre[g.view][0];
        g.centre[1] = centre[g.view][1];
        w2_focus_tan(g.eyeTan, centre[g.view][0], centre[g.view][1], fx, fy, g.focusTan);
        g.f = w2_on_eye(g.eyeTan, g.focusTan, static_cast<float>(W), static_cast<float>(H));
        g.fv = fv;
        // 0.9.11: a focus view the upscaler enlarges is drawn at its render size in the same place (even sizes).
        if (upFocusScale_[e] < 1)
            g.fv = w2_focus_viewport(W, up_render_size(fw, upFocusScale_[e]), up_render_size(fh, upFocusScale_[e]));
        const W2Rect full = {0, 0, static_cast<float>(W), static_cast<float>(H)};
        if (!w2_remap(full, g.f, g.remap))
            continue;
        std::memcpy(g.remap0, g.remap, sizeof(g.remap0));
        sqvfr::MultiViewPixelRemap r;
        const float vp[4] = {g.fv.x, g.fv.y, g.fv.w, g.fv.h}, onEye[4] = {g.f.x, g.f.y, g.f.w, g.f.h};
        sqvfr::multi_view_pixel_remap(r, 0, vp, onEye);
        static_assert(sizeof(r) == sizeof(g.pixel), "the pixel remap's four rows");
        std::memcpy(g.pixel, &r, sizeof(r));
        g.fitOk = w2_fit_rect(g.f, W, H, g.fit);
        g.valid = true;
        // (W4 0.8.0: a chain found by structure waits for a replay check to be shown: one every 30 frames until then;
        // 0.9.0: that replay check alone, the self-checks' compares only with ac_checks)
        g.compare = w1CompareFrame_;
        g.proof = !g.compare && !quiet_ && w4_wants_check();
        g.save = w1SaveFrame_;
    }
    if (!again && w2Frame_[0].valid)
        gateSweep_.frame(w2Frame_[0].fw, w2Frame_[0].fh);  // (0.9.5: the sizes the session drew, for the gate's sweep)
    if (again) {  // (the move measured from the frame before's box again, not from this frame's first take)
        std::memcpy(w3PrevCentre_, w3PrevCentreFrame_, sizeof(w3PrevCentre_));
        w3HavePrev_ = w3HavePrevFrame_;
    } else {
        std::memcpy(w3PrevCentreFrame_, w3PrevCentre_, sizeof(w3PrevCentre_));
        w3HavePrevFrame_ = w3HavePrev_;
    }
    if (w3Settings_.on && w2Frame_[0].valid && w2Frame_[1].valid) {  // the largest move of a box between two frames
        float now[2][2];
        for (int e = 0; e < 2; ++e) {
            const int v = w2Frame_[e].view;
            if (v >= 0 && v <= 1) {
                now[v][0] = w2Frame_[e].centre[0];
                now[v][1] = w2Frame_[e].centre[1];
            }
        }
        if (w3HavePrev_)
            for (int v = 0; v < 2; ++v)
                w3c_.maxMoveDeg = std::max(w3c_.maxMoveDeg, w3_angle_deg(w3PrevCentre_[v], now[v]));
        std::memcpy(w3PrevCentre_, now, sizeof(now));
        w3HavePrev_ = true;
    }
    if (!w2GeometrySaid_ && w2Frame_[0].valid) {
        w2GeometrySaid_ = true;
        const W2Eye& g = w2Frame_[0];
        log(printf_string("W2 geometry (session %u, eye 0 = view %d): the eye's edges %.4f %.4f %.4f %.4f (tangents), the "
                          "focus box %.4f %.4f %.4f %.4f; its picture on the eye %.1f,%.1f %.1fx%.1f of %ux%u, drawn at "
                          "%g,%g %gx%g in the room (%.3fx the eye's density across, %.3fx down); the twins' remap a %.5f b "
                          "%.5f c %.5f d %.5f; the fit's rectangle %u,%u %ux%u",
                          sessions_, g.view, g.eyeTan[0], g.eyeTan[1], g.eyeTan[2], g.eyeTan[3], g.focusTan[0],
                          g.focusTan[1], g.focusTan[2], g.focusTan[3], g.f.x, g.f.y, g.f.w, g.f.h, W, H, g.fv.x, g.fv.y,
                          g.fv.w, g.fv.h, g.fv.w / g.f.w, g.fv.h / g.f.h, g.remap[0], g.remap[1], g.remap[2],
                          g.remap[3], g.fit[0], g.fit[1], g.fit[2], g.fit[3]));
    }
    if (!w2Fits_ && !w2FitSaid_) {
        w2FitSaid_ = true;
        log(printf_string("W2 (session %u): the focus view %ux%u at %g,%g doesn't fit the widened targets (%ux%u): nothing "
                          "drawn into the room, the eyes as stock",
                          sessions_, fw, fh, fv.x, fv.y, realW, realH));
    }
    if (w3Settings_.on) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        w3TakeQpc_ = now.QuadPart;
        w3BoxLocateQpc_ = locateQpc;
        if (!again && w3SeqAtEye1_ != UINT64_MAX && seq >= w3SeqAtEye1_)
            w3Latency_.afterEye1 += seq - w3SeqAtEye1_;
        if (!again)
            w3SeqAtEye1_ = UINT64_MAX;
        w3SeqAtTake_ = seq;
    }
}

// The game's projection (cbCamera's +64.., read at eye 0's first scene draw) against the edges W2 records for that eye:
// the record says where the compositor puts the eye's picture; it must be the frustum the game drew.
void W0::w2_projection_check() {
    if (w2ProjectionSaid_ || !cameraProjRead_ || !w2Frame_[0].valid || !w2OrderSeen_)
        return;
    w2ProjectionSaid_ = true;
    const float* e = w2Frame_[0].eyeTan;
    const double p00 = 2.0 / (e[1] - e[0]), p11 = 2.0 / (e[2] - e[3]);
    const double ox = (e[1] + e[0]) / (e[1] - e[0]), oy = (e[2] + e[3]) / (e[2] - e[3]);
    const auto near_ = [](double a, double b) { return std::fabs(std::fabs(a) - std::fabs(b)) <= 0.02 * std::fabs(b) + 1e-3; };
    const bool match = near_(cameraProj_[0], p00) && near_(cameraProj_[5], p11) && near_(cameraProj_[2], ox) &&
                       near_(cameraProj_[6], oy);
    w2ProjectionMatch_ = match ? 1 : 2;
    log(printf_string("W2 projection check (eye 0 = view %d): cbCamera +64 %.5f, +72 %.5f, +84 %.5f, +88 %.5f against the "
                      "view's edges' 2/(R-L) %.5f, (R+L)/(R-L) %.5f, 2/(U-D) %.5f, (U+D)/(U-D) %.5f (sizes, sign aside) "
                      "-> %s",
                      w2Frame_[0].view, cameraProj_[0], cameraProj_[2], cameraProj_[5], cameraProj_[6], p00, ox, p11, oy,
                      match ? "MATCH (the record's eye edges are the frustum the game drew)"
                            : "MISMATCH (the compositor would place the eye's picture off what the game drew: CHECK)"));
}

bool W0::w2_crop_on() const {
    return ac_crop_on(layout_, layoutKnown_);
}

// 0.9.2, the self-check's crop line (ac_checks: cbCamera is read then): the frustum the game drew with against the cropped
// eye the layer located, at the first read and again whenever the verdict or the located eye changes (a crop the game
// didn't take, or one changed under it).
void W0::w2_crop_check() {
    if (!settings_.checks || !cameraProjRead_ || !w2Frame_[0].valid || !w2OrderSeen_)
        return;
    const double kw = layoutKnown_ ? layout_.cropWidth : 1.0, kh = layoutKnown_ ? layout_.cropHeight : 1.0;
    const W2CropCheck c = acmod::w2_crop_check(cameraProj_, w2Frame_[0].eyeTan, kw, kh);
    const int verdict = c.pass ? 1 : 2;
    // (0.9.3: its centre too, so a crop moved from one side to the other, its size kept, is checked again: with the
    // core's development-only ac_crop_live_probe the crop is live, and this line says whether the game follows it.)
    const bool changed = std::fabs(c.eyeW - w2CropCheckW_) > 1e-4 || std::fabs(c.eyeH - w2CropCheckH_) > 1e-4 ||
                         std::fabs(c.eyeOx - w2CropCheckOx_) > 1e-4 || std::fabs(c.eyeOy - w2CropCheckOy_) > 1e-4;
    if (verdict == w2CropCheck_ && !changed)
        return;
    w2CropCheck_ = verdict;
    w2CropCheckW_ = c.eyeW;
    w2CropCheckH_ = c.eyeH;
    w2CropCheckOx_ = c.eyeOx;
    w2CropCheckOy_ = c.eyeOy;
    log(printf_string("crop check (session %u, frame %llu, eye 0 = view %d, crop %s): ", sessions_,
                      static_cast<unsigned long long>(current_), w2Frame_[0].view, w2_crop_on() ? "on" : "off") +
        w2_crop_check_text(c, kw, kh));
}

bool W0::w2_buffers() {
    if (!device_)
        return false;
    D3D11_BUFFER_DESC rb = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (!w2RemapCb_ && FAILED(device_->CreateBuffer(&rb, nullptr, &w2RemapCb_)))
        w2RemapCb_ = nullptr;
    if (!w2RemapDrawCb_ && FAILED(device_->CreateBuffer(&rb, nullptr, &w2RemapDrawCb_)))
        w2RemapDrawCb_ = nullptr;
    D3D11_BUFFER_DESC pb = {sizeof(sqvfr::MultiViewPixelRemap), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (!w2PixelCb_ && FAILED(device_->CreateBuffer(&pb, nullptr, &w2PixelCb_)))
        w2PixelCb_ = nullptr;
    return w2RemapCb_ && w2RemapDrawCb_ && w2PixelCb_;
}

// 0.8.1: the box's latency at each eye's scene start (w3_latency_text), and with ac_w3_box_at_eye the box taken again at
// the first eye's start when a newer locate came since the frame's take (nothing drawn with it yet; both eyes then draw
// with that one box and the record is the box drawn).
void W0::w3_eye_latency(int e) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    uint64_t seq;
    int64_t latest;
    {
        std::lock_guard<std::mutex> guard(w2Mutex_);
        seq = w3GazeSeq_;
        latest = w3LocateQpc_;
    }
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const auto ms = [&](int64_t from, int64_t to) {
        return static_cast<double>(to - from) * 1000.0 / static_cast<double>(freq.QuadPart);
    };
    if (e == 0) {
        if (w3EyeFrame_ == current_)
            return;  // (once a frame)
        w3EyeFrame_ = current_;
        ++w3Latency_.frames;
        w3Latency_.boxToEye0 += seq >= w3SeqAtTake_ ? seq - w3SeqAtTake_ : 0;
        const bool newer = seq != w3SeqAtTake_;
        if (newer)
            ++w3Latency_.newerAtEye0;
        if (w3BoxLocateQpc_ && latest && w3TakeQpc_) {
            ++w3Latency_.timed;
            w3Latency_.boxAgeMs += ms(w3BoxLocateQpc_, now.QuadPart);
            w3Latency_.latestAgeMs += ms(latest, now.QuadPart);
            w3Latency_.takeToEye0Ms += ms(w3TakeQpc_, now.QuadPart);
        }
        if (newer && w3Settings_.boxAtEye) {
            w2_take_box(true);
            ++w3Latency_.retaken;
        }
        w3SeqAtEye0_ = seq;
    } else if (w3SeqAtEye0_ != UINT64_MAX && w3SeqAtEye1_ == UINT64_MAX) {
        w3Latency_.eye0ToEye1 += seq >= w3SeqAtEye0_ ? seq - w3SeqAtEye0_ : 0;
        w3SeqAtEye1_ = seq;
        w3SeqAtEye0_ = UINT64_MAX;
    }
}

void W0::w2_eye_start(ID3D11DeviceContext* context) {
    if (!w2Settings_.on)
        return;
    const int e = tracker_.eye();
    if (w3Settings_.on && (e == 0 || e == 1))
        w3_eye_latency(e);
    if (e < 0 || e > 1 || !w2Frame_[e].valid || !w2_buffers())
        return;
    up_eye_start(e);  // (0.9.11: the upscaler's jitter: the focus remap shifted to the focus view's own jitter)
    const W2Eye& g = w2Frame_[e];
    context->UpdateSubresource(w2RemapCb_, 0, nullptr, g.remap, 0, 0);
    context->UpdateSubresource(w2PixelCb_, 0, nullptr, g.pixel, 0, 0);
    w2Snap_[e].done = false;  // this eye's snapshot is redrawn this frame
    if (w3Settings_.on) {
        // The box this eye draws with: the focus edges its remap was made from (the record is checked against them).
        const W2Rect full = {0, 0, static_cast<float>(offeredW_.load()), static_cast<float>(offeredH_.load())};
        const W2Rect onEye = w2_on_eye(g.eyeTan, g.focusTan, full.w, full.h);
        float back[4];
        if (w2_remap(full, onEye, back) && std::fabs(back[0] - g.remap0[0]) < 1e-4f &&
            std::fabs(back[1] - g.remap0[1]) < 1e-4f && std::fabs(back[2] - g.remap0[2]) < 1e-4f &&
            std::fabs(back[3] - g.remap0[3]) < 1e-4f) {
            std::memcpy(w3Drawn_[e], g.focusTan, sizeof(w3Drawn_[e]));
            w3DrawnValid_[e] = true;
        } else {
            w3DrawnValid_[e] = false;  // (a remap not made from these edges: the record check counts it a mismatch)
        }
        w3DrawnFrame_[e] = current_;
        if (e == 1) {  // a newer gaze since the frame's box was taken: kept for the next frame (the box held)
            std::lock_guard<std::mutex> guard(w2Mutex_);
            if (w3GazeSeq_ != w3GazeSeqAtFrame_)
                ++w3c_.lateGaze;
        }
    }
}

// W1's doubled draw, W2's part: the focus viewport, the remap for the draw's viewport, the scissor mapped (w1_before).
bool W0::w2_draw(ID3D11DeviceContext* context, const float (&vp)[6], D3D11_VIEWPORT (&two)[2], uint32_t scissors,
                 const long (&scissor0)[4], long (&scissor1)[4]) {
    const int e = tracker_.eye();
    if (e < 0 || e > 1 || !w2Frame_[e].valid || !w2_buffers())
        return false;
    const W2Eye& g = w2Frame_[e];
    two[1].TopLeftX = g.fv.x;
    two[1].TopLeftY = g.fv.y;
    two[1].Width = g.fv.w;
    two[1].Height = g.fv.h;
    const float W = static_cast<float>(offeredW_.load()), H = static_cast<float>(offeredH_.load());
    ID3D11Buffer* remap = w2RemapCb_;
    if (vp[0] != 0 || vp[1] != 0 || vp[2] != W || vp[3] != H) {
        float abcd[4];
        if (!w2_remap({vp[0], vp[1], vp[2], vp[3]}, g.f, abcd))
            return false;
        // 0.9.11: the upscaler's jitter: this remap's own scale takes the eye's clip shift (mod_upscale_logic.h).
        const int fv = 2 + (g.view & 1);
        if (up_on() && upView_[fv].frame == current_) {
            const float plain[4] = {abcd[0], abcd[1], abcd[2], abcd[3]};
            up_focus_remap(plain, upView_[fv].clip[0], upView_[fv].clip[1], upView_[fv].j[0], upView_[fv].j[1],
                           upView_[fv].rw, upView_[fv].rh, abcd);
        }
        context->UpdateSubresource(w2RemapDrawCb_, 0, nullptr, abcd, 0, 0);
        remap = w2RemapDrawCb_;
        ++w2c_.otherViewportDraws;
    }
    context->VSSetConstantBuffers(8, 1, &remap);  // (mod_main.cpp's kVertexRemapSlot)
    if (scissors)
        w2_scissor(scissor0, g.f, g.fv, scissor1);
    return true;
}

// ---- An eye's scene end: the snapshots ----

bool W0::w2_texture(W2Tex& t, uint32_t w, uint32_t h, DXGI_FORMAT format, bool rtv) {
    if (t.tex && t.w == w && t.h == h && t.format == format)
        return true;
    drop(t.srv);
    drop(t.rtv);
    drop(t.tex);
    t = W2Tex();
    D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE | (rtv ? D3D11_BIND_RENDER_TARGET : 0u), 0, 0};
    if (!w || !h || FAILED(device_->CreateTexture2D(&td, nullptr, &t.tex)) ||
        FAILED(device_->CreateShaderResourceView(t.tex, nullptr, &t.srv)) ||
        (rtv && FAILED(device_->CreateRenderTargetView(t.tex, nullptr, &t.rtv)))) {
        drop(t.srv);
        drop(t.rtv);
        drop(t.tex);
        t = W2Tex();
        return false;
    }
    t.w = w;
    t.h = h;
    t.format = format;
    return true;
}

bool W0::w2_tools() {
    if (w2ToolsTried_)
        return w2ToolsOk_;
    w2ToolsTried_ = true;
    if (!device_ || !make_check_tools())
        return false;
    ID3DBlob *vs = nullptr, *resolve = nullptr, *apply = nullptr, *upscale = nullptr, *fit = nullptr, *curve = nullptr,
             *residual = nullptr, *fitQ = nullptr, *curveQ = nullptr;
    bool ok = w2_compile("VS", "vs_5_0", &vs) && w2_compile("Resolve", "ps_5_0", &resolve) &&
              w2_compile("Apply", "ps_5_0", &apply) && w2_compile("Upscale", "ps_5_0", &upscale) &&
              w2_compile("Fit", "cs_5_0", &fit) && w2_compile("Curve", "cs_5_0", &curve) &&
              w2_compile("Residual", "cs_5_0", &residual);
    // The low-quantile fit's own: without them the mean fit (W2 stays on).
    w2QuantileOk_ = w2_compile("FitQ", "cs_5_0", &fitQ) && w2_compile("CurveQ", "cs_5_0", &curveQ) &&
                    SUCCEEDED(device_->CreateComputeShader(fitQ->GetBufferPointer(), fitQ->GetBufferSize(), nullptr,
                                                           &w2FitQCs_)) &&
                    SUCCEEDED(device_->CreateComputeShader(curveQ->GetBufferPointer(), curveQ->GetBufferSize(), nullptr,
                                                           &w2CurveQCs_));
    if (!w2QuantileOk_ && w2Settings_.lowQuantile)
        log("W2: the low-quantile fit's shaders couldn't be made: the curve each bin's mean (ac_w2_fit 0's fit) "
            "instead");
    ok = ok && SUCCEEDED(device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &w2Vs_)) &&
         SUCCEEDED(device_->CreatePixelShader(resolve->GetBufferPointer(), resolve->GetBufferSize(), nullptr, &w2ResolvePs_)) &&
         SUCCEEDED(device_->CreatePixelShader(apply->GetBufferPointer(), apply->GetBufferSize(), nullptr, &w2ApplyPs_)) &&
         SUCCEEDED(device_->CreatePixelShader(upscale->GetBufferPointer(), upscale->GetBufferSize(), nullptr, &w2UpscalePs_)) &&
         SUCCEEDED(device_->CreateComputeShader(fit->GetBufferPointer(), fit->GetBufferSize(), nullptr, &w2FitCs_)) &&
         SUCCEEDED(device_->CreateComputeShader(curve->GetBufferPointer(), curve->GetBufferSize(), nullptr, &w2CurveCs_)) &&
         SUCCEEDED(device_->CreateComputeShader(residual->GetBufferPointer(), residual->GetBufferSize(), nullptr,
                                                &w2ResidualCs_));
    for (ID3DBlob* b : {vs, resolve, apply, upscale, fit, curve, residual, fitQ, curveQ})
        if (b)
            b->Release();
    if (ok) {
        D3D11_BUFFER_DESC kd = {sizeof(W2K), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_BUFFER_DESC ad = {kAccWords * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                                0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC au = {};
        au.Format = DXGI_FORMAT_R32_TYPELESS;
        au.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        au.Buffer.NumElements = kAccWords;
        au.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        D3D11_SHADER_RESOURCE_VIEW_DESC as = {};
        as.Format = DXGI_FORMAT_R32_TYPELESS;
        as.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        as.BufferEx.NumElements = kAccWords;
        as.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        D3D11_BUFFER_DESC cd = {3 * kW2Bins * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                                0, 0, 0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC cu = {};
        cu.Format = DXGI_FORMAT_R32_FLOAT;
        cu.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        cu.Buffer.NumElements = 3 * kW2Bins;
        D3D11_SHADER_RESOURCE_VIEW_DESC cs = {};
        cs.Format = DXGI_FORMAT_R32_FLOAT;
        cs.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        cs.Buffer.NumElements = 3 * kW2Bins;
        D3D11_BUFFER_DESC rd = {kW2Grid * kW2Grid * 16, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, 0, 0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC ru = {};
        ru.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        ru.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ru.Buffer.NumElements = kW2Grid * kW2Grid;
        D3D11_SHADER_RESOURCE_VIEW_DESC rs = {};
        rs.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        rs.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        rs.Buffer.NumElements = kW2Grid * kW2Grid;
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ok = SUCCEEDED(device_->CreateBuffer(&kd, nullptr, &w2K_)) &&
             SUCCEEDED(device_->CreateBuffer(&ad, nullptr, &w2Acc_)) &&
             SUCCEEDED(device_->CreateUnorderedAccessView(w2Acc_, &au, &w2AccUav_)) &&
             SUCCEEDED(device_->CreateShaderResourceView(w2Acc_, &as, &w2AccSrv_)) &&
             SUCCEEDED(device_->CreateBuffer(&cd, nullptr, &w2Curve_)) &&
             SUCCEEDED(device_->CreateUnorderedAccessView(w2Curve_, &cu, &w2CurveUav_)) &&
             SUCCEEDED(device_->CreateShaderResourceView(w2Curve_, &cs, &w2CurveSrv_)) &&
             SUCCEEDED(device_->CreateBuffer(&rd, nullptr, &w2Resid_)) &&
             SUCCEEDED(device_->CreateUnorderedAccessView(w2Resid_, &ru, &w2ResidUav_)) &&
             SUCCEEDED(device_->CreateShaderResourceView(w2Resid_, &rs, &w2ResidSrv_)) &&
             SUCCEEDED(device_->CreateSamplerState(&sd, &w2Sampler_));
    }
    w2ToolsOk_ = ok;
    if (!ok)
        log("W2: its shaders, buffers or deferred context couldn't be made: nothing composed (the eyes as stock)");
    return ok;
}

ID3D11ShaderResourceView* W0::w2_scene_view() {
    if (w2SceneSrvOf_ != sceneResource_) {
        drop(w2SceneSrv_);
        w2SceneSrvOf_ = sceneResource_;
        auto* res = static_cast<ID3D11Resource*>(sceneResource_);
        ID3D11Texture2D* t = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
            D3D11_TEXTURE2D_DESC d = {};
            t->GetDesc(&d);
            t->Release();
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = colour_read_format(d.Format);
            sd.ViewDimension = d.SampleDesc.Count > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
            if (d.SampleDesc.Count < 2 || !(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
                FAILED(device_->CreateShaderResourceView(res, &sd, &w2SceneSrv_))) {
                w2SceneSrv_ = nullptr;
                log(printf_string("W2: the eye's scene colour (format %u x%u, bind 0x%x) can't be read by W2's resolve: "
                                  "nothing composed",
                                  static_cast<unsigned>(d.Format), d.SampleDesc.Count, d.BindFlags));
            }
        }
    }
    return w2SceneSrv_;
}

void W0::w2_snapshot(ID3D11DeviceContext* context, int e) {
    if (!w2Settings_.on || e < 0 || e > 1)
        return;
    W2Snap& s = w2Snap_[e];
    s.done = false;
    if (w1OffFrame_ || !sceneWide_.widened || !sceneResource_ || !w2Frame_[e].valid || !w2Frame_[e].fitOk)
        return;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    const W2Eye& g = w2Frame_[e];
    ID3D11ShaderResourceView* scene = w2_tools() ? w2_scene_view() : nullptr;
    // The room's focus view as drawn (0.9.12: drawn smaller for the upscaler, its render size; else the focus view's).
    const uint32_t fw = static_cast<uint32_t>(g.fv.w), fh = static_cast<uint32_t>(g.fv.h);
    if (!scene || !w2_texture(w2FocusPre_[e], fw, fh, DXGI_FORMAT_R16G16B16A16_FLOAT, true) ||
        !w2_texture(w2EyePre_[e], g.fit[2], g.fit[3], DXGI_FORMAT_R16G16B16A16_FLOAT, true))
        return;
    w1_stamp(context, 4 + 2 * e);
    ID3D11DeviceContext* d = deferred_;
    d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d->VSSetShader(w2Vs_, nullptr, 0);
    d->PSSetShader(w2ResolvePs_, nullptr, 0);
    d->PSSetShaderResources(0, 1, &scene);
    d->PSSetConstantBuffers(0, 1, &w2K_);
    const struct {
        W2Tex* t;
        int32_t x, y;
    } parts[2] = {{&w2FocusPre_[e], static_cast<int32_t>(g.fv.x), static_cast<int32_t>(g.fv.y)},
                  {&w2EyePre_[e], static_cast<int32_t>(g.fit[0]), static_cast<int32_t>(g.fit[1])}};
    for (const auto& p : parts) {
        W2K k = {};
        k.src[0] = p.x;
        k.src[1] = p.y;
        d->UpdateSubresource(w2K_, 0, nullptr, &k, 0, 0);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(p.t->w), static_cast<float>(p.t->h), 0, 1};
        d->RSSetViewports(1, &vp);
        d->OMSetRenderTargets(1, &p.t->rtv, nullptr);
        d->Draw(3, 0);
    }
    d->OMSetRenderTargets(0, nullptr, nullptr);
    if (w3Settings_.on && g.compare) {
        // W3's scene compare: the eye's resolved scene colour over the fit's rectangle (A, at 0,0 of its texture) against
        // the room's (B, the focus view whole), both tone mapped as displayed-ish, at the eye's density.
        const int32_t shift[2] = {-static_cast<int32_t>(g.fit[0]), -static_cast<int32_t>(g.fit[1])};
        const int32_t bounds[4] = {static_cast<int32_t>(g.fit[0]), static_cast<int32_t>(g.fit[1]),
                                   static_cast<int32_t>(g.fit[0] + g.fit[2]), static_cast<int32_t>(g.fit[1] + g.fit[3])};
        const int32_t region[4] = {static_cast<int32_t>(g.fit[0]), static_cast<int32_t>(g.fit[1]),
                                   static_cast<int32_t>(g.fit[2]), static_cast<int32_t>(g.fit[3])};
        float jitterShift[2] = {};  // (0.9.13: the two views' jitters taken out of the comparison)
        up_scene_shift(e, jitterShift);
        w3_measure(d, false, e, w2EyePre_[e].srv, shift, bounds, w2FocusPre_[e].srv, g, region, -1, jitterShift);
    }
    ID3D11CommandList* list = nullptr;
    if (SUCCEEDED(d->FinishCommandList(FALSE, &list)) && list) {
        context->ExecuteCommandList(list, TRUE);
        list->Release();
        s.frame = current_;
        s.done = true;
        s.g = g;
    }
    w1_stamp(context, 5 + 2 * e);
    // The room against the eye before any post, over the focus rectangle (A the eye's part, B the room's matching part).
    if (s.done && g.compare) {
        const float sx = g.fv.w / g.f.w;
        int32_t a[4], b[4];
        if (w2_compare_rects(g.f, g.fv, offeredW_.load(), offeredH_.load(), g.fv.x, g.fv.y, a, b) &&
            sqvfr::compare_regions(host_, context, sceneResource_, a, sceneResource_, b, kSceneTag[e]))
            log(printf_string("W2 compare queued (session scene frame %llu, eye %d): the room's scene colour (x %d..%d, the "
                              "focus camera) against the eye's over the same rectangle (%d,%d %dx%d), resolved, before any "
                              "post: the same scene at %.2fx the density (expected brightness and cell median 1.00 within "
                              "%.2f, differing cells at most %.0f%%, alignment 0,0)",
                              static_cast<unsigned long long>(counts_.sceneFrames + 1), e, b[0], b[0] + b[2], a[0], a[1],
                              a[2], a[3], sx, kW2SceneBrightness, kW2SceneDiffering));
    }
    // Convergence: the left eye's depth read where the aim is (ac_w2_follow).
    if (s.done && (w2Settings_.follow || w3Settings_.on) && g.view == 0 && depthResource_ && cameraRead_ && cameraNearFar_[0] > 0 &&
        cameraNearFar_[1] > cameraNearFar_[0]) {
        float aim[2] = {0, 0};
        bool aimed;
        {
            std::lock_guard<std::mutex> guard(w2Mutex_);
            aimed = w2AimValid_;
            aim[0] = w2Aim_[0];
            aim[1] = w2Aim_[1];
        }
        if (!aimed) {
            aim[0] = 0.5f * (g.focusTan[0] + g.focusTan[1]);
            aim[1] = 0.5f * (g.focusTan[2] + g.focusTan[3]);
        }
        const uint32_t W = offeredW_.load(), H = offeredH_.load();
        const int32_t rect[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
        const float* et = g.eyeTan;
        const int32_t px = std::clamp(static_cast<int32_t>((aim[0] - et[0]) / (et[1] - et[0]) * W), 0,
                                      static_cast<int32_t>(W) - 1);
        const int32_t py = std::clamp(static_cast<int32_t>((et[2] - aim[1]) / (et[2] - et[3]) * H), 0,
                                      static_cast<int32_t>(H) - 1);
        const double n = cameraNearFar_[0], f = cameraNearFar_[1];
        // AC's depth: d = f / (f - n) - n f / ((f - n) z), so a = f / (f - n), b = -n f / (f - n).
        w2Fixation_.request(depthResource_, rect, px, py, std::max<int32_t>(2, static_cast<int32_t>(W) / 150), aim[0],
                            aim[1], f / (f - n), -n * f / (f - n));
    }
    const double ms = w2_ms_since(t0);
    w2c_.cpuMs += ms;
    w2Since_.cpuMs += ms;
}

}  // namespace acmod
