// The NGX focus DLSS (src/probe/focus_ngx/): our own SuperSampling features (the focus views'), made, evaluated
// and released inside the game's NGX lifetime, and what runs for the headset menu (state()).

#include "../focus_ngx.h"
#include "state.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>

#include "../../engine/d3d12_multiview_logic.h"
#include "../../log.h"

#if defined(SIM_QVFR_NGX)

namespace simqvfr::focus_ngx {

struct Feature {
    NVSDK_NGX_Handle* handle = nullptr;
    Bag* bag = nullptr;
    uint64_t generation = 0;  // NGX's lifetime it was made in
    uint64_t bytes = 0;       // about what its creation took (the adapter's usage before and after)
};
uint64_t feature_bytes(const Feature* f) {
    return f ? f->bytes : 0;
}

State state() {
    const CreateInfo c = create_info();
    State s;
    s.seen = c.seen;
    s.forcedDlaa = forcedDlaa.load();
    s.gameQuality = c.quality;
    s.width = c.width;
    s.height = c.height;
    s.outWidth = c.outWidth;
    s.outHeight = c.outHeight;
    // the preset slot NGX reads: DLAA's when the feature is DLAA, else the mode's (the override fills them all)
    const int slot = (s.forcedDlaa || c.quality == static_cast<int>(NVSDK_NGX_PerfQuality_Value_DLAA)) ? 0
                     : c.quality == static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxQuality)         ? 1
                     : c.quality == static_cast<int>(NVSDK_NGX_PerfQuality_Value_Balanced)           ? 2
                     : c.quality == static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxPerf)            ? 3
                     : c.quality == static_cast<int>(NVSDK_NGX_PerfQuality_Value_UltraPerformance)   ? 4
                                                                                                     : 5;
    s.eyePreset = eyePreset.load() > 0 ? eyePreset.load() : static_cast<int>(c.presets[slot]);
    s.focusPreset = focusPreset.load() > 0 ? focusPreset.load() : static_cast<int>(c.presets[0]);
    s.focusRunning = focusRunning.load();
    return s;
}

Feature* make(ID3D12GraphicsCommandList* list, unsigned width, unsigned height, int extraFlags, unsigned outWidth,
              unsigned outHeight, bool* overBudget) {
    if (overBudget) *overBudget = false;
    if (!outWidth || !outHeight) {
        outWidth = width;
        outHeight = height;
    }
    // The mode by both sizes (NGX refuses UltraQuality: the LMU work), DLAA at render = output; none (sizes no mode
    // takes: too small, or not one share both ways) never reaches NGX.
    const char* notMode = nullptr;
    const mv12::UpscalePair pair = mv12::upscale_pair(width, height, outWidth, outHeight, notMode);
    if (pair == mv12::UpscalePair::kNone) {
        static std::atomic<int> notModeLogged{0};
        if (notModeLogged.fetch_add(1) < 8)
            logf("focus dlss: our feature %ux%u -> %ux%u not made: %s (NGX not asked)", width, height, outWidth,
                 outHeight, notMode);
        return nullptr;
    }
    const int mode = pair == mv12::UpscalePair::kDlaa       ? static_cast<int>(NVSDK_NGX_PerfQuality_Value_DLAA)
                     : pair == mv12::UpscalePair::kQuality  ? static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxQuality)
                     : pair == mv12::UpscalePair::kBalanced ? static_cast<int>(NVSDK_NGX_PerfQuality_Value_Balanced)
                                                            : static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxPerf);
    if (!hooked.load())
        return nullptr;
    if (!creation_budget(1, "a focus feature", true, nullptr, pair == mv12::UpscalePair::kDlaa, true)) {  // (waits)
        if (overBudget) *overBudget = true;
        return nullptr;
    }
    const CreateInfo c = create_info();
    ID3D12Device* device = nullptr;
    uint64_t usedBefore = 0, budgetBytes = 0;
    if (list && SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device))) && !video_memory(device, usedBefore, budgetBytes))
        usedBefore = 0;
    auto* f = new Feature;
    life_enter();
    f->generation = generation.load();
    NVSDK_NGX_Result r = allocateFn(&f->bag);
    if (ok(r) && f->bag) {
        Bag* b = f->bag;
        b->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
        b->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
        b->Set(NVSDK_NGX_Parameter_Width, width);
        b->Set(NVSDK_NGX_Parameter_Height, height);
        b->Set(NVSDK_NGX_Parameter_OutWidth, outWidth);
        b->Set(NVSDK_NGX_Parameter_OutHeight, outHeight);
        // DLAA (render = output) or the mode by the ratio; the game's flags when its creation was seen, else HDR colour, reverse depth and
        // motion vectors at render size (ACE's targets: R11G11B10 linear, reverse-Z).
        b->Set(NVSDK_NGX_Parameter_PerfQualityValue, mode);
        const int flags = (c.seen ? c.flags
                                  : (NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted |
                                     NVSDK_NGX_DLSS_Feature_Flags_MVLowRes)) |
                          extraFlags;
        b->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        b->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 1);
        const int ownPreset = focusPreset.load();  // the focus views' preset override (0: the game's presets)
        for (int i = 0; i < 6; ++i) {
            if (ownPreset > 0)
                b->Set(kPresetKeys[i], static_cast<unsigned>(ownPreset));
            else if (c.presetSet[i])
                b->Set(kPresetKeys[i], c.presets[i]);
        }
        r = createOriginal(list, NVSDK_NGX_Feature_SuperSampling, b, &f->handle);
        uint64_t usedAfter = 0;
        if (usedBefore && video_memory(device, usedAfter, budgetBytes) && usedAfter > usedBefore)
            f->bytes = usedAfter - usedBefore;
        static std::atomic<int> refusedLogged{0};  // (a caller retrying a refused creation: the first few logged)
        const bool created = ok(r) && f->handle;
        if (created || refusedLogged.fetch_add(1) < 8)
            (created ? logd : logf)(
                "focus dlss: our feature %ux%u -> %ux%u (mode %d, flags 0x%x, preset %s%d, the game's creation %s): "
                "result 0x%08x",
                width, height, outWidth, outHeight, mode, flags, ownPreset > 0 ? "ours " : "the game's ",
                ownPreset > 0 ? ownPreset : static_cast<int>(c.presets[0]), c.seen ? "seen" : "not seen",
                static_cast<unsigned>(r));
    } else {
        static std::atomic<int> bagLogged{0};
        if (bagLogged.fetch_add(1) < 8)
            logf("focus dlss: NGX parameters not allocated (0x%08x)", static_cast<unsigned>(r));
    }
    life_leave();
    if (device) device->Release();
    if (!ok(r) || !f->handle) {
        release(f);
        return nullptr;
    }
    return f;
}

void release(Feature* f) {
    if (!f)
        return;
    // Not waited for: the replay probe releases under its focus.lock, and a shutdown holding lifeLock may reach that
    // lock through the queue hook. Held exclusively means a shutdown is under way, which frees this feature itself.
    if (lifeDepth == 0 && !TryAcquireSRWLockShared(&lifeLock)) {
        if (staleLogged.fetch_add(1) < 8)
            logd("focus dlss: a feature of ours dropped during NGX's shutdown, not released (NGX frees it)");
        delete f;
        return;
    }
    ++lifeDepth;
    if (f->generation != generation.load()) {  // NGX was shut down since: it freed the handle and the bag itself
        if (staleLogged.fetch_add(1) < 8)
            logd("focus dlss: a feature of ours from before NGX's shutdown is dropped, not released (NGX freed it)");
    } else if (releaseFn && destroyFn && !guarded_release(f->handle, f->bag)) {
        logf("focus dlss: NGX faulted releasing a feature of ours (handle %p): caught; the feature is left to NGX",
             static_cast<const void*>(f->handle));
    }
    life_leave();
    delete f;
}

bool alive(const Feature* f) { return f && f->generation == generation.load(); }
uint64_t lifetime() { return generation.load(); }
bool in_lifetime(uint64_t life, const std::function<void()>& run) {
    const LifeShared hold;
    if (life != generation.load())
        return false;
    run();
    return true;
}

bool optimal_query(Feature* f, unsigned outW, unsigned outH, int quality, OptimalAnswer& a) {
    a = {};
    const LifeShared life;  // (a shutdown would free the bag)
    if (!f || !f->bag || f->generation != generation.load() || !optimalOriginal || !outW || !outH) return false;
    Bag* b = f->bag;
    const char* const uiKeys[] = {NVSDK_NGX_Parameter_Width,
                                  NVSDK_NGX_Parameter_Height,
                                  NVSDK_NGX_Parameter_OutWidth,
                                  NVSDK_NGX_Parameter_OutHeight,
                                  NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width,
                                  NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height,
                                  NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width,
                                  NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height};
    // Only the keys set before the call are put back (Get says whether one is). NGX's bag can't remove a key, so one
    // the call set for the first time (the dynamic range, RTXValue, Sharpness: answers, never read by an evaluation)
    // keeps the query's value.
    unsigned saved[8] = {};
    bool had[8] = {};
    for (int i = 0; i < 8; ++i) had[i] = ok(b->Get(uiKeys[i], &saved[i]));
    bool hadQuality = false, hadRtx = false, hadSharp = false;
    const int savedQuality = get_i(b, NVSDK_NGX_Parameter_PerfQualityValue, &hadQuality),
              savedRtx = get_i(b, NVSDK_NGX_Parameter_RTXValue, &hadRtx);
    const float savedSharp = get_f(b, NVSDK_NGX_Parameter_Sharpness, &hadSharp);
    b->Set(NVSDK_NGX_Parameter_Width, outW);
    b->Set(NVSDK_NGX_Parameter_Height, outH);
    b->Set(NVSDK_NGX_Parameter_PerfQualityValue, quality);
    b->Set(NVSDK_NGX_Parameter_RTXValue, 0);
    const NVSDK_NGX_Result r = optimalOriginal(b);  // (NGX's own, not our detour)
    a.result = static_cast<int>(r);
    if (ok(r)) {
        a.w = get_ui(b, NVSDK_NGX_Parameter_OutWidth), a.h = get_ui(b, NVSDK_NGX_Parameter_OutHeight);
        a.maxW = get_ui(b, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width);
        a.maxH = get_ui(b, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height);
        a.minW = get_ui(b, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width);
        a.minH = get_ui(b, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height);
    }
    for (int i = 0; i < 8; ++i)
        if (had[i]) b->Set(uiKeys[i], saved[i]);
    if (hadQuality) b->Set(NVSDK_NGX_Parameter_PerfQualityValue, savedQuality);
    if (hadRtx) b->Set(NVSDK_NGX_Parameter_RTXValue, savedRtx);
    if (hadSharp) b->Set(NVSDK_NGX_Parameter_Sharpness, savedSharp);
    return ok(r);
}
bool evaluate(ID3D12GraphicsCommandList* list, Feature* f, const Inputs& in) {
    // held from the generation check to the end of the evaluation: a shutdown in between would free the bag and handle
    const LifeShared life;
    if (!f || !f->bag || !f->handle || f->generation != generation.load())
        return false;
    Bag* b = f->bag;
    b->Set(NVSDK_NGX_Parameter_Color, in.color);
    b->Set(NVSDK_NGX_Parameter_Output, in.output);
    b->Set(NVSDK_NGX_Parameter_Depth, in.depth);
    b->Set(NVSDK_NGX_Parameter_MotionVectors, in.motion);
    b->Set(NVSDK_NGX_Parameter_ExposureTexture, in.exposure);
    b->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, in.jitter[0]);
    b->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, in.jitter[1]);
    b->Set(NVSDK_NGX_Parameter_MV_Scale_X, in.motionScale[0]);
    b->Set(NVSDK_NGX_Parameter_MV_Scale_Y, in.motionScale[1]);
    b->Set(NVSDK_NGX_Parameter_Reset, in.reset ? 1 : 0);
    for (const char* k : {NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X,
                          NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X})
        b->Set(k, in.base[0]);
    b->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, in.ownOutBase ? in.outBase[0] : in.base[0]);
    b->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, in.ownOutBase ? in.outBase[1] : in.base[1]);
    for (const char* k : {NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y,
                          NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y})
        b->Set(k, in.base[1]);
    b->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, in.width);
    b->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, in.height);
    if (in.game) {
        if (in.game->hasPreExposure)
            b->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, in.game->preExposure);
        if (in.game->hasExposureScale)
            b->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, in.game->exposureScale);
        b->Set(NVSDK_NGX_Parameter_Sharpness, in.game->sharpness);
        if (in.game->hasFrameTime)
            b->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, in.game->frameTime);
    }
    const NVSDK_NGX_Result r = evaluateOriginal(list, f->handle, b, nullptr);
    static std::atomic<int> failures{0};
    if (!ok(r) && failures.fetch_add(1) < 3)
        logf("focus dlss: our evaluation refused: 0x%08x", static_cast<unsigned>(r));
    return ok(r);
}

}  // namespace simqvfr::focus_ngx

#endif
