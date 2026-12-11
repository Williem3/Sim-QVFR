// ACC's API route (api_focus.h): its public entry points: config, start, frame end, stop, setters, totals.

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdint>

#include "dev_build.h"
#include "games/acc/focus_dlaa.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/api_focus_trace.h"
#include "engine/gpu_marks.h"
#include "games/acc/api_focus/atlas.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/cut.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/cut_draw.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_census.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr.h"
#include "games/acc/api_focus/mvr_probes.h"
#include "games/acc/api_focus/observers.h"
#include "games/acc/api_focus/pass_compare.h"
#include "games/acc/api_focus/room.h"
#include "games/acc/api_focus/rt_cpu_logs.h"
#include "games/acc/api_focus/shader_diag.h"
#include "games/acc/api_focus/shader_variants.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

void api_focus_set_room(double scale) {
    std::lock_guard guard(mutex);
    roomScale = std::max(1.0, scale);
}

void api_focus_set_room_no_dlss(bool on) {
    std::lock_guard guard(mutex);
    roomNoDlss = on;
}

void api_focus_set_cut(double scale) {
    std::lock_guard guard(mutex);
    if (std::fabs(scale - wantCut) > 1e-4)
        simqvfr::logf("acc api focus: the periphery asked at %.0f%% of the launch size", scale * 100);
    wantCut = scale;
}

int api_focus_multi_view_way() { return multiViewWay.load(std::memory_order_relaxed); }

void api_focus_set_dlss(int focusScalePercent, int preset) {
    std::lock_guard guard(mutex);
    if (focusScalePercent != wantScale || preset != wantPreset)
        simqvfr::logf("acc api focus: the focus views' DLSS asked: mode %d%%, preset %d", focusScalePercent, preset);
    wantScale = focusScalePercent;
    wantPreset = preset;
}

void api_focus_set_layout(int width, int height, double boxX, double boxY) {
    std::lock_guard guard(mutex);
    if (width == wantFocus[0] && height == wantFocus[1] && std::clamp(boxX, 0.05, 1.0) == wantBox[0] &&
        std::clamp(boxY, 0.05, 1.0) == wantBox[1])
        return;  // as asked before
    wantFocus[0] = width;
    wantFocus[1] = height;
    wantBox[0] = std::clamp(boxX, 0.05, 1.0);
    wantBox[1] = std::clamp(boxY, 0.05, 1.0);
    layoutWanted = true;
}

void api_focus_cell(int (&c)[2]) {
    std::lock_guard guard(mutex);
    c[0] = cell[0];
    c[1] = cell[1];
}

bool api_focus_record(simqvfr::Views4Frame& out) {
    std::lock_guard guard(mutex);
    if (!haveRecord || focusComposeOff)
        return false;
    out = record;
    return true;
}

ApiFocusConfig api_focus_config(const wchar_t* ini) {
    ApiFocusConfig c;
    if (!ini)
        return c;
    c.on = GetPrivateProfileIntW(L"experiment", L"acc_api_focus", 1, ini) != 0;  // ACC's QVFR since 2026-11-26
    c.base = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_base", 1, ini) != 0;
    c.after = c.base && GetPrivateProfileIntW(L"experiment", L"acc_api_focus_after", 1, ini) != 0;
    c.eyeCensus = GetPrivateProfileIntW(L"experiment", L"acc_api_eye_census", 1, ini) != 0;
    c.eyePasses = c.after && GetPrivateProfileIntW(L"experiment", L"acc_api_focus_eye", 1, ini) != 0;
    c.dlaa = c.eyePasses && GetPrivateProfileIntW(L"experiment", L"acc_api_focus_dlaa", 1, ini) != 0;
    c.tone = c.dlaa && GetPrivateProfileIntW(L"experiment", L"acc_api_focus_tone", 1, ini) != 0;
    // Development builds keep the shaders' code by default: the dump key writes the marked passes' disassembly.
    c.shaders = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_shaders", simqvfr::kDevBuild ? 1 : 0, ini) != 0;
    c.censusFrame = GetPrivateProfileIntW(L"experiment", L"acc_api_census_frame", 0, ini);
    c.maskEyeLayout = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_mask_eye", 1, ini) != 0;
    c.lightEyeLayout = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_light_eye", 1, ini) != 0;
    c.lightEyeMarch = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_light_eye_march", 1, ini) != 0;
    c.traceInEye = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_trace_eye", 1, ini) != 0;
    c.traceUpscale = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_trace_upscale", 1, ini) != 0;
    // Off since 2026-11-26: the hybrid's own trace over the eye's image left the focus views' reflections at 40-45% of
    // the eye's in every MVR dump (both eyes); the eye's image alone matches it (98-99% of points, the same brightness).
    c.traceHybrid = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_trace_hybrid", 0, ini) != 0;
    c.hybridGameFilter = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_hybrid_game_filter", 1, ini) != 0;
    c.reflectionBlur = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_reflection_blur", 6, ini);
    c.bloomUpscale = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_bloom_upscale", 1, ini) != 0;
    c.filterFromTrace = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_filter_from_trace", 0, ini) != 0;
    c.upscaleByDepth = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_upscale_depth", 1, ini) != 0;
    c.aoUpscale = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_ao_upscale", 1, ini) != 0;
    c.toneEyeScreen = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_tone_eye_screen", 1, ini) != 0;
    c.boxMatrices = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_box_matrices", 1, ini) != 0;
    c.gaze = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_gaze", 1, ini) != 0;
    c.gazeSweep = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_gaze_sweep", 0, ini) != 0;
    c.compose = c.tone && GetPrivateProfileIntW(L"experiment", L"acc_api_focus_compose", 1, ini) != 0;
    c.feather = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_api_focus_feather", 4, ini)), 0, 40) / 100.0;
    c.outline = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_outline", 0, ini) != 0;
    c.box = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_api_focus_box", 30, ini)), 5, 100) / 100.0;
    c.boxY = c.box;
    c.density =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_api_focus_density", 150, ini)), 25, 400) / 100.0;
    c.gateFirst = GetPrivateProfileIntW(L"experiment", L"acc_api_gate_first", 300, ini);
    c.gateEvery = std::max(1u, static_cast<unsigned>(GetPrivateProfileIntW(L"experiment", L"acc_api_gate_every", 90, ini)));
    c.gateSamples = GetPrivateProfileIntW(L"experiment", L"acc_api_gate_samples", 8, ini);
    c.gpuTimingEvery = GetPrivateProfileIntW(L"experiment", L"acc_api_gpu_timing", 8, ini);
    c.gpuMarks = GetPrivateProfileIntW(L"experiment", L"acc_gpu_marks", 0, ini) != 0;
    c.fixation = GetPrivateProfileIntW(L"experiment", L"acc_fixation", 1, ini) != 0;
    c.gpuGame = GetPrivateProfileIntW(L"experiment", L"acc_api_gpu_game", 0, ini) != 0;
    cutFogOn = GetPrivateProfileIntW(L"experiment", L"acc_cut_fog", 1, ini) != 0;
    // The render thread's CPU cuts (rt_cpu.h; each draws the same images) and their hands-free A/B
    rtMemoOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_cb_memo", 1, ini) != 0;
    rtAgeOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_cache_age", 1, ini) != 0;
    rtStateOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_cached_state", 1, ini) != 0;
    rtBigOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_cache_size", 1, ini) != 0;
    rtPrefilterOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_scan_prefilter", 1, ini) != 0;
    rtSlotKeepOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_slot_keep", 1, ini) != 0;
    rtSlotCheck = GetPrivateProfileIntW(L"experiment", L"acc_rt_slot_check", 0, ini) != 0;
    rtLayoutOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_layout_ops", 1, ini) != 0;
    rtBufInfoOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_buffer_info", 1, ini) != 0;
    rtMvrPlanOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_mvr_plan", 1, ini) != 0;
    rtMvrStickyOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_mvr_sticky", 1, ini) != 0;
    rtUploadReuseOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_upload_reuse", 1, ini) != 0;
    rtRecordLeanOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_record_lean", 1, ini) != 0;
    rtCheck = GetPrivateProfileIntW(L"experiment", L"acc_rt_check", 0, ini) != 0;
    rtSrvExactOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_srv_exact", 1, ini) != 0;
    // (default 0: the 2026-11-15 probe runs found UE makes its device before xrCreateInstance, so the hook can't catch
    // it, and a device-creation hook then caught the runtime's own device and Pimax's runtime crashed; kept for a
    // run on another runtime only)
    lateTwinsOn = GetPrivateProfileIntW(L"experiment", L"acc_mvr_late_twins", 0, ini) != 0 &&
                  GetPrivateProfileIntW(L"experiment", L"acc_d3d11_debug", 0, ini) == 0;  // (that one hooks it itself)
    rtAbMode = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_rt_ab", 0, ini)), 0, 4);
    // acc_rt_ab=4 (acccpu3b): round 5's machinery with one steady phase, every fix on ("plus state once"), so the gates,
    // census and pictures cover the whole session; its 10 s "phases" only pace the pictures
    rtSteady = rtAbMode == 4;
    if (rtSteady)
        rtAbMode = 3;
    rtAb = rtAbMode != 0;
    rtAbClock.phases = rtSteady ? 1 : rtAbMode == 1 || rtAbMode == 3 ? 3 : 2;
    rtAbClock.phaseMs = rtAbMode == 3 ? rt::kRound5PhaseMs : rt::AbClock::kPhaseMs;
    // Round 5 (each default on but upload_ring, left out of this build; the A/B acc_rt_ab=3 switches them by phase)
    rtClockLeanOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_clock_lean", 1, ini) != 0;
    rtDispatchCutOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_dispatch_cut", 1, ini) != 0;
    rtUploadRingOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_upload_ring", 0, ini) != 0;
    rtUploadTopupOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_upload_topup", 1, ini) != 0;
    rtLayoutFastOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_layout_fast", 1, ini) != 0;
    // accprof2's keys (each default 1; 0 the old way); the flat hash read once a process (its maps keep their entries)
    rtRoomInputsOnce = GetPrivateProfileIntW(L"experiment", L"acc_rt_room_inputs_once", 1, ini) != 0;
    rtBoundMirror = GetPrivateProfileIntW(L"experiment", L"acc_rt_bound_mirror", 1, ini) != 0;
    rtTrimsOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_trims", 1, ini) != 0;
    rtSlackOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_slack", 0, ini) != 0;
    slack = SlackCount{};
    rtBoundMirrorCheck = GetPrivateProfileIntW(L"experiment", L"acc_rt_bound_mirror_check", 0, ini) != 0;
    boundMirror = BoundTargets{};
    if (!rtFlatHashSet) {
        rtFlatHashSet = true;
        rtFlatHash = GetPrivateProfileIntW(L"experiment", L"acc_rt_flat_caches", 1, ini) != 0;
    }
    simqvfr::logf("experiment: acc render-thread accprof2: acc_rt_room_inputs_once=%d acc_rt_bound_mirror=%d "
                  "acc_rt_bound_mirror_check=%d acc_rt_flat_caches=%d (the last read once a process); accprof3: acc_rt_trims=%d acc_rt_slack=%d",
                  rtRoomInputsOnce ? 1 : 0, rtBoundMirror ? 1 : 0, rtBoundMirrorCheck ? 1 : 0, rtFlatHash.load() ? 1 : 0,
                  rtTrimsOn ? 1 : 0, rtSlackOn ? 1 : 0);
    rtSameFrameExactOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_same_frame_exact", 1, ini) != 0;
    rtExactOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_exact", 0, ini) != 0;
    rtMarkOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_mark", 0, ini) != 0;
    rtPhasePicturesOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_phase_pictures", 0, ini) != 0;
    rtFogKeepOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_fog_twin_keep", 1, ini) != 0;
    rtStateOnceOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_state_once", 1, ini) != 0;
    rtPictureFull = GetPrivateProfileIntW(L"experiment", L"acc_rt_picture_full", 0, ini) != 0;
    rtPhasePictureEvery = std::max(0, static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_rt_phase_picture_every", 0, ini)));
    rtPictureCap = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_rt_picture_cap", 40, ini)), 0, 400);
    rtLightCrops = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_rt_light_crops", 0, ini)), 0, 100);
    // acc_rt_light_crop_every N (acccpu3b, default 1): a crop at every Nth light gate, so they spread over the session
    rtLightCropEvery = std::max(1, static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_rt_light_crop_every", 1, ini)));
    rtLightTrail = GetPrivateProfileIntW(L"experiment", L"acc_rt_light_trail", 0, ini) != 0;
    rtLightTrailEvery = std::max(1, static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_rt_light_trail_every", 1, ini)));
    rtPictureScale = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_rt_picture_scale", 100, ini)), 10, 100);
    rtGateVramCap = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_rt_gate_vram_cap", 88, ini)), 0, 100);
    rtGateMaxMs = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_rt_gate_max_ms", 1000, ini)), 0, 60000);
    simqvfr::logf("experiment: acc gate load (acccpu3c): acc_rt_light_trail_every=%d acc_rt_picture_scale=%d "
                  "acc_rt_gate_vram_cap=%d acc_rt_gate_max_ms=%d (pictures never on a gate frame; crops numbered)",
                  rtLightTrailEvery, rtPictureScale, rtGateVramCap, rtGateMaxMs);
    rtCensusOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_census", 0, ini) != 0;
    simqvfr::logf("experiment: acc render-thread diagnostics (acccpu3): acc_rt_fog_twin_keep=%d (A/B: from \"plus fog "
                  "keep\") acc_rt_state_once=%d (A/B: in \"plus state once\") acc_rt_picture_full=%d acc_rt_phase_picture_every=%d acc_rt_picture_cap=%d acc_rt_light_crops=%d "
                  "acc_rt_light_trail=%d acc_rt_census=%d (the trail, the crops and the census on gate frames only)",
                  rtFogKeepOn ? 1 : 0, rtStateOnceOn ? 1 : 0, rtPictureFull ? 1 : 0, rtPhasePictureEvery, rtPictureCap, rtLightCrops,
                  rtLightTrail ? 1 : 0, rtCensusOn ? 1 : 0);
    simqvfr::logf("experiment: acc render-thread round 5: acc_rt_srv_exact=%d acc_rt_same_frame_exact=%d acc_rt_clock_lean=%d "
                  "acc_rt_dispatch_cut=%d acc_rt_upload_ring=%d (left out of this build: not used) acc_rt_upload_topup=%d "
                  "acc_rt_layout_fast=%d; acc_rt_exact=%d acc_rt_mark=%d acc_rt_phase_pictures=%d%s",
                  rtSrvExactOn ? 1 : 0, rtSameFrameExactOn ? 1 : 0, rtClockLeanOn ? 1 : 0, rtDispatchCutOn ? 1 : 0,
                  rtUploadRingOn ? 1 : 0, rtUploadTopupOn ? 1 : 0, rtLayoutFastOn ? 1 : 0, rtExactOn ? 1 : 0,
                  rtMarkOn ? 1 : 0, rtPhasePicturesOn ? 1 : 0,
                  rtAbMode == 3 ? "; acc_rt_ab=3: \"Round 5 (cut)\", \"plus fog keep\", \"plus state once\", 10 s each from the first "
                                  "frame with the scene, the first 10 frames after each switch left out" : "");
    simqvfr::logf("experiment: acc render-thread cuts: acc_rt_cb_memo=%d acc_rt_cache_age=%d acc_rt_cached_state=%d "
                  "acc_rt_cache_size=%d acc_rt_scan_prefilter=%d acc_rt_slot_keep=%d (acc_rt_slot_check=%d) "
                  "acc_rt_layout_ops=%d; round 4: acc_rt_buffer_info=%d acc_rt_mvr_plan=%d acc_rt_mvr_sticky=%d "
                  "acc_rt_upload_reuse=%d acc_rt_record_lean=%d (acc_rt_check=%d); acc_rt_ab=%d%s",
                  rtMemoOn ? 1 : 0, rtAgeOn ? 1 : 0, rtStateOn ? 1 : 0, rtBigOn ? 1 : 0, rtPrefilterOn ? 1 : 0,
                  rtSlotKeepOn ? 1 : 0, rtSlotCheck ? 1 : 0, rtLayoutOn ? 1 : 0, rtBufInfoOn ? 1 : 0,
                  rtMvrPlanOn ? 1 : 0, rtMvrStickyOn ? 1 : 0, rtUploadReuseOn ? 1 : 0, rtRecordLeanOn ? 1 : 0,
                  rtCheck ? 1 : 0, rtAbMode,
                  rtAbMode == 1   ? " (round 4's three phases, 30 s each from the first frame with the scene: \"Round 4 OFF\", "
                                    "\"Round 4 ON, MVR per draw\", \"Round 4 ON\"; rounds 1-3 on throughout; logged as \"acc rt ab\")"
                  : rtAbMode == 2 ? " (every cut on, then off, 30 s each from the first frame with the scene, logged as \"acc rt ab\")"
                                  : "");
    // Always on (MVR on an RTX 20 series or newer, SMVR elsewhere); [experiment] acc_mvr=0 turns it off (development)
    mvrOn = GetPrivateProfileIntW(L"experiment", L"acc_mvr", 1, ini) != 0;
    mvrForceSoftware = GetPrivateProfileIntW(L"experiment", L"acc_mvr_software", 0, ini) != 0;
    if (mvrOn)
        c.shaders = true;  // the vertex shaders' code kept at creation (their twins)
    c.gateImages = GetPrivateProfileIntW(L"experiment", L"acc_api_gate_images", 0, ini) != 0;
    c.batch = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_batch", 1, ini) != 0;
    c.abFrames = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_ab", 0, ini);
    c.abParts = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_ab_parts", 0, ini);
    // The settings resilience fixes (default 1; api_focus_trace.inl): scene colour by identity in R11G11B10 too, a 10-bit
    // final (tone) image; acc_settings_ab_seconds N flips both together every N seconds (0: never)
    c.sceneColourAnyFormat = GetPrivateProfileIntW(L"experiment", L"acc_scene_colour_any_format", 1, ini) != 0;
    c.toneAnyFinalFormat = GetPrivateProfileIntW(L"experiment", L"acc_tone_any_final_format", 1, ini) != 0;
    c.toneNoGapTarget = GetPrivateProfileIntW(L"experiment", L"acc_tone_no_gap_target", 1, ini) != 0;
    c.toneSingleClaim = GetPrivateProfileIntW(L"experiment", L"acc_tone_single_claim", 1, ini) != 0;
    // Phase 6 (default 0, flipped with the others): the cut rewrites the eye's normalised values (fixCutUv)
    // The settings resilience fixes, proven in the accset7 headset run (2026-12-02): every one ON by default; each key
    // stays as an off switch for debugging (=0), the A/B flips them only while the guided steps run. In one place:
    //   acc_scene_colour_any_format  scene colour known by identity in R11G11B10 too (Effects below Epic)
    //   acc_tone_any_final_format    a 10-bit final (tone) image composed into the atlas by a draw
    //   acc_tone_no_gap_target       ACC's final image two eyes wide with no gap (AA at TAA, FSR's output)
    //   acc_tone_single_claim        one eye-size tone pass per eye a frame (FSR's FXAA not taken for it)
    //   acc_room_no_dlss             (adapter.cpp) the layer's room without ACC's DLSS: MVR with DLSS off and with FSR
    //   acc_cut_uv_rewrite           the cut rewrites the eye's normalised values (FSR's upscale, the right eye's centre
    //                                and edges: the right eye dark, FSR's periphery missing)
    //   acc_mirror_stale_view        a View left only in the pixel stage of a depth-only draw into the eye depth isn't
    //                                another View's (ACC's mirror frames)
    //   acc_dlaa_output_format       our DLSS output in ACC's DLSS output's format (the focus area black at R11G11B10)
    c.cutUvRewrite = GetPrivateProfileIntW(L"experiment", L"acc_cut_uv_rewrite", 1, ini) != 0;
    c.mirrorStaleView = GetPrivateProfileIntW(L"experiment", L"acc_mirror_stale_view", 1, ini) != 0;
    c.dlaaOutputFormat = GetPrivateProfileIntW(L"experiment", L"acc_dlaa_output_format", 1, ini) != 0;
    // Phase 7 (P1): every [experiment] acc_* key as this process read it, and from which file (accset5: a key set in the
    // per-game copy, which a launch doesn't read for [experiment], never reached the game)
    {
        std::vector<wchar_t> section(32768);
        const DWORD n = GetPrivateProfileSectionW(L"experiment", section.data(), static_cast<DWORD>(section.size()), ini);
        std::string line;
        for (const wchar_t* k = section.data(); k < section.data() + n && *k; k += wcslen(k) + 1) {
            if (_wcsnicmp(k, L"acc_", 4) != 0)
                continue;
            for (const wchar_t* ch = k; *ch; ++ch)
                line += *ch < 128 ? static_cast<char>(*ch) : '?';
            line += ' ';
        }
        std::string path;
        for (const wchar_t* ch = ini; ch && *ch; ++ch)
            path += *ch < 128 ? static_cast<char>(*ch) : '?';
        simqvfr::logf("acc fixes loaded (from %s): %s", path.c_str(), line.empty() ? "(no acc_ key)" : line.c_str());
    }
    c.settingsAbSeconds =
        std::min(3600u, static_cast<unsigned>(GetPrivateProfileIntW(L"experiment", L"acc_settings_ab_seconds", 0, ini)));
    focus_trace::configure(ini);  // [experiment] acc_settings_trace (default 0): the settings resilience trace
    return c;
}

bool api_focus_start(ID3D11Device* d, const ApiFocusConfig& c) {
    if (!d)
        return false;
    ComPtr<ID3D11DeviceContext> ctx;
    d->GetImmediateContext(&ctx);
    ComPtr<ID3D11DeviceContext1> ctx1;
    if (!ctx || FAILED(ctx.As(&ctx1))) {
        simqvfr::log_line("acc api focus: no ID3D11DeviceContext1: off");
        return false;
    }
    {
        std::lock_guard guard(mutex);
        config = c;
        if (c.gpuMarks)
            simqvfr::gpu_marks::start(d, "acc gpu marks");  // (armed where the room fits, at the first composed frames
                                                            // and after each new focus size: the menus' frames aren't)
        device = d;
        context1 = ctx1;
#ifdef SIM_QVFR_MOD_BUILD
        fixationOn = c.fixation && fixation.start(sqvfr_shim::bound_host(), d, "acc fixation");
#else
        fixationOn = c.fixation && fixation.start(d, "acc fixation");
#endif
        fixationDepth.Reset();
        if (c.shaders)
            keep_shaders_of(d);
        if (c.gpuTimingEvery && !gpuTimer.start(d, c.gpuTimingEvery, 4096))
            simqvfr::log_line("acc api focus: GPU timing: the queries couldn't be made; no GPU times");
        fixSceneAny = c.sceneColourAnyFormat;
        fixToneAny = c.toneAnyFinalFormat;
        fixToneNoGap = c.toneNoGapTarget;
        fixToneSingle = c.toneSingleClaim;
        fixCutUv = c.cutUvRewrite;
        fixMirrorStale = c.mirrorStaleView;
        fixDlaaOutFormat = c.dlaaOutputFormat;
        roomEverFit = roomOffNotified = false;
        roomLostMs = -1;
        focus_trace::start();  // (with acc_settings_trace: the settings snapshot; acc_settings_ab_seconds' A/B)
    }
    hooks::Observers o;
    o.map = &on_map;
    o.unmap = &on_unmap;
    o.update = &on_update;
    o.draw_call_after = &on_draw_call;
    o.draw = &on_draw_before;
    o.draw_replace = &on_draw_replace;
    o.draw_after = &on_draw_after_cut;
    o.dispatch_replace = &on_dispatch_cut;
    o.dispatch_after = &on_dispatch_after_cut;
    o.clear_depth = &on_clear_depth;
    o.clear_target = &on_clear_target;
    o.dispatch = &on_dispatch;
    o.targets = &on_targets;
    o.map_before = &on_map_before;
    o.bind = &on_bind;
    o.viewports = &on_viewports_seen;
    o.scissors = &on_scissors_seen;
    if (rtMvrStickyOn || rtStateOnceOn)  // (a game's command list never runs under our MVR state or the cut's left)
        o.execute = &on_execute;
    using E = hooks::Entry;
    uint32_t wanted = 0;
    for (const E e : {E::kOMSetRenderTargets, E::kOMSetRenderTargetsAndUavs, E::kDrawIndexed, E::kDraw,
                      E::kDrawIndexedInstanced, E::kDrawInstanced, E::kMap, E::kUnmap,
                      E::kUpdateSubresource, E::kClearDepthStencilView, E::kClearRenderTargetView, E::kDispatch,
                      E::kDispatchIndirect, E::kRSSetViewports, E::kRSSetScissorRects, E::kVSSetConstantBuffers,
                      E::kVSSetConstantBuffers1, E::kPSSetConstantBuffers, E::kPSSetConstantBuffers1,
                      E::kCSSetConstantBuffers, E::kCSSetConstantBuffers1, E::kPSSetShaderResources, E::kClearState})
        wanted |= 1u << e;
    // acc_rt_mvr_sticky: the draws round 3 never observed (indirect, DrawAuto) and command lists, observed only to put
    // the MVR state back before them (unobserved_draw: nothing else of ours runs for them)
    if (rtMvrStickyOn || rtStateOnceOn)  // (acc_rt_state_once: the same, for the cut's state left)
        for (const E e : {E::kDrawIndexedInstancedIndirect, E::kDrawInstancedIndirect, E::kDrawAuto, E::kExecuteCommandList})
            wanted |= 1u << e;
    if (!hooks::install(ctx.Get(), wanted, o)) {
        simqvfr::log_line("acc api focus: the immediate context's hooks NOT installed: off");
        return false;
    }
    {  // accprof3: whether the driver records command lists itself and creates in parallel (the off-thread recorder's
       // question: a deferred context's recording is real work on its own thread only with DriverCommandLists)
        D3D11_FEATURE_DATA_THREADING th{};
        const HRESULT hr = device ? device->CheckFeatureSupport(D3D11_FEATURE_THREADING, &th, sizeof(th)) : E_POINTER;
        simqvfr::logf("acc api focus: D3D11 threading: DriverConcurrentCreates %d, DriverCommandLists %d%s",
                      SUCCEEDED(hr) && th.DriverConcurrentCreates ? 1 : 0, SUCCEEDED(hr) && th.DriverCommandLists ? 1 : 0,
                      SUCCEEDED(hr) ? "" : " (not answered)");
    }
    // (dump_acc_eval read ACC's DLSS images back inside its evaluation and hung ACC, 2026-11-24 17:48: replaced by
    // periphery_dlaa_capture_arm, which copies there and reads them evaluations later)
    if constexpr (simqvfr::kDevBuild)
        periphery_dlaa_set_watch(&trace_watch);
    // (D3D11's multithread protection was tried here for the track-load crashes, 2026-11-24 3da08a1: our observers'
    // CPU went about three times up with it, every call locking; removed.)
    simqvfr::logf("acc api focus: on (R1, log only: the two-eye depth prepass%s drawn again for the focus views); box "
                  "%.0f%%, density %.0f%%; gates from frame %u every %u, %u samples",
                  c.eyePasses ? ", base pass, velocity, translucency and the per-eye passes"
                  : c.after   ? ", base pass, velocity and translucency"
                  : c.base    ? " and base pass"
                              : "", c.box * 100, c.density * 100, c.gateFirst, c.gateEvery, c.gateSamples);
    return true;
}

void api_focus_frame_end() {
    if (!hooks::installed())
        return;
    hooks::rescan();
    std::lock_guard guard(mutex);
    sticky_flush(kStickyFrameEnd);  // (acc_rt_mvr_sticky: never left past the game's frame)
    state_put_back(kSoFrameEnd);    // (acc_rt_state_once: as the sticky MVR's)
    early_device_unhook();          // (acc_mvr_late_twins: the game's device is the session's by now)
    {
        hooks::Bypass through;
        end_game_piece(context1.Get());  // (a clear's piece ends before the layer's own work at the frame's end)
        simqvfr::gpu_marks::frame_end(context1.Get(), fs.frame);
        fixation_request();
        pool_reuse_checks();  // (acc_rt_check: refilled pool buffers read back)
    }
    if constexpr (simqvfr::kDevBuild) {
        const double now = qpc_ms();
        FrameNote& n = frameNotes[frameNoteCount++ % 240];
        const uint64_t seq = periphery_dlaa_sequence();
        n = FrameNote{fs.frame, fs.prepass, fs.base, fs.eyeDraws, fs.eyeDispatches, seq - frameNoteSeq,
                      gameDrawsNow, gamePairDrawsNow, noteBatched, noteFallback, noteNoView, noteNoTwin,
                      noteOtherDepth, noteMask, noteLights, note36, note36Box, noteMaskClear, noteLightCbs,
                      noteClearsNoTwin, noteClearsReplayed,
                      toneMade[0] == fs.frame, toneMade[1] == fs.frame, fs.dlaaDone, haveRecord,
                      frameNoteLast > 0 ? now - frameNoteLast : 0};
        gameDrawsNow = gamePairDrawsNow = 0;
        noteBatched = noteFallback = noteNoView = noteNoTwin = noteOtherDepth = noteMask = 0;
        noteLights = note36 = note36Box = noteMaskClear = noteLightCbs = 0;
        noteClearsNoTwin = noteClearsReplayed = 0;
        frameNoteSeq = seq;
        frameNoteLast = now;
        note_prepass_frame(fs.frame);
    }
    {  // the overlay's badge: how this frame drew the focus views (api_focus_multi_view_way)
        static unsigned long long mvrDrawsSeen = 0;
        const unsigned long long drawn = mvrDraws >= mvrDrawsSeen ? mvrDraws - mvrDrawsSeen : mvrDraws;
        mvrDrawsSeen = mvrDraws;
        multiViewWay.store(!mvrActive ? 0 : drawn ? (mvrInstancing ? 2 : 1) : 3, std::memory_order_relaxed);
    }
    if constexpr (simqvfr::kDevBuild) {  // a diagnostic hotkey: never in a player's build (dev_build.h)
        const bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                          (GetAsyncKeyState('D') & 0x8000);
        if (down && !dumpKeyDown && !dumpArmed && dumpsTaken < 20) {
            dumpArmed = true;
            ++dumpsTaken;
            std::thread([] { Beep(1760, 120); }).detach();  // heard: the dump is taken
            print_frame_notes();
            ring_write();
            periphery_dlaa_capture_arm();  // ACC's DLSS inputs and outputs, now and ~240 frames on
            if (cutScale < 0.999 && cutW > 16) {  // and the cut's census (above census_frame)
                const uint64_t f = frame.load(std::memory_order_relaxed);
                cutCensusAt[0] = f + 4;
                cutCensusAt[1] = f + 8;
            } else if constexpr (simqvfr::kDevBuild) {  // without the cut: one census and trace of a normal frame
                cutCensusAt[0] = 0;
                cutCensusAt[1] = frame.load(std::memory_order_relaxed) + 8;
            }
        }
        dumpKeyDown = down;
        // Ctrl+Alt+1 / 2 / 3: the AO resample, the reflections' resample, the filter from the unfiltered tracing image,
        // each flipped while looking (which of them carries an artefact).
        static bool extraDown[7] = {false, false, false, false, false, false, false};
        for (int k = 0; k < 7; ++k) {  // Ctrl+Alt+4 to 9 and 0 (above)
            const int digit = k < 6 ? '4' + k : '0';
            const int pad = k < 6 ? VK_NUMPAD4 + k : VK_NUMPAD0;
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              ((GetAsyncKeyState(digit) & 0x8000) || (GetAsyncKeyState(pad) & 0x8000));
            if (held && !extraDown[k] && k == 4) {  // 8: the focus views composed or not, their work running
                focusComposeOff = !focusComposeOff;
                simqvfr::logf("acc api focus: switch 8 (frame %llu): the focus views' work running, the eyes composed "
                              "alone: %s", static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                              focusComposeOff ? "ON" : "off");
                const int tone = focusComposeOff ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            if (held && !extraDown[k] && k >= 5) {  // 9, 0: one part of the focus work left out (again: none)
                const int part = k - 4;  // 9: the two-eye redraws, 0: the per-eye passes
                abForce = abForce == part ? 0 : part;
                simqvfr::logf("acc api focus: switch %c (frame %llu): the focus views' %s left out: %s", digit,
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                              part == 1 ? "two-eye redraws" : part == 2 ? "per-eye passes" : "post chain",
                              abForce == part ? "ON" : "off");
                const int tone = abForce == part ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            if (held && !extraDown[k] && k < 4) {
                bool& v = k == 0 ? cutLegacy : k == 1 ? cutHeldOff : k == 2 ? toneVignetteFix : focusAllOff;
                v = !v;
                simqvfr::logf("acc api focus: switch %d (frame %llu): %s %s", 4 + k,
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                              k == 0 ? "the cut's per-draw path as before (state read back each draw):"
                              : k == 1 ? "the cut held off:"
                              : k == 2 ? "the tone pass's vignette set for the focus view:"
                              : k == 3 ? "the focus views' work all left out:"
                                       : "the focus views' work all left out:",
                              v ? "ON" : "off");
                const int tone = v ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            extraDown[k] = held;
        }
        {  // Ctrl+Alt+G: the focus views' light grid made again at every use (the A/B above gridEveryUse)
            static bool gDown = false;
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              (GetAsyncKeyState('G') & 0x8000);
            if (held && !gDown) {
                gridEveryUse = !gridEveryUse;
                simqvfr::logf("acc api focus: switch G (frame %llu): the focus views' light grid made again at every use: %s",
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                              gridEveryUse ? "ON" : "off");
                const int tone = gridEveryUse ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            gDown = held;
        }
        {  // Ctrl+Alt+R: the tracing pass recognised by the HZB alone (traceNoTall)
            static bool tDown = false;
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              (GetAsyncKeyState('R') & 0x8000);
            if (held && !tDown) {
                traceNoTall = !traceNoTall;
                simqvfr::logf("acc api focus: switch R (frame %llu): the reflections' tracing pass recognised by the HZB "
                              "alone: %s", static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                              traceNoTall ? "ON" : "off");
                const int tone = traceNoTall ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            tDown = held;
        }
        {  // Ctrl+Alt+Y: the two-eye draws' light grids made the focus views' (pairGridOn) on / off
            static bool yDown = false;
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              (GetAsyncKeyState('Y') & 0x8000);
            if (held && !yDown) {
                pairGridOn = !pairGridOn;
                simqvfr::logf("acc api focus: switch Y (frame %llu): the two-eye draws' light grids the focus views': %s "
                              "(%llu grid buffers given so far)", static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                              pairGridOn ? "ON" : "off", pairGridSwaps);
                const int tone = pairGridOn ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            yDown = held;
        }
        {  // Ctrl+Alt+U: the contact-shadow march through the game's View instead of the eye as drawn (eyeDrawnViewOn)
            static bool uDown = false;
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              (GetAsyncKeyState('U') & 0x8000);
            if (held && !uDown) {
                eyeDrawnViewOn = !eyeDrawnViewOn;
                simqvfr::logf("acc api focus: switch U (frame %llu): the contact-shadow march through the eye as drawn: %s",
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                              eyeDrawnViewOn ? "ON" : "off (the game's View)");
                const int tone = eyeDrawnViewOn ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            uDown = held;
        }
        {  // Ctrl+Alt+O: the glass's reflection trace over the eye's image (glass_twin) on / off
            static bool oDown = false;
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              (GetAsyncKeyState('O') & 0x8000);
            if (held && !oDown) {
                glassTraceOn = !glassTraceOn;
                std::string why;
                for (const auto& [reason, n] : glassRefusals)
                    why += (why.empty() ? "" : ", ") + std::to_string(n) + " " + reason;
                simqvfr::logf("acc api focus: switch O (frame %llu): the glass's reflection trace over the eye's image: %s "
                              "(%u twins, %llu draws; refused: %s)",
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), glassTraceOn ? "ON" : "off",
                              glassTwinsMade, glassDraws, why.empty() ? "none" : why.c_str());
                const int tone = glassTraceOn ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            oDown = held;
        }
        {  // Ctrl+Alt+B: the translucency parameters of two-eye draws (pair_params_cb) on / off
            static bool tDown = false;
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              (GetAsyncKeyState('B') & 0x8000);
            if (held && !tDown) {
                pairParamsOn = !pairParamsOn;
                highSrvTwins = pairParamsOn;
                for (auto& m : pairParams)
                    m.clear();
                simqvfr::logf("acc api focus: switch B (frame %llu): two-eye draws' translucency parameters converted: %s "
                              "(swaps so far: focus pair %llu, cut %llu; inputs past t23 %llu; glass history %llu, from the focus DLSS output %llu)",
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), pairParamsOn ? "ON" : "off",
                              pairParamsSwaps[0], pairParamsSwaps[1], highSrvSwaps, pairHistoryUses, postHistoryUses);
                const int tone = pairParamsOn ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            tDown = held;
        }
        {  // Ctrl+Alt+P: MVR's focus pixels at the eye's screen position (posRemapOn) on / off
            static bool pDown = false;
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              (GetAsyncKeyState('P') & 0x8000);
            if (held && !pDown) {
                posRemapOn = !posRemapOn;
                mvr_plan_stale();
                simqvfr::logf("acc api focus: switch P (frame %llu): MVR's focus pixels at the eye's screen position: %s",
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), posRemapOn ? "ON" : "off");
                const int tone = posRemapOn ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            pDown = held;
        }
        {  // Ctrl+Alt+J / Ctrl+Alt+H: the eye-layout View's jitter as drawn; the contact-shadow march twin
            static bool jDown = false, hDown = false;
            const bool ctrlAlt = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000);
            const bool jHeld = ctrlAlt && (GetAsyncKeyState('J') & 0x8000), hHeld = ctrlAlt && (GetAsyncKeyState('H') & 0x8000);
            if (jHeld && !jDown) {
                eyeLayoutJitterDrawn = !eyeLayoutJitterDrawn;
                eyeLayoutViews.clear();  // made again with the switch
                simqvfr::logf("acc api focus: switch J (frame %llu): the eye-layout View's jitter as the eye is drawn: %s",
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                              eyeLayoutJitterDrawn ? "ON" : "off");
                const int tone = eyeLayoutJitterDrawn ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            if (hHeld && !hDown) {
                config.lightEyeMarch = !config.lightEyeMarch;
                simqvfr::logf("acc api focus: switch H (frame %llu): the contact-shadow march over the eye's depth: %s",
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                              config.lightEyeMarch ? "ON" : "off");
                const int tone = config.lightEyeMarch ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            jDown = jHeld;
            hDown = hHeld;
        }
        {  // Ctrl+Alt+M: NVIDIA's multi-view rendering on / off (from the next frame): the focus views' A/B
            static bool mDown = false;
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              (GetAsyncKeyState('M') & 0x8000);
            if (held && !mDown) {
                mvrOn = !mvrOn;
                simqvfr::logf("acc api focus: switch M (frame %llu): NVIDIA's multi-view rendering %s",
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), mvrOn ? "ON" : "off");
                const int tone = mvrOn ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            mDown = held;
        }
        static bool switchDown[3] = {false, false, false};
        for (int k = 0; k < 3; ++k) {
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              ((GetAsyncKeyState('1' + k) & 0x8000) || (GetAsyncKeyState(VK_NUMPAD1 + k) & 0x8000));
            if (held && !switchDown[k]) {
                flip_switch(k + 1);
                // Heard in the headset's audio or the speakers: a high tone for on (3: unfiltered), a low one for off.
                // 2: three states, by pitch (high the hybrid, middle the eye's image alone, low traced again).
                const bool hybridNow = config.traceUpscale && config.traceHybrid;
                const int tone = k == 1   ? (!config.traceUpscale ? 440 : config.traceHybrid ? 1320 : 880)
                                 : k == 2 && hybridNow ? (config.hybridGameFilter ? 1760 : config.reflectionBlur == 0 ? 440
                                                          : config.reflectionBlur < 12 ? 880 : 1320)
                                 : (k == 0 ? config.aoUpscale : config.filterFromTrace) ? 1320 : 440;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            switchDown[k] = held;
        }
    }
    if (batch.draws) {
        hooks::Bypass through;  // our call on the game's thread, outside an observer
        flush_batch(5);
    }
    focus_trace::frame_end();  // the fixes' A/B; the settings trace: the ledger, the settings' poll, captures, Ctrl+Alt+K
    ++totals.frames;
    ++windowFrames;
    if (fs.frame == frame.load()) {
        windowPrepass += fs.prepass;
        windowBase += fs.base;
        windowVelocity += fs.velocity;
        windowTranslucent += fs.translucent;
        windowEyeDraws += fs.eyeDraws;
        windowEyeDispatches += fs.eyeDispatches;
        windowMs += fs.ms;
    }
    if (census.frame == frame.load())
        census_write();
    trace_write();
    {  // A/B and the clean CPU numbers: frames without a gate or a census, by group
        const double now = qpc_ms();
        const double cpu = windowObserverMs + windowMapMs;
        if (fs.frame == frame.load() && abLastFrameEnd > 0 && fs.abGroup >= 0 && !fs.gateDue && !censusNow) {
            const int g = fs.abGroup;
            abCpuMs[g] += cpu - abFrameCpuStart;
            abWallMs[g] += now - abLastFrameEnd;
            ++abFrames[g];
            if (fs.abWindow != abWindow) {
                ab_window_done();
                abWindow = fs.abWindow;
                abWindowSkip = fs.abSkip;
                abWindowMs = 0;
                abWindowN = 0;
            }
            abWindowMs += now - abLastFrameEnd;
            ++abWindowN;
        }
        abLastFrameEnd = now;
        abFrameCpuStart = cpu;
    }
    rt_frame_end();

    frame.fetch_add(1);
    if (windowFrames >= 900) {
        log_vram("now");
        rt_window_log(static_cast<double>(windowFrames));
        {  // accprof2's keys at work this window
            static uint64_t seen[8] = {};
            const uint64_t now[8] = {roomInputsLooked, roomInputsSkipped, edgeRejected, edgeTried,
                                     boundMirrorUses, boundMirrorReads, boundMirrorChecked, boundMirrorDiffer};
            double d[8];
            for (int k = 0; k < 8; ++k) {
                d[k] = static_cast<double>(now[k] - seen[k]) / static_cast<double>(windowFrames);
                seen[k] = now[k];
            }
            simqvfr::logf("acc rt accprof2: a frame: room_inputs looked at %.1f views, %.1f skipped (seen this frame); "
                          "cut_edge_rect %.1f refused at once, %.1f tried; the bound targets kept %.1f draws, read back %.1f%s",
                          d[0], d[1], d[2], d[3], d[4], d[5],
                          rtBoundMirrorCheck ? (std::string("; checked ") + std::to_string(now[6] - 0) + " since the start, " +
                                                std::to_string(now[7]) + " differ").c_str() : "");
        }
        if (rtSlackOn) {  // acc_rt_slack: the window's redraws and their time to the flush
            const double n = static_cast<double>(windowFrames);
            std::string line = "acc rt slack: a frame";
            for (int k = 0; k < 2; ++k) {
                const uint64_t* h = slack.hist[k];
                const double all = static_cast<double>(h[0] + h[1] + h[2] + h[3]);
                char b[256];
                std::snprintf(b, sizeof(b), "; %s %.1f queued, to the flush: < 20 us %.0f%%, 20-100 us %.0f%%, 100 us-1 ms %.0f%%, "
                              "> 1 ms %.0f%% (by the flush's reason:", k ? "two-eye draws recorded" : "per-eye redraws",
                              static_cast<double>(slack.queued[k]) / n, all ? 100 * h[0] / all : 0.0, all ? 100 * h[1] / all : 0.0,
                              all ? 100 * h[2] / all : 0.0, all ? 100 * h[3] / all : 0.0);
                line += b;
                for (int w = 0; w < 8; ++w)
                    if (slack.byWhy[k][w]) {
                        std::snprintf(b, sizeof(b), " %s %.1f", kFlushWhy[w], static_cast<double>(slack.byWhy[k][w]) / n);
                        line += b;
                    }
                line += ")";
            }
            char b[64];
            std::snprintf(b, sizeof(b), "; flushes %.1f a frame", static_cast<double>(slack.flushes) / n);
            simqvfr::log_line((line + b).c_str());
            for (int k = 0; k < 2; ++k) {
                std::fill(std::begin(slack.hist[k]), std::end(slack.hist[k]), 0);
                std::fill(std::begin(slack.byWhy[k]), std::end(slack.byWhy[k]), 0);
                slack.queued[k] = 0;
            }
            slack.flushes = 0;
        }
        if (cutDraws || cutDispatches)
            simqvfr::logf("acc api focus: the cut (%dx%d): %llu draws and %llu dispatches of ACC's drawn in the eyes' corner "
                          "over %u frames, the cut's own hooks %.3f ms a frame; since the start %llu ambiguous values "
                          "kept as the targets' (their partner was), %llu last-frame rules kept",
                          cutW, cutH, cutDraws, cutDispatches, windowFrames, cutHookMs / std::max(1.0, static_cast<double>(windowFrames)),
                          static_cast<unsigned long long>(totals.cutBufferKept),
                          static_cast<unsigned long long>(totals.cutRulesKept));
        if (totals.roundPairsMapped)
            simqvfr::logf("acc api focus: %llu eye float2s with one value too round to map alone mapped as pairs since "
                          "the start (the room's UV scales at 0.5 / 0.25)",
                          static_cast<unsigned long long>(totals.roundPairsMapped));
        mvr_census_log();
        if (mvrOn && (mvrDraws || mvrNoTwin))
            simqvfr::logf("acc api focus: MVR: %llu two-eye draws drawn with their focus views (%.1f a frame); %llu without a "
                          "twin (%llu shaders without code, %llu refused); left to the room's redraws: %llu tessellated, %llu "
                          "with a geometry shader", mvrDraws, mvrDraws / std::max(1.0, static_cast<double>(windowFrames)),
                          mvrNoTwin, mvrNoCode, mvrRefused, mvrTessellated, mvrGeometry);
        if (mvrOn && mvrInstancing)
            simqvfr::logf("acc api focus: SMVR (instancing): %llu draws doubled; %llu left to the redraws (an input layout "
                          "with per-instance data made before the session), %llu layout twins made",
                          smvrDraws, smvrNoLayout, smvrLayoutTwins);
        smvrDraws = smvrNoLayout = 0;
        mvrTessellated = mvrGeometry = 0;
        if (bboxDraws)
            simqvfr::logf("acc api focus: MVR raster probe: %u draws replayed, %u with view 1 misplaced", bboxDraws, bboxUnzoomed);
        if (mvrOn || roomRedraws)
            simqvfr::logf("acc api focus: MVR's room: %llu prepass/base draws redrawn into it (no twin), %llu targets copied "
                          "into the twins, %llu depth copies, %llu inputs copied into it (%.1f / %.1f / %.1f / %.1f a frame)",
                          roomRedraws, roomCopies, roomDepthCopies, roomInputCopies,
                          roomRedraws / std::max(1.0, static_cast<double>(windowFrames)), roomCopies / std::max(1.0, static_cast<double>(windowFrames)),
                          roomDepthCopies / std::max(1.0, static_cast<double>(windowFrames)), roomInputCopies / std::max(1.0, static_cast<double>(windowFrames)));
        roomRedraws = roomCopies = roomDepthCopies = roomInputCopies = 0;
        mvrDraws = mvrNoTwin = 0;
        if (cutFastDraws || cutLegacyDraws)
            simqvfr::logf("acc api focus: the cut's per-draw cost: bound state %.3f ms a frame over %llu draws (%.2f us a draw; "
                          "%llu slot copies worked out, %llu slots set; bindings checked %llu times, %llu differed), read back each draw %.3f ms a frame over %llu "
                          "draws (%.2f us a draw)",
                          cutFastMs / std::max(1.0, static_cast<double>(windowFrames)), static_cast<unsigned long long>(cutFastDraws),
                          cutFastDraws ? cutFastMs * 1000 / cutFastDraws : 0.0,
                          static_cast<unsigned long long>(cutSlotsWorked), static_cast<unsigned long long>(cutSlotsSet),
                          static_cast<unsigned long long>(cutChecked), static_cast<unsigned long long>(cutCheckMismatches),
                          cutLegacyMs / std::max(1.0, static_cast<double>(windowFrames)), static_cast<unsigned long long>(cutLegacyDraws),
                          cutLegacyDraws ? cutLegacyMs * 1000 / cutLegacyDraws : 0.0);
        cutFastMs = cutLegacyMs = 0;
        cutFastDraws = cutLegacyDraws = cutSlotsWorked = cutSlotsSet = 0;
        cutDraws = cutDispatches = 0;
        cutHookMs = 0;
        const double n = static_cast<double>(windowFrames);
        // Once, on track: what of ACC's frame was recognised (its fingerprints: no address is read), so a log after an ACC
        // update shows at a glance whether every piece still matches. "no" lines name what fell back.
        static bool fingerprintsLogged = false;
        static int fingerprintWindows = 0;
        if (!fingerprintsLogged && fs.base > 0 && ++fingerprintWindows >= 2) {  // (the second window on track)
            fingerprintsLogged = true;
            const auto yn = [](bool v) { return v ? "yes" : "NO"; };
            simqvfr::logf("acc fingerprints: eye Views %s; tone pass %s (%llu drawn again); light grid %s (%llu focus grids); "
                          "fog factors %s; reflections' tracing pass %s (%llu resampled); contact-shadow march %s (%llu); "
                          "MVR %s (%llu draws with their focus views, %llu without a twin); leaf-edge twins %u, position "
                          "twins %u",
                          yn(eyes[0].valid && eyes[1].valid), yn(totals.toneReissued > 0),
                          static_cast<unsigned long long>(totals.toneReissued), yn(totals.gridRemaps > 0),
                          static_cast<unsigned long long>(totals.gridRemaps), yn(fogFactorIndex >= 0),
                          yn(totals.traceResamples > 0), static_cast<unsigned long long>(totals.traceResamples),
                          yn(totals.eyeMarches > 0), static_cast<unsigned long long>(totals.eyeMarches),
                          !mvrOn ? "off" : mvrDraws > 0 ? (mvrInstancing ? "yes (SMVR)" : "yes") : "NO",
                          static_cast<unsigned long long>(mvrDraws), static_cast<unsigned long long>(mvrNoTwin),
                          leafTwinsMade, posTwinsMade);
        }
        simqvfr::logf("acc api focus: %llu frames: per frame %.1f prepass, %.1f base pass, %.1f velocity and %.1f "
                      "translucency draws drawn again (%.3f ms CPU), %.1f screen inputs read from twins; not drawn: %llu without a View twin, %llu without a target "
                      "twin, %.1f per frame into other depth targets (shadow maps); %llu View twins, %llu syntheses, %llu "
                      "texture twins; per-eye passes per frame: %.1f draws and %.1f dispatches drawn again, %.1f "
                      "parameter buffers rewritten, %.1f skipped (an output without a twin)",
                      static_cast<unsigned long long>(windowFrames), windowPrepass / n, windowBase / n,
                      windowVelocity / n, windowTranslucent / n, windowMs / n,
                      windowSrvs / n, static_cast<unsigned long long>(windowNoView),
                      static_cast<unsigned long long>(windowNoTwin), windowOtherDepth / n,
                      static_cast<unsigned long long>(totals.twinsMade), static_cast<unsigned long long>(totals.syntheses),
                      static_cast<unsigned long long>(totals.twinTextures), windowEyeDraws / n, windowEyeDispatches / n,
                      windowCbsRewritten / n, windowEyeSkipped / n);
        if (config.dlaa) {
            const FocusDlaaTotals dt = focus_dlaa_totals();
            simqvfr::logf("acc api focus: focus DLAA: run in %llu of %llu frames, %.3f ms CPU a frame (inputs and NGX's "
                          "calls); since the start %llu evaluations, %llu failed, %llu features made",
                          static_cast<unsigned long long>(windowDlaaRuns), static_cast<unsigned long long>(windowFrames),
                          windowDlaaMs / n, dt.evaluations, dt.failed, dt.featuresMade);
        }
        if (windowBatched || windowBatchFallback) {
            std::string why;
            char item[64];
            for (int i = 0; i < 8; ++i)
                if (windowFlushWhy[i]) {
                    std::snprintf(item, sizeof(item), "%s%s %.1f", why.empty() ? "" : ", ", kFlushWhy[i], windowFlushWhy[i] / n);
                    why += item;
                }
            simqvfr::logf("acc api focus: batches per frame: %.1f two-eye draws recorded in %.1f lists (%.1f left "
                          "interleaved: not recordable); executed at %s", windowBatched / n, windowBatches / n,
                          windowBatchFallback / n, why.empty() ? "-" : why.c_str());
        }
        windowBatched = windowBatches = windowBatchFallback = 0;
        for (uint64_t& w : windowFlushWhy)
            w = 0;
        // Step 8: the render thread's time in our observers, and the GPU's in our work.
        simqvfr::logf("acc api focus: CPU on the render thread per frame: %.3f ms in the draw/dispatch/clear observers "
                      "(of it %.3f ms the per-eye passes drawn again, %.3f ms tone mapping and paste, %.3f ms the two-eye "
                      "draws drawn again, %.3f ms DLAA), %.3f ms copying the game's buffer writes; %.0f observer calls",
                      windowObserverMs / n, windowEyeCpuMs / n, windowToneCpuMs / n, windowMs / n, windowDlaaMs / n,
                      windowMapMs / n, windowObserverCalls / n);
        simqvfr::logf("acc api focus: CPU details per frame: parameter buffer rewrites %.3f ms (%.1f from the cache, %.1f "
                      "worked out), %.1f bound from the pool, %.1f uploaded; batched draws recorded %.3f ms, lists "
                      "executed %.3f ms", windowRewriteMs / n, windowRewriteHits / n, windowRewriteMisses / n,
                      windowPoolHits / n, windowPoolUploads / n, windowRecordMs / n, windowExecuteMs / n);
        windowRewriteMs = windowRecordMs = windowExecuteMs = 0;
        windowRewriteHits = windowRewriteMisses = windowPoolHits = windowPoolUploads = 0;
        if (gpuTimer.running()) {
            const simqvfr::D3D11SectionTimer::Report r = gpuTimer.take();
            for (int g = 0; g < kAbGroups; ++g) {
                abGpuMs[g] += r.groupMs[g] * r.groupFrames[g];
                abGpuFrames[g] += r.groupFrames[g];
            }
            if (r.sampled) {
                double ours = 0;
                std::string parts;
                char item[96];
                for (int i = 0; i < kGpuSections; ++i) {
                    ours += r.ms[i];
                    if (r.count[i] <= 0)
                        continue;
                    std::snprintf(item, sizeof(item), "%s%s %.3f (%.0f)", parts.empty() ? "" : ", ", kGpuSectionName[i],
                                  r.ms[i], r.count[i]);
                    parts += item;
                }
                simqvfr::logf("acc api focus: GPU (timestamps, %u of %u frames sampled): the frame's GPU period %.2f ms "
                              "(%.2f ms in sampled frames); the focus views' work %.2f ms a frame: %s ms (pieces)%s",
                              r.sampled, r.frames, r.periodMs, r.periodSampledMs, ours, parts.c_str(),
                              r.capped > 0 ? "; some pieces not timed (out of queries)" : "");
                std::string top;
                for (size_t i = 0; i < r.labels.size() && i < (config.gpuGame ? 40u : 12u); ++i) {
                    const auto& l = r.labels[i];
                    if (l.ms < 0.005)
                        break;
                    std::snprintf(item, sizeof(item), "%s%s", top.empty() ? "" : "; ", kGpuSectionName[l.section]);
                    top += item;
                    if (!l.name.empty())
                        top += " [" + l.name + "]";
                    std::snprintf(item, sizeof(item), " %.3f ms (%.1fx)", l.ms, l.count);
                    top += item;
                }
                if (!top.empty())
                    simqvfr::logf("acc api focus: GPU, heaviest pieces a frame: %s", top.c_str());
            }
        }
        {
            const auto per = [](double v, uint64_t k) { return k ? v / static_cast<double>(k) : 0.0; };
            if (config.abFrames) {  // the session's so far
                std::string groups;
                char item[200];
                for (int g = 0; g < kAbGroups; ++g) {
                    if (!abFrames[g])
                        continue;
                    std::snprintf(item, sizeof(item), "%s%s: %llu frames, frame time %.2f ms, GPU period %.2f ms, CPU %.3f ms",
                                  groups.empty() ? "" : "; ", kAbGroupName[g], static_cast<unsigned long long>(abFrames[g]),
                                  per(abWallMs[g], abFrames[g]), per(abGpuMs[g], abGpuFrames[g]), per(abCpuMs[g], abFrames[g]));
                    groups += item;
                }
                if (!groups.empty())
                    simqvfr::logf("acc api focus: A/B since the start (windows of %u frames, gate frames and each window's "
                                  "first 30 left out; CPU: the render thread in our observers): %s", config.abFrames,
                                  groups.c_str());
                std::string paired;
                for (int g = 1; g < kAbGroups; ++g) {
                    if (!abDeltaN[g])
                        continue;
                    const double k = abDeltaN[g], mean = abDeltaSum[g] / k;
                    const double sd = k > 1 ? std::sqrt(std::max(0.0, (abDeltaSq[g] - k * mean * mean) / (k - 1))) : 0;
                    std::snprintf(item, sizeof(item), "%s%s %+.2f ms (%d pairs, spread %.2f)", paired.empty() ? "" : "; ",
                                  kAbGroupName[g], mean, abDeltaN[g], sd);
                    paired += item;
                }
                if (!paired.empty())
                    simqvfr::logf("acc api focus: A/B paired (each OFF window's frame time against the ON windows either "
                                  "side, minus: what leaving it out saves): %s", paired.c_str());
            } else if (abFrames[0]) {
                simqvfr::logf("acc api focus: without gate frames: frame time %.2f ms, render-thread CPU in our observers "
                              "%.3f ms (%llu frames)", per(abWallMs[0], abFrames[0]), per(abCpuMs[0], abFrames[0]),
                              static_cast<unsigned long long>(abFrames[0]));
                abCpuMs[0] = abWallMs[0] = 0;
                abFrames[0] = 0;
            }
        }
        abFrameCpuStart = 0;
        windowObserverMs = windowMapMs = windowEyeCpuMs = windowToneCpuMs = 0;
        windowObserverCalls = 0;
        windowDlaaRuns = 0;
        windowDlaaMs = 0;
        windowFrames = windowPrepass = windowBase = windowNoView = windowNoTwin = windowOtherDepth = windowSrvs = 0;
        windowVelocity = windowTranslucent = 0;
        windowEyeDraws = windowEyeDispatches = windowEyeSkipped = windowCbsRewritten = 0;
        windowMs = 0;
        rtLastCpu = rtLastCut = 0;  // (the A/B's per-frame deltas: the window's sums start from zero again)
    }
}

void api_focus_stop() {
    hooks::uninstall();
    std::lock_guard guard(mutex);
    if (rtAbMode == 3 && rtTestStaticDone)  // acccpu3b: the verdict at the session's end too (a run cut short has one)
        rt5_test_log(rt5_test_facts(true), "the session's end: the whole check");
    focus_trace::stop();
    fixationOn = false;
    fixationDepth.Reset();
    fixation.stop();
    batch = Batch{};  // not executed: the session ends (and this may not be the game's thread)
    leave_post_phase();
    clear_post_set();
    twinViews.clear();
    twinViewOf.clear();
    rtvTwins.clear();
    dsvTwins.clear();
    srvTwins.clear();
    uavTwins.clear();
    twinTextures.clear();
    mipTwinEye.clear();
    fog_volumes_clear();
    srv_exact_clear();
    fogFactorIndex = -1;
    fogFactorLogged = false;
    hzbSize[0] = hzbSize[1] = 0;
    mainHzb[0] = mainHzb[1] = 0;
    shadows.clear();
    eyeBuffer[0] = eyeBuffer[1] = 0;
    for (EyeFocus& ef : eyes)
        ef = EyeFocus{};
    eyeDepth.Reset();
    twinDepth.Reset();
    depthCopy.Reset();
    depthCopyOrigin.Reset();
    for (auto& t : eyeTargets)
        t.Reset();
    for (auto& t : twinTargets)
        t.Reset();
    eyeVelocity.Reset();
    twinVelocity.Reset();
    frameColourTwin.Reset();
    frameVelocityTwin.Reset();
    gameVectors.Reset();
    focus_dlaa_stop(device.Get());
    gpuTimer.stop();
    postCbs.clear();
    eyeLayoutViews.clear();
    focusFinal.Reset();
    focusFinalRtv.Reset();
    focusFinalFormat = DXGI_FORMAT_UNKNOWN;
    virtualColour.Reset();
    virtualColourSrv.Reset();
    toneRectangleLogged = -1;
    focusFinalSrv.Reset();
    atlas.Reset();
    atlasRtv.Reset();
    atlasConvertVs.Reset();
    atlasConvertPs.Reset();
    atlasConvertParams.Reset();
    atlasConvertRaster.Reset();
    frameScene.Reset();
    eyeSizeFinal.Reset();
    traceResample.shutdown();
    traceResampleTried = false;
    traceResampleLogged = aoResampleLogged = traceComputeLogged = 0;
    overBlend.Reset();
    bloomLogged = 0;
    reflectionBlurCs.Reset();
    reflectionBlurParams.Reset();
    reflectionBlurScratch.Reset();
    reflectionBlurTried = false;
    depthResampleViews.clear();
    depthResampleCs.Reset();
    depthResampleParams.Reset();
    depthResampleTried = false;
    tracedTextures.clear();
    focusSource[0].Reset();
    focusSource[1].Reset();
    cell[0] = cell[1] = 0;
    haveRecord = false;
    recordFrame = atlasTaken = ~0ull;
    toneMade[0] = toneMade[1] = ~0ull;
    pasteVs.Reset();
    pastePs.Reset();
    pasteParams.Reset();
    pasteBlend.Reset();
    pasteRaster.Reset();
    outputSize[0] = outputSize[1] = 0;
    outputSizeChanged = false;
    latestGaze = frameGaze = Gaze{};
    gazeLogged = 0;
    for (ToneGate& g : toneGate)
        g = ToneGate{};
    census = Census{};
    twinCbs.clear();
    rewriteCache.clear();
    // (the cut set's memos too: their entries are gone. shadowGenerations isn't reset: never repeated)
    cbPool.clear();
    cbPoolBytes = 0;
    cbFree.clear();  // (round 4: the let-go buffers, the plans, the sticky state, the reuse checks)
    cbFreeCount = 0;
    mvrPlans.clear();
    mvr_plan_stale();
    mvrSticky = MvrSticky{};
    for (ReuseCheck& k : reuseChecks)
        k = ReuseCheck{};
    focusGrids[0].clear();
    focusGrids[1].clear();
    gridCs.Reset();
    gridParams.Reset();
    gridLogged = 0;
    boxLogged = 0;
    eyeScreenLogged = -1;
    valueMap = ValueMap{};
    gatesTaken = censusesWritten = 0;
    censusNow = false;
    context1.Reset();
    device.Reset();
}

ApiFocusTotals api_focus_totals() {
    std::lock_guard guard(mutex);
    ApiFocusTotals t = totals;
    t.mvrFocusDraws = mvrDraws;
    t.mvrNoTwinDraws = mvrNoTwin;
    return t;
}

}  // namespace acc
