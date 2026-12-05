// ACC's periphery at DLAA in every in-game DLSS mode, on the API path (api_focus.h), at NVIDIA's NGX API only: ACC's own
// DLSS (NVIDIA's UE4 plugin, linked into the exe) asks NGX's optimal-settings query for its render size in the chosen
// mode, and that answer is made render = output, so ACC draws its eyes at the full size it was offered and its DLSS
// only antialiases them (ACC has no DLAA mode of its own). As ACE's API path does (probe/focus_ngx.cpp, D3D12), here
// through the driver's _nvngx.dll D3D11 exports: the parameter bags it hands out carry the query's callback (in the
// nvngx_dlss.dll ACC loaded), which is detoured; ACC's SuperSampling features are made with DLAA's quality value when
// their render size is their output size. Nothing of ACC's code or memory is touched.
// [experiment] acc_periphery_dlaa (default 1 on the API path).
#pragma once

#include <cstdint>

namespace acc {

// Detours NGX's exports once _nvngx.dll is loaded (cheap to call again; true once installed). `on` false: the query and
// the features pass unchanged (only logged).
bool periphery_dlaa_install(bool on);
void periphery_dlaa_set(bool on);  // live
// R2's room: ACC's render size answered at `percent` of its output (<= 100: the output), its feature made at the
// output. Before ACC asks (once, at its DLSS's start).
void periphery_dlaa_room_probe(int percent);
int periphery_dlaa_room();
// As early as possible (the layer's load): detours NGX's exports the moment _nvngx.dll is mapped (Windows' DLL-load
// notification), before ACC's DLSS asks its render size, which it does once at its start. False: not watching.
bool periphery_dlaa_watch(bool on);

// Our own NGX calls (focus DLAA) are made inside this scope on their thread: the hooks leave them alone.
struct PeripheryDlaaOwnScope {
    PeripheryDlaaOwnScope();
    ~PeripheryDlaaOwnScope();
};

// ACC's DLSS evaluations (one per eye a frame): the last one's output texture (what ACC's post chain reads next) and
// sizes; `sequence` counts them (0: none seen).
struct PeripheryDlaaEval {
    uint64_t sequence = 0;
    void* output = nullptr;  // ID3D11Resource*, not held
    void* colour = nullptr;
    unsigned render[2] = {}, outputSize[2] = {};
    unsigned eyeOutput[2] = {};  // each view's output (its feature's OutWidth x OutHeight; the texture may hold two)
    unsigned outBase[2] = {}, colourBase[2] = {};  // its output and colour subrects' corners
};
PeripheryDlaaEval periphery_dlaa_last_eval();
// The two latest evaluations, older first (one per eye a frame): `two[i].sequence` 0 where none.
void periphery_dlaa_last_two(PeripheryDlaaEval (&two)[2]);
uint64_t periphery_dlaa_sequence();  // the same count, cheaply
// The count at eye `eye`'s latest evaluation (0 left: its colour subrect at x 0; 1 right), 0 before any.
uint64_t periphery_dlaa_eye_sequence(int eye);
// R2's cut (api_focus.h api_focus_set_cut): ACC's eyes drawn at `w` x `h` in their targets' corner, the right eye's at x
// `rightX`: its evaluations then read that region (render subrect and input bases rewritten). w 0: as ACC set them.
void periphery_dlaa_set_cut(unsigned w, unsigned h, unsigned rightX);
// A diagnostic (development builds' Ctrl+Alt+D): called around each of ACC's evaluations with its inputs (`after`
// false) and its output (`after` true); resources not held. Null: none.
// A capture (development builds' Ctrl+Alt+D): ACC's DLSS evaluations' inputs and outputs copied to the CPU at two
// points (the next frame, and about 240 frames on), written to logs\captures\accdlss-<n>-<point>-<eye>-<name>.raw a
// few evaluations after each (no waits inside ACC's calls); its pre-exposure logged every 30 evaluations for 1500.
void periphery_dlaa_capture_arm();
using PeripheryDlaaWatch = void (*)(bool after, bool right, void* colour, void* depth, void* motion, void* exposure,
                                    void* output, float preExposure, float exposureScale, unsigned reset);
void periphery_dlaa_set_watch(PeripheryDlaaWatch watch);
// `resource` is one of the textures ACC's DLSS wrote lately (its pool: a few per eye).
bool periphery_dlaa_is_output(const void* resource);
// On this thread, inside one of ACC's DLSS evaluations: the Direct3D calls seen now are NGX's own, not ACC's.
bool periphery_dlaa_in_eval();

struct PeripheryDlaaTotals {
    bool installed = false, callbackHooked = false;
    uint64_t queries = 0, forced = 0, featuresMade = 0, featuresDlaa = 0, evaluations = 0;
    unsigned lastTarget[2] = {}, lastRender[2] = {};  // the last query's output size and the render size answered
};
PeripheryDlaaTotals periphery_dlaa_totals();

// Tests: the answer the query gets for an output `w` x `h` whose optimal render size NGX gave as `rw` x `rh`.
void periphery_dlaa_answer(bool on, unsigned w, unsigned h, unsigned& rw, unsigned& rh, int mode = 1);
// [experiment] acc_periphery_dlaa: 1 render = output, 2 one part in a thousand under it (before the watch starts).
void periphery_dlaa_mode(int mode);

// Four views (views.cpp; ACC's one method): ACC's DLSS makes a feature per view, and the query's render = output answer
// puts its whole family at 1.0, so the eyes render at their output size (DLAA) and the focus views at the size
// views_set_focus_render gives them (super resolution at Sim-QVFR's focus mode, or DLAA at 1.0). Each feature ACC makes
// is told apart by its output size (an eye's or a focus view's: views_output_rect) and made as Sim-QVFR's DLSS settings
// ask: quality MaxQuality (its render range 50-100% of the output), the eyes with `eyePreset`, the focus views with
// `focusPreset` (0: NGX's default for the mode). A focus feature NGX refuses: the focus views back to UE's size
// (views_set_focus_render(0)), logged, so they render at full size rather than not at all. Presets apply to the next
// features ACC makes (the adapter has the focus views' remade: views_focus_render_renew). `on` false: ACC's features as
// the API path makes them (DLAA at render = output, else unchanged).
void periphery_dlaa_four_views(bool on, int eyePreset, int focusPreset);
// A piece four views' DLSS needs didn't come up this launch (logged, the headset told, Sim-QVFR's part off).
bool periphery_dlaa_four_views_failed();
// Four views: a preset changed live (periphery_dlaa_four_views) remakes each feature of its role at that feature's next
// evaluation, from the parameters ACC made it with, ACC's handle mapped to ours (released with it); its history starts
// again. Without NGX's release detoured: presets at the next ACC start.
// [experiment] acc_four_views_dlss_dll (default 1): `folder` (Sim-QVFR's own nvngx_dlss.dll's, or the player's [dlss]
// folder) put first in the DLSS DLL path list ACC's NGX init hands the driver (NVSDK_NGX_D3D11_Init_Ext /
// Init_ProjectID of _nvngx.dll, detoured with the others at its load), ACC's own paths after it; nothing written into
// the game's folder. The DLL version line (at the first feature) then says which loaded. Before periphery_dlaa_watch;
// empty: off (ACC's own paths only).
void periphery_dlaa_dll_folder(const wchar_t* folder);

// Pure, for the tests: a feature's role by its output size, and how it is made.
enum class DlssFeatureRole { Unknown, Eye, Focus };
// (Eyes and focus views one output size, a periphery as dense as the focus box: a feature rendered below its output is
// a focus view's, one at it an eye's; at focus DLAA both are made alike but for the preset, the eye's taken.)
inline DlssFeatureRole dlss_feature_role(unsigned w, unsigned h, unsigned ow, unsigned oh, const int (&eyeOut)[2],
                                         const int (&focusOut)[2]) {
    if (!ow || !oh)
        return DlssFeatureRole::Unknown;
    const bool eye = static_cast<int>(ow) == eyeOut[0] && static_cast<int>(oh) == eyeOut[1];
    const bool focus = static_cast<int>(ow) == focusOut[0] && static_cast<int>(oh) == focusOut[1];
    if (eye && focus)
        return w < ow || h < oh ? DlssFeatureRole::Focus : DlssFeatureRole::Eye;
    return eye ? DlssFeatureRole::Eye : focus ? DlssFeatureRole::Focus : DlssFeatureRole::Unknown;
}
struct DlssFeatureMake {
    bool change = false;  // the bag rewritten (quality and preset)
    bool dlaa = false;    // render = output
    int quality = 0;      // NVSDK_NGX_PerfQuality_Value (MaxQuality 2)
    unsigned preset = 0;  // the Quality hint (0: left as ACC set it)
};
inline DlssFeatureMake dlss_feature_make(DlssFeatureRole role, unsigned w, unsigned h, unsigned ow, unsigned oh,
                                         int eyePreset, int focusPreset) {
    DlssFeatureMake m;
    if (role == DlssFeatureRole::Unknown || !w || !h || w > ow || h > oh)
        return m;  // (render above output: the room, the API path's)
    m.change = true;
    m.dlaa = w == ow && h == oh;
    m.quality = 2;  // MaxQuality: DLAA at render = output, its range 50-100% of the output below it
    const int preset = role == DlssFeatureRole::Eye ? eyePreset : focusPreset;
    m.preset = preset > 0 ? static_cast<unsigned>(preset) : 0;
    return m;
}

}  // namespace acc
