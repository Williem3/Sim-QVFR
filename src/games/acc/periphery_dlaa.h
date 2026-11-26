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

}  // namespace acc
