// Assetto Corsa's mod, 0.9.11: the four views through the core's upscaler service (mod_upscale_logic.h says what each
// input is and how the jitter reaches each view). Built with the SDK alone: only sqvfr::upscale_* and
// sqvfr::vectors_make of the public table.
//
// Where each input is taken:
//  - the eye's colour: the target of the eye's resolve (the post's draw reading the eye's widened multisampled scene
//    colour into an eye-size single-sample float target, or the game's ResolveSubresource of it), right after it and
//    before the post's next draw; the result written back into that target (in place: the service may write over its
//    colour), so every post pass the game runs reads it whatever the post's settings. A typeless target goes through a
//    typed copy of the mod's and back.
//  - the focus view's colour (0.9.12): at the eye's resolve, every frame, the game's resolve as W4 recorded it replayed
//    over the focus view in the room (else W2's own box resolve of it), at the render size, upscaled into an FP16 image
//    at the focus view's size that both W4's replay and W3's transfer read (up_focus_frame).
//  - depth: the sample-0 copy frame generation's inputs make (one R32_FLOAT texture over the eye and its focus view).
//  - vectors: the helper's, purpose UPSCALER, for the four views each frame (mod_fgen.cpp calls them after the depth copy).
#include "mod_w0.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>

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

constexpr uint32_t kUpGridX = 32, kUpGridY = 24;
constexpr uint64_t kUpCheckEvery = 36;  // the checks' frames (with ac_checks, outside the cost window)
constexpr uint64_t kUpFollowAt = 18;    // current_ % kUpCheckEvery: a jitter-follow sample
constexpr uint64_t kUpReadGiveUp = 30;
constexpr size_t kUpReadsMax = 8;
constexpr uint64_t kUpZeroEvery = 1000;  // answers of 0 said: the first, then every 1000th

constexpr char kUpShaders[] = R"(
Texture2D<float4> colour : register(t0);
Texture2D<float2> motion : register(t1);
cbuffer G : register(b0) { float4 g; };  // the grid's first texel x, y; its step x, y
float4 Grid(float4 p : SV_Position) : SV_Target {
    int2 q = int2(g.xy + floor(p.xy) * g.zw);
    float3 c = colour.Load(int3(q, 0)).rgb;
    float2 v = motion.Load(int3(q, 0));
    return float4(dot(c, float3(0.2126, 0.7152, 0.0722)), length(v), 0, 1);
}
Texture2D<float4> src : register(t0);
SamplerState lin : register(s0);
float4 Stretch(float4 p : SV_Position) : SV_Target { return src.SampleLevel(lin, p.xy / g.xy, 0); }
)";

bool up_compile(const char* entry, ID3DBlob** out) {
    ID3DBlob* errors = nullptr;
    const HRESULT hr = D3DCompile(kUpShaders, sizeof(kUpShaders) - 1, "ac_upscale", nullptr, nullptr, entry, "ps_5_0",
                                  0, 0, out, &errors);
    drop(errors);
    return SUCCEEDED(hr) && *out;
}

bool up_typeless(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return true;
        default:
            return false;
    }
}
bool up_srgb(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}
bool up_float(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
           f == DXGI_FORMAT_R32G32B32A32_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT;
}
const char* up_name(int u) {
    return u == SQVFR_UPSCALE_DLSS ? "DLSS" : u == SQVFR_UPSCALE_FSR ? "FSR" : "none";
}

}  // namespace

void W0::configure_upscale(const UpscaleSettings& s, bool offered, bool vectors) {
    upSettings_ = s;
    upOffered_ = offered;
    upVectors_ = vectors;
    upWanted_ = s.on && offered && vectors && w2Settings_.on && w4Settings_.on && !stock_.load();
}

std::string W0::up_off_why() const {
    if (!upSettings_.on)
        return upSettings_.key == 0 ? "ac_upscale 0 (a developer key: never)"
               : upSettings_.uncounted
                   ? "the player's [dlss] on=1 not counted yet (the launch's settings lack [launcher] "
                     "switches_reset_ac=1: open Sim-QVFR's launcher once)"
                   : "the player's [dlss] on=0 at the race's start (off by default)";
    if (stock_.load()) return "the off test: QVFR off this launch";
    if (!upOffered_)
        return "this core has no upscaler service (SqvfrHost::upscale_*): a Sim-QVFR older than 2026-12-16";
    if (!upVectors_) return "this core has no vector helper (SqvfrHost::vectors_make)";
    if (!w2Settings_.on) return "ac_w2 0: no focus views";
    if (!w4Settings_.on) return "ac_w4 0: the focus views' colour is W4's replay of the eye's resolve";
    return upOff_.empty() ? "?" : upOff_;
}

void W0::up_session_start() {
    up_session_end();
    upLive_ = upWanted_;
    upStarted_ = upTried_ = upOffSaid_ = upProbeSaid_ = upMipSaid_ = false;
    upOff_.clear();
    upJitterLive_.store(false);
    {
        std::lock_guard<std::mutex> guard(upMutex_);
        upLocate_ = UpLocate();
    }
    for (int v = 0; v < 4; ++v) {
        upView_[v] = UpView();
        upT_[v] = UpEvalTally();
        upSw_[v] = UpSwitch();
        upInputsSaid_[v] = false;
        upInputsKey_[v].clear();
    }
    for (auto& p : upCall_)
        for (UpCall& c : p) c = UpCall();
    upFocusStretched_ = 0;
    for (int e = 0; e < 2; ++e) {
        upFocusScale_[e] = 1;
        upFocusFrame_[e] = UINT64_MAX;
        upFocusSource_[e].clear();
        upEyeDone_[e] = false;
        upEyeFrame_[e] = upHwFrame_[e] = UINT64_MAX;
        upHwTarget_[e] = nullptr;
    }
    upDepthFrame_ = UINT64_MAX;
    upDepthEye_ = -1;
    upModes_ = UpFocusModes();
    upSwT_ = UpSwitchTally();
    upIn_ = UpInputsGate();
    upSteady_ = upSteadyCtl_ = UpSteadyTally();
    upSelftest_ = UpSelftestWindow();
    upGridPrev_.clear();
    upGridPrevFrame_ = UINT64_MAX;
    upMs_ = 0;
    upMsFrames_ = 0;
    upSessionFrames_ = 0;
    upVar_ = upVarLast_ = up_keys_variant(upSettings_);
    for (bool& r : upVarReset_) r = false;
    upVarJitterEyes_.store(upVar_.jitterEyes);
    upVarOff_.store(false);
    for (auto& ph : upUm_)
        for (UmTally& t : ph) t = UmTally();
    for (bool& r : upRectsSaid_) r = false;
    upHoleSaid_[0] = upHoleSaid_[1] = upHoleFailed_[0] = upHoleFailed_[1] = false;
    upHoleFills_ = upClamps_ = 0;
    for (uint64_t& n : upSkipped_) n = 0;
    upMeasured_[0] = upMeasured_[1] = 0;
    upEyeColourFrame_[0] = upEyeColourFrame_[1] = UINT64_MAX;
    upHoleFrame_[0] = upHoleFrame_[1] = UINT64_MAX;
    upPhaseLast_[0] = upPhaseLast_[1] = 0;
    upUmLastQpc_[0] = upUmLastQpc_[1] = 0;
    upUmLastPhase_[0] = upUmLastPhase_[1] = -1;
    upBypass_ = false;
    upSceneOk_ = upAllOff_ = false;  // (0.9.22)
    upRefusal_ = UpRefusal::None;
    upWd_ = UpWatchdog();
    upWd_.eyesLeftOut = !upSettings_.eyes;
    upMixedFrame_ = UINT64_MAX;
    upMixedSaid_ = upMarkSaid_ = false;
    upMeasure_.restart();
    if (!upLive_) {
        if (upSettings_.on) {
            // (0.9.22: a core without the service is an older Sim-QVFR: no DLSS card or page there, so no notice)
            if (!upOffered_) upRefusal_ = UpRefusal::NoService;
            up_log(printf_string("ac upscale: off (session %u): %s; the views drawn as today", sessions_,
                                 up_off_why().c_str()));
        }
        return;
    }
    up_log(printf_string(
        "ac upscale: on (%s, session %u): the service started at the session's first frame, the four views handed to "
        "it once the eyes' scene is seen (MSAA 2x, 4x or 8x): the eyes' resolved scene (DLAA), the focus views' colour "
        "at each eye's "
        "resolve every frame (the game's resolve replayed over the room, else the mod's box resolve; DLAA, or super "
        "resolution drawn smaller), read by W4's replay and W3's transfer alike; jitter through the located FOV, "
        "vectors by the helper (UPSCALER, head box "
        "%s, the head's motion left in); mip bias not applied (the mod hooks no sampler state)%s",
        upSettings_.key == 1 ? "ac_upscale 1" : "the player's [dlss] on=1", sessions_,
        fgen_box_text(fgenSettings_.box).c_str(),
        upSettings_.selftest
            ? printf_string("; ac_upscale_selftest 1: the jitter handed to the service negated over %llu frames, once, "
                            "from the first still moment after session frame %llu (a steady pair with %llu still "
                            "texels or more: the dlss-steady control)",
                            static_cast<unsigned long long>(kUpSelftestFrames),
                            static_cast<unsigned long long>(kUpSelftestAfter),
                            static_cast<unsigned long long>(kUpSelftestStill))
                  .c_str()
            : ""));
    // 0.9.15: the developer keys and the cycle, in plain words.
    const UpscaleSettings& k = upSettings_;
    up_log(printf_string(
        "ac upscale: variants (session %u): %s; the focus mask's hole in the focus views' inputs %s; the foreign-pixel "
        "measure %s",
        sessions_,
        k.ab ? printf_string(
                   "ac_upscale_ab 1: the phases %s in turn (ac_upscale_ab_phases %s), %llu frames each "
                   "(ac_upscale_ab_frames), then again (A today's with the "
                   "hole as drawn, B clamp 16, C clamp 64, D depth nearest of the samples, E depth nearest of "
                   "a 3x3, F no jitter, G the upscaler off, H the eyes only, I the focus views only, J the focus "
                   "mask not drawn, K the hole repaired, L depth the farthest of the samples, M the jitter at half "
                   "its amplitude, drawn and handed alike, N the mod's upscale path bypassed as ac_upscale=0 draws); "
                   "each switch resets the upscaler's history; the marker %s",
                   up_ab_list_text(k).c_str(),
                   k.abListBad ? printf_string("'%s' holds no phase letter: all taken", k.abListText.c_str()).c_str()
                   : k.abListText.empty() ? "unset: all"
                                          : printf_string("'%s'", k.abListText.c_str()).c_str(),
                   static_cast<unsigned long long>(up_ab_frames(&k)),
                   k.marker ? printf_string("on (ac_upscale_ab_marker 1): k white squares in a row for the k-th phase "
                                            "of the list, in both eyes' picture after the upscaler (before the post), "
                                            "centred %.0f%% of the width in from the nasal side and %.0f%% of the "
                                            "height up from the bottom (ac_upscale_ab_marker_x / _y); the measure "
                                            "leaves its rectangle out",
                                            k.markerX, k.markerY)
                                  .c_str()
                            : "off (ac_upscale_ab_marker 0)")
                   .c_str()
             : printf_string(
                   "jitter %s, colour clamp %s, depth %s, eyes %s, focus views %s",
                   k.jitter ? "on"
                            : "OFF (ac_upscale_jitter 0: the located FOV untouched, 0, 0 handed to the "
                              "vector helper and the service: DLAA without jitter, softer)",
                   k.clamp > 0
                       ? printf_string("%.0f x the scene's log-average luminance (ac_upscale_clamp)", k.clamp).c_str()
                       : "off",
                   k.depth == 1   ? "the nearest of each pixel's samples (ac_upscale_depth 1)"
                   : k.depth == 2 ? "the nearest of a 3x3 of those (ac_upscale_depth 2)"
                   : k.depth == 3 ? "the farthest of each pixel's samples (ac_upscale_depth 3)"
                                  : "sample 0 (as before)",
                   k.eyes ? "evaluated" : "NOT evaluated (ac_upscale_eyes 0: as drawn, not jittered)",
                   k.focus ? "evaluated" : "NOT evaluated (ac_upscale_focus 0: as drawn, not jittered)")
                   .c_str(),
        k.ab           ? "as each phase says"
        : k.maskInputs ? "repaired: its depth the eye's at its place, its colour the eye's "
                         "(the mask's depth 0 and an unshaded colour would reach the upscaler)"
                       : "AS DRAWN (ac_upscale_mask_inputs 0: before 0.9.15)",
        k.measure
            ? "on (eye 0 and its focus view, every frame outside the cost window; 'ac gate dlss-edges' lines at the "
              "session's end)"
            : "off (ac_upscale_measure or ac_upscale_ab)"));
    // 0.9.21: the tone-map trial, in plain words (ac_upscale_tonemap; mod_upscale_watch_logic.h).
    if (k.tonemap)
        up_log(printf_string(
            "ac upscale tonemap: on (ac_upscale_tonemap 1, session %u): every view's colour handed as y = x / (x + L) "
            "per channel (a negative channel 0; y at most %.5f, FP16's largest under 1: x up to %.0f L, %.1f stops "
            "above L, clamped there), the service started for colour in 0..1 (no HDR flag, no auto exposure, "
            "exposure 1), its output mapped back x = L y / (1 - y) before the game's post reads an eye and before "
            "W4's replay and W3's transfer read a focus view; L the scene's slow log-average luminance x %.2f "
            "(%.2f before the first measure), measured once a frame at the frame's first view and read on the GPU by "
            "every view of that frame, both maps alike (the level maps to 0.2); the mod's in and out FP16: a round "
            "trip's relative error at most 2^-10 x (2 + x / L) (%.2f%% at the scene's level, %.2f%% at 10 x it, "
            "%.1f%% at 100 x; half that where the GPU rounds to nearest); L said every %d frames",
            sessions_, kUtCeiling, kUtCeiling / (1 - kUtCeiling), std::log2(kUtCeiling / (1 - kUtCeiling)), kUtScale,
            kUtFallback, 100 * ut_bound(1, kUtScale), 100 * ut_bound(10, kUtScale) / 10,
            100 * ut_bound(100, kUtScale) / 100, 600));
}

// 0.9.15: this frame's variant (the keys', or the cycle's phase); a change of input resets each view's history.
void W0::up_variant_frame() {
    upVarLast_ = upVar_;
    const uint64_t f = upSessionFrames_ ? upSessionFrames_ - 1 : 0;
    upVar_ = up_variant(upSettings_, f);
    upBypass_ = upVar_.bypass;
    if (upSettings_.ab && up_ab_starts(f, &upSettings_)) {
        LARGE_INTEGER now, freq;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&freq);
        const int k = up_ab_slot(f, &upSettings_) + 1;
        up_log(printf_string(
            "ac upscale ab: phase %c (%s) from session frame %llu (frame %llu, %.1f s into the session, "
            "session %u); the marker %d square%s (place %d of the list %s)%s",
            upVar_.letter, upVar_.what, static_cast<unsigned long long>(f), static_cast<unsigned long long>(current_),
            static_cast<double>(now.QuadPart - sessionQpc_) / static_cast<double>(freq.QuadPart), sessions_, k,
            k == 1 ? "" : "s", k, up_ab_list_text(upSettings_).c_str(),
            upSettings_.marker ? "" : " (not drawn: ac_upscale_ab_marker 0)"));
    }
    if (!up_variant_same_input(upVar_, upVarLast_) || (upSettings_.ab && up_ab_starts(f, &upSettings_) && f))
        for (bool& r : upVarReset_) r = true;
    upVarJitterEyes_.store(upVar_.jitterEyes && !upVar_.off, std::memory_order_release);
    upVarOff_.store(upVar_.off, std::memory_order_release);
    upVarJitterScale_.store(upVar_.jitterScale, std::memory_order_release);
}

// A shader view of `r` as `f`, made once and kept while `r` stays the one at `slot`.
ID3D11ShaderResourceView* W0::up_view_of(ID3D11Resource* r, DXGI_FORMAT f, int slot) {
    if (!r || slot < 0 || slot > 2) return nullptr;
    if (upSrvRes_[slot] == r && upSrvFmt_[slot] == f && upSrv_[slot]) return upSrv_[slot];
    drop(upSrv_[slot]);
    upSrvRes_[slot] = r;
    upSrvFmt_[slot] = f;
    D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
    d.Format = f;
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    d.Texture2D.MipLevels = 1;
    if (FAILED(device_->CreateShaderResourceView(r, &d, &upSrv_[slot]))) upSrv_[slot] = nullptr;
    return upSrv_[slot];
}

// The measure's read-backs (never waited for, but at the session's end on the drawing thread): each into its phase's tally.
void W0::up_measure_read(ID3D11DeviceContext* context, bool wait) {
    const StallScope ss(stall_, "up_measure_read (the measure's maps)");
    for (auto it = upUmPending_.begin(); it != upUmPending_.end();) {
        if (!wait && current_ < it->frame + 2) {
            ++it;
            continue;
        }
        UmFrame f;
        if (!UpMeasureDraw::read(context, it->staging, f, wait) && !wait && current_ < it->frame + 60) {
            ++it;
            continue;
        }
        if (f.c[kUmZRest][kUmPixels] || f.total(kUmPixels)) {
            // (the time measured: between two measures of one view in one phase, a gap over 0.25 s not counted)
            LARGE_INTEGER freq;
            QueryPerformanceFrequency(&freq);
            const int sl = it->slot;
            const double dt = upUmLastPhase_[sl] == it->phase && upUmLastQpc_[sl] && it->qpc > upUmLastQpc_[sl]
                                  ? static_cast<double>(it->qpc - upUmLastQpc_[sl]) / static_cast<double>(freq.QuadPart)
                                  : 0.0;
            upUmLastQpc_[sl] = it->qpc;
            upUmLastPhase_[sl] = it->phase;
            upUm_[it->phase][it->slot].add(f, it->jitterPhase, dt <= 0.25 ? dt : 0.0);
        }
        drop(it->staging);
        it = upUmPending_.erase(it);
    }
}

void W0::up_measure_drop() {
    for (UmPending& p : upUmPending_) drop(p.staging);
    upUmPending_.clear();
    drop(upMeasInSrv_);
    drop(upMeasIn_);
    upMeasInW_ = upMeasInH_ = 0;
    for (int i = 0; i < 3; ++i) {
        drop(upSrv_[i]);
        upSrvRes_[i] = nullptr;
    }
    for (int e = 0; e < 2; ++e) {
        drop(upMarkRtv_[e]);
        upMarkRes_[e] = nullptr;
    }
    for (W4Img* set :
         {upClamp_, upClamp_ + 1, upClamp_ + 2, upFocusIn_, upFocusIn_ + 1, upHole_, upHole_ + 1, &upMixed_}) {
        for (ID3D11ShaderResourceView*& v : set->srv) drop(v);
        drop(set->rtv);
        drop(set->tex);
        *set = W4Img();
    }
    upMeasure_.release();
}

// The session's end: a gate line per phase measured and view, and the phases ranked (0.9.16: by rates, and not at all
// when phase G, whose output is its input, reads foreign pixels: a broken measure).
void W0::up_measure_lines() {
    if (!upSettings_.measure) return;
    const char* views[2] = {"eye0", "eye0_focus"};
    for (int slot = 0; slot < 2; ++slot) {
        std::vector<std::pair<double, char>> rank, flipRank;
        std::string broken;
        for (int ph = 0; ph <= kUpAbPhases; ++ph) {
            const UmTally& t = upUm_[ph][slot];
            if (!t.frames) continue;
            const char letter = ph < kUpAbPhases ? static_cast<char>('A' + ph) : '-';
            bool pass = false;
            const std::string edges = um_gate_line(letter, views[slot], t, ph == 6, pass);
            up_log(edges + printf_string(" [session %u]", sessions_));
            if (ph == 6 && edges.find("BROKEN MEASURE") != std::string::npos)
                broken =
                    printf_string("phase G reads %.1f strict foreign pixels a frame", t.mean(kUmFcS) + t.mean(kUmFlS));
            bool flipPass = false, epiPass = false;
            up_log(um_flips_line(letter, views[slot], t, flipPass) + printf_string(" [session %u]", sessions_));
            up_log(um_episodes_line(letter, views[slot], t, epiPass) + printf_string(" [session %u]", sessions_));
            const double judged = t.mean(kUmPixels), ppm = judged > 0 ? 1e6 / judged : 0.0;
            rank.emplace_back(
                (t.mean(kUmFcS) + t.mean(kUmFlS)) * ppm + 100.0 * (t.mean(kUmHTiles) + t.mean(kUmVTiles)) * ppm,
                letter);
            flipRank.emplace_back(um_flip_share(t, 1), letter);
        }
        std::sort(rank.begin(), rank.end());
        std::sort(flipRank.begin(), flipRank.end());
        std::string text, flips;
        for (const auto& r : rank) text += printf_string("%s%c %.1f", text.empty() ? "" : ", ", r.second, r.first);
        for (const auto& r : flipRank)
            flips += printf_string("%s%c %.4f%%", flips.empty() ? "" : ", ", r.second, r.first);
        up_log(printf_string(
            "ac gate dlss-edges summary: view=%s phases ranked by strict foreign pixels plus 100 x line tiles, per "
            "million judged pixels (fewest first): %s; by the output's flips over the still tiles: %s; measured frames "
            "%llu [session %u]",
            views[slot],
            !broken.empty()
                ? printf_string("BROKEN MEASURE (%s; its output is its input): not ranked", broken.c_str()).c_str()
            : text.empty() ? "none measured"
                           : text.c_str(),
            !broken.empty() ? "not ranked"
            : flips.empty() ? "none measured"
                            : flips.c_str(),
            static_cast<unsigned long long>(upMeasured_[slot]), sessions_));
    }
}

void W0::up_session_end() {
    upJitterLive_.store(false);
    {  // 0.9.15: the measure's last read-backs (on the drawing thread only), its lines, its resources
        const bool here = context_ && GetCurrentThreadId() == renderThread_.load();
        if (here) up_measure_read(context_, true);
        if (upStarted_) up_measure_lines();
        up_measure_drop();
    }
    if (upStarted_) {
        // (on the drawing thread the service stops now; elsewhere the core stops it at the session's end on its own)
        const bool here = context_ && GetCurrentThreadId() == renderThread_.load();
        if (here) sqvfr::upscale_stop(host_, context_);
        up_log(printf_string(
            "ac upscale: session %u ends: view 0 %llu/%llu/%llu, view 1 %llu/%llu/%llu, view 2 %llu/%llu/%llu, view 3 "
            "%llu/%llu/%llu (evaluated/failed/refused); focus pictures of W3's transfer only stretched (a focus view "
            "drawn smaller, not evaluated that frame) %llu; %s",
            sessions_, static_cast<unsigned long long>(upT_[0].evals), static_cast<unsigned long long>(upT_[0].failed),
            static_cast<unsigned long long>(upT_[0].refused), static_cast<unsigned long long>(upT_[1].evals),
            static_cast<unsigned long long>(upT_[1].failed), static_cast<unsigned long long>(upT_[1].refused),
            static_cast<unsigned long long>(upT_[2].evals), static_cast<unsigned long long>(upT_[2].failed),
            static_cast<unsigned long long>(upT_[2].refused), static_cast<unsigned long long>(upT_[3].evals),
            static_cast<unsigned long long>(upT_[3].failed), static_cast<unsigned long long>(upT_[3].refused),
            static_cast<unsigned long long>(upFocusStretched_),
            here ? "upscale_stop called" : "upscale_stop left to the core's session end (not the drawing thread)"));
    }
    up_motion_end();  // (0.9.20)
    {                 // 0.9.21: the watch's lines and the trial's last L (read on the drawing thread only)
        const bool here = context_ && GetCurrentThreadId() == renderThread_.load();
        up_watch_end(here ? context_ : nullptr);
        if (here) up_tm_read(context_, true);
        for (UpTmRead& r : upTmReads_) drop(r.staging);
        upTmReads_.clear();
        for (W4Img* set : {upTmIn_, upTmIn_ + 1, upTmIn_ + 2, upTmOut_, upTmOut_ + 1, upTmOut_ + 2}) {
            for (ID3D11ShaderResourceView*& v : set->srv) drop(v);
            drop(set->rtv);
            drop(set->tex);
            *set = W4Img();
        }
        for (int e = 0; e < 2; ++e) {
            drop(upTmRtv_[e]);
            upTmRes_[e] = nullptr;
        }
        if (upStarted_ && upSettings_.tonemap)
            up_log(printf_string(
                "ac upscale tonemap: session %u ends: views mapped %llu, mapped back %llu, not mapped "
                "(shown as drawn) %llu; the level measured once in each of %llu frames",
                sessions_, static_cast<unsigned long long>(upTmSame_), static_cast<unsigned long long>(upTmInverses_),
                static_cast<unsigned long long>(upTmFailed_), static_cast<unsigned long long>(upTmFrames_)));
        upTmLevelFrame_ = UINT64_MAX;
        upTmSame_ = upTmOther_ = upTmInverses_ = upTmFailed_ = upTmFrames_ = 0;
        upTmFailSaid_ = false;
    }
    upStarted_ = false;
    for (UpFollowRead& r : upFollowReads_) drop(r.staging);
    upFollowReads_.clear();
    for (UpGridRead& r : upGridReads_) {
        drop(r.in);
        drop(r.out);
    }
    upGridReads_.clear();
    for (UpTiming& t : upTimings_) {
        drop(t.disjoint);
        drop(t.ts[0]);
        drop(t.ts[1]);
    }
    upTimings_.clear();
    upTiming_ = nullptr;
    for (W4Img& img : upFocusOut_) {
        for (ID3D11ShaderResourceView*& v : img.srv) drop(v);
        drop(img.rtv);
        drop(img.tex);
        img = W4Img();
    }
    for (W4Img& img : upEyeChk_) {
        for (ID3D11ShaderResourceView*& v : img.srv) drop(v);
        drop(img.rtv);
        drop(img.tex);
        img = W4Img();
    }
    upEyeChkFrame_[0] = upEyeChkFrame_[1] = UINT64_MAX;
    drop(upEyeCopy_);
    upEyeCopyW_ = upEyeCopyH_ = 0;
    drop(upGridPs_);
    drop(upStretchPs_);
    drop(upSampler_);
    drop(upCb_);
    drop(upGridRtv_);
    drop(upGridTex_);
    upToolsTried_ = upToolsOk_ = false;
    for (UpView& u : upView_) u.out = SqvfrVectorsOut();  // (the core's textures: invalid from the session's end)
}

bool W0::up_tools() {
    if (upToolsTried_) return upToolsOk_;
    upToolsTried_ = true;
    if (!device_ || !make_check_tools() || !w2_tools()) return false;
    ID3DBlob *grid = nullptr, *stretch = nullptr;
    bool ok =
        up_compile("Grid", &grid) && up_compile("Stretch", &stretch) &&
        SUCCEEDED(device_->CreatePixelShader(grid->GetBufferPointer(), grid->GetBufferSize(), nullptr, &upGridPs_)) &&
        SUCCEEDED(
            device_->CreatePixelShader(stretch->GetBufferPointer(), stretch->GetBufferSize(), nullptr, &upStretchPs_));
    drop(grid);
    drop(stretch);
    if (ok) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        const D3D11_BUFFER_DESC cb = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_TEXTURE2D_DESC td = {kUpGridX,
                                         kUpGridY,
                                         1,
                                         1,
                                         DXGI_FORMAT_R32G32B32A32_FLOAT,
                                         {1, 0},
                                         D3D11_USAGE_DEFAULT,
                                         D3D11_BIND_RENDER_TARGET,
                                         0,
                                         0};
        ok = SUCCEEDED(device_->CreateSamplerState(&sd, &upSampler_)) &&
             SUCCEEDED(device_->CreateBuffer(&cb, nullptr, &upCb_)) &&
             SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &upGridTex_)) &&
             SUCCEEDED(device_->CreateRenderTargetView(upGridTex_, nullptr, &upGridRtv_));
    }
    upToolsOk_ = ok;
    if (!ok)
        up_log(
            printf_string("ac upscale (session %u): its shaders couldn't be made: no stretch of a focus view drawn "
                          "smaller, no steady check",
                          sessions_));
    return ok;
}

// The session's frame: the service started once the eyes' scene is seen (MSAA wanted), each view's state, the focus
// views' render scale for this frame, the switches counted.
// 0.9.23: a focus view is drawn smaller only in a frame the service upscales it: refused, stopped, not started or
// switched off, the frame's scales stay 1 (W2 draws the focus views at their full size, as without the upscaler).
void W0::up_frame_begin(ID3D11DeviceContext* context) {
    const bool wasSmaller = upFocusScale_[0] < 1 || upFocusScale_[1] < 1;
    upFocusScale_[0] = upFocusScale_[1] = 1.0;
    up_frame_state(context);
    if (!wasSmaller || upFocusScale_[0] < 1 || upFocusScale_[1] < 1) return;
    const char* why = !upLive_      ? (upRefusal_ != UpRefusal::None ? "the upscaler refused for the session"
                                                                     : "the upscaler off for the session")
                      : !upStarted_ ? "the service not started"
                      : upAllOff_   ? "every view off (the player's switch, live)"
                      : upBypass_   ? "the mod's upscale path bypassed this frame (ac_upscale_ab phase N)"
                                    : "the service asks the focus views' full size (DLAA)";
    up_log(printf_string("ac upscale: focus views at their full size (session %u, frame %llu): %s", sessions_,
                         static_cast<unsigned long long>(current_), why));
}

void W0::up_frame_state(ID3D11DeviceContext* context) {
    if (!upLive_) return;
    ++upSessionFrames_;
    up_variant_frame();  // (0.9.15)
    up_watch_frame();    // (0.9.21: the frame before's take queued, its order complete)
    up_measure_read(context, false);
    if (!quiet_) up_read(context);
    // 0.9.22: the service started at the session's first frame, so the headset's DLSS page is there from the race's
    // start; nothing is handed to it until the scene is seen and its sample count taken (up_on: upSceneOk_).
    if (!upStarted_ && !upTried_) {
        upTried_ = true;
        SqvfrUpscaleStart s = sqvfr::sized<SqvfrUpscaleStart>();
        s.api = 0;
        s.views = 0xF;
        // (0.9.21, the tone-map trial: colour in 0..1, so the upscaler applies no exposure of its own)
        s.colourRange = upSettings_.tonemap ? SQVFR_UPSCALE_COLOUR_LDR : SQVFR_UPSCALE_COLOUR_HDR;
        if (!sqvfr::upscale_start(host_, device_, s)) {
            up_refuse(context, UpRefusal::Service,
                      "the core's upscale_start answered 0 (its 'upscale: ac: not started' line says why: NVIDIA DLSS "
                      "and AMD FSR can't run here)");
            return;
        }
        upStarted_ = true;
        upJitterLive_.store(true);
        up_log(printf_string(
            "ac upscale: started (session %u, frame %llu): views 0-3, colour %s, the eye %ux%u; the views handed over "
            "once the scene is seen",
            sessions_, static_cast<unsigned long long>(current_),
            upSettings_.tonemap ? "0..1 (the tone-map trial, ac_upscale_tonemap 1: no HDR flag, no auto exposure)"
                                : "HDR (the scene before the game's tone mapping)",
            offeredW_.load(), offeredH_.load()));
    }
    if (!upStarted_) return;
    if (!upSceneOk_ && sceneWide_.known && depthWide_.known) {
        if (!sceneWide_.widened || !depthWide_.widened) {
            up_refuse(context, UpRefusal::NotWidened,
                      "the eye's scene targets aren't widened (W0 doesn't run this session: Sim-QVFR's own notice "
                      "says so)");
            return;
        }
        if (!msaa_supported(sceneWide_.samples)) {
            up_refuse(
                context, UpRefusal::Msaa,
                printf_string("the eye's scene colour is x%u multisampled: MSAA off in the game's video settings, "
                              "or a count the mod doesn't take (2x, 4x and 8x)",
                              sceneWide_.samples));
            return;
        }
        upSceneOk_ = true;
        up_log(
            printf_string("ac upscale: the scene seen (session %u, frame %llu): x%u multisampled (2x, 4x and 8x "
                          "taken: every sample read by its count), its views handed to the service from now on",
                          sessions_, static_cast<unsigned long long>(current_), sceneWide_.samples));
    }
    for (int v = 0; v < 4; ++v) {
        UpView& u = upView_[v];
        SqvfrUpscaleState st = sqvfr::sized<SqvfrUpscaleState>();
        st.view = v;
        u.stOk = sqvfr::upscale_state(host_, st);
        if (!u.stOk) st = SqvfrUpscaleState();
        u.st = st;
        if (up_switch_step(upSw_[v], upSwT_, st.on, st.upscaler, st.renderScale, current_) || !u.said) {
            u.said = true;
            up_log(printf_string("ac upscale: view %d (session %u, frame %llu): %s", v, sessions_,
                                 static_cast<unsigned long long>(current_),
                                 st.on
                                     ? printf_string("on, %s, render scale %.3f, mip bias %.2f (not applied), %u "
                                                     "jitter phases",
                                                     up_name(st.upscaler), st.renderScale, st.mipBias, st.jitterPhases)
                                           .c_str()
                                     : "off (the service answers off: the view shown as drawn)"));
        }
        if (v >= 2 && st.on) upModes_.add(st.upscaler, st.renderScale);
    }
    // 0.9.22: every view off (the player's switch off live, the headset's DLSS page): the mod's path not entered this
    // frame, as without the upscaler (no copies, depth variants or vectors of its own).
    const bool allOff = !upView_[0].st.on && !upView_[1].st.on && !upView_[2].st.on && !upView_[3].st.on;
    if (allOff != upAllOff_) {
        upAllOff_ = allOff;
        up_log(printf_string("ac upscale: player switch (session %u, frame %llu): %s", sessions_,
                             static_cast<unsigned long long>(current_),
                             allOff ? "every view off (the player's [dlss] on=0, live): the mod's upscale path not "
                                      "entered until one is on again"
                                    : "a view on: the mod's upscale path entered"));
    }
    if (allOff) upBypass_ = true;
    // A focus view drawn smaller whenever the service asks it (0.9.12: W4's replay and W3's transfer both read the
    // focus colour upscaled at the eye's resolve, or stretched where it wasn't).
    for (int e = 0; e < 2; ++e) {
        const int v = w2ViewOfEye_[e];
        const SqvfrUpscaleState& st = upView_[2 + (v & 1)].st;
        upFocusScale_[e] = up_on() && st.on && st.renderScale > 0 && st.renderScale < 1 ? st.renderScale : 1.0;
    }
    if (settings_.checks && !quiet_ && current_ % kUpCheckEvery == 0 && upTimings_.size() < 4) {
        UpTiming t;
        const D3D11_QUERY_DESC dj = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, ts = {D3D11_QUERY_TIMESTAMP, 0};
        if (SUCCEEDED(device_->CreateQuery(&dj, &t.disjoint)) && SUCCEEDED(device_->CreateQuery(&ts, &t.ts[0])) &&
            SUCCEEDED(device_->CreateQuery(&ts, &t.ts[1]))) {
            t.frame = current_;
            upTimings_.push_back(t);
            upTiming_ = &upTimings_.back();
            context->Begin(upTiming_->disjoint);
        } else {
            drop(t.disjoint);
            drop(t.ts[0]);
            drop(t.ts[1]);
        }
    }
}

// An eye's scene starts (w2_eye_start, before its remap goes up): its jitter as located, its focus view's from the service,
// and the focus remap shifted so the focus view's drawn offset is the service's.
void W0::up_eye_start(int e) {
    if (!up_on() || e < 0 || e > 1) return;
    W2Eye& g = w2Frame_[e];
    const int v = g.view;
    if (v < 0 || v > 1) return;
    const uint32_t W = offeredW_.load(), H = offeredH_.load();
    UpView& u = upView_[v];
    {
        std::lock_guard<std::mutex> guard(upMutex_);
        u.jitterOn = upLocate_.frame != UINT64_MAX && upLocate_.on[v];
        u.phase = upLocate_.phase[v];
        u.j[0] = u.jitterOn ? upLocate_.j[v][0] : 0.0f;
        u.j[1] = u.jitterOn ? upLocate_.j[v][1] : 0.0f;
    }
    const bool selftest = up_selftest_frame(upSelftest_, upSettings_.selftest, upSessionFrames_);
    u.handed[0] = selftest ? -u.j[0] : u.j[0];
    u.handed[1] = selftest ? -u.j[1] : u.j[1];
    up_clip_shift(u.j[0], u.j[1], W, H, u.clip[0], u.clip[1]);
    u.rw = u.ow = W;
    u.rh = u.oh = H;
    u.frame = current_;
    if (u.st.on) ++upWd_.eyeScenes;  // (0.9.22: the watch until the first evaluation)
    UpView& f = upView_[2 + v];
    f.rw = static_cast<uint32_t>(g.fv.w);
    f.rh = static_cast<uint32_t>(g.fv.h);
    f.ow = g.fw;
    f.oh = g.fh;
    f.clip[0] = u.clip[0];
    f.clip[1] = u.clip[1];
    f.frame = current_;
    SqvfrUpscaleJitter j = sqvfr::sized<SqvfrUpscaleJitter>();
    j.view = 2 + v;
    j.renderWidth = f.rw;
    j.renderHeight = f.rh;
    j.outputWidth = f.ow;
    j.outputHeight = f.oh;
    f.jitterOn = g.valid && !w1OffFrame_ && sqvfr::upscale_jitter(host_, j);
    const bool focusJitter = f.jitterOn && upVar_.jitterFocus && !upVar_.off;  // (0.9.15: the variant's)
    f.j[0] = focusJitter ? j.jitter[0] * upVar_.jitterScale : 0.0f;
    f.j[1] = focusJitter ? j.jitter[1] * upVar_.jitterScale : 0.0f;
    f.handed[0] = selftest ? -f.j[0] : f.j[0];
    f.handed[1] = selftest ? -f.j[1] : f.j[1];
    if (g.valid) up_focus_remap(g.remap0, u.clip[0], u.clip[1], f.j[0], f.j[1], f.rw, f.rh, g.remap);
}

// The helper's jitter and postProjection for view `in.view` of tracker eye `e` (either purpose).
void W0::up_vectors_jitter(SqvfrVectorsView& in, int e, bool focus) {
    const W2Eye& g = w2Frame_[e];
    const int v = g.view & 1;
    const bool live = up_on() && upView_[v].frame == current_;
    const double cx = live ? upView_[v].clip[0] : 0, cy = live ? upView_[v].clip[1] : 0;
    const UpView& own = upView_[focus ? 2 + v : v];
    in.jitter[0] = live && own.frame == current_ ? own.j[0] : 0.0f;
    in.jitter[1] = live && own.frame == current_ ? own.j[1] : 0.0f;
    up_post_projection(cx, cy, focus ? g.remap0 : nullptr, in.postProjection);
    const int p = in.purpose == SQVFR_VECTORS_UPSCALER ? 1 : 0;
    const UpCall& rec = upCall_[p][in.view & 3];
    if (rec.frame != UINT64_MAX && rec.frame + 1 == current_)
        up_post_projection(rec.clip[0], rec.clip[1], focus ? rec.remap0 : nullptr, in.postProjectionBefore);
    else
        std::memcpy(in.postProjectionBefore, in.postProjection, sizeof(in.postProjection));
}

void W0::up_vectors_done(const SqvfrVectorsView& in, int e, bool focus) {
    const W2Eye& g = w2Frame_[e];
    const int v = g.view & 1;
    const bool live = up_on() && upView_[v].frame == current_;
    UpCall& rec = upCall_[in.purpose == SQVFR_VECTORS_UPSCALER ? 1 : 0][in.view & 3];
    rec.frame = current_;
    rec.clip[0] = live ? upView_[v].clip[0] : 0;
    rec.clip[1] = live ? upView_[v].clip[1] : 0;
    if (focus) std::memcpy(rec.remap0, g.remap0, sizeof(rec.remap0));
}

// The eye's scene is complete and the mod's depth copy made (mod_fgen.cpp): the helper's vectors for the eye and its focus
// view, purpose UPSCALER (head box on, the head's motion left in, as the upscalers take them).
void W0::up_scene_end(ID3D11DeviceContext* context, int e) {
    const StallScope ss(stall_, "up_scene_end (the upscaler's vectors)");
    if (!up_on()) return;
    const W2Eye& g = w2Frame_[e];
    const int v = g.view & 1;
    upDepthFrame_ = current_;
    upDepthEye_ = e;
    const int32_t eye[4] = {0, 0, static_cast<int32_t>(depthWide_.askedW), static_cast<int32_t>(depthWide_.askedH)};
    const int32_t foc[4] = {static_cast<int32_t>(g.fv.x), static_cast<int32_t>(g.fv.y), static_cast<int32_t>(g.fv.w),
                            static_cast<int32_t>(g.fv.h)};
    if (e == 0) upWatchPrevCall_ = upCall_[1][(2 + v) & 3].frame;  // (0.9.21: before this frame's call moves it on)
    for (int k = 0; k < 2; ++k) {
        const bool focus = k == 1;
        UpView& u = upView_[focus ? 2 + v : v];
        if (!u.st.on || (focus && (w1OffFrame_ || !g.valid))) continue;
        SqvfrVectorsView in = fgen_in(e, focus ? 2 + v : v, focus ? foc : eye, SQVFR_VECTORS_UPSCALER);
        up_vectors_jitter(in, e, focus);
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        if (sqvfr::vectors_make(host_, context, in, out)) {
            cars_live_out(in, out);  // (0.9.14: the volumes' counts)
            u.out = out;
            u.vectorsFrame = current_;
            up_vectors_done(in, e, focus);
        }
    }
    up_watch_mark("V", e);       // (0.9.21)
    up_watch_take(context, e);   // (0.9.21: before up_motion_take moves the box before on)
    up_motion_take(context, e);  // (0.9.20)
}

// 0.9.20: one point of eye e's focus view a frame: its vector and its eye's at the same place copied (one texel each)
// into a staging texture, with the box now and the frame before's; up_motion_read judges them (up_motion_sample).
void W0::up_motion_take(ID3D11DeviceContext* context, int e) {
    if (!upSettings_.watch) return;  // (0.9.22: a diagnostic, with ac_upscale_watch only: free in a player's frame)
    const W2Eye& g = w2Frame_[e];
    const int v = g.view & 1;
    UpMotionPrev& prev = upMotionPrev_[e];
    const float now[4] = {g.f.x, g.f.y, g.f.w, g.f.h}, before[4] = {prev.f[0], prev.f[1], prev.f[2], prev.f[3]};
    const bool havePrev = prev.frame != UINT64_MAX && prev.frame + 1 == current_;
    const bool valid = g.valid && !w1OffFrame_;
    prev.frame = valid ? current_ : UINT64_MAX;
    std::memcpy(prev.f, now, sizeof(now));
    const UpView &eye = upView_[v], &foc = upView_[2 + v];
    if (!valid || !havePrev || quiet_ || eye.vectorsFrame != current_ || foc.vectorsFrame != current_ ||
        upMotionReads_.size() >= 8)
        return;
    auto* em = static_cast<ID3D11Texture2D*>(eye.out.motionTexture);
    auto* fm = static_cast<ID3D11Texture2D*>(foc.out.motionTexture);
    D3D11_TEXTURE2D_DESC ed = {}, fd = {};
    if (em) em->GetDesc(&ed);
    if (fm) fm->GetDesc(&fd);
    const uint32_t rw = static_cast<uint32_t>(g.fv.w), rh = static_cast<uint32_t>(g.fv.h);
    const char* why = nullptr;
    if (!em || !fm)
        why = "no vectors texture from the helper";
    else if (ed.Format != DXGI_FORMAT_R16G16_FLOAT || fd.Format != DXGI_FORMAT_R16G16_FLOAT)
        why = "the vectors aren't R16G16_FLOAT";
    else if (fd.Width < rw || fd.Height < rh || !rw || !rh || g.f.w <= 0 || g.f.h <= 0)
        why = "the focus view's vectors are smaller than its render size";
    if (!upMotionSaid_) {
        upMotionSaid_ = true;
        up_log(printf_string(
            "ac upscale: focus motion measure (session %u, frame %llu): %s; one point a frame per focus view (five "
            "places in turn), its vector against its eye's at the same place scaled to the focus view plus the box's "
            "move since the frame before; a line per %llu samples a view, 'ac gate dlss-focus-motion' at the session's "
            "end",
            sessions_, static_cast<unsigned long long>(current_), why ? printf_string("OFF (%s)", why).c_str() : "on",
            static_cast<unsigned long long>(kUpMotionWindow)));
    }
    if (why) return;
    // The place: the focus view's centre, then four points halfway to its corners, in turn.
    static constexpr float kAt[5][2] = {{0.5f, 0.5f}, {0.25f, 0.25f}, {0.75f, 0.25f}, {0.25f, 0.75f}, {0.75f, 0.75f}};
    const float* at = kAt[current_ % 5];
    const uint32_t qx = (std::min)(rw - 1, static_cast<uint32_t>(at[0] * rw)),
                   qy = (std::min)(rh - 1, static_cast<uint32_t>(at[1] * rh));
    const double px = g.f.x + (qx + 0.5) * g.f.w / rw, py = g.f.y + (qy + 0.5) * g.f.h / rh;
    if (px < 0 || py < 0 || px >= ed.Width || py >= ed.Height) return;  // (the box past the eye's edge there)
    const uint32_t ex = static_cast<uint32_t>(px), ey = static_cast<uint32_t>(py);
    ID3D11Texture2D* st = nullptr;
    if (!upMotionFree_.empty()) {
        st = upMotionFree_.back();
        upMotionFree_.pop_back();
    } else {
        const D3D11_TEXTURE2D_DESC sd = {
            2, 1, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        if (FAILED(device_->CreateTexture2D(&sd, nullptr, &st)) || !st) return;
    }
    const D3D11_BOX eb = {ex, ey, 0, ex + 1, ey + 1, 1}, fb = {qx, qy, 0, qx + 1, qy + 1, 1};
    context->CopySubresourceRegion(st, 0, 0, 0, 0, em, 0, &eb);
    context->CopySubresourceRegion(st, 0, 1, 0, 0, fm, 0, &fb);
    UpMotionRead r;
    r.staging = st;
    r.frame = current_;
    r.view = 2 + v;
    std::memcpy(r.now, now, sizeof(now));
    std::memcpy(r.before, before, sizeof(before));
    r.rw = static_cast<float>(rw);
    r.rh = static_cast<float>(rh);
    upMotionReads_.push_back(r);
}

void W0::up_motion_read(ID3D11DeviceContext* context) {
    for (auto it = upMotionReads_.begin(); it != upMotionReads_.end();) {
        if (current_ < it->frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(it->staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < it->frame + kUpReadGiveUp) {
            ++it;
            continue;
        }
        if (hr == S_OK && m.pData) {
            uint16_t h[4];
            std::memcpy(h, m.pData, sizeof(h));
            context->Unmap(it->staging, 0);
            const float vEye[2] = {up_half(h[0]), up_half(h[1])}, vFocus[2] = {up_half(h[2]), up_half(h[3])};
            UpMotionSample s;
            if (up_motion_sample(it->now, it->before, it->rw, it->rh, vEye, vFocus, s)) {
                UpMotionWindow& w = upMotionWin_[it->view - 2];
                w.add(s);
                upMotionAll_.add(s);
                if (w.size() >= kUpMotionWindow) {
                    up_log(up_motion_line(sessions_, it->view, w));
                    w.clear();
                }
            }
        }
        upMotionFree_.push_back(it->staging);
        it = upMotionReads_.erase(it);
    }
}

// The session's end: the views' last partial lines, the verdict and its control, the staging textures released.
void W0::up_motion_end() {
    if (upStarted_ && upMotionSaid_) {
        for (int k = 0; k < 2; ++k)
            if (upMotionWin_[k].size() >= kUpMotionWindow / 10)
                up_log(up_motion_line(sessions_, 2 + k, upMotionWin_[k]));
        bool pass = false;
        up_log(up_gate_focus_motion(upMotionAll_, true, pass) + printf_string(" [session %u]", sessions_));
        up_log(up_gate_focus_motion_control(upMotionAll_, true, pass) + printf_string(" [session %u]", sessions_));
    }
    for (UpMotionRead& r : upMotionReads_) drop(r.staging);
    upMotionReads_.clear();
    for (ID3D11Texture2D*& t : upMotionFree_) drop(t);
    upMotionFree_.clear();
    for (UpMotionWindow& w : upMotionWin_) w.clear();
    upMotionAll_.clear();
    for (UpMotionPrev& p : upMotionPrev_) p = UpMotionPrev();
    upMotionSaid_ = false;
}

// After a draw of an eye's post (draw_call_after): the first one writing an eye-size single-sample float target while
// reading the eye's widened multisampled scene colour is the eye's resolve; its target is evaluated right after it.
void W0::up_post_draw(ID3D11DeviceContext* context) {
    if (!upStarted_ || tracker_.phase() != Phase::Post) return;
    const int e = tracker_.eye();
    if (e < 0 || e > 1 || upEyeFrame_[e] == current_ || !sceneResource_) return;
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return;
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rtv->GetDesc(&rd);
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    rtv->Release();
    bool target = false;
    if (res) {
        ID3D11Texture2D* t = nullptr;
        if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
            D3D11_TEXTURE2D_DESC td = {};
            t->GetDesc(&td);
            t->Release();
            target = td.SampleDesc.Count == 1 && td.Width == offeredW_.load() && td.Height == offeredH_.load() &&
                     up_float(rd.Format != DXGI_FORMAT_UNKNOWN ? rd.Format : td.Format);
        }
    }
    bool readsScene = false;
    if (target) {
        ID3D11ShaderResourceView* srvs[16] = {};
        context->PSGetShaderResources(0, 16, srvs);
        for (ID3D11ShaderResourceView*& s : srvs) {
            if (s && !readsScene) {
                ID3D11Resource* r = nullptr;
                s->GetResource(&r);
                readsScene = r == sceneResource_;
                drop(r);
            }
            drop(s);
        }
    }
    if (target && readsScene) {
        upEyeFrame_[e] = current_;
        if (up_on()) {
            up_eye_evaluate(context, e, res, rd.Format,
                            "after the game's resolve draw (the post's draw reading the eye's "
                            "multisampled scene colour), before the post's next draw");
            up_focus_frame(context, e);
        }
        up_marker_eye(context, e, res, rd.Format);  // (0.9.16: after both views' inputs were taken)
    }
    drop(res);
}

// The post's first draw after the game resolved the eye's scene colour with ResolveSubresource (the depth complete now).
void W0::up_hw_resolve(ID3D11DeviceContext* context, int e) {
    if (!upStarted_ || e < 0 || e > 1 || upEyeFrame_[e] == current_ || upHwFrame_[e] != current_ || !upHwTarget_[e])
        return;
    upEyeFrame_[e] = current_;
    if (up_on()) {
        up_eye_evaluate(context, e, static_cast<ID3D11Resource*>(upHwTarget_[e]), upHwFormat_[e],
                        "after the game's ResolveSubresource of the eye's scene colour, at its post's first draw");
        up_focus_frame(context, e);
    }
    up_marker_eye(context, e, static_cast<ID3D11Resource*>(upHwTarget_[e]), upHwFormat_[e]);
}

// 0.9.16: the cycle's marker for tracker eye `e`'s view (its place in the eye's picture).
UmMarker W0::up_marker_now(int view) const {
    if (!upSettings_.ab || !upSettings_.marker || !upSessionFrames_) return UmMarker();
    const int k = up_ab_slot(upSessionFrames_ - 1, &upSettings_) + 1;
    return um_marker(view, static_cast<int>(offeredW_.load()), static_cast<int>(offeredH_.load()), k,
                     upSettings_.markerX, upSettings_.markerY);
}

// 0.9.16: the marker into the eye's colour after its evaluation (and its focus view's input taken): the post reads it,
// the upscaler never does (its next input is the next frame's resolve).
void W0::up_marker_eye(ID3D11DeviceContext* context, int e, ID3D11Resource* target, DXGI_FORMAT format) {
    if (e < 0 || e > 1 || !target) return;
    const UmMarker m = up_marker_now(w2Frame_[e].view & 1);
    if (m.count <= 0) return;
    ID3D11Texture2D* tex = nullptr;
    D3D11_TEXTURE2D_DESC td = {};
    if (SUCCEEDED(target->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex) {
        tex->GetDesc(&td);
        tex->Release();
    }
    const DXGI_FORMAT f = up_typeless(td.Format) ? format : td.Format;
    const char* why = nullptr;
    if (!(td.BindFlags & D3D11_BIND_RENDER_TARGET) || td.SampleDesc.Count != 1 || up_typeless(f))
        why = "the eye's colour isn't a single-sample typed render target";
    else if (!upMeasure_.tools(device_))
        why = "the mod's shaders couldn't be made";
    if (!why && (upMarkRes_[e] != target || upMarkFmt_[e] != f || !upMarkRtv_[e])) {
        drop(upMarkRtv_[e]);
        upMarkRes_[e] = target;
        upMarkFmt_[e] = f;
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = f;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device_->CreateRenderTargetView(target, &rd, &upMarkRtv_[e]))) upMarkRtv_[e] = nullptr;
        if (!upMarkRtv_[e]) why = "no render target view of the eye's colour";
    }
    const PredicateOff np(context);
    if (!why && !upMeasure_.marker(context, upMarkRtv_[e], td.Width, td.Height, m, 1.0f)) why = "the draw failed";
    if (!upMarkSaid_) {
        upMarkSaid_ = true;
        up_log(printf_string(
            "ac upscale ab: the marker (session %u, frame %llu, eye %d): %s; %d squares of %.0f px (rim %.0f px) at "
            "%.0f,%.0f of the eye's %ux%u, white 1.0 linear (the post tone-maps it), in the focus view too where it "
            "covers the place and its view was made by the mod this frame",
            sessions_, static_cast<unsigned long long>(current_), e,
            why ? printf_string("NOT drawn (%s)", why).c_str() : "drawn", m.count, m.size, m.rim, m.x0, m.y0, td.Width,
            td.Height));
    }
}

void W0::up_eye_evaluate(ID3D11DeviceContext* context, int e, ID3D11Resource* target, DXGI_FORMAT rtvFormat,
                         const char* where) {
    const StallScope ss(stall_, "up_eye_evaluate (the eye's upscaler call, copies, measure)");
    const W2Eye& g = w2Frame_[e];
    const int v = g.view & 1;
    UpView& u = upView_[v];
    upEyeColour_[e] = nullptr;
    if (!u.st.on || u.frame != current_) return;
    ++upT_[v].asked;
    ++upWd_.resolves;  // (0.9.22)
    ++upIn_.frames;
    const uint32_t W = offeredW_.load(), H = offeredH_.load();
    ID3D11Texture2D* tex = nullptr;
    D3D11_TEXTURE2D_DESC td = {};
    if (target && SUCCEEDED(target->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex) {
        tex->GetDesc(&td);
        tex->Release();  // (the game's: held by its view while bound)
    }
    const DXGI_FORMAT typed = up_typeless(td.Format) ? rtvFormat : td.Format;
    const bool colourOk = tex && td.SampleDesc.Count == 1 && td.Width == W && td.Height == H && !up_srgb(typed) &&
                          !up_typeless(typed) && typed != DXGI_FORMAT_UNKNOWN;
    const bool inPlace = colourOk && !up_typeless(td.Format) && (td.BindFlags & D3D11_BIND_SHADER_RESOURCE) &&
                         td.Usage == D3D11_USAGE_DEFAULT;
    const bool depthOk = upDepthFrame_ == current_ && upDepthEye_ == e && fgenDepth_;
    const bool vectorsOk = u.vectorsFrame == current_ && u.out.motionTexture;
    upIn_.colourOk += colourOk;
    upIn_.depthOk += depthOk;
    const std::string key = printf_string("%ux%u/%u/%d/%d", td.Width, td.Height, static_cast<unsigned>(td.Format),
                                          inPlace ? 1 : 0, colourOk && depthOk && vectorsOk ? 1 : 0);
    if (key != upInputsKey_[v]) {
        upInputsKey_[v] = key;
        up_log(printf_string(
            "ac upscale: inputs (session %u, frame %llu, eye %d = view %d): colour %ux%u format %u x%u bind 0x%x (the "
            "eye's "
            "resolve target, %s; %s), depth %ux%u R32_FLOAT x1 at 0,0 (sample 0 of the eye's multisampled depth, the "
            "mod's copy) %s, vectors %ux%u R16G16_FLOAT (UPSCALER) %s, depth terms %.9g %.9g, jitter %.4f,%.4f px%s",
            sessions_, static_cast<unsigned long long>(current_), e, v, td.Width, td.Height,
            static_cast<unsigned>(td.Format), td.SampleDesc.Count, td.BindFlags, where,
            !colourOk ? "NOT taken: not a single-sample eye-size typed linear colour"
            : inPlace ? "evaluated in place: the result written over it, what the post reads next"
                      : "evaluated in a typed copy of the mod's, copied back over it",
            fgenDepthW_, fgenDepthH_, depthOk ? "made this frame" : "NOT made this frame", u.out.width, u.out.height,
            vectorsOk ? "made this frame" : "NOT made this frame", fgenTerms_[0], fgenTerms_[1], u.j[0], u.j[1],
            colourOk && depthOk && vectorsOk ? "" : ": not evaluated, the eye shown as drawn"));
    }
    // 0.9.22: on the player's path the eye is evaluated in place only (the copy path, ac_upscale 1's, was never run in
    // the headset): any other colour counts for the refusal at the verdict and is shown as drawn.
    const bool takeable = colourOk && (inPlace || upSettings_.key == 1);
    if (!takeable) {
        ++upWd_.colourBad;
        upWd_.colourWhy = printf_string("the eye's colour %ux%u format %u x%u bind 0x%x%s", td.Width, td.Height,
                                        static_cast<unsigned>(td.Format), td.SampleDesc.Count, td.BindFlags,
                                        colourOk ? ", not evaluable in place" : "");
        return;
    }
    if (!depthOk || !vectorsOk) {
        ++upWd_.inputsMissing;
        return;
    }
    const PredicateOff np(context);  // (0.9.14: the copies in and out never skipped by the game's predicate)
    if (!upRectsSaid_[v]) {          // 0.9.15: the rectangles handed, once a session per view
        upRectsSaid_[v] = true;
        up_log(printf_string(
            "ac upscale: rects (session %u, view %d, eye %d): colour 0,0 %ux%u of its %ux%u texture, depth 0,0 %ux%u "
            "of the mod's %ux%u copy (its eye rectangle 0,0 %ux%u), vectors 0,0 %ux%u (made for the rectangle 0,0 "
            "%ux%u), output 0,0 %ux%u -> %s",
            sessions_, v, e, W, H, td.Width, td.Height, W, H, fgenDepthW_, fgenDepthH_, depthWide_.askedW,
            depthWide_.askedH, u.out.width, u.out.height, depthWide_.askedW, depthWide_.askedH, W, H,
            up_rects_agree(
                UpRects{{0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)},
                        {0, 0, static_cast<int32_t>(depthWide_.askedW), static_cast<int32_t>(depthWide_.askedH)},
                        {0, 0, static_cast<int32_t>(u.out.width), static_cast<int32_t>(u.out.height)},
                        {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)}})
                .c_str()));
    }
    ID3D11Texture2D* colour = tex;
    const bool evaluate = upVar_.eyes && !upVar_.off;  // (0.9.15: the variant's)
    const bool measure = upSettings_.measure && e == 0 && !quiet_ && upMeasure_.tools(device_);
    const bool needLevel = measure || (evaluate && upVar_.clamp > 0);
    if (!inPlace || needLevel) {
        if (!upEyeCopy_ || upEyeCopyW_ != W || upEyeCopyH_ != H || upEyeCopyFormat_ != typed) {
            drop(upEyeCopy_);
            const D3D11_TEXTURE2D_DESC cd = {W, H, 1, 1, typed, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE,
                                             0, 0};
            if (FAILED(device_->CreateTexture2D(&cd, nullptr, &upEyeCopy_))) upEyeCopy_ = nullptr;
            upEyeCopyW_ = W;
            upEyeCopyH_ = H;
            upEyeCopyFormat_ = typed;
        }
        if (!upEyeCopy_) return;
        context->CopySubresourceRegion(upEyeCopy_, 0, 0, 0, 0, tex, 0, nullptr);
        if (!inPlace) colour = upEyeCopy_;
    }
    // 0.9.15: the scene's level (the clamp's and the measure's), the clamp, the input kept for the measure.
    ID3D11ShaderResourceView* inView = needLevel ? up_view_of(upEyeCopy_, typed, 2) : nullptr;
    if (needLevel && inView) {
        const int32_t rect[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
        upMeasure_.level(context, inView, rect);
    }
    ID3D11Texture2D* handed = colour;
    if (evaluate && upVar_.clamp > 0 && inView && w4_image(upClamp_[0], W, H, typed, typed) &&
        upMeasure_.clamp(context, inView, upClamp_[0].rtv, W, H, static_cast<float>(upVar_.clamp))) {
        handed = upClamp_[0].tex;
        ++upClamps_;
    }
    ID3D11ShaderResourceView* measIn = nullptr;
    if (measure) {
        if (!upMeasIn_ || upMeasInW_ != W || upMeasInH_ != H || upMeasInFmt_ != typed) {
            drop(upMeasInSrv_);
            drop(upMeasIn_);
            const D3D11_TEXTURE2D_DESC md = {W, H, 1, 1, typed, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE,
                                             0, 0};
            if (SUCCEEDED(device_->CreateTexture2D(&md, nullptr, &upMeasIn_)))
                device_->CreateShaderResourceView(upMeasIn_, nullptr, &upMeasInSrv_);
            upMeasInW_ = W;
            upMeasInH_ = H;
            upMeasInFmt_ = typed;
        }
        if (upMeasIn_ && upMeasInSrv_) {
            context->CopySubresourceRegion(upMeasIn_, 0, 0, 0, 0, handed, 0, nullptr);
            measIn = upMeasInSrv_;
        }
    }
    const auto measure_now = [&](ID3D11Resource* outRes) {
        upEyeColour_[e] = up_view_of(outRes, typed, e);
        upEyeColourFrame_[e] = current_;
        if (!measIn || !upEyeColour_[e]) return;
        UmGeometry mg;
        mg.w = mg.inW = static_cast<int>(W);
        mg.h = mg.inH = static_cast<int>(H);
        if (g.valid) {
            mg.focus[0] = g.f.x;
            mg.focus[1] = g.f.y;
            mg.focus[2] = g.f.w;
            mg.focus[3] = g.f.h;
        }
        const int32_t org[2] = {0, 0};
        const UmMarker mk = up_marker_now(v);
        if (mk.count > 0)
            for (int q = 0; q < 4; ++q) mg.exclude[q] = mk.rect[q];
        ID3D11ShaderResourceView* mixed = upMixedFrame_ == current_ ? w4_view(upMixed_, DXGI_FORMAT_R8_UNORM) : nullptr;
        ID3D11Buffer* st =
            upMeasure_.measure(context, 0, upEyeColour_[e], measIn, mg, org,
                               static_cast<ID3D11ShaderResourceView*>(u.out.motion), nullptr, org, 1.0f, mixed, org);
        if (st) {
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            upUmPending_.push_back({st, current_,
                                    upSettings_.ab ? up_ab_phase(upSessionFrames_ - 1, &upSettings_) : kUpAbPhases, 0,
                                    upPhaseLast_[0], q.QuadPart});
            ++upMeasured_[0];
        }
        upPhaseLast_[0] = u.phase;
    };
    if (!evaluate) {  // (0.9.15: not evaluated this frame: the eye shown as drawn)
        ++upSkipped_[v];
        measure_now(inPlace ? static_cast<ID3D11Resource*>(tex) : static_cast<ID3D11Resource*>(upEyeCopy_));
        return;
    }
    const bool check = settings_.checks && !quiet_ && e == 0 && up_tools();
    const bool selftest = up_selftest_frame(upSelftest_, upSettings_.selftest, upSessionFrames_);
    const bool steadyFrame = check && (current_ % kUpCheckEvery <= 1 || selftest) && upGridReads_.size() < kUpReadsMax;
    UpGridRead gr;
    if (steadyFrame && !up_grid(context, colour, static_cast<ID3D11ShaderResourceView*>(u.out.motion), gr.in, false))
        drop(gr.in);
    const bool hw = upHwFrame_[e] == current_ && upHwTarget_[e] == static_cast<void*>(target);
    up_watch_mark(hw ? "hE" : "E", e);  // (0.9.21)
    // 0.9.21, the tone-map trial: the colour handed mapped into 0..1, the service's output into the mod's texture, then
    // mapped back over the eye's colour (in place only: the inverse draws into it).
    ID3D11Texture2D *evalColour = handed, *evalOut = colour;
    ID3D11RenderTargetView* tmTarget = nullptr;
    if (upSettings_.tonemap) {
        const char* why = nullptr;
        if (!inPlace) {
            why = "the eye's colour isn't evaluated in place (a typeless target)";
        } else {
            if (upTmRes_[e] != tex || upTmFmt_[e] != typed || !upTmRtv_[e]) {
                drop(upTmRtv_[e]);
                upTmRes_[e] = tex;
                upTmFmt_[e] = typed;
                D3D11_RENDER_TARGET_VIEW_DESC rd = {};
                rd.Format = typed;
                rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                if ((td.BindFlags & D3D11_BIND_RENDER_TARGET) == 0 ||
                    FAILED(device_->CreateRenderTargetView(tex, &rd, &upTmRtv_[e])))
                    upTmRtv_[e] = nullptr;
            }
            tmTarget = upTmRtv_[e];
            ID3D11ShaderResourceView* hs =
                handed == upClamp_[0].tex ? w4_view(upClamp_[0], typed) : up_view_of(handed, typed, e);
            if (!tmTarget)
                why = "no render target view of the eye's colour";
            else if (!up_tm_forward(context, hs, W, H, upTmIn_[0]) ||
                     !w4_image(upTmOut_[0], W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT))
                why = "the map's shaders or textures couldn't be made";
        }
        if (why) {
            ++upTmFailed_;
            if (!upTmFailSaid_) {
                upTmFailSaid_ = true;
                up_log(
                    printf_string("ac upscale tonemap: eye %d (view %d, session %u, frame %llu) NOT mapped (%s): "
                                  "not evaluated, shown as drawn (the service takes colour in 0..1 only)",
                                  e, v, sessions_, static_cast<unsigned long long>(current_), why));
            }
            up_watch_eye(e, false, false, hw);
            drop(gr.in);
            measure_now(tex);
            return;
        }
        evalColour = upTmIn_[0].tex;
        evalOut = upTmOut_[0].tex;
    }
    if (upTiming_ && upTiming_->frame == current_ && !upTiming_->busy && e == 0) context->End(upTiming_->ts[0]);
    SqvfrUpscaleView in = sqvfr::sized<SqvfrUpscaleView>();
    in.api = 0;
    in.view = v;
    in.colour = evalColour;
    in.colourRect[2] = static_cast<int32_t>(W);
    in.colourRect[3] = static_cast<int32_t>(H);
    in.depth = fgenDepth_;
    in.motion = u.out.motionTexture;
    in.output = evalOut;
    in.outputRect[2] = static_cast<int32_t>(W);
    in.outputRect[3] = static_cast<int32_t>(H);
    in.depthTerms[0] = fgenTerms_[0];
    in.depthTerms[1] = fgenTerms_[1];
    in.jitter[0] = u.handed[0];
    in.jitter[1] = u.handed[1];
    in.reset = up_reset(u.lastEval, current_) || upVarReset_[v] ? 1 : 0;
    upVarReset_[v] = false;
    in.fovY = static_cast<float>(std::atan(g.eyeTan[2]) - std::atan(g.eyeTan[3]));
    bool ok = sqvfr::upscale_evaluate(host_, context, in);
    if (ok && upSettings_.tonemap) ok = up_tm_inverse(context, upTmOut_[0], tmTarget, W, H);
    up_watch_eye(e, in.reset != 0, ok, hw);
    if (upTiming_ && upTiming_->frame == current_ && !upTiming_->busy && e == 0) context->End(upTiming_->ts[1]);
    if (ok && !inPlace) context->CopySubresourceRegion(tex, 0, 0, 0, 0, upEyeCopy_, 0, nullptr);
    measure_now(ok && !inPlace ? static_cast<ID3D11Resource*>(upEyeCopy_) : static_cast<ID3D11Resource*>(tex));
    // 0.9.13: W4's replay check reads the eye's scene as the post read it: upscaled, over the fit's rectangle.
    if (ok && w4Settings_.on && !w4CheckResolve_ && (g.compare || g.proof) && g.fitOk &&
        w4_image(upEyeChk_[e], g.fit[2], g.fit[3], typed, typed)) {
        const D3D11_BOX box = {g.fit[0], g.fit[1], 0, g.fit[0] + g.fit[2], g.fit[1] + g.fit[3], 1};
        context->CopySubresourceRegion(upEyeChk_[e].tex, 0, 0, 0, 0, colour, 0, &box);
        upEyeChkFrame_[e] = current_;
    }
    UpEvalTally& t = upT_[v];
    ++(ok ? upWd_.evals : upWd_.serviceZero);  // (0.9.22)
    if (ok) {
        ++t.evals;
        t.dlss += u.st.upscaler == SQVFR_UPSCALE_DLSS;
        t.fsr += u.st.upscaler == SQVFR_UPSCALE_FSR;
        u.lastEval = current_;
        up_switch_evaluated(upSw_[v]);
    } else {
        (u.jitterOn ? t.failed : t.refused) += 1;
        t.fsrFailed += u.jitterOn && u.st.upscaler == SQVFR_UPSCALE_FSR;
        if (u.zero++ % kUpZeroEvery == 0)
            up_log(printf_string(
                "ac upscale: view %d (session %u, frame %llu): the service answered 0 (%s: the core's "
                "'upscale: ac: view %d' line says why; %llu so far): shown as drawn",
                v, sessions_, static_cast<unsigned long long>(current_),
                u.jitterOn ? "failed: the view was evaluated the frame before at these sizes" : "refused or settling",
                v, static_cast<unsigned long long>(u.zero)));
    }
    if (gr.in && ok && up_grid(context, colour, static_cast<ID3D11ShaderResourceView*>(u.out.motion), gr.out, true)) {
        gr.frame = current_;
        gr.sessionFrame = upSessionFrames_;
        gr.selftest = selftest;
        upGridReads_.push_back(gr);
    } else {
        drop(gr.in);
        drop(gr.out);
    }
    // The jitter-follow sample (both eyes): this eye's cbCamera copy of this frame read back (never waited for).
    if (settings_.checks && !quiet_ && current_ % kUpCheckEvery == kUpFollowAt && upFollowReads_.size() < kUpReadsMax &&
        fgenCam_[e] && fgenCamFrame_[e] == current_) {
        UpFollowRead r;
        const D3D11_BUFFER_DESC sd = {kCameraBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &r.staging)) && r.staging) {
            context->CopyResource(r.staging, fgenCam_[e]);
            r.frame = current_;
            std::memcpy(r.s.eyeTan, g.eyeTan, sizeof(r.s.eyeTan));
            r.s.jitter[0] = u.j[0];
            r.s.jitter[1] = u.j[1];
            r.s.w = W;
            r.s.h = H;
            const UpView& f = upView_[2 + v];
            r.s.focus = g.valid && f.frame == current_ && f.st.on;
            std::memcpy(r.s.remap0, g.remap0, sizeof(r.s.remap0));
            std::memcpy(r.s.remapDrawn, g.remap, sizeof(r.s.remapDrawn));
            r.s.focusJitter[0] = f.j[0];
            r.s.focusJitter[1] = f.j[1];
            r.s.rw = f.rw;
            r.s.rh = f.rh;
            upFollowReads_.push_back(r);
        }
    }
}

void W0::up_scene_shift(int e, float (&uv)[2]) const {
    uv[0] = uv[1] = 0;
    if (!up_on() || e < 0 || e > 1) return;
    const W2Eye& g = w2Frame_[e];
    const UpView& eye = upView_[g.view & 1];
    const UpView& foc = upView_[2 + (g.view & 1)];
    const float zero[2] = {0, 0};
    const float f[4] = {g.f.x, g.f.y, g.f.w, g.f.h};
    up_scene_compare_shift(eye.frame == current_ && eye.jitterOn ? eye.j : zero,
                           foc.frame == current_ && foc.jitterOn ? foc.j : zero, f, g.fv.w, g.fv.h, uv);
}

bool W0::up_focus_wanted(int e) const {
    if (!up_on() || e < 0 || e > 1) return false;
    const UpView& f = upView_[2 + (w2Frame_[e].view & 1)];
    return f.st.on && f.frame == current_;
}

bool W0::up_focus_ready(int e, uint64_t frame) const {
    return e >= 0 && e <= 1 && upFocusFrame_[e] == frame && frame != UINT64_MAX && upFocusOut_[e].tex;
}

// At the eye's resolve (after its own evaluation), every frame the service is on for its focus view, whatever W4 makes of
// the post after it: the focus view's single-sample linear HDR colour at its render size, upscaled into upFocusOut_[e]
// at the focus view's size. The colour: the game's resolve as W4 recorded it this frame, replayed over the focus view in
// the room (its pixel-position twin, or W4's box average for a ResolveSubresource: the game's own rule); else W2's own
// box average of the room's samples (its snapshot at the scene's end: exact for a ResolveSubresource, a plain average
// where the game's resolve draw weights its samples otherwise).
void W0::up_focus_frame(ID3D11DeviceContext* context, int e) {
    const StallScope ss(stall_, "up_focus_frame (the focus view's resolve replay, upscaler call, measure)");
    if (!up_focus_wanted(e) || upFocusFrame_[e] == current_ || w1OffFrame_) return;
    const W2Eye& g = w2Frame_[e];
    if (!g.valid || !g.fw || !g.fh) return;
    const uint32_t rw = static_cast<uint32_t>(g.fv.w), rh = static_cast<uint32_t>(g.fv.h);
    const int R = static_cast<int>(W4Role::Resolve);
    // 0.9.19: in a frame the fix resolved the eye the game's way (resolve_fix_rs), W4's pass isn't seeded yet here (the
    // post's first draw): the recording as the resolve pass, else W2's box would flash the focus view alone.
    W4Pass fixPass;
    const bool fromFix = !(w4Pass_[R].seen && w4Pass_[R].eye == e && w4Pass_[R].frame == current_) && w4Settings_.on &&
                         w4Live_.load() && resolve_fix_pass(e, fixPass);
    const W4Pass& p = fromFix ? fixPass : w4Pass_[R];
    ID3D11Texture2D* colour = nullptr;
    ID3D11ShaderResourceView* src = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::string source;
    const bool gameResolve = w4Settings_.on && w4Live_.load() && p.seen && p.eye == e && p.frame == current_ &&
                             (fromFix || w4Chain_.linked[R]) && (p.twin || p.box) && w4_tools();
    if (gameResolve) {
        const float W = static_cast<float>(offeredW_.load()), H = static_cast<float>(offeredH_.load());
        W4Geometry rg;
        rg.eyeUv[0] = g.f.x / W;
        rg.eyeUv[1] = g.f.y / H;
        rg.eyeUv[2] = g.f.w / W;
        rg.eyeUv[3] = g.f.h / H;
        rg.w = rw;
        rg.h = rh;
        rg.msOffset[0] = g.fv.x;
        rg.msOffset[1] = g.fv.y;
        w4TypedResolve_ = true;
        bool ok = w4_replay(W4Role::Resolve, p, rg, nullptr, w4Img_[R], -1);
        w4TypedResolve_ = false;
        ID3D11CommandList* list = nullptr;
        ok = SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list && ok;
        if (list) {
            if (ok) context->ExecuteCommandList(list, TRUE);
            list->Release();
        }
        if (ok) {
            colour = w4Img_[R].tex;
            format = w4Img_[R].format;
            src = w4_view(w4Img_[R], format);
            source = p.box     ? "the game's ResolveSubresource replayed by W4 (a box average)"
                     : fromFix ? "the game's resolve draw as the resolve fix recorded it, replayed by W4 (its "
                                 "pixel-position twin)"
                               : "the game's resolve draw replayed by W4 (its pixel-position twin)";
            if (fromFix) ++resolveFixC_.upFocus;
        }
    }
    const W2Tex& snap = w2FocusPre_[e];
    if (!src && w2Snap_[e].done && w2Snap_[e].frame == current_ && snap.tex && snap.w == rw && snap.h == rh) {
        colour = snap.tex;
        src = snap.srv;
        format = snap.format;
        source = "W2's own box average of the room's samples (the game's resolve not seen by W4 this frame)";
    }
    if (!src || !colour) return;
    if (!w4_image(upFocusOut_[e], g.fw, g.fh, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT)) return;
    if (up_focus_evaluate(
            context, e, colour, src, format,
            printf_string("%s over the focus view in the room at %.0f,%.0f", source.c_str(), g.fv.x, g.fv.y),
            upFocusOut_[e]))
        upFocusFrame_[e] = current_;
}

// The focus colour (`colour` at the render size, `src` its view) through the service into `out` (the focus view's size,
// FP16); answered 0: stretched (bilinear) over the focus view's size, the view shown as drawn.
bool W0::up_focus_evaluate(ID3D11DeviceContext* context, int e, ID3D11Texture2D* colour, ID3D11ShaderResourceView* src,
                           DXGI_FORMAT format, const std::string& source, W4Img& out) {
    const W2Eye& g = w2Frame_[e];
    const int v = 2 + (g.view & 1);
    UpView& u = upView_[v];
    const uint32_t fw = out.w, fh = out.h;
    if (!colour || !out.tex) return false;
    ++upT_[v].asked;
    const bool depthOk = upDepthFrame_ == current_ && upDepthEye_ == e && fgenDepth_;
    const bool vectorsOk = u.vectorsFrame == current_ && u.out.motionTexture;
    const std::string key = printf_string("%ux%u>%ux%u/%u/%d/%s", u.rw, u.rh, fw, fh, static_cast<unsigned>(format),
                                          depthOk && vectorsOk ? 1 : 0, source.substr(0, 24).c_str());
    if (key != upInputsKey_[v]) {
        upInputsKey_[v] = key;
        up_log(printf_string(
            "ac upscale: inputs (session %u, frame %llu, eye %d's focus view = view %d): colour %ux%u format %u x1 "
            "(%s, "
            "at the eye's resolve: evaluated every frame whatever W4 replays after it), output %ux%u FP16 (the "
            "focus colour W4's replay and W3's transfer both read), depth at %.0f,%.0f of the mod's copy %s, vectors "
            "%ux%u (UPSCALER) %s; jitter %.4f,%.4f px: the eye's clip shift %.6f,%.6f through the remap's a %.5f c "
            "%.5f, its offsets moved by %.6f, %.6f (b %.5f -> %.5f, d %.5f -> %.5f)",
            sessions_, static_cast<unsigned long long>(current_), e, v, u.rw, u.rh, static_cast<unsigned>(format),
            source.c_str(), fw, fh, g.fv.x, g.fv.y, depthOk ? "made this frame" : "NOT made this frame", u.out.width,
            u.out.height, vectorsOk ? "made this frame" : "NOT made this frame", u.j[0], u.j[1], u.clip[0], u.clip[1],
            g.remap0[0], g.remap0[2], g.remap[1] - g.remap0[1], g.remap[3] - g.remap0[3], g.remap0[1], g.remap[1],
            g.remap0[3], g.remap[3]));
    }
    // 0.9.15: the variant (evaluated or as drawn), the mask hole's repair, the clamp, the rectangles once, the measure.
    const PredicateOff np(context);
    const bool evaluate = upVar_.focus && !upVar_.off;
    ID3D11Texture2D* handed = colour;
    ID3D11ShaderResourceView* handedSrv = src;
    if (evaluate && upVar_.maskInputs && mask_active() && maskDrawnView_[g.view & 1] == current_) {
        // the mask's hole (never shown, never shaded: the mask's depth 0 and a colour left from before) given the eye's
        // colour at its place, so the upscaler's history can't pull a foreign colour out of it
        const char* why = nullptr;
        ID3D11ShaderResourceView* depth =
            upHoleFrame_[e] == current_ ? w4_view(upHole_[e], DXGI_FORMAT_R8_UNORM) : nullptr;
        const float W = static_cast<float>(offeredW_.load()), H = static_cast<float>(offeredH_.load());
        const float map[4] = {g.f.x / W, g.f.y / H, g.f.w / static_cast<float>(u.rw) / W,
                              g.f.h / static_cast<float>(u.rh) / H};
        if (upEyeColourFrame_[e] != current_ || !upEyeColour_[e])
            why = "no shader view of the eye's colour this frame";
        else if (!src || !depth)
            why = "no shader view of the focus colour, or no map of the hole made at the scene's end";
        else if (!upMeasure_.tools(device_) || !w4_image(upFocusIn_[e], u.rw, u.rh, format, format))
            why = "the mod's shaders or texture couldn't be made";
        else if (!upMeasure_.fill(context, src, depth, upEyeColour_[e], upFocusIn_[e].rtv, u.rw, u.rh, map))
            why = "the fill's draw couldn't be made";
        if (!why) {
            handed = upFocusIn_[e].tex;
            handedSrv = w4_view(upFocusIn_[e], format);
            ++upHoleFills_;
        }
        if (!upHoleSaid_[e] || (why != nullptr) != upHoleFailed_[e]) {
            upHoleSaid_[e] = true;
            upHoleFailed_[e] = why != nullptr;
            up_log(printf_string(
                "ac upscale: the focus mask's hole in eye %d's focus view (view %d, session %u, frame %llu): %s", e, v,
                sessions_, static_cast<unsigned long long>(current_),
                why ? printf_string("NOT repaired (%s): handed as drawn", why).c_str()
                    : "repaired: its colour the eye's at its place (the eye's upscaled colour), its depth the eye's "
                      "(the depth copy): the service and the helper read no mask depth 0 nor an unshaded colour"));
        }
    }
    if (evaluate && upVar_.clamp > 0 && handedSrv && upMeasure_.tools(device_) &&
        w4_image(upClamp_[1 + e], u.rw, u.rh, format, format) &&
        upMeasure_.clamp(context, handedSrv, upClamp_[1 + e].rtv, u.rw, u.rh, static_cast<float>(upVar_.clamp))) {
        handed = upClamp_[1 + e].tex;
        handedSrv = w4_view(upClamp_[1 + e], format);
        ++upClamps_;
    }
    if (!upRectsSaid_[v] && depthOk && vectorsOk) {
        upRectsSaid_[v] = true;
        const float fvr[4] = {g.fv.x, g.fv.y, g.fv.w, g.fv.h};
        UpRects r = up_focus_rects(fvr, fw, fh);
        r.vectors[2] = static_cast<int32_t>(u.out.width);  // (the vectors as made)
        r.vectors[3] = static_cast<int32_t>(u.out.height);
        up_log(printf_string(
            "ac upscale: rects (session %u, view %d, eye %d's focus view): colour 0,0 %dx%d (%s), depth at %d,%d of "
            "the mod's %ux%u copy (its depth copy's focus rectangle %d,%d %dx%d), vectors %ux%u made for the rectangle "
            "%d,%d %dx%d, output 0,0 %ux%u (the focus view drawn at %.2f,%.2f %.2fx%.2f in the room) -> %s",
            sessions_, v, e, u.rw, u.rh, source.c_str(), r.depth[0], r.depth[1], fgenDepthW_, fgenDepthH_, r.depth[0],
            r.depth[1], static_cast<int32_t>(g.fv.w), static_cast<int32_t>(g.fv.h), u.out.width, u.out.height,
            r.depth[0], r.depth[1], static_cast<int32_t>(g.fv.w), static_cast<int32_t>(g.fv.h), fw, fh, g.fv.x, g.fv.y,
            g.fv.w, g.fv.h, up_rects_agree(r).c_str()));
    }
    // 0.9.16: the eye's marker mapped into the focus view (its output's pixels), drawn after the measure
    const auto focus_marker = [&]() {
        UmMarker m = up_marker_now(g.view & 1);
        if (m.count <= 0 || g.f.w <= 0 || g.f.h <= 0) return UmMarker();
        const float sx = static_cast<float>(fw) / g.f.w, sy = static_cast<float>(fh) / g.f.h;
        m.x0 = (m.x0 - g.f.x) * sx;
        m.y0 = (m.y0 - g.f.y) * sy;
        m.size *= sx;
        m.gap *= sx;
        m.rim = (std::max)(1.0f, m.rim * sx);
        const float row = m.count * m.size + (m.count - 1) * m.gap;
        if (m.x0 + row < 0 || m.y0 + m.size < 0 || m.x0 >= fw || m.y0 >= fh) return UmMarker();
        m.rect[0] = static_cast<int32_t>(std::floor(m.x0)) - 2;
        m.rect[1] = static_cast<int32_t>(std::floor(m.y0)) - 2;
        m.rect[2] = static_cast<int32_t>(row) + 4;
        m.rect[3] = static_cast<int32_t>(m.size) + 4;
        return m;
    };
    const auto marker_now = [&]() {
        const UmMarker fm = focus_marker();
        if (fm.count > 0 && out.rtv && upMeasure_.tools(device_)) upMeasure_.marker(context, out.rtv, fw, fh, fm, 1.0f);
    };
    const auto measure_now = [&]() {
        if (!upSettings_.measure || e != 0 || quiet_ || !handedSrv || !upMeasure_.tools(device_)) return;
        ID3D11ShaderResourceView* outView = w4_view(out, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!outView) return;
        UmGeometry mg;
        mg.w = static_cast<int>(fw);
        mg.h = static_cast<int>(fh);
        mg.inW = static_cast<int>(u.rw);
        mg.inH = static_cast<int>(u.rh);
        mg.scaleX = static_cast<float>(u.rw) / static_cast<float>(fw);
        mg.scaleY = static_cast<float>(u.rh) / static_cast<float>(fh);
        const int32_t org[2] = {0, 0}, holeOrg[2] = {static_cast<int32_t>(g.fv.x), static_cast<int32_t>(g.fv.y)};
        const UmMarker fm = focus_marker();
        if (fm.count > 0)
            for (int q = 0; q < 4; ++q) mg.exclude[q] = fm.rect[q];
        ID3D11ShaderResourceView* mixed = upMixedFrame_ == current_ ? w4_view(upMixed_, DXGI_FORMAT_R8_UNORM) : nullptr;
        ID3D11Buffer* st =
            upMeasure_.measure(context, 1, outView, handedSrv, mg, org,
                               vectorsOk ? static_cast<ID3D11ShaderResourceView*>(u.out.motion) : nullptr,
                               upHoleFrame_[e] == current_ ? w4_view(upHole_[e], DXGI_FORMAT_R8_UNORM) : nullptr,
                               holeOrg, 1.0f, mixed, holeOrg);
        if (st) {
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            upUmPending_.push_back({st, current_,
                                    upSettings_.ab ? up_ab_phase(upSessionFrames_ - 1, &upSettings_) : kUpAbPhases, 1,
                                    upPhaseLast_[1], q.QuadPart});
            ++upMeasured_[1];
        }
        upPhaseLast_[1] = upView_[g.view & 1].phase;
    };
    bool ok = false, resetHanded = false;
    if (!evaluate) ++upSkipped_[v];
    up_watch_mark("F", e);  // (0.9.21)
    // 0.9.21, the tone-map trial: the colour mapped into 0..1, the output mapped back into `out` (W4's and W3's).
    ID3D11Texture2D *evalColour = handed, *evalOut = out.tex;
    bool mapped = true;
    if (depthOk && vectorsOk && evaluate && upSettings_.tonemap) {
        mapped = handedSrv && up_tm_forward(context, handedSrv, u.rw, u.rh, upTmIn_[1 + e]) &&
                 w4_image(upTmOut_[1 + e], fw, fh, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
                 out.rtv;
        if (mapped) {
            evalColour = upTmIn_[1 + e].tex;
            evalOut = upTmOut_[1 + e].tex;
        } else {
            ++upTmFailed_;
            if (!upTmFailSaid_) {
                upTmFailSaid_ = true;
                up_log(
                    printf_string("ac upscale tonemap: eye %d's focus view (view %d, session %u, frame %llu) NOT "
                                  "mapped (no shader view of its colour, or the map's shaders or textures): not "
                                  "evaluated, shown as drawn",
                                  e, v, sessions_, static_cast<unsigned long long>(current_)));
            }
        }
    }
    if (depthOk && vectorsOk && evaluate && mapped) {
        SqvfrUpscaleView in = sqvfr::sized<SqvfrUpscaleView>();
        in.api = 0;
        in.view = v;
        in.colour = evalColour;
        in.colourRect[2] = static_cast<int32_t>(u.rw);
        in.colourRect[3] = static_cast<int32_t>(u.rh);
        in.depth = fgenDepth_;
        in.depthOrigin[0] = static_cast<int32_t>(g.fv.x);
        in.depthOrigin[1] = static_cast<int32_t>(g.fv.y);
        in.motion = u.out.motionTexture;
        in.output = evalOut;
        in.outputRect[2] = static_cast<int32_t>(fw);
        in.outputRect[3] = static_cast<int32_t>(fh);
        in.depthTerms[0] = fgenTerms_[0];
        in.depthTerms[1] = fgenTerms_[1];
        in.jitter[0] = u.handed[0];
        in.jitter[1] = u.handed[1];
        in.reset = up_reset(u.lastEval, current_) || upVarReset_[v] ? 1 : 0;
        upVarReset_[v] = false;
        if (in.reset) {  // (0.9.20: the focus motion's lines count them)
            ++upMotionWin_[v - 2].resets;
            ++upMotionAll_.resets;
        }
        in.fovY = static_cast<float>(std::atan(g.focusTan[2]) - std::atan(g.focusTan[3]));
        resetHanded = in.reset != 0;
        ok = sqvfr::upscale_evaluate(host_, context, in);
        if (ok && upSettings_.tonemap) ok = up_tm_inverse(context, upTmOut_[1 + e], out.rtv, fw, fh);
    }
    up_watch_focus(context, e, handed, format, resetHanded, ok);  // (0.9.21: the colour handed, before any map)
    UpEvalTally& t = upT_[v];
    if (ok) {
        ++upWd_.focusEvals;
        upWd_.focusJittered += u.j[0] != 0 || u.j[1] != 0;
        ++t.evals;
        t.dlss += u.st.upscaler == SQVFR_UPSCALE_DLSS;
        t.fsr += u.st.upscaler == SQVFR_UPSCALE_FSR;
        u.lastEval = current_;
        up_switch_evaluated(upSw_[v]);
        measure_now();
        marker_now();
        return true;
    }
    if (depthOk && vectorsOk && evaluate) {
        (u.jitterOn ? t.failed : t.refused) += 1;
        t.fsrFailed += u.jitterOn && u.st.upscaler == SQVFR_UPSCALE_FSR;
        if (u.zero++ % kUpZeroEvery == 0)
            up_log(printf_string(
                "ac upscale: view %d (session %u, frame %llu): the service answered 0 (%s: the core's "
                "'upscale: ac: view %d' line says why; %llu so far): shown as drawn%s",
                v, sessions_, static_cast<unsigned long long>(current_),
                u.jitterOn ? "failed: the view was evaluated the frame before at these sizes" : "refused or settling",
                v, static_cast<unsigned long long>(u.zero),
                u.rw < fw || u.rh < fh ? ", stretched from its render size" : ""));
    }
    // As drawn: stretched (bilinear; texel for texel at the same size) over the focus view's size.
    if (!src || !out.rtv || !up_tools()) return false;
    up_stretch(deferred_, src, out);
    ID3D11CommandList* list = nullptr;
    if (FAILED(deferred_->FinishCommandList(FALSE, &list)) || !list) return false;
    context->ExecuteCommandList(list, TRUE);
    list->Release();
    measure_now();
    marker_now();
    return true;
}

// `src` over the whole of `out` (bilinear), recorded on `d` (a deferred context: the caller finishes it).
void W0::up_stretch(ID3D11DeviceContext* d, ID3D11ShaderResourceView* src, W4Img& out) {
    const float k[4] = {static_cast<float>(out.w), static_cast<float>(out.h), 0, 0};
    d->UpdateSubresource(upCb_, 0, nullptr, k, 0, 0);
    d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d->IASetInputLayout(nullptr);
    d->VSSetShader(w2Vs_, nullptr, 0);
    d->PSSetShader(upStretchPs_, nullptr, 0);
    d->PSSetConstantBuffers(0, 1, &upCb_);
    d->PSSetSamplers(0, 1, &upSampler_);
    d->PSSetShaderResources(0, 1, &src);
    d->RSSetState(nullptr);
    d->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    d->OMSetDepthStencilState(nullptr, 0);
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(out.w), static_cast<float>(out.h), 0, 1};
    d->RSSetViewports(1, &vp);
    d->OMSetRenderTargets(1, &out.rtv, nullptr);
    d->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    d->PSSetShaderResources(0, 1, &none);
    d->OMSetRenderTargets(0, nullptr, nullptr);
}

// W3's transfer (w2_atlas, on its deferred context `d`): the focus colour of eye e's snapshot frame at fw x fh. The
// upscaled one when made that frame; a focus view drawn smaller but not evaluated: the room's colour stretched (never the
// room read past its drawn rectangle); null: W2's snapshot as it is (the focus view drawn at its size).
ID3D11ShaderResourceView* W0::up_focus_picture(ID3D11DeviceContext* d, int e, uint32_t fw, uint32_t fh,
                                               uint64_t frame) {
    if (e < 0 || e > 1 || upBypass_) return nullptr;  // (0.9.16, phase N: W2's snapshot as with ac_upscale=0)
    W4Img& out = upFocusOut_[e];
    if (up_focus_ready(e, frame) && out.w == fw && out.h == fh) return w4_view(out, out.format);
    const W2Tex& snap = w2FocusPre_[e];
    if (!snap.srv || (snap.w == fw && snap.h == fh) || !up_tools() ||
        !w4_image(out, fw, fh, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT))
        return nullptr;
    up_stretch(d, snap.srv, out);
    upFocusFrame_[e] = UINT64_MAX;  // (not an evaluation: W4 doesn't take it)
    ++upFocusStretched_;
    return w4_view(out, out.format);
}

// A grid of the eye's luminance and its vectors' length (kUpGridX x kUpGridY over the eye) into a staging copy.
bool W0::up_grid(ID3D11DeviceContext* context, ID3D11Texture2D* colour, ID3D11ShaderResourceView* motion,
                 ID3D11Texture2D*& staging, bool) {
    if (!colour || !motion || !up_tools()) return false;
    D3D11_TEXTURE2D_DESC cd = {};
    colour->GetDesc(&cd);
    ID3D11ShaderResourceView* srv = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = up_typeless(cd.Format) ? upEyeCopyFormat_ : cd.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(device_->CreateShaderResourceView(colour, &sd, &srv)) || !srv) return false;
    const D3D11_TEXTURE2D_DESC td = {
        kUpGridX, kUpGridY, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ,
        0};
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging)) || !staging) {
        drop(srv);
        return false;
    }
    const float sx = static_cast<float>(cd.Width) / kUpGridX, sy = static_cast<float>(cd.Height) / kUpGridY;
    const float k[4] = {std::floor(sx / 2), std::floor(sy / 2), std::floor(sx), std::floor(sy)};
    ID3D11DeviceContext* d = deferred_;
    d->UpdateSubresource(upCb_, 0, nullptr, k, 0, 0);
    d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d->IASetInputLayout(nullptr);
    d->VSSetShader(w2Vs_, nullptr, 0);
    d->PSSetShader(upGridPs_, nullptr, 0);
    d->PSSetConstantBuffers(0, 1, &upCb_);
    ID3D11ShaderResourceView* srvs[2] = {srv, motion};
    d->PSSetShaderResources(0, 2, srvs);
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(kUpGridX), static_cast<float>(kUpGridY), 0, 1};
    d->RSSetViewports(1, &vp);
    d->OMSetRenderTargets(1, &upGridRtv_, nullptr);
    d->Draw(3, 0);
    ID3D11ShaderResourceView* none[2] = {};
    d->PSSetShaderResources(0, 2, none);
    d->OMSetRenderTargets(0, nullptr, nullptr);
    d->CopyResource(staging, upGridTex_);
    drop(srv);
    ID3D11CommandList* list = nullptr;
    if (FAILED(d->FinishCommandList(FALSE, &list)) || !list) {
        drop(staging);
        return false;
    }
    context->ExecuteCommandList(list, TRUE);
    list->Release();
    return true;
}

void W0::up_read(ID3D11DeviceContext* context) {
    // The jitter-follow samples.
    for (auto it = upFollowReads_.begin(); it != upFollowReads_.end();) {
        if (current_ < it->frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(it->staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < it->frame + kUpReadGiveUp) {
            ++it;
            continue;
        }
        if (hr == S_OK && m.pData) {
            float ox = 0, oy = 0;
            std::memcpy(&ox, static_cast<const uint8_t*>(m.pData) + 72, 4);
            std::memcpy(&oy, static_cast<const uint8_t*>(m.pData) + 88, 4);
            context->Unmap(it->staging, 0);
            it->s.measured[0] = ox;
            it->s.measured[1] = oy;
            up_follow_add(upIn_.follow, it->s);
        }
        drop(it->staging);
        it = upFollowReads_.erase(it);
    }
    // The steady grids: each frame's in and out; consecutive frames paired.
    for (auto it = upGridReads_.begin(); it != upGridReads_.end();) {
        if (current_ < it->frame + 2) {
            ++it;
            continue;
        }
        std::vector<float> grid[2];
        bool done = true;
        HRESULT last = S_OK;
        for (int k = 0; k < 2 && done; ++k) {
            ID3D11Texture2D* s = k ? it->out : it->in;
            D3D11_MAPPED_SUBRESOURCE m = {};
            last = context->Map(s, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            if (last != S_OK || !m.pData) {
                done = false;
                break;
            }
            grid[k].resize(kUpGridX * kUpGridY * 4);
            for (uint32_t y = 0; y < kUpGridY; ++y)
                std::memcpy(grid[k].data() + y * kUpGridX * 4, static_cast<const uint8_t*>(m.pData) + y * m.RowPitch,
                            kUpGridX * 16);
            context->Unmap(s, 0);
        }
        if (!done && last == DXGI_ERROR_WAS_STILL_DRAWING && current_ < it->frame + kUpReadGiveUp) {
            ++it;
            continue;
        }
        if (done) {
            if (upGridPrevFrame_ != UINT64_MAX && upGridPrevFrame_ + 1 == it->frame && upGridPrev_.size() == 2 &&
                upGridPrevSelftest_ == it->selftest) {
                UpSteadyTally& t = it->selftest ? upSteadyCtl_ : upSteady_;
                ++t.pairs;
                std::vector<UpSteadyTexel> texels(kUpGridX * kUpGridY);
                for (uint32_t i = 0; i < kUpGridX * kUpGridY; ++i) {
                    UpSteadyTexel& x = texels[i];
                    x.inA = upGridPrev_[0][i * 4];
                    x.outA = upGridPrev_[1][i * 4];
                    x.vA = std::max(upGridPrev_[0][i * 4 + 1], upGridPrev_[1][i * 4 + 1]);
                    x.inB = grid[0][i * 4];
                    x.outB = grid[1][i * 4];
                    x.vB = std::max(grid[0][i * 4 + 1], grid[1][i * 4 + 1]);
                    up_steady_add(t, x);
                }
                // 0.9.12: the selftest's window starts at the first still pair after kUpSelftestAfter (not over the
                // cost window: its frames grid every frame).
                if (!it->selftest && upSettings_.selftest && upSelftest_.from == UINT64_MAX &&
                    !cost_window_within(kUpSelftestFrames + 1)) {
                    const uint64_t still = up_steady_still(texels);
                    if (up_selftest_arm(upSelftest_, true, upGridPrevSession_, still, upSessionFrames_))
                        up_log(printf_string(
                            "ac upscale: dlss-steady control window started (session %u, frame %llu, session frame "
                            "%llu): the steady pair of session frames %llu/%llu came back with %llu still texels of "
                            "%u (%llu needed): the jitter handed to the service negated over session frames "
                            "%llu..%llu, each frame's grid read",
                            sessions_, static_cast<unsigned long long>(current_),
                            static_cast<unsigned long long>(upSessionFrames_),
                            static_cast<unsigned long long>(upGridPrevSession_),
                            static_cast<unsigned long long>(it->sessionFrame), static_cast<unsigned long long>(still),
                            kUpGridX * kUpGridY, static_cast<unsigned long long>(kUpSelftestStill),
                            static_cast<unsigned long long>(upSelftest_.from),
                            static_cast<unsigned long long>(upSelftest_.from + kUpSelftestFrames - 1)));
                }
            }
            upGridPrev_ = {grid[0], grid[1]};
            upGridPrevFrame_ = it->frame;
            upGridPrevSession_ = it->sessionFrame;
            upGridPrevSelftest_ = it->selftest;
        }
        drop(it->in);
        drop(it->out);
        it = upGridReads_.erase(it);
    }
    // The eyes' evaluations' GPU time.
    if (upTiming_ && upTiming_->frame != current_ && !upTiming_->busy) {
        context->End(upTiming_->disjoint);
        upTiming_->busy = true;
        upTiming_ = nullptr;
    }
    for (auto it = upTimings_.begin(); it != upTimings_.end();) {
        if (!it->busy || current_ < it->frame + 3) {
            ++it;
            continue;
        }
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        UINT64 a = 0, b = 0;
        const bool ready = context->GetData(it->disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                           context->GetData(it->ts[0], &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                           context->GetData(it->ts[1], &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!ready && current_ < it->frame + kUpReadGiveUp) {
            ++it;
            continue;
        }
        // (eye 0's evaluation timed; both eyes' cost counted as twice it: the eyes are the same size and mode)
        if (ready && !dj.Disjoint && dj.Frequency && b > a) {
            upMs_ =
                (upMs_ * static_cast<double>(upMsFrames_) + 2.0 * 1000.0 * static_cast<double>(b - a) / dj.Frequency) /
                static_cast<double>(upMsFrames_ + 1);
            ++upMsFrames_;
        }
        drop(it->disjoint);
        drop(it->ts[0]);
        drop(it->ts[1]);
        it = upTimings_.erase(it);
    }
    up_motion_read(context);        // (0.9.20)
    up_watch_read(context, false);  // (0.9.21)
    up_tm_read(context, false);
}

void W0::up_gate_lines() {
    if (!settings_.checks || !upSettings_.on || !counts_.sceneFrames)
        return;  // (a session that drew no eye: Assetto Corsa's first session of a launch is observed only)
    const bool live = upStarted_ || (upLive_ && upTried_ && upOff_.empty());
    const std::string off =
        upLive_ ? (upOff_.empty() ? "the service never started (no scene seen)" : upOff_) : up_off_why();
    bool pass = false;
    UpInputsGate in = upIn_;
    in.live = live;
    in.off = off;
    // The fg-vectors check's strict fit by class (it runs on the upscaler's own vectors of eye 0 while upscaling).
    const FgenFitTally& t = fgenGate_.fit;
    if (t.reads) {
        const double world = fgen_pct(t.worldFit, t.worldJudged), cockpit = fgen_pct(t.cockpitFit, t.cockpitJudged);
        in.fit =
            printf_string("world %.1f/%llu cockpit %.1f/%llu", world, static_cast<unsigned long long>(t.worldJudged),
                          cockpit, static_cast<unsigned long long>(t.cockpitJudged));
        in.fitPass = t.worldJudged >= kFgenWorldMin && world >= kFgenFitPass && t.cockpitJudged >= kFgenCockpitMin &&
                     cockpit >= kFgenFitPass;
    }
    up_log(up_gate_inputs(in, pass) + printf_string(" [session %u]", sessions_));
    up_log(up_gate_inputs_control(in, pass));
    up_log(up_gate_dlaa(upT_, upMs_, upMsFrames_, live, off, pass) + printf_string(" [session %u]", sessions_));
    up_log(up_gate_focus(upT_, upModes_, live, off, pass) + printf_string(" [session %u]", sessions_));
    up_log(up_gate_fsr(upT_, live, pass) + printf_string(" [session %u]", sessions_));
    up_log(up_gate_switch(upSwT_, live, pass) + printf_string(" [session %u]", sessions_));
    up_log(up_gate_steady(upSteady_, live, pass) + printf_string(" [session %u]", sessions_));
    up_log(up_gate_steady_control(upSteadyCtl_, upSettings_.selftest, upSelftest_, pass));
}

}  // namespace acmod
