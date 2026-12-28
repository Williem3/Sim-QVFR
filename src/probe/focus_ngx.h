// P2a: NVIDIA DLSS for the focus views, at the NGX API (the driver's _nvngx.dll exports, which the game's own NGX
// library calls with its arguments unchanged). Detours on CreateFeature / EvaluateFeature read what the game sends
// (logged, and the latest evaluation of each eye kept); our own SuperSampling features, one per focus view, are made
// and evaluated through the same exports inside the game's NGX session. The game's calls pass unchanged, but for the
// eyes' preset override (set_presets) at its feature creation.
#pragma once

#include <d3d12.h>

#include <cstdint>
#include <functional>
#include <string>

#include "live_dlss.h"
#include "ngx_budget.h"

namespace simqvfr::focus_ngx {

// One of the game's DLSS evaluations, as its parameter bag held it.
struct EyeEval {
    uint64_t sequence = 0;  // evaluations seen before this one (0: none kept)
    const void* list = nullptr;  // (identity only) the command list it was recorded on
    uint64_t lifetime = 0;       // NGX's lifetime it was recorded in (lifetime())
    ID3D12Resource *color = nullptr, *depth = nullptr, *motion = nullptr, *output = nullptr, *exposure = nullptr;
    ID3D12Resource *transparency = nullptr, *bias = nullptr;
    std::string colorName, depthName, motionName, outputName, exposureName, biasName;
    float jitter[2] = {}, motionScale[2] = {1, 1};
    float preExposure = 0, exposureScale = 0, sharpness = 0, frameTime = 0;
    bool hasPreExposure = false, hasExposureScale = false, hasFrameTime = false;
    int reset = 0;
    unsigned renderW = 0, renderH = 0;
    unsigned colorBase[2] = {}, depthBase[2] = {}, motionBase[2] = {}, outputBase[2] = {};
    unsigned biasBase[2] = {};  // the bias mask's own subrect base (NGX's Bias_Current_Color_SubrectBase)
};

// The game's SuperSampling feature as it was made (the last one), if the detour saw it.
struct CreateInfo {
    bool seen = false;
    unsigned width = 0, height = 0, outWidth = 0, outHeight = 0;
    int quality = 0, flags = 0;
    unsigned presets[6] = {};  // DLAA, Quality, Balanced, Performance, UltraPerformance, UltraQuality
    bool presetSet[6] = {};
};

// Hooks the exports once _nvngx.dll is loaded (cheap to call again; true once installed).
bool install();
// No NGX hook of ours for the rest of the process (focus_aa=1: the core's FSR instead): install and preload do nothing
// (one line says so).
void forbid();
bool forbidden();
// At instance creation: NVIDIA's NGX core (_nvngx.dll, from the folder the driver registers) loaded and detoured, so the
// game's own load gets the same module and its feature creation is seen (its create flags, presets).
void preload();
bool installed();
// This thread is inside one of the game's NGX evaluations (between its call into NGX's export and its return).
bool inside_evaluation();
// NGX render presets by number (0: the game's own): `eye` for the game's own feature (its eyes, the periphery), set at its
// creation in place of the game's; `focus` for our focus features. While running, the eyes' preset waits for the game's
// next feature, unless set_options' remakeEyes: the eyes' feature is then replaced at its next evaluation by one of ours
// with the same sizes, mode and flags and the new preset (the game's own handle stays the game's). The focus features
// are made again by their owner (focus_preset).
void set_presets(int eye, int focus);
// The focus features' preset as last set: a change while running has the caller make its features again.
int focus_preset();
// jitterX: the share of the game's horizontal jitter NGX is told (the game's eyes and our focus features). ACE's
// single-pass stereo applies half the horizontal jitter it reports (its NDC jitter is over the double-wide target):
// 0.5 tells NGX the shift really drawn; 1 leaves the game's value. peripheryDlaa: the game's eyes at DLAA in every
// in-game DLSS mode (its optimal-settings query answered with render = output, its feature made as DLAA).
// remakeEyes: a live eye preset change remakes the game's feature at its next evaluation; otherwise it waits for the
// game's next feature (a feature remade mid-session with K smeared ACE's right eye).
void set_options(float jitterX, bool peripheryDlaa, bool remakeEyes = false);
float jitter_x();
// The right eye evaluated from copies of its inputs at x 0, its output copied back: NGX's preset K smears the right eye
// read at a subrect base past 0 of the game's double-wide targets.
void set_right_own_inputs(bool on);
// Whether that is on (replay_dlss_right_own_inputs, and not switched off for churning its textures). Our own focus
// features follow it too.
bool right_own_inputs();
// The game's resource transitions (its lists' ResourceBarrier): the right eye's inputs' states, for those copies.
bool watching();
void note_transition(ID3D12Resource* r, D3D12_RESOURCE_STATES after);
// What runs, for the headset menu. Not seen until the game has made its DLSS feature.
struct State {
    bool seen = false, forcedDlaa = false;
    int gameQuality = 0;        // the in-game mode as the game asked (NGX's PerfQuality value)
    unsigned width = 0, height = 0, outWidth = 0, outHeight = 0;  // the eyes' feature as made
    int eyePreset = 0, focusPreset = 0;  // as used (the game's own preset when not overridden)
    bool focusRunning = false;
};
State state();
void note_focus_running(bool running);
bool latest(int eye, EyeEval& out);  // eye 0 / 1 by the colour subrect (x > 0: the right eye)
CreateInfo create_info();
uint64_t game_evaluations();

struct Feature;
// Our SuperSampling feature at the focus size (render = output: DLAA), with the game's flags, quality and presets.
// Recorded into `list`; nullptr (result logged) when NGX refuses.
// outWidth / outHeight (0: as the render size): the output size of a feature that upscales, its mode by the ratio.
// overBudget: set when creation_budget held it back (nullptr returned, NGX not asked: wait, it isn't a refusal).
Feature* make(ID3D12GraphicsCommandList* list, unsigned width, unsigned height, int extraFlags = 0,
              unsigned outWidth = 0, unsigned outHeight = 0, bool* overBudget = nullptr);
void release(Feature* f);
// NGX's optimal-settings answer for `quality` (NVSDK_NGX_PerfQuality_Value) at an output of outW x outH: the render
// size it advises, and the dynamic range a feature of that mode takes (NGX_DLSS_GET_OPTIMAL_SETTINGS's). Asked through
// the callback NGX gave the game, on our feature's own parameters, every key it touches that was set put back after
// (a key it sets for the first time stays: the bag can't remove one): no creation,
// no budget, nothing else. Call it where that feature is never evaluated meanwhile. False: not asked (no callback seen,
// a feature of another lifetime) or refused (`result`, NGX's).
struct OptimalAnswer {
    int result = 0;
    unsigned w = 0, h = 0, maxW = 0, maxH = 0, minW = 0, minH = 0;
};
bool optimal_query(Feature* f, unsigned outW, unsigned outH, int quality, OptimalAnswer& a);
// Every NGX feature creation of ours in this process asks here first, whoever makes it (one owner, one budget:
// BudgetRules, ngx_budget.h). charge: `n` counted when there is room (true); false: nothing counted, the caller waits
// (`wait`: which limit), what it runs stays. charge false: the room looked at only. One line when a wait starts.
// dlaa: DLAA features (render = output), never held by the session's limit (DLAA always reachable).
// focus: a focus view's feature, which may use a creation a decision kept (creation_reserve); anything else never does
// and leaves the last BudgetRules::modeRoom free for a focus mode.
bool creation_budget(unsigned n, const char* who, bool charge, BudgetWait* wait = nullptr, bool dlaa = false,
                     bool focus = false);
// A decision (a focus mode or size sent) keeps the `n` creations it needs now, replacing what that holder kept before:
// true when kept (the decision goes ahead), false: it waits (`wait`: which limit; one line when a wait starts). The
// creations then use them; what isn't used in BudgetRules::holdMs is given back (a line says so).
bool creation_reserve(BudgetUse use, unsigned n, const char* who, BudgetWait* wait = nullptr, bool dlaa = false);
// What `use` kept, given back (a decision superseded or not needing it); `why` for its line (none when nothing kept).
void creation_give_back(BudgetUse use, const char* why);
struct BudgetState {
    uint32_t made = 0, thisMinute = 0;
    BudgetRules rules;
    uint32_t held = 0;  // kept by decisions, not made yet
};
BudgetState budget_state();
void budget_reset_for_tests(const BudgetRules& rules);  // (the tests) emptied, with these rules
// The device's adapter's video memory: this process's usage and the OS's budget for it (false: not known).
bool video_memory(ID3D12Device* device, uint64_t& usage, uint64_t& budget);
// About what a feature of ours took at its creation (the adapter's usage before and after it; 0: not known; NGX may
// take more at its first evaluation).
uint64_t feature_bytes(const Feature* f);
// The live periphery: the game's own DLSS evaluations run on the region of its eye targets in use (lw | lh << 16 |
// ew << 32 | eh << 48: each eye drawn lw x lh of its ew x eh, eye 1 right beside eye 0; 0: off), by a feature of ours
// of that size in place of the game's.
void set_eye_live(uint64_t packed);
// With it, when the game upscales: the region at the output size, ow | oh << 16 | outW << 32 | outH << 48 (0: the
// output x the same share as the render size).
void set_eye_live_out(uint64_t packed);
// Live eyes with the game's own DLSS (live_dlss.h): `region` answers the region the game's work on a list is drawn
// with (the core's list_eye_region; false: not known). While a region below the launch size is drawn for one of the
// game's evaluations, the evaluate detour tells NGX the jitter in the region's pixels (and the vectors' scale when
// they are in uv), a reset on the evaluation the region changed for, and puts the game's values back after its call.
// No feature of ours, no handle swapped. Null: off (the game's evaluations as before).
using LiveRegionOf = bool (*)(ID3D12GraphicsCommandList* list, live_dlss::Region& out);
void set_live_region(LiveRegionOf region);
struct LiveDlssStats {
    uint64_t evaluations = 0;          // the game's evaluations seen with `region` set
    uint64_t live = 0;                 // ... drawn with a region below the launch size
    uint64_t corrected = 0;            // ... whose jitter NGX was told in the region's pixels
    uint64_t resets = 0;               // ... told a reset for a region change
    uint64_t mvUv = 0, mvUnknown = 0;  // live evaluations whose vectors' scale was uv (put right), or not understood
};
LiveDlssStats live_dlss_stats();
// False once NGX has been shut down since the feature was made (the game does that on an upscaling change): the
// feature is dead and must be made again.
bool alive(const Feature* f);
// NGX's lifetime now (bumped by every shutdown): a list holding our evaluation recorded in an older one must not run.
uint64_t lifetime();
// Runs `run` (a submission of lists holding our evaluations) only while `life` is still NGX's lifetime, a shutdown
// waiting for it; false, not run, once NGX was shut down since.
bool in_lifetime(uint64_t life, const std::function<void()>& run);
// Told of the game's own feature releases (the handle) and of NGX shutdowns (nullptr: every handle gone), once install()
// has hooked NGX; one observer (ACE's views4 DLSS extents, which key NGX's handles).
using ReleaseObserver = void (*)(const void* handle);
void set_release_observer(ReleaseObserver observer);
// Called after each of the game's DLSS evaluations, on its list, with what it sent (the D3D12 multi-view route's focus
// DLSS: games/ace/focus_images.cpp). One observer; null removes it.
using AfterEvaluation = void (*)(ID3D12GraphicsCommandList* list, const EyeEval& eval, int eye);
void set_after_evaluation(AfterEvaluation after);

// Frame generation (the core's, layer/framegen.h): after each of the game's DLSS evaluations, on the game's own list,
// its eye's motion vectors and depth copied from their subrect into textures of ours at 0,0, a few in turn per eye (the
// core reads one while the next frames are drawn into the others). Ours rest in kFramegenState between copies. Paused
// from a release of the game's feature or an NGX shutdown to its next feature; the game's inputs' states are as the
// game left them (note_transition), a frame skipped until they are known. Textures of ours replaced (a new size) are
// released 64 evaluations later, never while the GPU may still use them.
inline constexpr D3D12_RESOURCE_STATES kFramegenState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
void set_framegen_copies(bool on);
// The glass inputs' copies (FramegenGlass) with them: only while something reads them (framegen_copy.h
// ace_glass_copies_needed); off (the default) skips them, each view's glass then none (`why` says so).
void set_framegen_glass(bool on);
// The game's opaque scene before its translucent layers (ACE's refraction source opaqueSceneBlur, mip 0), found by the
// replay: copied with each eye's vectors as the glass mask's "before" (FramegenGlass). A reference is held; null drops it.
void set_framegen_opaque(ID3D12Resource* opaque);
// The reactive mask with them (frame generation holds those pixels as frame N drew them: particles, smoke, spray): the
// game's DLSS "bias current colour" mask (EyeEval::bias), its eye's part copied the same way (`texture` null: the
// evaluation had none, or it couldn't be copied: `why`).
struct FramegenReactive {
    ID3D12Resource* texture = nullptr;  // ours
    unsigned base[2] = {};              // where it was in the game's mask
    std::string name;
    int format = 0;                     // the source's (DXGI_FORMAT)
    unsigned sourceW = 0, sourceH = 0;  // the source's size
    const char* why = "";               // why there's none ("" with one)
};
// The glass inputs with them (frame generation's glass mask, framegen_glass_mode): the view's scene colour before its
// translucent layers (the windshield, rain on it, reflections in it, smoke: ACE draws them after its refraction source
// opaqueSceneBlur, whose mip 0 is the opaque scene) and after them (what DLSS is given), the same region copied into
// two textures of ours at 0,0. The core's warp takes their difference as the glass mask (framegen_warp.h
// warp_glass_value). `opaque` null: none this frame (`why`).
struct FramegenGlass {
    ID3D12Resource *opaque = nullptr, *composed = nullptr;  // ours
    unsigned base[2] = {};                                   // where they were in the sources
    std::string opaqueName, composedName;
    int opaqueFormat = 0, composedFormat = 0;  // the sources' (DXGI_FORMAT)
    int opaqueState = 0, composedState = 0;    // the sources' states on the list (as the game left them)
    unsigned opaqueW = 0, opaqueH = 0, composedW = 0, composedH = 0;  // the sources' sizes
    const char* why = "";
};
struct FramegenCopy {
    uint64_t sequence = 0;  // the evaluation copied (EyeEval::sequence)
    ID3D12Resource *motion = nullptr, *depth = nullptr;  // ours (depth null: the game's couldn't be copied)
    unsigned width = 0, height = 0;  // the region copied (the eye as drawn: its render size, or its live part)
    unsigned motionBase[2] = {}, depthBase[2] = {};  // where it was in the game's textures
    float jitter[2] = {}, motionScale[2] = {1, 1};   // the game's (EyeEval)
    float frameTime = 0;                              // the game's frame time for that evaluation (ms)
    std::string motionName, depthName;
    bool depthStaged = false;  // the depth copied whole into a stage first (a depth-stencil source: framegen_copy.h)
    unsigned motionSamples = 0, depthSamples = 0;  // the sources' sample counts (1: single-sample)
    int motionFormat = 0, depthFormat = 0;         // the sources' formats (DXGI_FORMAT)
    FramegenReactive reactive;                     // the game's bias mask's copy (the eyes only)
    FramegenGlass glass;                           // the scene before and after its translucent layers
};
// The latest copy of view `view` (0-1 the eyes, 2-3 their focus views; false: none, off, or paused).
bool framegen_copy(int view, FramegenCopy& out);
// The focus views' own (views 2-3): after our focus DLSS evaluations (ACE's replay, games/ace/replay_post.cpp), on the
// same list, each focus eye's vectors and depth (both eyes side by side in one texture each, eye e at base e * width)
// copied into textures of ours at 0,0, as the eyes' copies (a ring per view, the same pause and retirement). Each source
// is in `motionState` / `depthState` on the list there and is put back in it.
struct FocusSource {
    ID3D12Resource *motion = nullptr, *depth = nullptr;
    // The glass inputs (FramegenGlass): the focus scene before its translucent layers (our refraction source's mip 0)
    // and after them (our focus DLSS's colour), side by side as the vectors, each in its state on the list; null: none.
    ID3D12Resource *opaque = nullptr, *colour = nullptr;
    D3D12_RESOURCE_STATES opaqueState = D3D12_RESOURCE_STATE_COMMON, colourState = D3D12_RESOURCE_STATE_COMMON;
    std::string opaqueName, colourName;
    const char* glassWhy = "";  // why there are none (opaque or colour null)
    D3D12_RESOURCE_STATES motionState = D3D12_RESOURCE_STATE_COMMON, depthState = D3D12_RESOURCE_STATE_COMMON;
    unsigned width = 0, height = 0;  // each focus eye's render
    unsigned base[2][2] = {};        // eye e's top-left in the sources
    uint64_t sequence[2] = {};       // the game's evaluation of each eye the focus evaluation followed (EyeEval::sequence)
    float jitter[2][2] = {};         // the game's NGX jitter of each eye (as EyeEval: the rule of framegen_copy.h applies)
    float motionScale[2][2] = {{1, 1}, {1, 1}};  // as our focus evaluations were told
    float frameTime = 0;
    std::string motionName, depthName;
};
void framegen_focus_after(ID3D12GraphicsCommandList* list, const FocusSource& source);
uint64_t framegen_focus_copies_made();  // focus frames copied (both views each)
// Copies being made: asked for, the game's DLSS made and not released or shut down since.
bool framegen_running();
// The game's evaluations so far (both eyes): the core's hand-overs against them in the log.
uint64_t framegen_copies_made();

struct Inputs {
    ID3D12Resource *color = nullptr, *depth = nullptr, *motion = nullptr, *output = nullptr, *exposure = nullptr;
    unsigned base[2] = {};  // every input's and the output's subrect base (one eye of a side-by-side target)
    unsigned outBase[2] = {};  // the output's own base when `ownOutBase` (a feature that upscales)
    bool ownOutBase = false;
    unsigned width = 0, height = 0;
    float jitter[2] = {}, motionScale[2] = {1, 1};
    const EyeEval* game = nullptr;  // pre-exposure, exposure scale, sharpness, frame time copied as the game set them
    bool reset = false;
};
// Records our evaluation into `list` (inputs in shader-resource states, output in UNORDERED_ACCESS). False when NGX
// refuses (logged a few times).
bool evaluate(ID3D12GraphicsCommandList* list, Feature* f, const Inputs& in);

}  // namespace simqvfr::focus_ngx
