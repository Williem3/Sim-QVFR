// Sim-QVFR's own DLSS for a game that ships none (engine/dlss_views.h): the player's settings, [dlss] in sim-qvfr.ini,
// shared by the launcher's DLSS pane, the headset menu's DLSS page and the game's adapter (at launch and live). A game
// has them with games::GameFeatures::sideLoadedDlss. The inputs' diagnostics stay the game's [experiment] keys.
// Before [dlss], LMU had these as [experiment] lmu_dlss, lmu_dlss_folder, lmu_dlss_focus_scale, lmu_dlss_preset and
// lmu_dlss_eye_preset: each is read from there while [dlss] lacks it.
#pragma once

#include <cstddef>
#include <cstdlib>
#include <cwchar>
#include <string>

#include <windows.h>

#include "../ini_put.h"
#include "../i18n.h"
#include "dlss_math.h"

namespace simqvfr {

struct DlssSettings {
    bool on = false;       // on: DLSS on the eyes and the focus views (live)
    std::wstring folder;   // folder: another nvngx_dlss.dll's (empty: the one Sim-QVFR includes; next launch)
    int focusScale = 100;  // focus_scale: the focus views' mode, percent of their size each way (kDlssFocusModes; live)
    int focusPreset = 0;   // focus_preset: their NGX preset, 0 NGX's default for the mode (kDlssFocusPresets; live)
    int eyePreset = 11;    // eye_preset: the eyes' (the periphery's) NGX preset, K or F (kDlssEyePresets; live)
    // texture_sharpening: textures sampled sharper under DLSS, NVIDIA's mip bias (kDlssTextureSharpening; live): 0 off,
    // 1 the focus views, 2 the focus views and the eyes (engine/dlss_views.h dlss_mip_bias).
    int textureSharpening = 0;
    // car_vectors: the game's other cars' own motion in DLSS's vectors where the game's side tracks them (LMU:
    // games/lmu/mvr_pass.h mvr_car_slots); with DLSS on at launch only (next launch). On: moving cars stay clean.
    bool carVectors = true;
    // car_motion: where that motion comes from (kDlssCarMotionSources; next launch): 0 the CPU's tracking of each car's
    // draws ("tracking"), 1 NVIDIA's optical flow on the GPU ("flow", experimental; engine/flow_cars.h, nvof_flow.h):
    // no per-draw tracking, so less CPU, and Game Lighting Enhancement (which needs the tracking) off for that run.
    // Offered only in a build with the Optical Flow SDK (kOpticalFlowBuilt); otherwise read as tracking.
    int carMotion = 0;
    // upscaler: what runs the views, 0 NVIDIA DLSS ("dlss"), 1 AMD FSR ("fsr"; live; engine/dlss_views.h
    // DlssRun::upscaler). The SCS games take it as the player sets it (the launcher's Upscaler, the headset menu's); LMU
    // only where its [experiment] lmu_fsr=1 allows it, else DLSS. Without an NVIDIA RTX card FSR runs either way.
    int upscaler = 0;
    // light_glow: DLSS's exposure lowered so it keeps very bright lights for the game's bloom, percent (kDlssLightGlow;
    // live; engine/dlss_views.h DlssRun::lightGlow): 0 off. Night headlights and floodlights keep their glow.
    // kDlssLightGlowBright (200): Bright lights instead, the drawn view's peaks merged over the upscaler's output
    // (fabz011's PR 41; DLSS's exposure left as it is; under AMD FSR too).
    int lightGlow = 0;
    // fsr_version: AMD FSR's version where FSR runs (kFsrVersions; live): 0 the newest AMD's runtime offers on the GPU
    // ("auto": FSR 4 where the GPU has it, else FSR 3.1), 3 FSR 3.1 ("3.1") even where FSR 4 is offered.
    int fsrVersion = 0;
    // periphery: the eyes (the periphery) upscaled as well as the focus views (next launch), where the game's side can
    // leave them out (Assetto Corsa). Off: the focus views only, the periphery as the game drew it, for headroom.
    bool periphery = true;
    bool operator==(const DlssSettings&) const = default;
};

// This build has NVIDIA's Optical Flow SDK (CMake: NVOF_SDK_DIR): the cars' motion may come from the flow.
#ifdef SIM_QVFR_NVOF_BUILT
inline constexpr bool kOpticalFlowBuilt = true;
#else
inline constexpr bool kOpticalFlowBuilt = false;
#endif

// The choices offered, each a value and its name. NGX's presets by number (dlss_math.h preset_name): F 6, K 11, M 13.
struct DlssChoice {
    int value;
    const wchar_t* name;
};
inline constexpr DlssChoice kDlssFocusModes[] = {
    {100, L"DLAA"}, {77, I18N(L"Ultra quality")}, {67, I18N(L"Quality")}, {58, I18N(L"Balanced")},
    {50, I18N(L"Performance")}};
// The same modes as AMD FSR names them (engine/fsr_upscale.h): its native AA for DLAA; FSR takes any render size.
inline constexpr DlssChoice kFsrFocusModes[] = {
    {100, I18N(L"Native AA")}, {77, I18N(L"Ultra quality")}, {67, I18N(L"Quality")}, {58, I18N(L"Balanced")},
    {50, I18N(L"Performance")}};
// The focus views' preset: NGX's default for the mode (K; M at Performance), or either.
inline constexpr DlssChoice kDlssFocusPresets[] = {{0, I18N(L"Default")}, {11, L"K"}, {13, L"M"}};
// The eyes': K, the steadier, or F, the older model at about half the cost with more aliasing (eye tracking keeps that
// out of where you look; K suits a fixed focus).
inline constexpr DlssChoice kDlssEyePresets[] = {{11, I18N(L"K (steadier)")}, {6, I18N(L"F (cheaper)")}};
// Textures sampled sharper where DLSS works (NVIDIA's mip bias): off, the focus views only, or the eyes too.
inline constexpr DlssChoice kDlssTextureSharpening[] = {
    {0, I18N(L"Off")}, {1, I18N(L"Focus only")}, {2, I18N(L"Focus and periphery")}};
// The lights' glow kept under DLSS (light_glow): off, DLSS's exposure lowered some (low) or more (high).
// Bright lights (200, experimental): the drawn view's brightest texels put back over the upscaler's output before the
// game's bloom (engine/dlss_views.h DlssRun::lightGlow), DLSS's exposure as it is.
inline constexpr int kDlssLightGlowBright = 200;
inline constexpr DlssChoice kDlssLightGlow[] = {{0, I18N(L"Off")},
                                                {50, I18N(L"Low")},
                                                {100, I18N(L"High")},
                                                {kDlssLightGlowBright, I18N(L"Bright lights (experimental)")}};
// Where the other cars' motion comes from (car_motion): the CPU's tracking, or NVIDIA's optical flow (experimental).
inline constexpr DlssChoice kDlssCarMotionSources[] = {{0, I18N(L"Tracking")}, {1, I18N(L"Optical flow")}};
// The player's choice of the optical flow for the cars' motion, as it takes effect: DLSS on, the cars' motion on, the
// flow chosen, a build with it (engine/flow_cars.h adds the run's test keys).
inline bool dlss_flow_chosen(const DlssSettings& s) {
    return kOpticalFlowBuilt && s.on && s.carVectors && s.carMotion == 1;
}
// The upscaler ([dlss] upscaler) where a game offers both on an RTX PC (the SCS games' card): its makers' own names.
inline constexpr DlssChoice kUpscalers[] = {{0, L"DLSS"}, {1, L"FSR"}};
// AMD FSR's version ([dlss] fsr_version): FSR 4 (the newest the GPU has: FSR 3.1 where it has no FSR 4) or FSR 3.1.
inline constexpr DlssChoice kFsrVersions[] = {{0, L"FSR 4"}, {3, L"FSR 3.1"}};
// The same under AMD FSR: its auto exposure has no scale, so only Bright lights (FSR card, headset menu under FSR).
inline constexpr DlssChoice kFsrLightGlow[] = {{0, I18N(L"Off")},
                                               {kDlssLightGlowBright, I18N(L"Bright lights (experimental)")}};

// `value`'s place in `list`: the exact one, else (`nearest`) the closest value, else the first.
template <size_t N>
int dlss_choice_index(const DlssChoice (&list)[N], int value, bool nearest = false) {
    int best = 0;
    for (size_t i = 0; i < N; ++i) {
        if (list[i].value == value)
            return static_cast<int>(i);
        if (nearest && std::abs(list[i].value - value) < std::abs(list[best].value - value))
            best = static_cast<int>(i);
    }
    return best;
}

// The value `step` places on from `value`'s (no wrap: the ends hold).
template <size_t N>
int dlss_choice_step(const DlssChoice (&list)[N], int value, int step) {
    int at = dlss_choice_index(list, value, true) + step;
    at = at < 0 ? 0 : at >= static_cast<int>(N) ? static_cast<int>(N) - 1 : at;
    return list[at].value;
}

template <size_t N>
const wchar_t* dlss_choice_name(const DlssChoice (&list)[N], int value) {
    return list[dlss_choice_index(list, value, true)].name;
}

// A preset as the ini holds it: its letter, "" for 0 (NGX's default).
inline const wchar_t* dlss_preset_letter(int preset) {
    static const wchar_t* const letters[] = {L"",  L"A", L"B", L"C", L"D", L"E", L"F", L"G",
                                             L"H", L"I", L"J", L"K", L"L", L"M", L"N", L"O"};
    return preset >= 0 && preset <= 15 ? letters[preset] : L"";
}

namespace dlss_detail {

// [section] key, or nothing (`found` false) when the file has no such key.
inline std::wstring read_text(const wchar_t* ini, const wchar_t* section, const wchar_t* key, bool& found) {
    wchar_t text[MAX_PATH] = {};
    GetPrivateProfileStringW(section, key, L"\x01", text, MAX_PATH, ini);
    found = !(text[0] == L'\x01' && text[1] == 0);
    return found ? std::wstring(text) : std::wstring();
}

// [dlss] key, else the old [experiment] key (an ini from before [dlss]).
inline std::wstring read_either(const wchar_t* ini, const wchar_t* key, const wchar_t* oldKey, bool& found) {
    std::wstring text = read_text(ini, L"dlss", key, found);
    if (!found && oldKey)
        text = read_text(ini, L"experiment", oldKey, found);
    return text;
}

}  // namespace dlss_detail

inline DlssSettings read_dlss_settings(const wchar_t* ini) {
    DlssSettings s;
    if (!ini)
        return s;
    using dlss_detail::read_either;
    bool found = false;
    const std::wstring on = read_either(ini, L"on", L"lmu_dlss", found);
    s.on = found && !on.empty() && _wtoi(on.c_str()) != 0;  // lmu_dlss=1 (the eyes only, once) reads as on
    s.folder = read_either(ini, L"folder", L"lmu_dlss_folder", found);
    const std::wstring scale = read_either(ini, L"focus_scale", L"lmu_dlss_focus_scale", found);
    if (found && !scale.empty())  // a value between the modes snaps to the nearest
        s.focusScale = kDlssFocusModes[dlss_choice_index(kDlssFocusModes, _wtoi(scale.c_str()), true)].value;
    const std::wstring focusPreset = read_either(ini, L"focus_preset", L"lmu_dlss_preset", found);
    const int focus = dlss::preset_from_text(focusPreset.c_str(), 0);
    s.focusPreset = kDlssFocusPresets[dlss_choice_index(kDlssFocusPresets, focus)].value;  // another: NGX's default
    const std::wstring eyePreset = read_either(ini, L"eye_preset", L"lmu_dlss_eye_preset", found);
    int eye = dlss::preset_from_text(eyePreset.c_str(), -1);
    if (eye < 0)  // the old empty lmu_dlss_eye_preset: as the focus views' (NGX's default for DLAA: K)
        eye = focus == 6 ? 6 : 11;
    s.eyePreset = eye == 6 ? 6 : 11;
    const std::wstring sharpening = dlss_detail::read_text(ini, L"dlss", L"texture_sharpening", found);
    if (found && !sharpening.empty())
        s.textureSharpening =
            kDlssTextureSharpening[dlss_choice_index(kDlssTextureSharpening, _wtoi(sharpening.c_str()), true)].value;
    const std::wstring cars = dlss_detail::read_text(ini, L"dlss", L"car_vectors", found);
    s.carVectors = !found || cars.empty() || _wtoi(cars.c_str()) != 0;
    const std::wstring motion = dlss_detail::read_text(ini, L"dlss", L"car_motion", found);
    s.carMotion = found && (_wcsicmp(motion.c_str(), L"flow") == 0 || motion == L"1") ? 1 : 0;
    const std::wstring upscaler = dlss_detail::read_text(ini, L"dlss", L"upscaler", found);
    s.upscaler = found && (_wcsicmp(upscaler.c_str(), L"fsr") == 0 || upscaler == L"1") ? 1 : 0;
    const std::wstring glow = dlss_detail::read_text(ini, L"dlss", L"light_glow", found);
    if (found && !glow.empty())
        s.lightGlow = kDlssLightGlow[dlss_choice_index(kDlssLightGlow, _wtoi(glow.c_str()), true)].value;
    const std::wstring fsrVersion = dlss_detail::read_text(ini, L"dlss", L"fsr_version", found);
    s.fsrVersion = found && (fsrVersion == L"3" || fsrVersion == L"3.1") ? 3 : 0;  // "auto" (or none): the newest
    const std::wstring periphery = dlss_detail::read_text(ini, L"dlss", L"periphery", found);
    s.periphery = !found || periphery.empty() || _wtoi(periphery.c_str()) != 0;
    return s;
}

inline bool write_dlss_settings(const wchar_t* ini, const DlssSettings& s) {
    bool ok = ini_put(ini, L"dlss", L"on", s.on ? 1 : 0);
    ok &= ini_put(ini, L"dlss", L"folder", s.folder.c_str());
    ok &= ini_put(ini, L"dlss", L"focus_scale", kDlssFocusModes[dlss_choice_index(kDlssFocusModes, s.focusScale, true)].value);
    const int focus = kDlssFocusPresets[dlss_choice_index(kDlssFocusPresets, s.focusPreset)].value;
    ok &= ini_put(ini, L"dlss", L"focus_preset", focus ? dlss_preset_letter(focus) : L"");
    ok &= ini_put(ini, L"dlss", L"eye_preset", dlss_preset_letter(s.eyePreset == 6 ? 6 : 11));
    ok &= ini_put(ini, L"dlss", L"texture_sharpening",
                  kDlssTextureSharpening[dlss_choice_index(kDlssTextureSharpening, s.textureSharpening, true)].value);
    ok &= ini_put(ini, L"dlss", L"car_vectors", s.carVectors ? 1 : 0);
    ok &= ini_put(ini, L"dlss", L"car_motion", s.carMotion == 1 ? L"flow" : L"tracking");
    ok &= ini_put(ini, L"dlss", L"upscaler", s.upscaler == 1 ? L"fsr" : L"dlss");
    ok &= ini_put(ini, L"dlss", L"light_glow", kDlssLightGlow[dlss_choice_index(kDlssLightGlow, s.lightGlow, true)].value);
    ok &= ini_put(ini, L"dlss", L"fsr_version", s.fsrVersion == 3 ? L"3.1" : L"auto");
    ok &= ini_put(ini, L"dlss", L"periphery", s.periphery ? 1 : 0);
    return ok;
}

}  // namespace simqvfr
