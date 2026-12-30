// Live settings: re-reading sim-qvfr.ini while the game runs (on the ini worker), applying them, and
// writing the menu's changes back.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "probe/cpu_isolation.h"
#include "input/hotkeys.h"
#include "ini.h"
#include "lang.h"
#include "log.h"
#include "mod_api/mod_loader.h"
#include "quad/focus_mask.h"
#include "quad/focus_shape.h"
#include "quad/fov_crop.h"
#include "quad/helmet.h"
#include "quad/osd.h"
#include "quad/regulator_settings.h"
#include "quad/settings_menu.h"
#include "quad/showcase.h"
#include "quad/size_sweep.h"
#include "xr.h"
#include "dev_build.h"
#include "engine/d3d12_multiview.h"
#include "engine/periphery_mip.h"
#include "engine/upscale_service.h"
#include "layer/framegen_paced/hooks.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "layer/ini_diff.h"
#include "layer/layer.h"
#include "layer/config.h"

namespace simqvfr::layer {

namespace {

// The focus mask last handed to the game live (live_apply): its line is logged on a change only.
FocusMaskHanded liveMaskHanded;
bool liveMaskHandedAny = false;

// A game that takes its field of view once per start (GameFeatures fovCrop with peripheryNextStart: Assetto Corsa,
// whose projection is taken when the race starts, a new acs.exe per race): the FOV crop it launched with stays until
// its next start (fov_crop.h held_crop). A live change would move the FOV the layer locates and composes while the game
// kept drawing the launch's frustum. A mod's game too, by its qvfr_periphery_next_start (config.cpp game_features).
// [mod_ac] ac_crop_live_probe=1 (development builds, config.cpp): not held, live as for any other game (a probe of whether
// the game follows a crop changed while it runs: the mod's crop check says).
bool crop_held() {
    const games::GameFeatures f = game_features();
    return experiment.views4 && f.fovCrop && f.peripheryNextStart && !experiment.cropLiveProbe;
}

const char* sides_text(const FovCrop& c, char (&out)[96]) {
    std::snprintf(out, sizeof(out), "top %.0f%%, bottom %.0f%%, outer %.0f%%, inner %.0f%%", c.top * 100, c.bottom * 100,
                  c.outer * 100, c.inner * 100);
    return out;
}

// The crop asked while it is held (crop_held): shown at once as a mask wherever it is tighter than the launch's (each
// side the larger: fov_crop.h shown_crop; views4_d3d11.cpp submits that part of the composed eyes, views.cpp keeps the
// focus boxes inside it); a side asked looser than the launch's waits for the game's next start, and so does the
// tighter crop's pixel saving (the game renders the launch's view until then). With pad_stereo_crop the part is
// clipped while composing instead. One line per change.
void crop_shown_apply(const FovCrop& asked) {
    static FovCrop said;
    static bool saidOnce = false;
    const FovCrop launch = experiment.crop();
    const FovCrop shown = shown_crop(asked, launch);
    const bool masked = crop_masks(shown, launch), waits = crop_waits(asked, launch);
    experiment.set_crop_shown(shown, masked);
    const bool same = saidOnce && asked.top == said.top && asked.bottom == said.bottom && asked.outer == said.outer &&
                      asked.inner == said.inner;
    said = asked;
    if (same || (!saidOnce && !masked && !waits)) {
        saidOnce = true;
        return;
    }
    saidOnce = true;
    char a[96], l[96], s[96];
    std::string waiting;
    const auto wait = [&](double x, double y, const char* side) {
        if (x < y - 1e-9)
            waiting += waiting.empty() ? side : std::string(", ") + side;
    };
    wait(asked.top, launch.top, "top");
    wait(asked.bottom, launch.bottom, "bottom");
    wait(asked.outer, launch.outer, "outer");
    wait(asked.inner, launch.inner, "inner");
    logf("live: FOV crop asked %s; the launch's (what %ls renders until its next start) %s; shown %s%s; %s", sides_text(asked, a),
         game->info()->shortName, sides_text(launch, l), sides_text(shown, s),
         masked ? " (a mask over the composed eyes now)" : " (as the launch's)",
         waits ? ("the next race for the side" + std::string(waiting.find(',') != std::string::npos ? "s " : " ") +
                  waiting + " (less crop than at the start)")
                     .c_str()
               : "no side waits for the next race");
}

// Live resolution (views4): periphery_scale and focus_density resize the views inside ACE's target,
// up to their launch size (views4_live). A larger focus box at the same density needs more pixels;
// beyond the launch size the density gives.
// live_resolution's last layout in effect against the asked (the scripted size sweep says which landed).
struct LastFit {
    bool set = false;
    Views4Sizes wanted;
    Views4Fit fit;
} lastFit;

void live_resolution(const LiveSettings& l) {
    const Views4Layout& launch = experiment.views4Layout;
    const Views4Sizes wanted = views4_sizes(live.ini.c_str(), l.focusFraction, l.focusFractionY);
    // The outer views take the live crop (the launch's where it is held).
    const FovCrop crop = held_crop(l.crop, experiment.crop(), crop_held());
    const double cw = crop.kept_width(), ch = crop.kept_height();
    // One view size (X-Plane) or separate views (LMU): periphery and focus each sized on its own inside the launch
    // layers. Eye columns (ACC): each pair its own width within the launch column, the outer and focus rows sharing
    // the height.
    const bool columns = game->qvfr_eye_columns(),
               oneSize = (columns && game->qvfr_one_view_size()) || game->qvfr_separate_views();
    Views4Layout liveLayout =
        game->qvfr_focus_own_targets() ? views4_live_own_focus(launch, wanted.outer, wanted.focus, wanted.focusHeight, cw, ch)
        : oneSize ? views4_live_one_size(launch, wanted.outer, wanted.focus, wanted.focusHeight, cw, ch)
        : columns ? views4_live_eye_columns(launch, wanted.outer, wanted.focus, wanted.focusHeight, cw, ch)
                  : views4_live(launch, wanted.outer, wanted.focus, wanted.focusHeight, cw, ch);
    // (focus views in the adapter's own images, ACC's API path: views4_live_own_focus, the sizes asked)
    game->qvfr_set_live_layout(liveLayout);
    const Views4Fit fit = oneSize   ? views4_fit_one_size(launch, wanted.outer, wanted.focus, wanted.focusHeight, cw, ch)
                          : columns ? views4_fit_eye_columns(launch, wanted.outer, wanted.focus, wanted.focusHeight, cw, ch)
                                    : views4_fit(launch, wanted.outer, wanted.focus, wanted.focusHeight, cw, ch);
    lastFit.set = true;
    lastFit.wanted = wanted;
    lastFit.fit = fit;
    // A game whose periphery waits for its next start (Assetto Corsa): it still draws the launch's; the asked value is
    // saved for its next start (said here only: nothing handed or composed changes).
    const bool held = !fit.outerCapped && game->qvfr_periphery_next_start() &&
                      std::lround(wanted.outer * 100) != std::lround(launch.outer * 100);
    char heldText[96] = "";
    if (held)
        std::snprintf(heldText, sizeof(heldText),
                      " (periphery %.0f%% asked: the game draws the launch's until its next start)", wanted.outer * 100);
    logf(
        "live: periphery %.0f%% of native, focus density %.0f%% x %.0f%% (focus views %.0f%% x %.0f%% of the native "
        "eye; launch %.0f%%, %.0f%% x %.0f%%)%s%s",
        (held ? launch.outer : fit.outer) * 100, fit.focus / l.focusFraction * 100,
        fit.focusHeight / experiment.focus_y() * 100, fit.focus * 100, fit.focusHeight * 100, launch.outer * 100,
        launch.focus * 100, launch.focusHeight * 100,
        fit.focusCapped ? " (focus capped: larger than the launch target allows)" : "",
        held              ? heldText
        : fit.outerCapped ? (fit.outerByRoom ? " (periphery capped: the focus views use the width)"
                                             : " (periphery capped: larger than the launch target allows)")
                          : "");
}

// Frame generation's live keys (framegen_live_*: each logs its own change). Alone when nothing else changed
// (IniSnapshot::framegenOnly).
void live_apply_framegen(const LiveSettings& l) {
    framegen_note_ini_applied();
    // ([experiment] framegen_msaa_vectors*: framegen_* keys, so here; a change of them alone comes only this way)
    mv12::set_msaa_vectors(l.fgMsaaVectors, l.fgMsaaVectorsCockpitCm, l.fgMsaaVectorsLimitPpm, l.fgMsaaVectorsCutCm,
                           l.fgMsaaVectorsCutDeg);
    framegen_paced::live(l);  // (nothing where engine core runs)
    framegen_paced_d3d12::live(l);
    if (experiment.framegen) {  // Automatic 2x's settings and the reactive threshold (their own lines when they change)
        framegen_live_on(l.fgOn);
        framegen_live_automatic(l.fgAutomatic, l.fgAutoBelow, l.fgAutoHeadroom);
        framegen_live_reactive(l.fgReactiveThreshold, l.fgReactiveBits, l.fgDebugReactive);
        framegen_live_glass(l.fgGlassMode, l.fgGlassThreshold);
        framegen_live_head_removal(l.fgHeadRemoval);
        framegen_live_soft_blend(l.fgSoftBlend);
        framegen_live_disocclusion_bg(l.fgDisocclusionBg);
        framegen_live_mode(l.fgMode);
    }
}

// The headset menu's view as a game composing its own box takes it (GameAdapter::live_view; a mod: SqvfrLiveView):
// the sizes, the look and, for a game with GameFeatures::sharpening, its sharpening and colour correction.
games::GameAdapter::LiveView live_view_of(const LiveSettings& l, const wchar_t* ini) {
    const Views4Sizes wanted = views4_sizes(ini, l.focusFraction, l.focusFractionY);
    games::GameAdapter::LiveView v;
    v.periphery = wanted.outer;
    v.focusX = l.focusFraction;
    v.focusY = l.focusFractionY > 0 ? l.focusFractionY : l.focusFraction;
    v.density = wanted.density;
    v.feather = l.feather;
    v.cornerRadius = l.cornerRadius;
    v.border = l.border;
    std::memcpy(v.borderColor, l.borderColor, sizeof(v.borderColor));
    v.gaze = l.gaze;
    if (game_features().sharpening) {  // a game composing its own box sharpens and grades it itself (SCS, RF2)
        v.sharpness = l.sharpen / 100.0;
        color_grade_constants(l.color, v.grade);
    }
    return v;
}

// Live settings: applies the ini's live keys (LiveSettings). Called between display frames.
void live_apply(const LiveSettings& l) {
    live_apply_framegen(l);
    if (experiment.composing()) {  // the helmet: either compositor
        std::lock_guard guard(quad.mutex);
        if (!(helmetSettings == l.helmet))
            logf("live: helmet %d, rim %d%%, corners %d%%, light %d%%, size %d deg, height %d deg, depth %d cm, visor %ls%s",
                 l.helmet.on ? 1 : 0, l.helmet.rim, l.helmet.corners, l.helmet.light, l.helmet.size, l.helmet.height,
                 l.helmet.depth,
                 kVisorPositionNames[static_cast<int>(l.helmet.visor)], l.helmet.debugLight ? ", showing its light" : "");
        helmetSettings = l.helmet;
    }
    if (crop_held()) {
        // What the game renders stays the launch's until its next start (the change is in the ini for it); the asked crop
        // shows as a mask where it is tighter.
        crop_shown_apply(l.crop);
    } else if (experiment.views4 || experiment.replayCompose) {
        const FovCrop before = experiment.crop();
        experiment.set_crop(l.crop);
        if (before.top != l.crop.top || before.bottom != l.crop.bottom || before.outer != l.crop.outer ||
            before.inner != l.crop.inner)
            logf("live: FOV crop top %.0f%%, bottom %.0f%%, outer %.0f%%, inner %.0f%%%s", l.crop.top * 100,
                 l.crop.bottom * 100, l.crop.outer * 100, l.crop.inner * 100,
                 experiment.views4 && game->qvfr_dlss_held()
                     ? " (DLSS is on: the views keep their launch sizes until the next launch)"
                     : "");
    }
    experiment.focusFraction = l.focusFraction;
    experiment.focusFractionY = l.focusFractionY;
    experiment.feather = l.feather;
    experiment.cornerRadius = l.cornerRadius;
    experiment.focusShape.store(focus_shape_words(l.shape));
    std::memcpy(experiment.borderColor, l.borderColor, sizeof(experiment.borderColor));
    experiment.border = l.border;
    experiment.gaze = l.gaze;
    experiment.fixedOffsetY = l.offset.fixed;
    experiment.gazeOffsetY = l.offset.gaze;
    experiment.fixedOffsetX = l.offset.fixedX;
    experiment.gazeOffsetX = l.offset.gazeX;
    experiment.gazeDeadzone = l.gazeDeadzone;
    if (experiment.textureMatch.exchange(l.textureMatch) != l.textureMatch)
        logf("live: periphery texture match %d%%%s", l.textureMatch, l.textureMatch ? "" : " (off)");
    mv12::set_periphery_mip(l.peripheryDetail);  // (logs a change itself: "d3d12 multiview: periphery texture detail")
    mv12::set_rain_switches(l.mvFlagsWidth,
                            l.mvOitComposite);  // (logs a change itself: "d3d12 multiview: rain switches")
    mv12::set_flags_eyes_game(l.mvFlagsEyesGame);  // (logs a change itself: "d3d12 multiview: flags eyes")
    mv12::set_live_slice1(l.mvLiveSlice1);         // (logs a change itself: "d3d12 multiview: live eyes: slice 1")
    mv12::set_live_census(l.mvLiveCensus);         // (logs a change itself: "d3d12 multiview: live eyes: census")
    mv12::set_live_compute_pass(l.mvLiveComputePass);  // (logs a change itself: "... live eyes: compute pass")
    mv12::set_live_holds_off(l.mvLiveHoldsOff);        // (logs a change itself: "... live eyes: holds")
    mv12::set_resolve_census(l.mvResolveCensus);       // (each logs a change itself)
    mv12::set_msaa_trace(l.mvMsaaTrace);
    mv12::set_msaa_vectors_log(l.mvMsaaVectorsLog);
    mv12::set_object_motion_log(l.mvObjectMotionLog);  // ([experiment] ace_object_motion_log)
    mv12::set_object_motion_mode(l.mvObjectMotion, l.mvObjectMotionOwn);  // ([experiment] ace_object_motion)
    mv12::set_msaa_depth_fill_own_list(l.mvMsaaDepthFillOwn);
    mv12::set_live_slice1_msaa(l.mvLiveSlice1Msaa);
    mv12::set_focus_textures_msaa(l.mvFocusTexturesMsaa);
    mv12::set_shadow_dump(l.mvShadowDump);             // (logs a change itself: "... shadow dump")
    // (logs each change itself: "d3d12 multiview: leave out: ...")
    mv12::set_leave_out(l.mvLeaveOut.c_str(), l.mvLeaveOutDump, l.mvLeaveOutFill.c_str());
    mv12::set_live_mask_fix(l.mvLiveMaskFix);  // (its line once a frame used it: "... live mask fix: in force")
    mv12::set_live_read_fix(l.mvLiveReadFix);  // (its line once a frame used it: "... live read fix: in force")
    mv12::set_live_mirror_fix(l.mvLiveMirrorFix);    // (its line on each change: "... live mirror fix: in force")
    mv12::set_focus_hold_size(l.mvFocusHoldSize);    // (logs a change itself: "... focus textures: hold size")
    mv12::set_live_patch_ahead(l.mvLivePatchAhead);  // (logs a change itself: "... live eyes: patch ahead")
    mv12::set_sky_eye_fix(l.mvSkyEyeFix);      // (its line once a frame used it: "... sky eye fix: in force")
    mv12::set_sky_own_map(l.mvSkyOwnMap);      // (its line once a frame used it: "... sky own map: in force")
    mv12::set_live_tile_fix(l.mvLiveTileFix);  // (its line once a frame used it: "... live tile fix: in force")
    mv12::set_live_tile_wipe(l.mvLiveTileWipe);  // (its line once a dispatch used it: "... live tile wipe: in force")
    mv12::set_live_block(l.mvLiveBlock);         // (logs a change itself: "... live sizes in whole N-pixel blocks")
    mv12::set_flags_fixes(l.mvFlagsWholeClear, l.mvFlagsTwoVp);  // (each logs a change itself)
    mv12::set_focus_group(l.mvFocusGroup);  // (logs a change itself: "d3d12 multiview: focus groups")
    mv12::set_focus_quality_keys(l.mvFocusUpscale, l.mvFocusJitter, l.mvFocusMip);  // (logs a change itself)
    mv12::set_ghost_probe(l.mvGhostProbe);
    mv12::set_ghost_bisect(l.mvGhostBisect);
    if (experiment.sharpen.exchange(l.sharpen) != l.sharpen)
        logf("live: sharpening %d%%%s", l.sharpen, l.sharpen ? " (CAS)" : " (off)");
    if (const uint64_t bits = color_grade_bits(l.color); experiment.colorGrade.exchange(bits) != bits)
        logf("live: colour correction %s", color_grade_log(l.color).c_str());
    if (experiment.outputDensityMax.exchange(l.outputDensityMax) != l.outputDensityMax)
        logf("live: output density up to %d%% of the native eye%s", l.outputDensityMax,
             l.outputDensityMax <= 100 ? " (composed at native size)" : "");
    if (experiment.cpuSettings && experiment.cpuIsolate != l.cpuIsolate) {
        logf("live: main thread core %s", l.cpuIsolate == 1 ? "its own" : l.cpuIsolate > 1 ? "A/B" : "shared");
        experiment.cpuIsolate = l.cpuIsolate;
        cpu_isolation_mode(l.cpuIsolate);
    }
    if (experiment.turbo.exchange(l.turbo) != l.turbo)  // armed or disarmed at the game's next xrWaitFrame
        logf("live: turbo %s", l.turbo ? "asked for" : "off");
    if (car_lighting() != l.carLight) {
        set_car_lighting(l.carLight);
        logf("live: game lighting enhancement %s", car_lighting_log(l.carLight).c_str());
    }
    if (eye_off() != l.eyeOff) {
        set_eye_off(l.eyeOff);
        logf("live: %s", eye_off_name(l.eyeOff));
    }
    {  // the showcase: the game takes it at its next frame boundary (quad/showcase.h)
        static bool refusedLogged = false;
        const char* why = l.stock ? stock_refusal() : nullptr;
        const bool stock = l.stock && !why;
        if (why && !refusedLogged)
            logf("live: showcase: Stock asked, but %s: QVFR stays", why);
        refusedLogged = why != nullptr;
        if (stock_wanted() != stock) {
            set_stock_wanted(stock);
            logf("live: showcase: %s", stock ? "Stock (the eyes at the native size, no focus views)" : "QVFR");
        }
        if (experiment.replayCompose)
            if (FocusImages* images = focus_images())
                images->set_stock(stock);
    }
    // focus_layer_alpha (the headset menu's Focus layer edge): applied when the ini's value changes, so a Ctrl+Alt+A pick
    // (views4_submit) holds until then; unset leaves the runtime's choice (focus_layer_alpha_for_runtime).
    if (experiment.focusLayer && l.focusLayerAlpha != experiment.focusLayerAlphaIni) {
        experiment.focusLayerAlphaIni = l.focusLayerAlpha;
        if (l.focusLayerAlpha >= 0 && experiment.focusLayerAlpha.exchange(l.focusLayerAlpha) != l.focusLayerAlpha)
            logf("live: focus_layer_alpha=%d: %s", l.focusLayerAlpha,
                 l.focusLayerAlpha == 8   ? "the focus alone, feather in alpha, premultiplied in linear light"
                 : l.focusLayerAlpha == 7 ? "the focus alone, feather in alpha, premultiplied sRGB-encoded"
                 : l.focusLayerAlpha == 2 ? "premultiplied in sRGB-encoded values"
                 : l.focusLayerAlpha == 1 ? "premultiplied in linear light"
                 : l.focusLayerAlpha == 0 ? "unpremultiplied (the layer's flag set)"
                                          : "DIAGNOSTIC (3-6: see the experiment line's list)");
    }
    if (experiment.focusLayer == 2 && experiment.focusQuadDistance.exchange(l.focusQuadDistance) != l.focusQuadDistance)
        logf("live: focus_layer=2: the focus quads %d m out", l.focusQuadDistance);
    bool gazeAvailable;
    {
        std::lock_guard guard(gaze.mutex);
        gazeAvailable = gaze.set != XR_NULL_HANDLE;
    }
    if (experiment.views4 && game_features().objectDetail)
        game->qvfr_set_object_detail(l.objectDetail);  // the adapter logs a change
    if (experiment.views4 && !experiment.views4EyeCamera)
        game->qvfr_set_live(experiment.box_x(l.focusFraction),
                        experiment.box_y(l.focusFractionY > 0 ? l.focusFractionY : l.focusFraction),
                        1.0 + l.feather + experiment.views4FocusCullMargin,
                        l.gaze && experiment.composing());
    else if (!experiment.views4 && game->adapter_qvfr()) {  // QVFR in the adapter (RF2): its focus box and sizes, from the ini
        const double fy = l.focusFractionY > 0 ? l.focusFractionY : l.focusFraction;
        game->qvfr_set_live(l.focusFraction, fy, 1.0 + l.feather, l.gaze);
        const Views4Sizes sizes = views4_sizes(live.ini.c_str(), l.focusFraction, l.focusFractionY);
        game->qvfr_set_density(sizes.outer, sizes.focus, sizes.focusHeight);
        game->qvfr_set_regulator(read_regulator(live.ini.c_str()), sizes.density);  // [regulator], from the set sizes down
        // The look, and the offset of the mode the menu edits (focus_offset.h: eye tracked or fixed).
        game->qvfr_set_focus_look(l.feather, l.cornerRadius, l.border, l.borderColor, l.offset.for_mode(l.gaze));
        game->qvfr_set_sharpness(l.sharpen / 100.0);  // [quad] sharpen_percent: CAS in the game's own composition
        // Colour correction in the game's own composition, as a mod takes it: live_view's grade (mod ABI 1 since 2.0.1;
        // RF2 reads only that). The whole view as an overlay game gets it, so a mod reading its sizes reads true ones.
        if (!game->shows_overlay())
            game->live_view(live_view_of(l, live.ini.c_str()));
    }
    if (experiment.views4 && game_features().gpuRegulator) { const Views4Sizes sizes = views4_sizes(live.ini.c_str(), l.focusFraction, l.focusFractionY); game->qvfr_set_regulator(read_regulator(live.ini.c_str()), sizes.density); }
    // The focus mask and road focus, live as at launch (config.cpp): every game, not only views4's (ACE's API path,
    // focus-image and adapter QVFR mods run as mode=off and kept the launch mask: corners skipped after a live change).
    {
        const FocusMaskHanded mask{l.focusMask, focus_area_from(focus_shape_words(l.shape), l.cornerRadius),
                                   l.focusMaskMargin};
        if (focus_mask_changed(liveMaskHanded, liveMaskHandedAny, mask))
            logf("live: focus mask to the game: on %d, shape %ls, corners %.0f%%, margin %d (views4 %d)",
                 mask.on ? 1 : 0, focus_shape_text(l.shape).c_str(), mask.area.radius * 100.0, mask.margin,
                 experiment.views4 ? 1 : 0);
        game->qvfr_set_focus_mask(mask.on, mask.area, mask.margin);  // games only store it (ACE rebuilds on a change)
        mv12::set_focus_corners(mask.on, mask.area.radius, mask.area.points, mask.area.point, mask.margin);
        game->qvfr_set_focus_corridor(l.focusCorridor && !l.gaze,  // road focus, fixed foveation (the game logs a change)
                                      l.focusCorridorWidth, l.focusCorridorHeight, l.focusCorridorSpread,
                                      l.focusCorridorBlend, l.focusCorridorShow);
    }
    if (experiment.views4 && !experiment.views4EyeCamera)
        native_quad_focus_visible();  // what the runtime shows of the box (its size may have changed)
    if (game->shows_overlay()) {
        game->live_view(live_view_of(l, live.ini.c_str()));
    }
    logf("live: focus box %.0f%% x %.0f%%, feather %.0f%%, corners %.0f%%, outline %d, gaze %d, offset fixed %d deg, "
         "gaze %d deg, across fixed %d deg, gaze %d deg, gaze dead-zone %.1f deg",
         l.focusFraction * 100, experiment.focus_y() * 100, l.feather * 100, l.cornerRadius * 100, l.border ? 1 : 0,
         l.gaze ? 1 : 0, l.offset.fixed, l.offset.gaze, l.offset.fixedX, l.offset.gazeX, l.gazeDeadzone);
    logf("live: focus shape %ls", focus_shape_text(l.shape).c_str());
    if (FocusImages* images = experiment.replayCompose ? focus_images() : nullptr) {
        // The API path: the focus views' pixels (focus density x box) and the box's size are live; ACE's eye size (the
        // periphery) is live from its launch size down to a quarter of it, above that at the next launch.
        const double boxX = experiment.box_x(l.focusFraction),
                     boxY = experiment.box_y(l.focusFractionY > 0 ? l.focusFractionY : l.focusFraction);
        const Views4Sizes wanted = views4_sizes(live.ini.c_str(), l.focusFraction, l.focusFractionY);
        if (experiment.replayEyeShareX > 0 && experiment.replayEyeShareY > 0) {
            const double bx = std::clamp(boxX, 0.05, 0.6), by = std::clamp(boxY, 0.05, 0.6);
            images->set_size(std::clamp(wanted.focus / experiment.replayEyeShareX / bx, 0.5, 12.0) * bx,
                             std::clamp(wanted.focusHeight / experiment.replayEyeShareY / by, 0.5, 12.0) * by, 0);
            live_density_sent(static_cast<int>(std::lround(wanted.density * 100)));
        }
        images->set_box(boxX, boxY);
        // Periphery texture match; [experiment] replay_periphery_mip_bias (development builds) sets the mip levels
        // itself, in hundredths (-130: 1.3 levels sharper).
        images->set_eye_texture_match(
            l.textureMatch / 100.0,
            simqvfr::kDevBuild ? ini_signed(live.ini.c_str(), L"experiment", L"replay_periphery_mip_bias", 0) / 100.0 : 0.0);
        if (simqvfr::kDevBuild)  // diagnostic switches: development builds only (dev_build.h)
            images->set_live_diag(GetPrivateProfileIntW(L"experiment", L"replay_live_diag", 0, live.ini.c_str()));
        if (simqvfr::kDevBuild) {  // the self-test's fixed head pose and capture burst (development builds)
            const wchar_t* ini = live.ini.c_str();
            dev_pose_set(GetPrivateProfileIntW(L"experiment", L"dev_pose", 0, ini) != 0,
                         static_cast<float>(GetPrivateProfileIntW(L"experiment", L"dev_pose_yaw", 0, ini)),
                         static_cast<float>(GetPrivateProfileIntW(L"experiment", L"dev_pose_pitch", 0, ini)));
            frame_census_set_burst(GetPrivateProfileIntW(L"experiment", L"replay_census_burst", 1, ini));
        }
        // The periphery: live below its launch size (ACE's eyes drawn into a smaller region of its launch-size targets).
        const double launchOuter = experiment.eyeScale > 0 ? experiment.eyeScale : 1.0;
        const double share = std::clamp(wanted.outer / launchOuter, 0.25, 1.0);
        images->set_eye_scale(share);
        if (mv12::running() && mv12::live_eyes_state().offered)  // ACE's Four views with the core's live eyes
            logf(
                "live: API path (four views): the focus box and focus density apply now; the periphery at %.0f%% of "
                "its "
                "launch size (%.0f%% of the native eye, launched at %.0f%%) through the core's live eyes (their lines "
                "say when the launch size holds)%s",
                share * 100, wanted.outer * 100, launchOuter * 100,
                wanted.outer > launchOuter + 1e-6 ? ": above the launch size needs the next launch" : "");
        else if (mv12::running())  // ACE's Four views: its eyes stay at their launch size (its mod ignores the share)
            logf(
                "live: API path (four views): the focus box and focus density apply now; the periphery stays at its "
                "launch size (%.0f%% of the native eye) until the next launch (asked %.0f%%)",
                launchOuter * 100, wanted.outer * 100);
        else
            logf(
                "live: API path: the focus box and focus density apply now; the periphery at %.0f%% of its launch size "
                "(%.0f%% of the native eye, launched at %.0f%%)%s",
                share * 100, wanted.outer * 100, launchOuter * 100,
                wanted.outer > launchOuter + 1e-6 ? ": above the launch size needs the next launch" : "");
    }
    if (experiment.views4 && game_features().liveResolution)
        live_resolution(l);
    else if (experiment.views4)
        logf("live: %ls resizes its views at the next launch (no live resolution yet)", game->info()->shortName);
    if (l.gaze && !gazeAvailable && experiment.composing())
        log_line("live: gaze turned on, but eye tracking was off at launch; it starts at the next launch");
    if (l.border && !experiment.borderAtLaunch && experiment.views4 && !experiment.composing())
        log_line("live: debug_border without views4_compose starts at the next launch");
}

constexpr int64_t kLiveCheckMs = 250;
// A headset menu step's write waits this long after the last step (a slider held or clicked through: one write, one
// re-read, not one per step).
constexpr uint64_t kMenuWriteDebounceMs = 500;

// The ini's keys as the worker last read them (ini_diff.h), for the next read's comparison; on the worker only.
struct KeysSeen {
    std::wstring ini;
    IniKeys keys;
    bool known = false;
} keysSeen;

IniKeys read_ini_keys(const wchar_t* ini) {
    HANDLE file = CreateFileW(ini, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    std::string bytes;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (64ll << 20)) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr))
            read = 0;
        bytes.resize(read);
    }
    CloseHandle(file);
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE) {
        // UTF-16 LE (WritePrivateProfileString keeps a file's encoding): to UTF-8 for the comparison
        const std::wstring_view wide(reinterpret_cast<const wchar_t*>(bytes.data() + 2), (bytes.size() - 2) / 2);
        std::string utf8(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                                                 nullptr, 0, nullptr, nullptr)),
                         '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(),
                            static_cast<int>(utf8.size()), nullptr, nullptr);
        return ini_keys_of(utf8);
    }
    return ini_keys_of(bytes);
}

// This read's keys against the last read's: IniSnapshot::framegenOnly and changedKeys.
void compare_keys(const std::wstring& ini, IniSnapshot& s) {
    IniKeys now = read_ini_keys(ini.c_str());
    if (keysSeen.known && keysSeen.ini == ini) {
        const std::vector<std::string> changed = ini_changed_keys(keysSeen.keys, now);
        s.framegenOnly = ini_framegen_only(changed);  // (nothing changed: only the write time; nothing to re-apply)
        for (const std::string& k : changed)
            s.changedKeys += (s.changedKeys.empty() ? "" : ", ") + k;
        if (s.changedKeys.empty())
            s.changedKeys = "none";
    }
    keysSeen = {ini, std::move(now), true};
}

// The headset menu's and overlay's language ([launcher] language, lang.h): from the launcher's own ini (SIM_QVFR_SETTINGS,
// where its Language card writes, so a change reaches the running game), else the game's copy. Loaded here, on the ini
// worker (each pass), never on the render thread; the menu and overlay show it from their next drawing.
}  // namespace

void follow_language(const wchar_t* ini) {
    static std::wstring loaded = L"";  // nothing yet
    wchar_t settings[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_SETTINGS", settings, MAX_PATH);
    const wchar_t* from = n > 0 && n < MAX_PATH ? settings : ini;
    std::wstring choice = ini_get(from, L"launcher", L"language", L"auto");
    if (choice.empty())
        choice = L"auto";
    if (choice == loaded)
        return;
    loaded = choice;
    const std::wstring code = lang::select(lang::folder_near(layer_directory()), choice);
    logf("language: %ls (%ls)", code.empty() ? L"English" : code.c_str(), choice.c_str());
}

namespace {

IniSnapshot read_snapshot(const wchar_t* ini) {
    IniSnapshot s;
    s.live = read_live(ini);
    s.menu = read_menu_values(ini);
    s.menuPlacement = read_menu_placement(ini);
    s.osd = read_osd_placement(ini);
    s.clock = read_clock_placement(ini);
    s.hotkeys = read_hotkeys(ini);
    s.restartKeys = restart_keys(ini, experiment.views4);
    for (const mod_api::LoadedModSettings& m : mod_api::loaded_mod_settings())
        if (!m.settings.empty())
            s.mods.emplace_back(m.id, mod_api::mod_values(ini, m.id, m.settings));
    return s;
}

void ini_worker_loop() {
    std::unique_lock lock(iniWorker.mutex);
    for (;;) {
        iniWorker.wake.wait_for(lock, std::chrono::milliseconds(kLiveCheckMs),
                                [] { return iniWorker.poke || !iniWorker.writes.empty(); });
        // A menu step last in the queue waits out kMenuWriteDebounceMs from when it was queued (a newer step standing
        // in for it restarts the wait); ini_worker_sync doesn't wait.
        while (!iniWorker.flush && !iniWorker.writes.empty() && iniWorker.writes.back().kind == IniWrite::MenuStep) {
            const uint64_t age = GetTickCount64() - iniWorker.writes.back().queuedMs;
            if (age >= kMenuWriteDebounceMs)
                break;
            iniWorker.wake.wait_for(lock, std::chrono::milliseconds(kMenuWriteDebounceMs - age));
        }
        iniWorker.flush = false;
        iniWorker.poke = false;
        std::deque<QueuedIniWrite> writes;
        writes.swap(iniWorker.writes);
        const std::wstring ini = iniWorker.ini;
        const FILETIME seen = iniWorker.written;
        const uint64_t pass = iniWorker.requested;
        // Numbered in order; a menu step that stood in for an older one skips that one's number.
        const uint64_t through = writes.empty() ? iniWorker.writesDone : writes.back().number;
        lock.unlock();
        for (auto& w : writes)
            w.write();
        if (!ini.empty())  // every pass (one key, ~0.25 ms): the launcher's ini changes without the game's changing
            follow_language(ini.c_str());
        // After its own writes it reads the ini whatever its write time says (a write can leave it unchanged).
        std::optional<IniSnapshot> snapshot;
        WIN32_FILE_ATTRIBUTE_DATA attributes{};
        const bool stamped = !ini.empty() && GetFileAttributesExW(ini.c_str(), GetFileExInfoStandard, &attributes);
        const bool changed = stamped && (!writes.empty() || CompareFileTime(&attributes.ftLastWriteTime, &seen) != 0);
        // The comparison's first keys: the ini as it stands while unchanged since its last read (the launch's), so the
        // first menu step compares too; changed already, the first read applies everything.
        if (stamped && !changed && (!keysSeen.known || keysSeen.ini != ini))
            keysSeen = {ini, read_ini_keys(ini.c_str()), true};
        if (changed) {
            snapshot = read_snapshot(ini.c_str());
            snapshot->writesBefore = through;
            compare_keys(ini, *snapshot);
        }
        lock.lock();
        iniWorker.writesDone = through;
        if (snapshot && ini == iniWorker.ini) {
            if (iniWorker.ready && !iniWorker.ready->framegenOnly) {  // a read not applied yet had other keys changed
                snapshot->framegenOnly = false;
                snapshot->changedKeys = iniWorker.ready->changedKeys + "; then " + snapshot->changedKeys;
            }
            iniWorker.ready = std::move(snapshot);
            iniWorker.written = attributes.ftLastWriteTime;
        }
        iniWorker.done = std::max(iniWorker.done, pass);
        iniWorker.settled.notify_all();
    }
}

// The session record's stints (quad/session_stint.h): a new one when a setting that changes the picture or its cost
// changes. Not the panels' places, the in-game hotkeys' footer or the focus outline. The first snapshot after the
// launch is compared with the ini as the launch read it (read once, here).
struct StintKey {
    MenuValues menu;
    bool operator==(const StintKey&) const = default;
};
std::optional<StintKey> stintKey;

StintKey stint_key(MenuValues values) {
    values.overlay = {};
    values.clock = {};
    values.placement = {};
    values.hotkeyFooter = true;
    values.outline = false;
    return {values};
}

}  // namespace

void stint_key_init() {
    if (!stintKey && !live.ini.empty())
        stintKey = stint_key(read_menu_values(live.ini.c_str()));
}

namespace {

void stint_check(const IniSnapshot& s) {
    const StintKey key = stint_key(s.menu);
    if (stintKey && *stintKey == key)
        return;
    stintKey = key;  // without a key from the launch (a change before the first report): a new stint all the same
    stintGeneration.fetch_add(1, std::memory_order_relaxed);
}

// Starts the worker (once) and points it at `ini`, read from `written` on (a new path drops what it read).
// Under iniWorker.mutex.
void ini_worker_watch(const std::wstring& ini, const FILETIME& written) {
    if (!iniWorker.started) {
        iniWorker.started = true;
        std::thread(ini_worker_loop).detach();  // ends with the process (ExitProcess stops it before teardown)
    }
    if (ini != iniWorker.ini) {
        iniWorker.ini = ini;
        iniWorker.written = written;
        iniWorker.ready.reset();
    }
}

}  // namespace

// Queues a write to the ini (or the launcher's) and wakes the worker; the live reload follows it. Returns
// the write's number: snapshots read after it carry writesBefore >= it. A menu step queued right behind another
// one not yet written replaces it: it writes every value the older one did (only the last in the queue, so a
// write of another kind between them keeps its order).
uint64_t ini_write_later(std::function<void()> write, IniWrite kind) {
    std::lock_guard guard(iniWorker.mutex);
    ini_worker_watch(live.ini, live.written);
    const uint64_t number = ++iniWorker.writesQueued;
    const uint64_t queuedMs = GetTickCount64();
    if (kind != IniWrite::Once && !iniWorker.writes.empty() && iniWorker.writes.back().kind == kind)
        iniWorker.writes.back() = {number, kind, std::move(write), queuedMs};
    else
        iniWorker.writes.push_back({number, kind, std::move(write), queuedMs});
    iniWorker.wake.notify_one();
    return number;
}

// Waits until the writes queued so far are done and the ini has been read after them (tests; the
// session's end, so no change is lost). Bounded: it runs inside the game's xrDestroySession, and a stuck file
// (a scanner, a network drive) must not hang the game; the worker still finishes the writes after it.
void ini_worker_sync() {
    constexpr auto kSyncLimit = std::chrono::seconds(2);
    std::unique_lock lock(iniWorker.mutex);
    if (!iniWorker.started)
        return;
    const uint64_t want = ++iniWorker.requested;
    iniWorker.poke = true;
    iniWorker.flush = true;
    iniWorker.wake.notify_one();
    if (!iniWorker.settled.wait_for(lock, kSyncLimit, [want] { return iniWorker.done >= want; }))
        log_line("live: the ini worker hadn't finished its writes after 2 s: going on (they finish later)");
}

// Applies the ini's live keys when the worker read a change, between display frames. No file access here.
// ---- The scripted size sweep ([experiment] size_sweep; quad/size_sweep.h) ----

namespace {
SizeSweep sizeSweep;
int sizeSweepRefused = 0, sizeSweepClamped = 0;
SizeSweepStep sizeSweepLaunch;
// The ini's live keys the steps are applied over: read when the sweep arms (xrCreateSession's thread) and taken from
// each settings change live_reload applies (the ini worker's snapshot), never read on the frame's thread.
LiveSettings sizeSweepBase;
bool sizeSweepSettingsChanged = false;
uint64_t sizeSweepComposedSeen = 0;

uint64_t composed_frames() { return quad.composed + v4d3d11.composed; }

// Applies table step `i` over the ini's keys; `again`: after a settings change. Logs what landed.
void size_sweep_apply(int i, bool again) {
    const size_t n = sizeSweep.table().size();
    const SizeSweepStep& s = sizeSweep.table()[static_cast<size_t>(i)];
    if (!game_features().liveResolution) {
        if (!again)
            ++sizeSweepRefused;
        logf("size sweep: step %d of %zu: focus %d%% x %d%%, density %d%%: refused: %ls resizes its views at the next "
             "launch (no live resolution)",
             i + 1, n, s.focusPercent, s.focusHeightPercent, s.densityPercent, game->info()->shortName);
        return;
    }
    // The same apply as a headset menu step (live_reload -> live_apply), with the step's box and density, in memory.
    LiveSettings l = sizeSweepBase;
    l.focusFraction = s.focusPercent / 100.0;
    l.focusFractionY = s.focusHeightPercent / 100.0;
    size_sweep_density(s.densityPercent);
    lastFit.set = false;
    live_apply(l);
    if (again) {
        logf("size sweep: step %d re-applied after a settings change", i + 1);
        return;
    }
    const bool capped = lastFit.set && (lastFit.fit.focusCapped || lastFit.fit.outerCapped);
    if (!capped) {
        logf("size sweep: step %d of %zu: focus %d%% x %d%%, density %d%%: applied", i + 1, n, s.focusPercent,
             s.focusHeightPercent, s.densityPercent);
        return;
    }
    ++sizeSweepClamped;
    const Views4Sizes& w = lastFit.wanted;
    const Views4Fit& f = lastFit.fit;
    logf("size sweep: step %d of %zu: focus %d%% x %d%%, density %d%%: clamped: asked focus views %.0f%% x %.0f%% and the "
         "periphery %.0f%% of the native eye, in effect %.0f%% x %.0f%% and %.0f%% (%s%s); composed and compared at what "
         "landed (any size works within the room: not a failure of the game's)",
         i + 1, n, s.focusPercent, s.focusHeightPercent, s.densityPercent, w.focus * 100, w.focusHeight * 100,
         w.outer * 100, f.focus * 100, f.focusHeight * 100, f.outer * 100,
         f.focusCapped ? "focus capped: larger than the launch target allows" : "",
         f.outerCapped ? (f.outerByRoom ? "; periphery capped: the focus views use the width"
                                        : "; periphery capped: larger than the launch target allows")
                       : "");
}

// The launch's values again (the ini's), the density override off.
void size_sweep_restore() {
    size_sweep_density(0);
    if (game && experiment.views4)
        live_apply(sizeSweepBase);
}
}  // namespace

void size_sweep_session_start() {
    size_sweep_density(0);
    sizeSweepRefused = sizeSweepClamped = 0;
    sizeSweepSettingsChanged = false;
    const int seconds = live.ini.empty() ? 0 : GetPrivateProfileIntW(L"experiment", L"size_sweep", 0, live.ini.c_str());
    sizeSweep.configure(0, {});
    if (seconds <= 0)
        return;
    if (!kDevBuild) {
        logf("size sweep: [experiment] size_sweep=%d ignored: development builds only", seconds);
        return;
    }
    if (!experiment.views4) {
        logf("size sweep: [experiment] size_sweep=%d: not run: %ls doesn't run QVFR through the layer's four views this "
             "launch (views4 off: another path, or QVFR off), whose sizes the sweep walks",
             seconds, game && game->info() ? game->info()->shortName : L"this game");
        return;
    }
    sizeSweepBase = read_live(live.ini.c_str());
    const LiveSettings& l = sizeSweepBase;
    const Views4Sizes sizes = views4_sizes(live.ini.c_str(), l.focusFraction, l.focusFractionY);
    sizeSweepLaunch.focusPercent = static_cast<int>(l.focusFraction * 100 + 0.5);
    sizeSweepLaunch.focusHeightPercent =
        static_cast<int>((l.focusFractionY > 0 ? l.focusFractionY : l.focusFraction) * 100 + 0.5);
    sizeSweepLaunch.densityPercent = static_cast<int>(sizes.density * 100 + 0.5);
    sizeSweep.configure(seconds, size_sweep_table(sizeSweepLaunch));
    sizeSweepComposedSeen = composed_frames();
    logf("size sweep: armed for this session: %zu steps, each held %d s of composed frames from the first frame that "
         "composes the game's views (focus %d%% x %d%%, density %d%% last: the launch's), each applied as a headset menu "
         "change is, nothing written to the ini",
         sizeSweep.table().size(), seconds, sizeSweepLaunch.focusPercent, sizeSweepLaunch.focusHeightPercent,
         sizeSweepLaunch.densityPercent);
}

void size_sweep_session_end() {
    if (!sizeSweep.on())
        return;
    const int step = sizeSweep.current();
    if (sizeSweep.session_end()) {
        size_sweep_restore();
        logf("size sweep: the session ended at step %d of %zu: the launch's values applied again, the density override "
             "off",
             step + 1, sizeSweep.table().size());
    }
    size_sweep_density(0);
}

void size_sweep_tick() {
    if (!sizeSweep.on() || sizeSweep.done())
        return;
    const uint64_t composed = composed_frames();
    const bool composedNow = composed != sizeSweepComposedSeen;  // a frame composed the game's views since the last
    sizeSweepComposedSeen = composed;
    if (sizeSweepSettingsChanged) {  // the ini's box back while the override stayed: the step again
        sizeSweepSettingsChanged = false;
        if (const int i = sizeSweep.reapply(); i >= 0)
            size_sweep_apply(i, true);
    }
    const int step = sizeSweep.tick(GetTickCount64(), composedNow);
    if (step >= 0)
        size_sweep_apply(step, false);
    if (sizeSweep.finished()) {
        size_sweep_restore();
        logf("size sweep: done: %zu steps, %d clamped, %d refused (the launch's values applied again)",
             sizeSweep.table().size(), sizeSweepClamped, sizeSweepRefused);
    }
}

void live_reload() {
    if (live.ini.empty())
        return;
    {
        std::lock_guard guard(iniWorker.mutex);
        ini_worker_watch(live.ini, live.written);
    }
    std::optional<IniSnapshot> s;
    {
        std::lock_guard guard(iniWorker.mutex);
        s.swap(iniWorker.ready);
    }
    if (!s)
        return;
    stint_check(*s);
    if (s->framegenOnly) {  // frame generation's keys alone changed (a headset menu step on its sliders): it alone
        live_apply_framegen(s->live);
        static bool logged = false;
        if (!logged) {
            logged = true;
            logf("live: frame generation's keys only (%s): frame generation re-applied (unchanged: focus not "
                 "re-applied; logged once, the same each time after)",
                 s->changedKeys.c_str());
        }
    } else {
        live_apply(s->live);
        if (sizeSweep.running()) {  // (the sweep's base follows the ini; its step is applied again after this)
            sizeSweepBase = s->live;
            sizeSweepSettingsChanged = true;
        }
    }
    simqvfr::upscale::settings_changed(s->menu.dlss);  // the upscaler service's [dlss] (idle unless a mod started it)
    // (The SCS games run their QVFR in the D3D11 layer, views4 off: their own DLSS takes the settings too.)
    if ((experiment.views4 || game_features().layerMultiView) &&
        (game_features().sideLoadedDlss || game->qvfr_focus_dlss())) {
        game->qvfr_set_dlss(s->menu.dlss);  // [dlss], read with the menu's values: the adapter applies a change
        game->qvfr_set_nr(s->menu.nr);      // [dlss_nr] likewise
    }
    if (experiment.replayCompose && experiment.replayDlss)  // the API path: the two presets, live
    {
        // The eyes' preset applies when ACE next makes its DLSS (focus_ngx.h set_presets), not mid-session.
        if (FocusImages* images = focus_images())
            images->set_dlss_presets(s->menu.dlss.eyePreset, s->menu.dlss.focusPreset);
        static int scaleSent = 0;  // the Focus views mode, live
        if (scaleSent != s->menu.dlss.focusScale) {
            scaleSent = s->menu.dlss.focusScale;
            experiment.replayDlssFocusScale = scaleSent;
            if (FocusImages* images = focus_images())
                images->set_size(0, 0, scaleSent / 100.0);
        }
    }
    menu_values_changed(*s);
    ab_values_changed(s->menu);
    menu_placement_changed(s->menuPlacement);
    osd_placement_changed(s->osd);
    clock_placement_changed(s->clock);
    hotkeys_changed(s->hotkeys);
    if (s->restartKeys != live.restartKeys) {
        // A game whose adapter makes QVFR (RF2) applies its sizes at once (live_apply above): nothing waits for a launch.
        if (!game->adapter_qvfr())
            logf("live: %ls-> %ls(applies at the next launch)", live.restartKeys.c_str(), s->restartKeys.c_str());
        live.restartKeys = s->restartKeys;
    }
}

}  // namespace simqvfr::layer
