// ACC's API-level QVFR, route R1 (api_focus.h).
#include "engine/d3d11_copy_guard.h"
#include "api_focus.h"

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../dev_build.h"
#include "../../engine/context_hooks.h"
#include "../../engine/d3d11_section_timer.h"
#include "../../engine/d3d11_state_guard.h"
#include "../game_notice.h"
#include "../../engine/code_patch.h"
#include "../../engine/object_vtable.h"
#include "../../log.h"
#include "../../quad/d3d11_view_resample.h"
#include "../../quad/offaxis_focus.h"
#include "../../probe/d3d11_capture.h"
#include "focus_dlaa.h"
#include "../../engine/ngx_dlss.h"
#include "periphery_dlaa.h"
#include "engine/dxbc_patch.h"
#include "engine/nvapi_stereo.h"
#include "focus_view.h"
#include "room_plan.h"
#include "rt_cpu.h"
#include "api_focus_trace.h"
#include "pass_classify.h"
#include "engine/gpu_marks.h"
#include "../../quad/d3d11_fixation.h"
#include "../qvfr_off.h"
#ifdef SIM_QVFR_MOD_BUILD
#include "../../mod_api/core_shim.h"
#include "../../mod_api/mod.hpp"
#endif

// GPU progress marks (engine/gpu_marks.h): counters for their details
static uint64_t marksDraws = 0, marksDispatches = 0, marksBatches = 0;

namespace acc {
namespace {

// fopen for writing a dump file (null when it can't be opened).
FILE* open_write(const wchar_t* path, const wchar_t* mode) {
    FILE* f = nullptr;
    return _wfopen_s(&f, path, mode) == 0 ? f : nullptr;
}

namespace hooks = simqvfr::context_hooks;
namespace fv = focus_view;
namespace pc = pass_classify;
using Microsoft::WRL::ComPtr;

constexpr int kSlots = 8;            // constant buffer slots looked at per stage
constexpr UINT kViewBytes = 8192;    // UE's View pool size in ACC (2026-11-15 census)
constexpr UINT kInstancedBytes = 4096;  // InstancedView's
constexpr int kMaxView = 8190;  // a focus view at most (the atlas holds two across: 16384 pixels)
constexpr int kGap = 2;              // between the pair's two views, as UE lays out its eyes

ApiFocusConfig config;
ComPtr<ID3D11Device> device;
ComPtr<ID3D11DeviceContext1> context1;
std::mutex mutex;  // the context's observers (UE's render thread) and the frame end
ApiFocusTotals totals;
std::atomic<uint64_t> frame{0};

// R1 step 8: what the focus views cost. GPU: timestamps around each piece of our work, one frame in
// acc_api_gpu_timing_every (engine/d3d11_section_timer.h); gate frames aren't sampled (their read-backs stall).
// CPU: every observer's time on the game's render thread (the CPU copies of its buffers, the decisions, our work).
enum GpuSection {
    kGpuPrepass, kGpuBase, kGpuVelocity, kGpuTranslucent, kGpuEyeDraw, kGpuEyeMask, kGpuEyeTrace, kGpuEyeDispatch,
    kGpuHzb, kGpuClear, kGpuFog, kGpuDlaa, kGpuVirtualCopy, kGpuTone, kGpuPaste, kGpuBatch, kGpuGameDraw,
    kGpuGameDispatch, kGpuGameClear, kGpuSections
};
const char* const kGpuSectionName[kGpuSections] = {
    "prepass", "base pass", "velocity", "translucency", "per-eye draws", "shadow masks", "reflections (traced)",
    "per-eye dispatches", "HZB", "twin clears", "fog volumes", "DLAA", "colour copy", "tone mapping", "paste",
    "two-eye draws (batched)", "ACC's draws", "ACC's dispatches", "ACC's clears"};
simqvfr::D3D11SectionTimer gpuTimer;
// ACC's own work timed (acc_api_gpu_game, sampled frames only): what R2's room made larger (2026-11-26 run 19:19: the
// GPU 14-18 ms a frame against ~13.5 before it). A clear is timed from its observer to the next observed call.
bool gamePieceOpen = false;
void end_game_piece(ID3D11DeviceContext* c) {
    if (!gamePieceOpen)
        return;
    gamePieceOpen = false;
    gpuTimer.end(c);
}
std::string target_label(ID3D11View* v) {
    if (!v)
        return "no target";
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    D3D11_RESOURCE_DIMENSION dim{};
    if (r)
        r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return "not 2D";
    D3D11_TEXTURE2D_DESC d{};
    static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
    char t[64];
    std::snprintf(t, sizeof(t), "%ux%u f%d", d.Width, d.Height, static_cast<int>(d.Format));
    return t;
}
void begin_game_piece(ID3D11DeviceContext* c, int section, const std::string& label) {
    if (!config.gpuGame || !gpuTimer.sampling() || gamePieceOpen)
        return;
    gpuTimer.begin(c, section, label);
    gamePieceOpen = true;
}
double windowObserverMs = 0, windowMapMs = 0, windowEyeCpuMs = 0, windowToneCpuMs = 0;
uint64_t windowObserverCalls = 0;
// Per A/B group (0: the focus views on, 1: off), frames that count (no gate, no census): the render thread's time in
// our observers and the wall time from one frame end to the next.
// Group 0: ON; 1-3: one part left out (scene draws, per-eye passes, DLAA + tone + paste); 4: all of it left out.
// 5: every draw of ours left out (our buffer writes, binds and clears kept); 6: and our buffer uploads too.
constexpr int kAbGroups = 10;
const char* const kAbGroupName[kAbGroups] = {"ON", "without the scene draws", "without the per-eye passes",
                                             "without DLAA, tone mapping and paste", "OFF (all, the hooks still watching)",
                                             "without any draw (writes, binds, clears kept)",
                                             "without any draw or buffer upload (binds, clears kept)",
                                             "without any draw, upload or target switch (other binds kept)",
                                             "without any draw, upload or bind (clears kept)",
                                             "interleaved (the two-eye draws not batched)"};
void flush_batch(int why);               // the batched two-eye draws executed (why: kFlushWhy)
// [experiment] acc_rt_mvr_sticky: the MVR state kept across back-to-back MVR draws put back (why: StickyWhy)
enum StickyWhy {
    kStickyNotMvr, kStickyNotCut, kStickyLegacy, kStickyTargets, kStickyClear, kStickyDispatch, kStickyMap,
    kStickyBind, kStickyOurWork, kStickyFrameEnd, kStickyOtherDraw, kStickyWhyCount
};
void sticky_flush(int why);
bool postPhase = false;                 // ACC's post chain's twins swapped in (swap_phase)
// MVR stage 2: the focus views' prepass and base pass come from the room (ACC's draws with their focus views, the rest
// redrawn into the room), copied into the twins after them; roomPhase: a redraw into the room (its Views' rectangles
// in the room, the game's own targets and buffer size).
bool roomPhase = false;
int mvr_room_x();
bool mvrOn = false;
// The last frame's way, for the overlay's badge: 0 none (multi-view off), 1 NVIDIA's, 2 instancing (SMVR), 3 on but not
// drawn (the focus views in passes of their own: the room didn't fit, or no twins).
std::atomic<int> multiViewWay{0};
bool mvrActive = false;   // this frame (taken from mvrOn at its start: Ctrl+Alt+M flips mvrOn)
// Ctrl+Alt+D with MVR on (2026-11-26, the broken focus views of run 20:24): three frames after the dump, each with
// one source of the focus views' prepass and base pass, the base pass's first target (room and twin) dumped:
// 1 MVR's draws alone (no redraws into the room), 2 the redraws into the room alone (no MVR), 3 MVR off (the twins).
int mvrIsolate = 0;            // this frame's (0: none)
uint64_t mvrIsolateAt[3] = {~0ull, ~0ull, ~0ull};
bool drawWasMvr = false;  // the draw being observed was drawn with its focus views (its redraw not needed)
bool mvrRoomDirty = false;
std::vector<ComPtr<ID3D11RenderTargetView>> roomCleared;  // targets whose room was cleared this frame
std::vector<ComPtr<ID3D11View>> roomTargets;               // the game's target views the room was drawn into this frame
uint64_t gbTargetsSerial = 1, roomTargetsSerial = 0, roomInputsSerial = 0;
std::vector<ComPtr<ID3D11Resource>> roomInputs;            // twins copied into the room this frame (DBuffer)
ComPtr<ID3D11Resource> roomDepth;
void room_to_twins();
void mvr_pixel_verdicts();
void enter_room();
void leave_room();
UINT gbRtCount = 0;  // the game's bound targets (on_targets): which pass a two-eye draw is
bool gbDsv = false;
// Where the eyes look, how far (quad/d3d11_fixation.h): ACC's scene depth (the base pass's depth target, bound beside
// three or more colour targets) read round the left focus box's centre in the left eye's rectangle (the cut's corner
// when the room runs), UE's reversed infinite depth (view z = near / depth, near = the projection's m[14] in cm). The
// layer aims both eyes' focus boxes at that point (GameAdapter::qvfr_fixation_m): what the old QVFR route did for ACC
// (2026-11-19), back on the API path (2026-11-28). [experiment] acc_fixation=0: parallel boxes.
#ifdef SIM_QVFR_MOD_BUILD
sqvfr::Fixation fixation;  // ACC's mod: the core's service (host->fixation_*), as any SDK mod
#else
simqvfr::D3D11Fixation fixation;
#endif
Microsoft::WRL::ComPtr<ID3D11Texture2D> fixationDepth;
bool fixationOn = false;
ComPtr<ID3D11Resource> mvrBaseTarget, mvrDepthTarget;  // what the MVR base pass drew into this frame (the dump)
bool mvrDumped = false;
// R2, the cut (docs/recon-acc.md "R2: room in ACC's targets"): the eyes drawn at the live periphery's share of their
// size, into the top left of ACC's own targets laid out as the focus pair is (eye 1 at cutW + 2), up to ACC's DLSS,
// which upscales them to their output. cutPhase: the cut's set swapped in around one of ACC's own draws.
// A clear of a game texture that has no twin yet, this frame: the twin made later in the frame (at the first redraw
// into it) takes it. ACC's render-target pool hands out a new texture now and then; its twin was made after ACC
// cleared it, uninitialised, and the focus views read that for one frame: the decal buffers' twins (three format-90
// eye-size targets before the base pass) left the road, kerbs and stands at a third of their light, the "black road"
// flashes in the focus area (2026-11-25: 11 of 11 events in three runs fell on such a twin's creation).
struct PendingClear {
    uint64_t frame = ~0ull;
    float color[4] = {};
    D3D11_RENDER_TARGET_VIEW_DESC view{};
};
std::unordered_map<ID3D11Resource*, PendingClear> pendingClears;
uint64_t noteClearsNoTwin = 0, noteClearsReplayed = 0;
bool cutPhase = false;
// Development switches for the 2026-11-25 run (Ctrl+Alt+4, Ctrl+Alt+5): 4, the eye-size tone pass's vertex parameters
// kept as ACC wrote them (the focus area darker toward its edges: a vignette of its own?); 5, the cut held off (the
// black pop-in while driving: does it need the cut?).
bool toneEyeVs = false, cutHeldOff = false;
// The cut's per-draw path as before 2026-11-26 (state read back and put back around every cut draw), for an A/B in one
// run against the bound-state path (Ctrl+Alt+4 in development builds; the tone pass's VS switch it replaced is done).
bool cutLegacy = false;
// The tone pass's large vertex parameter buffer (2048 B) left as ACC wrote it while the DrawRectangle buffer (64 B) is
// mapped: with every VS buffer left (switch 4) the focus area's brightness matched the eye's but its image was zoomed
// x5; mapped, the focus area was darker with a falloff of its own extent (2026-11-25 analysis, dumps 1006/4053/7859).
// On by default; Ctrl+Alt+6 back to mapping it (A/B).
bool toneKeepBigVs = true;
// Ctrl+Alt+7: the focus views' tone redraw reads a 1x1 white texture instead of each of the pass's inputs that has no
// twin (static textures: the 1024x1024 BC t2 there, 2026-11-25 analysis: a mask stretched over the eye would make the
// focus area's own falloff). Ctrl+Alt+8: the focus views' work all left out (the eyes alone in the headset): is the
// road's black pop-in ACC's own?
bool toneWhiteInputs = false, focusAllOff = false;
// The tone pass's vignette for the focus redraw (default on; Ctrl+Alt+6 toggles it for an A/B): UE turns the pass's
// UV into a pixel by the colour extent and then into a screen position by the eye's clip-to-pixel rule
// (VS0 [Extent.xy, _, InvExtent.xy, W/2, -H/2, W/2, H/2]); the focus redraw's UV is the focus view's, so the vignette
// was evaluated across the focus view (its own falloff: the focus area darker, 2026-11-25 analysis). Set to the twin's
// extent and the eye-screen viewport's own rule, the vignette is the eye's at the box's place.
bool toneVignetteFix = true;
ComPtr<ID3D11Buffer> toneVsFixed[2];
UINT toneVsFixedBytes[2] = {0, 0};
// abForce (Ctrl+Alt+8 / 9 / 0, development): one part of the focus views' work left out every frame (1 the two-eye
// redraws, 2 the per-eye passes, 3 the post chain), to find which part makes the road pop in as black.
int abForce = 0;
// Ctrl+Alt+8 (development): the focus views' work all runs but the layer composes the eyes alone (the road pop-in: is
// the black only what the focus slots show, or does our work change ACC's own image?).
bool focusComposeOff = false;
// The last 240 frames' counters (development builds), written to the log at Ctrl+Alt+D: the road pop-in is
// intermittent, so the press after seeing it shows the frames before.
struct FrameNote {
    uint64_t frame = 0, prepass = 0, base = 0, eyeDraws = 0, eyeDispatches = 0, dlssEvals = 0, gameDraws = 0,
             gamePairDraws = 0, batched = 0, fallback = 0, noView = 0, noTwin = 0, otherDepth = 0, maskDraws = 0,
             lights = 0, d36 = 0, d36Box = 0, maskClears = 0, lightCbs = 0, clearsNoTwin = 0, clearsReplayed = 0;
    bool tone0 = false, tone1 = false, dlaa = false, record = false;
    double ms = 0;
};
FrameNote frameNotes[240];
uint64_t frameNoteCount = 0, frameNoteSeq = 0;
// ACC's own draws this frame, counted before anything of ours (all of them, and the two-eye ones), whether or not
// the focus views' work runs: the baseline for the road pop-in (flapping draw counts with our work on?).
uint64_t gameDrawsNow = 0, gamePairDrawsNow = 0;
// The focus views' side of each frame (the road's black pieces are in the focus views only, 2026-11-25): two-eye draws
// recorded for them, drawn directly (fallback), and left out (no View twin, no target twin, another depth target).
uint64_t noteBatched = 0, noteFallback = 0, noteNoView = 0, noteNoTwin = 0, noteOtherDepth = 0, noteMask = 0;
// This frame's shadow-mask target (UE's light attenuation: the per-eye "mask" passes) and its focus twin, for the
// ring (the road pop-in: on single frames the focus views' lit surfaces drop to a third, 2026-11-25 ring 2206).
ComPtr<ID3D11Texture2D> maskGameNow, maskTwinNow;
// The lighting chain per frame (the focus-only drop to a third of the direct light, 2026-11-25): light draws (2376 /
// 1296 vertices) redrawn, 36-vertex projection draws redrawn and those with their box matrices found, 4-vertex draws
// into an 8-bit eye-pair target (the mask's clear quad), parameter buffers rewritten in them; and the focus scene
// colour right after the last light draw (copied into afterLights, kept by the ring).
uint64_t noteLights = 0, note36 = 0, note36Box = 0, noteMaskClear = 0, noteLightCbs = 0;
ComPtr<ID3D11Texture2D> afterLights, afterLightsNow;
// The two-eye depth-only draws (counted as prepass) of this frame and the last, by what they are: on the frames where
// the focus views lose their direct light their count jumps by 25-60 (2026-11-25 rings 2206, 3133); the extra ones are
// logged with their state (development builds, the first 6 jumps).
struct PrepassSig {
    const void* vs;
    const void* ps;
    UINT count, instances;
    UINT depthWrite, depthFunc, stencil, stencilRef, writeMask, targets;
    bool operator<(const PrepassSig& o) const {
        return std::tie(vs, ps, count, instances, depthWrite, depthFunc, stencil, stencilRef, writeMask, targets) <
               std::tie(o.vs, o.ps, o.count, o.instances, o.depthWrite, o.depthFunc, o.stencil, o.stencilRef, o.writeMask,
                        o.targets);
    }
    bool operator==(const PrepassSig& o) const { return !(*this < o) && !(o < *this); }
};
std::vector<PrepassSig> prepassNow, prepassLast;
unsigned prepassJumpsLogged = 0;
void note_prepass_frame(uint64_t frameNo) {
    std::sort(prepassNow.begin(), prepassNow.end());
    if (!prepassLast.empty() && prepassNow.size() > prepassLast.size() + 25 && prepassJumpsLogged < 6) {
        ++prepassJumpsLogged;
        std::vector<PrepassSig> extra;
        std::set_difference(prepassNow.begin(), prepassNow.end(), prepassLast.begin(), prepassLast.end(),
                            std::back_inserter(extra));
        std::string t;
        char one[200];
        for (size_t k = 0; k < extra.size() && k < 80; ++k) {
            const PrepassSig& g = extra[k];
            std::snprintf(one, sizeof(one), "\n  vs %p ps %p %u x%u depth write %u func %u stencil %u ref %u colour mask %u targets %u",
                          g.vs, g.ps, g.count, g.instances, g.depthWrite, g.depthFunc, g.stencil, g.stencilRef, g.writeMask,
                          g.targets);
            t += one;
        }
        simqvfr::logf("acc api focus: frame %llu: %zu two-eye depth-only draws against %zu the frame before; %zu not in it:%s",
                      static_cast<unsigned long long>(frameNo), prepassNow.size(), prepassLast.size(), extra.size(), t.c_str());
    }
    prepassLast.swap(prepassNow);
    prepassNow.clear();
}
double frameNoteLast = 0;
void print_frame_notes() {
    if (frameNoteCount > 0) {
            std::string t = "# frame prepass base per-eye-draws dispatches dlss-evals tone0 tone1 dlaa record ms "
                            "acc-draws acc-two-eye-draws focus-two-eye-recorded focus-fallback skipped-no-view "
                            "skipped-no-twin other-depth focus-mask-draws lights d36 d36-box mask-clears light-cbs clears-no-twin "
                            "clears-replayed";
            char one[220];
            const uint64_t count = std::min<uint64_t>(frameNoteCount, 240);
            for (uint64_t k = frameNoteCount - count; k < frameNoteCount; ++k) {
                const FrameNote& m = frameNotes[k % 240];
                std::snprintf(one, sizeof(one), "\n%llu %llu %llu %llu %llu %llu %d %d %d %d %.1f %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                              static_cast<unsigned long long>(m.frame), static_cast<unsigned long long>(m.prepass),
                              static_cast<unsigned long long>(m.base), static_cast<unsigned long long>(m.eyeDraws),
                              static_cast<unsigned long long>(m.eyeDispatches), static_cast<unsigned long long>(m.dlssEvals),
                              m.tone0, m.tone1, m.dlaa, m.record, m.ms, static_cast<unsigned long long>(m.gameDraws),
                              static_cast<unsigned long long>(m.gamePairDraws), static_cast<unsigned long long>(m.batched),
                              static_cast<unsigned long long>(m.fallback), static_cast<unsigned long long>(m.noView),
                              static_cast<unsigned long long>(m.noTwin), static_cast<unsigned long long>(m.otherDepth),
                              static_cast<unsigned long long>(m.maskDraws), static_cast<unsigned long long>(m.lights),
                              static_cast<unsigned long long>(m.d36), static_cast<unsigned long long>(m.d36Box),
                              static_cast<unsigned long long>(m.maskClears), static_cast<unsigned long long>(m.lightCbs),
                              static_cast<unsigned long long>(m.clearsNoTwin), static_cast<unsigned long long>(m.clearsReplayed));
                t += one;
            }
            const FrameNote& last = frameNotes[(frameNoteCount - 1) % 240];
            const std::wstring path = std::wstring(simqvfr::log_directory()) + L"\\captures\\acc-frames-" +
                                      std::to_wstring(last.frame) + L".txt";
            FILE* f = nullptr;
            if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
                std::fwrite(t.data(), 1, t.size(), f);
                std::fclose(f);
            }
            simqvfr::logf("acc api focus: the last %llu frames' counters in %ls", static_cast<unsigned long long>(count),
                          path.c_str());
        }
}
ComPtr<ID3D11ShaderResourceView> whiteSrv;
ID3D11ShaderResourceView* white_srv() {
    if (!whiteSrv && device) {
        const uint32_t px = 0xffffffffu;
        const D3D11_TEXTURE2D_DESC d = {1, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE,
                                        D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {&px, 4, 4};
        ComPtr<ID3D11Texture2D> t;
        if (SUCCEEDED(device->CreateTexture2D(&d, &init, &t)))
            device->CreateShaderResourceView(t.Get(), nullptr, &whiteSrv);
    }
    return whiteSrv.Get();
}
// The cut call being rewritten binds last frame's DLSS output (one of the two latest evaluations' outputs), and in
// which slots (the trace's note).
bool cutReadsLastOutput = false;
std::string cutOutputSlots;
double wantCut = 1;     // the live periphery against the launch one (api_focus_set_cut: any thread, under `mutex`)
double cutScale = 1;    // as taken at a frame's start
// The cut lays its eyes out as ACC does: the right eye cutGap past the left's end, ACC's own gap (0 when the eye pair
// fills its targets exactly, 4152 = 2 x 2076; 3 at 1557 in 3120). With UE's 2 px instead, the eye's 2076 stood for both
// the cut's width and its right eye's x and every such value was mapped to one of them (2026-11-25 08:20 log).
int cutGap = 2;
constexpr double kMinCut = 0.5;  // NGX's lowest render size for ACC's DLSS feature, of its output
int cutW = 0, cutH = 0;  // each eye's drawn size while cut (its corner: eye 0 at 0,0, eye 1 at cutW + 2, 0)
int cutW_() { return cutW; }
int cutH_() { return cutH; }
int cut_buffer_dim(int axis);  // the game's eye targets (cutPhase: the pair's "buffer" is the game's own)
bool batch_reads(ID3D11Resource* r);     // a batched draw reads it as the game's own
bool ab_no_targets();     // this frame leaves out our target switches (render targets, depth, UAVs)
bool ab_no_binds();       // and every other bind of ours
bool ab_skips(int part);  // this frame leaves out that part (1 scene draws, 2 per-eye passes, 3 post)
bool ab_no_uploads();     // this frame leaves out our buffer uploads
double abCpuMs[kAbGroups] = {}, abWallMs[kAbGroups] = {}, abGpuMs[kAbGroups] = {}, abFrameCpuStart = 0, abLastFrameEnd = 0;
uint64_t abFrames[kAbGroups] = {}, abGpuFrames[kAbGroups] = {};
bool abWasOff = false, abResetDlaa = false;
// Frames the focus views are drawn but not shown after a gap (run 7, 2026-11-16: the user saw a black box right as
// they came back: their first frames' histories, last frame's matrices and DLAA's, are seconds old).
constexpr int kWarmFrames = 3;
int warmFrames = 0;
// Paired: each OFF window's mean frame time against the mean of the ON windows either side of it (track position moves
// frame time far more than a part does: run 3, 2026-11-16).
int64_t abWindow = -1;   // the window being summed
int abWindowSkip = 0;
double abWindowMs = 0;
uint64_t abWindowN = 0;
double abOnBefore = -1, abPendingOff = -1;
int abPendingSkip = 0;
double abDeltaSum[kAbGroups] = {}, abDeltaSq[kAbGroups] = {};
int abDeltaN[kAbGroups] = {};
void ab_window_done() {
    if (abWindow < 0 || abWindowN < 30)
        return;
    const double mean = abWindowMs / static_cast<double>(abWindowN);
    if (abWindowSkip == 0) {
        if (abPendingOff >= 0 && abOnBefore >= 0) {
            const double d = abPendingOff - (abOnBefore + mean) / 2;
            abDeltaSum[abPendingSkip] += d;
            abDeltaSq[abPendingSkip] += d * d;
            ++abDeltaN[abPendingSkip];
        }
        abPendingOff = -1;
        abOnBefore = mean;
    } else {
        abPendingOff = mean;
        abPendingSkip = abWindowSkip;
    }
}
double cutHookMs = 0;  // the cut's own hooks (before, after, dispatch), this 900-frame window
struct ObserverClock {  // an observer's CPU time, into `into`
    double& into;
    double t0 = 0;
    uint64_t tk = 0;    // acc_rt_clock_lean: the time-stamp counter at the start
    bool lean = false;
    explicit ObserverClock(double& d);
    ObserverClock(double& d, uint64_t startTicks);  // (a hook's own read of the counter: one read fewer)
    ~ObserverClock();
};
void new_frame_if_needed();
std::string gpu_label(const char* fmt, ...);
bool frame_ab_off();  // this frame without the focus views' work (acc_api_focus_ab)

double qpc_ms() {
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) / perMs;
}

// ---- The render thread's CPU, piece by piece (rt_cpu.h; 2026-12-02 accfg8) ------------------------------------------
// The cuts, each an [experiment] key (default on), all switched off and on together by the A/B (acc_rt_ab=1, 30 s each):
//   acc_rt_cb_memo: a parameter buffer whose contents, eye, box and value map are those it was last rewritten with is
//     bound to the copy made then, without hashing it, looking its ops up, applying them and finding the copy in the pool
//     again (each frame, every buffer bound: ~1600 a frame in the full grid). Only where that copy is a pure function
//     of those (no screen-to-UV rule outside the cut: those follow the gaze; no box matrices: they follow the box).
//   acc_rt_cache_age: the ops cache (8192) and the pool (4096) at their bound let go of what wasn't used this frame or
//     the last, not everything (the full grid filled them in ~10 frames, and each clear had every buffer bound each
//     frame worked out and uploaded again).
//   acc_rt_cached_state: the cut's fog-volume test of the pixel shader's views (32 slots, a map lookup each) kept until
//     the game binds other views (our own count of the binds we see), not made again at every draw.
// Round 2 (accfg9; accfg8's run: the three above saved 0.23 ms; 420-780 full scans a frame at 6-9 us each were 3.7-4.6
// ms, the full grid's working set past both caches' bounds):
//   acc_rt_cache_size: the ops cache 32768 (was 8192) and the pool 16384 buffers or 32 MB of contents (was 4096), so
//     neither is cleared on track; with acc_rt_cache_age they still let go of what wasn't used this frame or the last.
//   acc_rt_scan_prefilter: the full scan tests a float against a value set only when the set has a value in its
//     magnitude bucket (ValueMap::Filter): the same floats rewritten, bit for bit (acc_scan_prefilter_test).
//   acc_rt_slot_keep: the cut's per-slot copies are no longer all made again each time the game binds other pixel shader
//     views; only when what those views decide (last frame's DLSS output read or not, in the slot's key) changes.
//     acc_rt_slot_check=1 (the debug package): the old way run beside it for every slot kept, logged when it differs.
// Round 3 (accfg11; accfg10's run: ~825 full scans a frame at ~8.7 us each, 7.1 of the 10.8 ms of parameter buffers,
// the ops cache missing on buffers whose contents change every frame, the cars'):
//   acc_rt_layout_ops: a buffer scanned again for the same eye, size, value map, cut state and box runs again only the
//     scan's steps near the floats that changed since its last scan (LayoutScan): the same output, bit for bit.
bool rtMemoOn = true, rtAgeOn = true, rtStateOn = true;
bool rtBigOn = true, rtPrefilterOn = true, rtSlotKeepOn = true, rtSlotCheck = false;
bool rtLayoutOn = true;  // [experiment] acc_rt_layout_ops (accfg11)
bool rtAb = false;       // [experiment] acc_rt_ab
bool rtCutsNow = true;   // this frame: the cuts on (the A/B's phase; always with the A/B off)
bool rt_memo() { return rtMemoOn && rtCutsNow; }
bool rt_age() { return rtAgeOn && rtCutsNow; }
bool rt_state() { return rtStateOn && rtCutsNow; }
bool rt_big() { return rtBigOn && rtCutsNow; }
bool rt_prefilter() { return rtPrefilterOn && rtCutsNow; }
bool rt_slot_keep() { return rtSlotKeepOn && rtCutsNow; }
bool rt_layout() { return rtLayoutOn && rtCutsNow; }
// Round 4 (acccpu1, 2026-12-03), each an [experiment] key (default on); with a key at 0 its code path is round 3's:
//   acc_rt_buffer_info: the View test kept per shadow generation; a two-eye draw's slot looked up once (its shadow) for
//     the twin View and the translucency parameters, and a slot with nothing to do kept as such while its inputs hold.
//   acc_rt_mvr_plan: an MVR draw's twins and layout resolved once per (vertex shader, pixel shader, layout) until a table
//     or setting they come from changes; this frame's boxes decided once.
//   acc_rt_mvr_sticky: across back-to-back MVR draws NVIDIA's two views, the three viewports and scissors, the vertex
//     shader's twin and its cb13 stay set; the game's put back once, before anything that isn't the next MVR draw.
//   acc_rt_upload_reuse: a pooled copy let go by age filled again (UpdateSubresource) instead of a new buffer made.
//   acc_rt_record_lean: the two-eye draws' recording without allocation per draw (a flat set of the resources read)
//     and with the views' resources from the srvResource cache.
//   acc_rt_check (on in test packages): every 64th use of each also made the old way and compared ("acc rt check:").
bool rtBufInfoOn = true, rtMvrPlanOn = true, rtMvrStickyOn = true, rtUploadReuseOn = true, rtRecordLeanOn = true;
bool rtCheck = false;
bool rtSrvExactOn = true;  // [experiment] acc_rt_srv_exact (round 5, A.1: not phase-switched, a correctness fix)
int rtAbMode = 0;            // acc_rt_ab: 0 off, 1 round 4's three phases, 2 every cut on, then off (accfg8-11)
rt::Round4Phase rt4Now;      // this frame's round 4 (the A/B's phase; all on with the A/B off)
bool rt_bufinfo() { return rtBufInfoOn && rtCutsNow && rt4Now.fixes; }
bool rt_mvr_plan() { return rtMvrPlanOn && rtCutsNow && rt4Now.fixes; }
bool rt_mvr_sticky() { return rtMvrStickyOn && rtCutsNow && rt4Now.fixes && rt4Now.sticky; }
bool rt_upload_reuse() { return rtUploadReuseOn && rtCutsNow && rt4Now.fixes; }
bool rt_record_lean() { return rtRecordLeanOn && rtCutsNow && rt4Now.fixes; }
// Round 5 (acccpu2, 2026-12-03), each an [experiment] key (default on; at 0 its code path is round 4's):
//   acc_rt_clock_lean: the CPU clocks on the per-draw paths (ObserverClock) read the time-stamp counter, scaled to ms by
//     the window's measured scale, instead of QueryPerformanceCounter; a hook's clock starts from the hook's own read.
//   acc_rt_dispatch_cut: the cut's dispatch hook reads the compute stage's views once (not up to three times) and asks
//     only the views known to be on a fog volume (srv_is_fog) for their cut twin.
//   acc_rt_upload_ring: a DYNAMIC constant buffer ring with offsets: LEFT OUT of this build (read and reported only).
//     focus_cb hands back buffers bound at ~20 call sites and recorded into deferred lists, each binding whole buffers;
//     offsets would have to go through all of them, and a ring slot written with NO_OVERWRITE can't be proven unread
//     by a deferred list still open. Not worth the risk against what upload_reuse and the top-up already save.
//   acc_rt_upload_topup: the pool lets go of copies unused for 8 frames into the free list every 8 frames (not only
//     when the pool is full), the free list bounded by bytes (16 MB) instead of 8192 buffers: more refills, fewer new.
//   acc_rt_layout_fast: a buffer whose last scan for this eye was a layout scan goes to the layout entry first (no key
//     hash, no scratch copy), and the entry's compare runs four words at a time (rt::dirty_words).
bool rtClockLeanOn = true, rtDispatchCutOn = true, rtUploadRingOn = false, rtUploadTopupOn = true, rtLayoutFastOn = true;
bool rt5Now = true;  // this frame's round 5 (the A/B's phase; on with the A/B off)
bool rt_clock_lean() { return rtClockLeanOn && rtCutsNow && rt5Now; }
bool rt_dispatch_cut() { return rtDispatchCutOn && rtCutsNow && rt5Now; }
bool rt_upload_topup() { return rtUploadTopupOn && rt_upload_reuse() && rt5Now; }
bool rt_layout_fast() { return rtLayoutFastOn && rt_layout() && rt5Now; }
// The round 5 self-check's facts: each fix's uses by round 5's phase (acc_rt_ab=3; -1 none), the phases run to their end
int rt5PhaseNow = -1;
unsigned rt5PhasesDone = 0;
uint64_t rt5Uses[3][5] = {};
inline void phase5_use(int k) {
    if (rt5PhaseNow >= 0 && rt5PhaseNow < 3)
        ++rt5Uses[rt5PhaseNow][k];
}
inline int rt5_slot() { return rt5PhaseNow >= 0 && rt5PhaseNow < 3 ? rt5PhaseNow : 3; }  // [3]: outside the A/B
// [experiment] acc_rt_exact (on in test packages): every 300th frame (150 after the gates' frames) each parameter buffer
// rewritten for the cut and the focus views is worked out again from nothing and compared byte for byte with what the
// fast paths bound ("acc rt exact:"); that frame is left out of the A/B's counts.
bool rtExactOn = false;
bool exactFrameNow = false;
int rtSkipFrames = 0;  // frames still to leave out of the A/B's counts (a picture taken)
// This frame's game draws and MVR/SMVR draws (rt_frame_end: "acc rt per 1000 draws:", "acc rt load buckets:")
uint64_t rtDrawsFrame = 0, rtMvrDrawsFrame = 0;
// "acc rt light gates:" the gates (depth, GBuffer, velocity, light, DLAA) run all session at a low rate, tallied by
// round 5's phase: runs, mean and worst agreement, the mean focus/eye brightness of the lit scene colour
struct RtGateTally {
    static constexpr int kKinds = 5;
    uint64_t gateFrames = 0, runs[kKinds] = {};
    double sum[kKinds] = {}, worst[kKinds] = {2, 2, 2, 2, 2};
    double brightSum = 0;
    uint64_t brightN = 0;
};
const char* const kGateKinds[RtGateTally::kKinds] = {"depth", "gbuffer", "velocity", "light", "dlaa"};
RtGateTally rtGates[4];
void rt_gate_note(int kind, double agree, double bright = -1) {
    RtGateTally& t = rtGates[rt5_slot()];
    ++t.runs[kind];
    t.sum[kind] += agree;
    t.worst[kind] = std::min(t.worst[kind], agree);
    if (bright > 0) {
        t.brightSum += bright;
        ++t.brightN;
    }
}
// Round 4's checks ("acc rt check:"): per fix, the uses checked against the old way and those that differed
rt::DiffNotes rtCheckInfo, rtCheckPlan, rtCheckSticky, rtCheckUpload, rtCheckRecord;
uint64_t rtCheckCounter[8] = {};  // ([5] layout_fast, [6] dispatch_cut: round 5's)
rt::DiffNotes rtCheckRound5;  // round 5's checks ("acc rt check: round5")
// (round 5: every 16th use, was every 64th)
bool rt_check_now(int k) { return rtCheck && ((++rtCheckCounter[k] & 15) == 0 || exactFrameNow); }  // (every use on exact frames)
// acc_rt_mvr_plan's entries all stale when this moves: a twin table or setting an MVR draw's plan came from changed
uint64_t mvrPlanSerial = 1;
void mvr_plan_stale() { ++mvrPlanSerial; }
// The test run's self-check ("acc rt test:", rt::round4_test_problems): each fix's uses by the A/B's phase (round 4's
// three; -1: none running), the phases that ran to their end
bool rtTestStaticDone = false, rtTestFullDone = false, rtMultiViewSeen = false;
std::string rtTestProblems;  // (empty: valid so far)
uint64_t rtPhaseUses[3][6] = {};
int rtPhaseNow = -1;
unsigned rtPhasesDone = 0;
inline void phase_use(int fix) {
    if (rtPhaseNow >= 0 && rtPhaseNow < 3)
        ++rtPhaseUses[rtPhaseNow][fix];
}
// The caches' bounds (acc_rt_cache_size: the large ones; else accfg8's)
size_t ops_bound() { return rt_big() ? 32768 : 8192; }
size_t pool_bound() { return rt_big() ? 16384 : 4096; }
size_t pool_byte_bound() { return rt_big() ? size_t(32) << 20 : ~size_t(0); }
rt::TickScale rtScale;
rt::AbClock rtAbClock;
// This 900-frame window's pieces (ticks unless named otherwise; counts per window)
struct RtWindow {
    // focus_cb: every call (the prelude: the shadow's lookup, the buffer's size from d3d11, the View test), the ones the
    // same frame already did, the memo's, the key's hash, the ops replayed (cache hits), the full scans (misses), the
    // pool (its hash and compare) and the uploads (CreateBuffer)
    uint64_t cbTicks = 0, cbCalls = 0, sameFrame = 0, memoHits = 0, memoTicks = 0;
    uint64_t hashTicks = 0, hashBytes = 0, hitTicks = 0, missTicks = 0, missBytes = 0;
    uint64_t poolTicks = 0, poolCalls = 0, uploadTicks = 0, uploads = 0;
    // The skip asked for (counted, not applied: rt_cpu.h PlainStreak): scans it would have left out, their time, and
    // those of them that did rewrite something (the skip would have drawn those wrong)
    uint64_t skipScans = 0, skipTicks = 0, skipWrong = 0, plainScans = 0;
    // The caches' bound: cleared whole, or entries let go by age
    uint64_t opsCleared = 0, opsEvicted = 0, poolCleared = 0, poolEvicted = 0;
    // The cut's bound-state path a draw (cut_draw_bound / restore_cut_bound): its slot loop (focus_cb / twin_view and
    // the cut set's swap), the constant buffers set, the fog views, the viewports and scissors (a draw drawn alone), the
    // MVR branch's reads of the game's state (VS/GS/HS/DS/PS shaders, input layout, PS constant buffers), its lookups
    // (twins, boxes, remap, leaf and position twins), its sets (shaders, buffers, layout, viewports, scissors), NVIDIA's
    // two views on; after the draw: the game's bindings put back, NVIDIA's two views off
    uint64_t cutSlots = 0, cutCbSet = 0, cutFog = 0, cutFogCached = 0, cutRs = 0, cutMvrGets = 0, cutMvrLookups = 0;
    uint64_t cutMvrSets = 0, cutNvOn = 0, cutRestore = 0, cutNvOff = 0, cutRest = 0, cutBoundDraws = 0;
    // Round 2: the full scans' floats and those the prefilter let through to any test; the cut's slot loop: its calls
    // into focus_cb / twin_view / pair_params_cb and their time (the loop's own is cutSlots less this), the slots kept
    // by acc_rt_slot_keep, and with acc_rt_slot_check those checked against the old way and found different
    uint64_t scanFloats = 0, scanTested = 0, slotCalls = 0, slotCallTicks = 0, slotKept = 0, slotChecked = 0,
             slotDiffer = 0;
    // Round 3: acc_rt_layout_ops' scans from a layout entry (their time: the compare, the steps run again, the copy), the
    // floats their steps ran again over, and the entries that didn't hold (more than a quarter changed: the full scan)
    uint64_t layoutHits = 0, layoutTicks = 0, layoutRerun = 0, layoutFloats = 0, layoutFails = 0;
    uint64_t layoutLapTicks = 0;  // the layout scans' whole path (hash to the pool: the grid, the fog, the box with it)
    // Round 4, per fix: its uses and their time (ticks)
    uint64_t infoViewCached = 0, infoViewTests = 0, infoNoneHits = 0, infoNoneSet = 0, infoSlotLooks = 0, infoTicks = 0;
    uint64_t planHits = 0, planMisses = 0, planTicks = 0, boxesSkipped = 0;
    uint64_t stickyKept = 0, stickyFlushes = 0, stickyFlushTicks = 0, stickySetsSkipped = 0;
    uint64_t flushWhy[12] = {};  // the sticky state put back: why (kStickyWhy)
    uint64_t reuses = 0, reuseTicks = 0, reuseRefused = 0, freeHeld = 0, lateTwinDraws = 0;
    uint64_t recDraws = 0, recState = 0, recCbs = 0, recSrvs = 0, recSamplers = 0, recRest = 0, recCached = 0;
    // Round 5: layout_fast's scans asked of the layout entry first (it held, it didn't), the top-up's copies let go;
    // focus_cb's calls by path (CbPath); the cut's dispatch hook by piece (ticks; "acc rt dispatch cut:") and its
    // focus_cbs' calls, scans, uploads and bytes; the per-eye redraws by piece ("acc rt per-eye redraw:") and by kind
    uint64_t layoutFirstHits = 0, layoutFirstFails = 0, topupLetGo = 0, cbByPath[8] = {};
    uint64_t dspCount = 0, dspCut = 0, dspRead = 0, dspLastOut = 0, dspMap = 0, dspCbs = 0, dspFog = 0, dspSets = 0,
             dspDispatch = 0, dspRestore = 0, dspRestores = 0, dspFogSwaps = 0;
    uint64_t dspCbCalls = 0, dspCbScans = 0, dspCbUploads = 0, dspCbBytes = 0;
    uint64_t eyeRedraws = 0, eyeFlush = 0, eyeMap = 0, eyeTwins = 0, eyeReads = 0, eyeCbs = 0, eyeSets = 0, eyeDraw = 0,
             eyeRestore = 0;
    uint64_t eyePath[8] = {}, eyeUploads = 0, kindCount[6] = {}, kindTicks[6] = {};
    // The layout scans' failures (scan_layout -1) by reason and size: [reason][size class]
    uint64_t layoutFailBy[4][8] = {};
    // The cut's hooks besides the bound-state path ("acc rt cut hooks besides:"): ticks per piece
    uint64_t hookLock = 0, hookNewFrame = 0, hookGpu = 0, hookBefore = 0, hookAfter = 0, hookAfterLock = 0;
    uint64_t hookDispatch = 0, hookBind = 0, hookBinds = 0, hookVp = 0, hookVps = 0, hookDraws = 0, hookAfters = 0;
} rtw;
// The A/B's phase totals (frames without a gate or a census): frames, wall ms, our observers' and the cut hooks' ms, the
// parameter-buffer work's
struct RtPhase {
    uint64_t frames = 0;
    double wallMs = 0, observerMs = 0, cutMs = 0;
    uint64_t cbTicks = 0, cutTicks = 0;
};
RtPhase rtPhase;
double rtLastCpu = 0, rtLastCut = 0, rtLastFrameEnd = 0;
uint64_t rtLastCb = 0, rtLastCutTicks = 0;
uint64_t twinViewWrites = 0, pairParamsWrites = 0;  // in-place rewrites of a twin View / translucency copy (acc_rt_slot_check)
uint64_t rewriteIds = 0;  // the ops cache's entries numbered as made (a memo holds while its entry is the one it came from)
uint64_t shadowGenerations = 0;  // shadows' generations, unique over the session (an erased and remade shadow too)
uint64_t rtSrvChanges = 0;   // the pixel shader views bound changed (our own count: the game's binds we saw, ClearState)
uint64_t srvIsFogEpoch = 0;  // the fog test's map cleared whole this many times

// acc_rt_clock_lean: the counter's ticks in ms by the window's measured scale (rtScale, QPC over each 900 frames: the
// same unit as before), QPC until the first window measured it
uint64_t rtLeanClocks = 0, rtQpcClocks = 0;
ObserverClock::ObserverClock(double& d) : into(d) {
    lean = rt_clock_lean() && rtScale.msPerTick > 0;
    if (lean) {
        tk = rt::ticks();
        ++rtLeanClocks;
        phase5_use(0);
    } else {
        t0 = qpc_ms();
        ++rtQpcClocks;
    }
}
ObserverClock::ObserverClock(double& d, uint64_t startTicks) : into(d) {
    lean = rt_clock_lean() && rtScale.msPerTick > 0;
    if (lean) {
        tk = startTicks;
        ++rtLeanClocks;
        phase5_use(0);
    } else {
        t0 = qpc_ms();
        ++rtQpcClocks;
    }
}
ObserverClock::~ObserverClock() {
    into += lean ? rtScale.ms(rt::ticks() - tk) : qpc_ms() - t0;
    if (&into == &windowObserverMs || &into == &windowMapMs)  // the entries, not the parts timed inside them
        ++windowObserverCalls;
}

unsigned buffer_bytes(ID3D11Buffer* b) {
    if (!b)
        return 0;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    return (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? d.ByteWidth : 0;
}

bool shadowed_size(unsigned bytes) { return bytes == kViewBytes || bytes == kInstancedBytes; }

// The per-eye pass census (acc_api_eye_census, log only): the first gate frame after the 1st counted gate and the
// first after the 5th (scheduled gate frames in menus had no scene: 2026-11-15 10:13), latched at the frame's start.
// From the frame before one, every constant buffer's contents are copied as written (not only the View pools'), so the
// census can say which of a pass's other constant buffers carry the eye's rectangle.
unsigned gatesTaken = 0, censusesWritten = 0;
bool censusNow = false;  // this frame is a census frame

// The cut's census (development builds, Ctrl+Alt+D while the cut applies): one frame drawn at the eyes' full size, then
// one cut, each written as a census with every pass's constants, so the two can be compared offline (which values
// follow the cut, which don't: exposure, the passes reading last frame's images).
uint64_t cutCensusAt[2] = {0, 0};
bool cutSuppressed = false;  // this frame: the cut left off (the census's full-size frame)
bool census_frame(uint64_t f) {
    if (focus_trace::on && focus_trace::census_wanted(f))  // a capture frame of the settings trace
        return true;
    if (f && (f == cutCensusAt[0] || f == cutCensusAt[1]))
        return true;
    if (config.eyeCensus && config.censusFrame && f == config.censusFrame)  // a scene the depth gate never counts (the garage)
        return true;
    if (!config.eyeCensus || censusesWritten >= 2 || gatesTaken >= config.gateSamples || f < config.gateFirst ||
        (f - config.gateFirst) % config.gateEvery != 0)
        return false;
    return gatesTaken >= (censusesWritten == 0 ? 1u : 5u);
}

bool shadow_all() { return config.eyePasses || censusNow || census_frame(frame.load(std::memory_order_relaxed) + 1); }

// ---- The View buffers' CPU copies, as written ------------------------------------------------------------------------

struct Shadow {
    std::vector<float> floats;
    uint64_t generation = 0;
    // [experiment] acc_rt_buffer_info: looks_like_view's answer for `viewGen` (the contents it was made from), and a
    // two-eye draw's slot with nothing to do (rt::NoneVerdict)
    uint64_t viewGen = ~0ull;
    bool view = false;
    rt::NoneVerdict none;
};
std::unordered_map<ID3D11Buffer*, Shadow> shadows;
struct PendingMap {
    ID3D11Resource* resource;
    const void* data;
    unsigned bytes;
};
std::vector<PendingMap> pendingMaps;

void cut_buffer_written(ID3D11Buffer* b);
void write_shadow(ID3D11Buffer* b, const void* data, unsigned offset, unsigned bytes, unsigned total) {
    cut_buffer_written(b);
    Shadow& s = shadows[b];
    if (s.floats.size() != total / 4) {
        s.floats.assign(total / 4, 0.0f);
        s.viewGen = ~0ull;  // (acc_rt_buffer_info: the answers kept for the old contents go, generation or not)
        s.none.clear();
    }
    if (offset + bytes > total)
        return;
    std::memcpy(reinterpret_cast<uint8_t*>(s.floats.data()) + offset, data, bytes);
    // Unique over the session, not per shadow: a shadow erased after a census and made again (or a new buffer at a
    // released one's address) never repeats a generation an older copy was keyed by (focus_cb's memo holds across frames)
    s.generation = ++shadowGenerations;
    ++totals.viewWrites;
}

void on_map(ID3D11DeviceContext*, ID3D11Resource* r, UINT, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE& m) {
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER || type == D3D11_MAP_READ)
        return;
    const unsigned bytes = buffer_bytes(static_cast<ID3D11Buffer*>(r));
    if (!shadowed_size(bytes) && !(bytes && bytes <= 65536 && shadow_all()))
        return;
    std::lock_guard guard(mutex);
    ObserverClock clock(windowMapMs);
    if (pendingMaps.size() < 64)
        pendingMaps.push_back({r, m.pData, bytes});
}

void on_unmap(ID3D11DeviceContext*, ID3D11Resource* r, UINT) {
    std::lock_guard guard(mutex);
    ObserverClock clock(windowMapMs);
    for (size_t i = 0; i < pendingMaps.size(); ++i)
        if (pendingMaps[i].resource == r) {
            if (pendingMaps[i].data)
                write_shadow(static_cast<ID3D11Buffer*>(r), pendingMaps[i].data, 0, pendingMaps[i].bytes, pendingMaps[i].bytes);
            pendingMaps.erase(pendingMaps.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
}

void on_update(ID3D11DeviceContext*, ID3D11Resource* r, UINT, const D3D11_BOX* box, const void* data, UINT, UINT) {
    {
        std::lock_guard guard(mutex);
        if (batch_reads(r))
            flush_batch(1);  // a batched draw reads it: executed before the write
    }
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER || !data)
        return;
    const unsigned bytes = buffer_bytes(static_cast<ID3D11Buffer*>(r));
    if (!shadowed_size(bytes) && !(bytes && bytes <= 65536 && shadow_all()))
        return;
    std::lock_guard guard(mutex);
    ObserverClock clock(windowMapMs);
    if (box)
        write_shadow(static_cast<ID3D11Buffer*>(r), data, box->left, box->right - box->left, bytes);
    else
        write_shadow(static_cast<ID3D11Buffer*>(r), data, 0, bytes, bytes);
}

// ---- The focus box and layout --------------------------------------------------------------------------------------

struct EyeFocus {
    bool valid = false;
    uint64_t frame = ~0ull;
    simqvfr::ClipRemap now, prev;
    bool hadPrev = false;
    float eyeRectMin[2] = {}, eyeSize[2] = {};
    float proj[16] = {};  // the deciding View's projection
    // Views of this eye taken later in a frame with another projection or rect, since the last gate (they get a
    // twin made with the deciding View's remap): the hand-off's suspect for eye 0's failing gates.
    unsigned others = 0, otherFrames = 0;
    uint64_t lastOtherFrame = ~0ull;
    // The eye's focus View as last made (the full-size one): what the focus view's DLAA takes (focus_dlaa.h).
    float focusClipToPrevClip[16] = {}, focusJitter[2] = {};
    uint64_t focusViewFrame = ~0ull;
    simqvfr::ClipRemap viewRemap;  // the eye's clip -> that focus View's, jitter included (fv::view_remap)
    // The focus view's top left pixel in the eye's output image, once the box is on that grid (-1: not yet).
    int boxPx[2] = {-1, -1};
    int lastBoxPx[2] = {-1, -1};  // the frame before's (counting the box's moves)
    float otherRect[2] = {}, otherSize[2] = {}, otherBuffer[2] = {}, otherProj[4] = {};
    simqvfr::FocusBox box;  // this frame's (composed: the record's tangents)
};
EyeFocus eyes[2];
// The API path composed by the layer (config.composed): the focus views' pixel size and box as the adapter asks for them
// (api_focus_set_layout, any thread, under `mutex`), taken at a frame's start; the frame's record and the atlas.
int wantFocus[2] = {0, 0};
double wantBox[2] = {0, 0};
bool layoutWanted = false;
DWORD renderThread = 0;     // the thread the game draws on (the atlas copies only there)
uint64_t toneMade[2] = {~0ull, ~0ull};  // the frame each eye's focus final image was made in
simqvfr::Views4Frame record{};
bool haveRecord = false;
uint64_t recordFrame = ~0ull;  // the frame the record and the focus finals are of; the atlas takes each once
uint64_t atlasTaken = ~0ull;
ComPtr<ID3D11Texture2D> focusSource[2];  // where each focus view's final image is (its region at focus_x0(e))
ComPtr<ID3D11Texture2D> atlas;
int cell[2] = {0, 0};
unsigned long long atlasFrames = 0, atlasRefused = 0;
const char* atlasRefusal = nullptr;
int focusW = 0, focusH = 0;  // each focus view as drawn (the twins), fixed at the first one
// The twins' capacity: each focus view's largest size their textures hold (the scene's drawn size; in the post set the
// shown size: capOutW), the size they were made at; never swapped with the phases' sets (the cut's twins are the eyes'
// targets' size, and a cut's set swapped in must not hide the capacity from focus_for's sizing). A live change within it keeps every twin and only moves what is drawn
// (focus views smaller in the corner of the same textures, as UE's views in its rounded-up targets); past it, or for any
// other new size (the HZB, ACC's output, our DLSS mode), everything is made again. 2026-11-28: each live step remade
// ~2 GB of twins near the memory budget, a 0.1-0.6 s hitch.
int capW = 0, capH = 0;
int capOutW = 0, capOutH = 0;  // the post set's (shown size)
bool softRemake = false;       // this remake is a live size change: kept within the capacity (see capW)
void drop_twins();
void log_vram(const char* when);
// Each focus view as shown: our DLSS's output, what the tone pass, the layer's atlas and every gate after the scene see.
// The same as focusW x focusH at DLAA; with the focus views' DLSS mode below 100% the twins are drawn at that share.
int outW = 0, outH = 0;
int focusScale = 100;   // the mode the focus views are drawn at, percent of outW x outH each way
int focusPreset = 0;    // their NGX preset (0: its default)
int wantScale = 100, wantPreset = 0;  // [dlss] focus_scale, focus_preset (api_focus_set_dlss: any thread, under `mutex`)
// The mode taken: the asked one once it has held for kScaleSettleFrames (stepping through modes in the menu made every
// twin again for each step, four times in half a second, and ACC's driver failed at 14:54, 2026-11-24).
int settledScale = 100, lastAskedScale = 100;
uint64_t askedScaleFrames = 0;
constexpr uint64_t kScaleSettleFrames = 45;
uint64_t accEvalSeen = 0;  // ACC's DLSS evaluations counted at the last frame's start (periphery_dlaa.h)
bool accDlssRunning = false;  // ... and whether it evaluated in the frame before
// ACC without its DLSS, launched with room in its targets (the layer offered it more than the periphery's size,
// api_focus_set_room_no_dlss): the cut draws its eyes in their corner through its whole post chain, to its final image.
bool roomNoDlss = false;
bool cut_runs() { return accDlssRunning || roomNoDlss; }
// Phase 4 (2026-12-02 accset2), flipped with them: ACC's final image two eyes wide with no gap (AA at TAA, FSR's
// output: [experiment] acc_tone_no_gap_target) and the tone pass never one reading an 8-bit image other than scene
// colour (FSR's render-size FXAA over the tone pass's image: acc_tone_single_claim).
std::atomic<bool> fixToneNoGap{true}, fixToneSingle{true};
// Phase 6 (2026-12-02 accset5), [experiment] acc_cut_uv_rewrite (flipped with the others): the cut rewrites the eye's
// normalised values too: its output ratios (FSR's upscale: W/O, 0.5 W/O - 0.5 + X1, O/W), the right eye's centre in
// pixels (X1 + W/2: UE's ScreenPosToViewportBias) and the right eye's UV minimum beside its maximum (X1/BW = 0.5, which
// is never mapped alone). cutOutput: each eye's size as the layer is handed it (api_focus_atlas), the O of those ratios.
std::atomic<bool> fixCutUv{true};
// Phase 7 (2026-12-02 accset5: the focus area showed bare sky on ACC's mirror frames at the lowest Mirrors quality, those
// frames' prepass redraws 176 of 253), [experiment] acc_mirror_stale_view (flipped with the others): a View that is no
// eye's bound only in the pixel stage of a draw with no pixel shader (a depth-only prepass draw after the mirror's base
// pass left its View there) doesn't make the draw "another View's": the draw is redrawn for the focus views.
std::atomic<bool> fixMirrorStale{true};
// Phase 8 (2026-12-02 accset6, the focus area black at Effects below Epic with DLSS): ACC's scene colour is R11G11B10 there
// while its DLSS output stays R16G16B16A16; our DLSS output took the scene colour's format, and its copy into the twin of
// ACC's DLSS output (which ACC's post chain reads for the focus views) was refused: "ACC's DLSS output twin (format 10)
// can't take the focus DLAA image (format 26)", the twin never written, the focus views black. [experiment]
// acc_dlaa_output_format (flipped with the others): our DLSS output made in the format of ACC's DLSS output's twin.
std::atomic<bool> fixDlaaOutFormat{true};
float cutOutput[2] = {0, 0};
uint64_t toneClaimFrame[2] = {~0ull, ~0ull};  // the frame each eye's eye-size tone pass was last taken in (second claims counted)
// The room lost after it fitted (room_fits): MVR off from then; told in the headset once it has stayed off 5 s
// (api_focus_frame_end), since only a restart of ACC asks its render size again.
bool roomEverFit = false, roomOffNotified = false;
double roomLostMs = -1;
// The mode the focus views are drawn at: the one asked for when our DLSS can upscale them (it runs: NGX started or not
// tried yet, the inputs made) and ACC's own DLSS runs (its eyes' post chain then takes an output-size image; without
// it the focus views are tone-mapped at their drawn size, so they're drawn at the size shown).
bool acc_output_eye_size();
int effective_focus_scale() {
    if (!config.dlaa || !config.dlaaEvaluate || settledScale >= 100 || !accDlssRunning)
        return 100;
    if (const FocusDlaaTotals t = focus_dlaa_totals(); t.featuresMade && !t.started)
        return 100;

    return std::clamp(settledScale, 33, 100);
}
// ACC's own DLSS has evaluated in this frame (periphery_dlaa.h): its post chain follows.
bool acc_dlss_now() { return periphery_dlaa_sequence() != accEvalSeen; }
// Eye e's own DLSS evaluated this frame: ACC runs each eye's motion vectors, DLSS and post chain in turn, so the right
// eye's motion vectors come after the left eye's DLSS (2026-11-25 08:35 trace: drawn full size into the cut's eyes,
// the right eye smeared and went black).
uint64_t accEyeSeen[2] = {0, 0};
bool acc_dlss_done(int e) { return periphery_dlaa_eye_sequence(e) != accEyeSeen[e ? 1 : 0]; }
// R2's room (option B): before an eye's DLSS its passes work at its View's size (the output times the room, the cut
// keeping the output's share in the corner); after it, ACC's post chain works at the output: the eye's geometry is
// the output's from its DLSS evaluation on (2026-11-26 run 18:51: the tone pass at 0,0 2076x1667 into 4152x1667 for
// an eye of 3633x2918 was no eye's, no focus view was composed). Put back at the next frame's start.
double roomScale = 1;
double roomFit = 1;
int chosenOut[2] = {0, 0};
int roomMaxFocus[2] = {0, 0};  // the largest focus view the room holds, as room_fits measured it (0: not measured)  // the focus views' shown size as asked (outW x outH, unless the room limits them)
extern float eyeBuffer[2];  // (below: the eye pair's targets)
UINT mainHzb[2] = {0, 0};    // the largest HZB chain seen (the main one), for the focus views' sizing  // the focus views' drawn size shrunk to fit the room (room_plan.h room_fit_scale), else 1
int mapEye = -1;  // the eye a per-eye redraw is for (build_value_map's geometry), -1 none (two-eye draws: pre-DLSS)
struct EyeGeometry {
    float size[2] = {}, rectMin[2] = {};
    bool post = false;
} preGeometry[2];
unsigned roomPostLogged = 0;
void room_post_geometry() {
    if (roomScale <= 1.001)
        return;
    for (int e = 0; e < 2; ++e) {
        EyeGeometry& g = preGeometry[e];
        if (g.post || !eyes[e].valid || !acc_dlss_done(e))
            continue;
        const PeripheryDlaaEval ev = periphery_dlaa_last_eval();
        if (!ev.eyeOutput[0] || !ev.eyeOutput[1])
            continue;
        std::memcpy(g.size, eyes[e].eyeSize, sizeof(g.size));
        std::memcpy(g.rectMin, eyes[e].eyeRectMin, sizeof(g.rectMin));
        g.post = true;
        eyes[e].eyeSize[0] = static_cast<float>(ev.eyeOutput[0]);
        eyes[e].eyeSize[1] = static_cast<float>(ev.eyeOutput[1]);
        eyes[e].eyeRectMin[0] = e == 0 ? 0.0f : static_cast<float>(ev.eyeOutput[0]);
        eyes[e].eyeRectMin[1] = 0;
        if (roomPostLogged < 2) {
            ++roomPostLogged;
            simqvfr::logf("acc api focus: the room: eye %d's passes after its DLSS at its output %ux%u at %.0f,0 (its View %gx%g "
                          "at %g)", e, ev.eyeOutput[0], ev.eyeOutput[1], eyes[e].eyeRectMin[0], g.size[0], g.size[1],
                          g.rectMin[0]);
        }
    }
}
void room_pre_geometry() {
    for (int e = 0; e < 2; ++e) {
        EyeGeometry& g = preGeometry[e];
        if (!g.post)
            continue;
        g.post = false;
        std::memcpy(eyes[e].eyeSize, g.size, sizeof(g.size));
        std::memcpy(eyes[e].eyeRectMin, g.rectMin, sizeof(g.rectMin));
    }
}
int out_x0(int e) { return e == 0 ? 0 : outW + 2; }
int out_pair_width() { return 2 * outW + 2; }
// The gaze (R1 step 7): as last handed over at xrLocateViews (another thread: under `mutex`), and this frame's copy,
// taken at the frame's first observed call so both eyes' boxes are of one sample.
struct Gaze {
    float tan[2][2] = {};
    bool valid[2] = {false, false};
    bool tracked = false;
    float aim[2] = {};  // the fixation read's aim: the left eye's gaze with no convergence (api_focus_set_fixation_aim)
    bool aimValid = false;
} latestGaze, frameGaze;
unsigned gazeLogged = 0;
// Each eye's output size (ACC upscales its eyes: 3462x2781 drawn, 5190x4168 shown), from its whole-output pass (the
// tone mapper's viewport); 0 until one was seen. With it the focus view is the box in OUTPUT pixels, one focus pixel
// per output pixel, its corner on a whole output pixel: the focus image then goes into the eye's final image texel
// for texel (R1 step 6), whatever the game's upscaling ratio.
float outputSize[2] = {0, 0};
bool outputSizeChanged = false;  // the focus size and every twin made for the old one go at the next frame's start

const float* vec(const std::vector<float>& f, int v) { return f.data() + v * 4; }

bool looks_like_view(const std::vector<float>& f) {
    if (f.size() < static_cast<size_t>(fv::kRewrittenBelow) * 4)
        return false;
    float shape[16];
    std::memcpy(shape, vec(f, fv::kViewToClipNoAA), sizeof(shape));
    return simqvfr::projection_shape(shape) && vec(f, fv::kViewSizeAndInvSize)[0] > 16;
}

// looks_like_view of a shadow; [experiment] acc_rt_buffer_info: kept per generation (its contents never change within one)
bool shadow_view(Shadow& s) {
    if (!rt_bufinfo())
        return looks_like_view(s.floats);
    if (s.viewGen == s.generation) {
        ++rtw.infoViewCached;
        return s.view;
    }
    ++rtw.infoViewTests;
    s.view = looks_like_view(s.floats);
    s.viewGen = s.generation;
    return s.view;
}

int eye_of(const std::vector<float>& f) { return vec(f, fv::kViewRectMin)[0] > 0.5f ? 1 : 0; }

// This frame's remap for the eye of View contents `f` (the first View of each eye in a frame decides it).
EyeFocus* focus_for(const std::vector<float>& f) {
    const int e = eye_of(f);
    EyeFocus& ef = eyes[e];
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (ef.frame == now) {
        if (ef.valid) {
            const float* p = vec(f, fv::kViewToClipNoAA);
            const float* rect = vec(f, fv::kViewRectMin);
            const float* size = vec(f, fv::kViewSizeAndInvSize);
            bool same = std::fabs(rect[0] - ef.eyeRectMin[0]) < 0.5f && std::fabs(rect[1] - ef.eyeRectMin[1]) < 0.5f &&
                        std::fabs(size[0] - ef.eyeSize[0]) < 0.5f && std::fabs(size[1] - ef.eyeSize[1]) < 0.5f;
            for (int i = 0; same && i < 16; ++i)
                same = std::fabs(p[i] - ef.proj[i]) <= 1e-4f * std::max(1.0f, std::fabs(ef.proj[i]));
            if (!same) {
                ++ef.others;
                if (ef.lastOtherFrame != now) {
                    ef.lastOtherFrame = now;
                    ++ef.otherFrames;
                }
                std::memcpy(ef.otherRect, rect, sizeof(ef.otherRect));
                std::memcpy(ef.otherSize, size, sizeof(ef.otherSize));
                std::memcpy(ef.otherBuffer, vec(f, fv::kBufferSizeAndInvSize), sizeof(ef.otherBuffer));
                ef.otherProj[0] = p[0];
                ef.otherProj[1] = p[5];
                ef.otherProj[2] = p[8];
                ef.otherProj[3] = p[9];
            }
        }
        return ef.valid ? &ef : nullptr;
    }
    float eyeP[16], focusP[16];
    std::memcpy(eyeP, vec(f, fv::kViewToClipNoAA), sizeof(eyeP));
    // The box's centre: where the eye looks (its tangents), else straight ahead; kept inside the eye below.
    double cx = config.gaze && frameGaze.valid[e] ? frameGaze.tan[e][0] : 0;
    double cy = config.gaze && frameGaze.valid[e] ? frameGaze.tan[e][1] : 0;
    simqvfr::FocusBox box;
    const double boxY = config.composed ? config.boxY : config.box;
    if (!simqvfr::clamp_focus_centre(eyeP, config.box, boxY, cx, cy) ||
        !simqvfr::focus_projection(eyeP, config.box, boxY, cx, cy, box, focusP)) {
        ef.valid = false;
        ef.frame = now;
        return nullptr;
    }
    std::memcpy(ef.proj, eyeP, sizeof(ef.proj));
    simqvfr::ClipRemap r = simqvfr::clip_remap(eyeP, focusP);
    const float* viewSize = vec(f, fv::kViewSizeAndInvSize);
    ef.box = box;
    if (!focusW && config.composed && wantFocus[0] > 0 && wantFocus[1] > 0) {
        // Composed by the layer: the box at the focus density of the native eye, whatever ACC renders or outputs.
        outW = std::max(16, 4 * static_cast<int>(std::lround((wantFocus[0] - 2) / 4.0)) + 2);
        outH = std::max(16, wantFocus[1]);
        chosenOut[0] = outW;
        chosenOut[1] = outH;
        // The atlas the layer composes from holds two of each view across: each at most half a texture's 16384 pixels.
        if (outW > kMaxView || outH > kMaxView) {
            const double down = std::min(static_cast<double>(kMaxView) / outW, static_cast<double>(kMaxView) / outH);
            outW = std::max(16, 4 * static_cast<int>(std::floor((outW * down - 2) / 4.0)) + 2);
            outH = std::max(16, static_cast<int>(std::floor(outH * down)));
            simqvfr::logf("acc api focus: the focus views asked at %dx%d, past a texture's limit for the atlas: %dx%d",
                          chosenOut[0], chosenOut[1], outW, outH);
        }
        focusScale = effective_focus_scale();
        // The room (room_plan.h): ACC's targets beside its eyes hold the pair as drawn, or the pair is drawn smaller to
        // fit, the focus views' DLSS (when it runs: ACC's DLSS on) bringing it back up to 3x; past that, or without our
        // DLSS, the shown size comes down with it (the focus density limited: the compositor scales the views to the
        // box). Every setting keeps the room and multi-view rendering (2026-11-28: past a fixed 200% the room was
        // dropped at a low periphery or a big box; densities go to 400%).
        roomFit = 1;
        {
            FocusSizingIn in;
            in.outW = outW;
            in.outH = outH;
            in.focusScale = focusScale;
            in.room = roomScale > 1.001 && eyeBuffer[0] > 0 && eyeBuffer[1] > 0;
            in.bufferW = eyeBuffer[0];
            in.bufferH = eyeBuffer[1];
            // The eyes' output width (the cut's): from the eye's View once known; before it (the first sizing, at the
            // session's first frames) ACC's output or its targets' share, not 0 (2026-11-28 run: the first focus views
            // made 3090 wide for a room that held 1542, made again a frame later at the heaviest moment).
            in.eyeOut = static_cast<int>(eyes[0].eyeSize[0] / roomScale + 0.5);
            if (in.eyeOut < 16)
                in.eyeOut = outputSize[0] > 0 ? static_cast<int>(std::lround(outputSize[0]))
                                              : static_cast<int>(std::lround((eyeBuffer[0] / roomScale - 4) / 2));
            in.eyeGap = eyes[1].valid ? std::max(2, static_cast<int>(std::lround(eyes[1].eyeRectMin[0] - eyes[0].eyeSize[0]))) : 2;
            in.hzbW = mainHzb[0];
            in.hzbH = mainHzb[1];
            in.roomMaxW = roomMaxFocus[0];
            in.roomMaxH = roomMaxFocus[1];
            in.capW = capW;
            in.capH = capH;
            in.capOutW = capOutW;
            in.capOutH = capOutH;
            in.upscaler = !roomNoDlss && accDlssRunning && config.dlaa;
            // The room, the HZB and the twins (room_plan.h plan_focus_size; tests/acc_room_plan_test.cpp replays the runs'
            // live steps through it)
            const FocusSizing z = plan_focus_size(in, kGap);
            const int chosenW = outW;
            focusW = z.focusW;
            focusH = z.focusH;
            outW = z.outW;
            outH = z.outH;
            if (z.fit < 0.999) {
                roomFit = z.fit;
                simqvfr::logf("acc api focus: the room: each focus view drawn at %dx%d to fit beside the eyes in ACC's %gx%g "
                              "targets%s, shown at %dx%d%s", focusW, focusH, eyeBuffer[0], eyeBuffer[1],
                              in.upscaler ? " (Sim-QVFR's DLSS bringing it up)" : "", outW, outH,
                              outW < chosenW ? " (the focus density limited by the room)" : "");
                totals.focusDensityLimited = outW < chosenW ? static_cast<double>(outW) / chosenW : 1.0;
            }
        }
        totals.focusSize[0] = focusW;
        totals.focusSize[1] = focusH;
        // The twins' capacity: these sizes inside the twins as made (a live change: nothing made again), else every twin
        // made again for them
        if (capW > 0 && focusW <= capW && focusH <= capH && outW <= capOutW && outH <= capOutH) {
            simqvfr::logf("acc api focus: the focus views now %dx%d drawn, %dx%d shown, within their twins (made for %dx%d, "
                          "%dx%d): nothing made again", focusW, focusH, outW, outH, capW, capH, capOutW, capOutH);
        } else {
            if (capW > 0) {
                ++totals.focusRemakes;
                log_vram("before the focus views are made again (past their twins' size)");
                const int w = focusW, h = focusH;
                drop_twins();
                focusW = w;
                focusH = h;
            }
            capW = focusW;
            capH = focusH;
            capOutW = outW;
            capOutH = outH;
        }
        simqvfr::logf("acc api focus: each focus view %dx%d (box %.0f%% x %.0f%% of the eye's tangent span, at the focus "
                      "density of the native eye; the eye drawn at %gx%g); the pair %dx%d; composed by the layer; drawn at "
                      "%dx%d (the focus views' DLSS mode %d%%: %s)",
                      outW, outH, config.box * 100, config.boxY * 100, viewSize[0], viewSize[1], 2 * outW + kGap, outH, focusW,
                      focusH, focusScale, focusScale >= 100 ? "DLAA" : "super resolution");
    }
    if (!focusW) {
        const bool output = outputSize[0] > 0 && outputSize[1] > 0;
        focusW = std::max(16, static_cast<int>(std::lround(output ? outputSize[0] * config.box : viewSize[0] * config.box * config.density)));
        focusH = std::max(16, static_cast<int>(std::lround(output ? outputSize[1] * config.box : viewSize[1] * config.box * config.density)));
        // The width 2 more than a multiple of 4: the pair's targets (2 x width + 4, the right view at half of that, as
        // UE lays out its eyes) then halve twice exactly, as UE's do for its half- and quarter-size passes.
        focusW = 4 * static_cast<int>(std::lround((focusW - 2) / 4.0)) + 2;
        totals.focusSize[0] = focusW;
        totals.focusSize[1] = focusH;
        if (output)
            simqvfr::logf("acc api focus: each focus view %dx%d (box %.0f%% of the eye's %gx%g output: one focus pixel per "
                          "output pixel; the eye is drawn at %gx%g); the pair %dx%d",
                          focusW, focusH, config.box * 100, outputSize[0], outputSize[1], viewSize[0], viewSize[1],
                          2 * focusW + kGap, focusH);
        else
            simqvfr::logf("acc api focus: each focus view %dx%d (box %.0f%% of the eye's %gx%g tangent span, density %.0f%%); "
                          "the pair %dx%d",
                          focusW, focusH, config.box * 100, viewSize[0], viewSize[1], config.density * 100, 2 * focusW + kGap,
                          focusH);
    }
    if (!outW) {  // not composed: shown as drawn
        outW = focusW;
        outH = focusH;
    }
    ef.boxPx[0] = ef.boxPx[1] = -1;
    if (!config.composed && outputSize[0] > 0 && outputSize[1] > 0) {
        ef.boxPx[0] = 0;  // (set below; marks that the last position is worth comparing)
        // The box on the output grid: its size exactly focusW x focusH output pixels, its corner the nearest whole pixel.
        const double wo = outputSize[0], ho = outputSize[1];
        const double a = wo / focusW, c = ho / focusH;
        const double centreX = -r.b / r.a, centreY = -r.d / r.c;  // the box's centre in the eye's clip space
        const double left = std::clamp(std::round((centreX - 1 / a + 1) / 2 * wo), 0.0, wo - focusW);
        const double top = std::clamp(std::round((1 - (centreY + 1 / c)) / 2 * ho), 0.0, ho - focusH);
        r.a = a;
        r.c = c;
        r.b = -a * (2 * left / wo - 1 + 1 / a);
        r.d = -c * (1 - 2 * top / ho - 1 / c);
        if (ef.boxPx[0] >= 0 && (static_cast<int>(left) != ef.lastBoxPx[0] || static_cast<int>(top) != ef.lastBoxPx[1]))
            ++totals.boxMoves;
        ef.boxPx[0] = ef.lastBoxPx[0] = static_cast<int>(left);
        ef.boxPx[1] = ef.lastBoxPx[1] = static_cast<int>(top);
    }
    ef.prev = ef.valid ? ef.now : r;
    ef.now = r;
    ef.valid = true;
    ef.frame = now;
    std::memcpy(ef.eyeRectMin, vec(f, fv::kViewRectMin), sizeof(ef.eyeRectMin));
    std::memcpy(ef.eyeSize, vec(f, fv::kViewSizeAndInvSize), sizeof(ef.eyeSize));
    return &ef;
}

int gap_now();
int pair_width() { return 2 * focusW + kGap; }
int pair_buffer_width() {
    return cutPhase || roomPhase ? cut_buffer_dim(0) : 2 * std::max(focusW, postPhase ? capOutW : capW) + 2 * kGap;  // (pair_width() + kGap at capacity)
}  // UE's eye targets are 2 px wider than their viewport
// UE's targets are their views' extent rounded up to 16 (2781 -> 2784); the focus pair's the same (1251 -> 1264), so
// the half-size targets (UE's 3464x1392) halve exactly too.
int pair_buffer_height() {
    return cutPhase || roomPhase ? cut_buffer_dim(1) : (std::max(focusH, postPhase ? capOutH : capH) + 15) / 16 * 16;
}

// ---- Focus twins of the View buffers -------------------------------------------------------------------------------

struct TwinView {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull, frame = ~0ull;
    std::vector<float> data;  // as last synthesized (the batched draws' copies are made from it)
    uint64_t version = 0;
};

// UE's volumetric fog (2026-11-15 census: per eye three compute passes into 433x348x128 RGBA16F volumes, one froxel
// per 8x8 pixels, 128 depth slices; read by the fog pass through the View: (SvPosition - ViewRectMin) x
// VolumetricFogSVPosToVolumeUV, and by translucency through WorldToClip). The froxels follow the eye's frustum, so
// the focus view's volume is a box of the eye's: a twin volume resampled from it each frame (not computed again),
// read through the focus View's own factors. The game volumes a per-eye compute pass wrote, with their eye.
struct FogVolume {
    int eye = 0;
    D3D11_TEXTURE3D_DESC game{};
    ComPtr<ID3D11ShaderResourceView> gameSrv;
    ComPtr<ID3D11Texture3D> twin;
    ComPtr<ID3D11ShaderResourceView> twinSrv;
    ComPtr<ID3D11UnorderedAccessView> twinUav;
    uint64_t resampled = ~0ull;  // the frame the twin was last filled in
    // The cut's (R2, 2026-11-26): the eye's fog computed at the cut's grid (ceil(cut / 8) froxels) in a volume of that
    // size, which ACC's fog passes write and its readers read while the cut runs. UE's fog grid follows the View's size
    // (455x365 for the room's 3633x2918 eyes: 2.9x the froxels of the 2076x1667 output), and a partial grid in ACC's own
    // volume can't work: its history is reprojected in 0-1 UV over the whole volume (the earlier black band).
    ComPtr<ID3D11Texture3D> cut;
    ComPtr<ID3D11ShaderResourceView> cutSrv;
    ComPtr<ID3D11UnorderedAccessView> cutUav;
    uint64_t cutWritten = ~0ull;  // the frame ACC's fog last wrote it
};
std::unordered_map<ID3D11Resource*, FogVolume> fogVolumes;
// [experiment] acc_rt_srv_exact (round 5, A.1): moves whenever fogVolumes gains a volume or is cleared, so the answers
// "is this view on a fog volume" (srvIsFog) made before are made again. Before, a view tested before its volume was
// known stayed "not fog" for the session's rest (or until 65536 views), and the cut read the eye's full-size volume.
uint64_t fogVolumesSerial = 0;
void fog_volumes_clear() {
    fogVolumes.clear();
    ++fogVolumesSerial;
}
bool cutFogOn = true;      // [experiment] acc_cut_fog (default 1): the fog follows the cut
UINT fogGrid[2] = {0, 0};  // ACC's grid (its volumes' size), and the cut's
UINT cutFogGrid[2] = {0, 0};
int cutW_(), cutH_();
// The cut's volume of ACC's fog volume `game` (made at the cut's grid), or null.
FogVolume* cut_fog(ID3D11Resource* game) {
    const auto it = fogVolumes.find(game);
    if (it == fogVolumes.end() || !cutFogOn || cutW_() <= 16)
        return nullptr;
    FogVolume& f = it->second;
    const UINT tw = static_cast<UINT>((cutW_() + 7) / 8), th = static_cast<UINT>((cutH_() + 7) / 8);
    if (f.cut) {
        D3D11_TEXTURE3D_DESC cur{};
        f.cut->GetDesc(&cur);
        if (cur.Width != tw || cur.Height != th || cur.Depth != f.game.Depth || cur.Format != f.game.Format) {
            f.cut.Reset();
            f.cutSrv.Reset();
            f.cutUav.Reset();
        }
    }
    if (!f.cut) {
        D3D11_TEXTURE3D_DESC td = f.game;
        td.Width = tw;
        td.Height = th;
        td.MipLevels = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        if (FAILED(device->CreateTexture3D(&td, nullptr, &f.cut)) ||
            FAILED(device->CreateShaderResourceView(f.cut.Get(), nullptr, &f.cutSrv)) ||
            FAILED(device->CreateUnorderedAccessView(f.cut.Get(), nullptr, &f.cutUav))) {
            f.cut.Reset();
            f.cutSrv.Reset();
            f.cutUav.Reset();
            return nullptr;
        }
        f.cutWritten = ~0ull;
        static unsigned made = 0;
        if (made++ < 4)
            simqvfr::logf("acc api focus: the cut's fog volume %ux%ux%u for eye %d's %ux%ux%u (format %d)", tw, th, td.Depth,
                          f.eye, f.game.Width, f.game.Height, f.game.Depth, static_cast<int>(td.Format));
    }
    fogGrid[0] = f.game.Width;
    fogGrid[1] = f.game.Height;
    cutFogGrid[0] = tw;
    cutFogGrid[1] = th;
    return &f;
}
// A view of ACC's: its fog volume's cut twin view (SRV or UAV), or null.
ID3D11Resource* view_resource(ID3D11View* v) {
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    return r.Get();  // (ACC's views hold their resources; not held here)
}
ID3D11ShaderResourceView* cut_fog_srv(ID3D11ShaderResourceView* v) {
    if (!v || fogVolumes.empty())
        return nullptr;
    FogVolume* f = cut_fog(view_resource(v));
    return f ? f->cutSrv.Get() : nullptr;
}
ID3D11UnorderedAccessView* cut_fog_uav(ID3D11UnorderedAccessView* v) {
    if (!v || fogVolumes.empty())
        return nullptr;
    FogVolume* f = cut_fog(view_resource(v));
    if (!f)
        return nullptr;
    f->cutWritten = frame.load(std::memory_order_relaxed);
    return f->cutUav.Get();
}
int fogFactorIndex = -1;  // the View's float holding VolumetricFogSVPosToVolumeUV.x, once found
bool fogFactorLogged = false;

// The focus View's fog factors: its own rectangle onto the twin volume's whole extent. UE's are 1 / (froxels x 8).
void patch_fog_factors(const float* eye, float* out, size_t floats) {
    if (fogVolumes.empty())
        return;
    const float* size = eye + fv::kViewSizeAndInvSize * 4;
    const double fx = 1.0 / (std::ceil(size[0] / 8.0) * 8.0), fy = 1.0 / (std::ceil(size[1] / 8.0) * 8.0);
    const auto at = [&](size_t i) {
        return i + 1 < floats && std::fabs(eye[i] - fx) <= 1e-5 * fx && std::fabs(eye[i + 1] - fy) <= 1e-5 * fy;
    };
    if (fogFactorIndex < 0 || !at(static_cast<size_t>(fogFactorIndex))) {
        fogFactorIndex = -1;
        int found = 0;
        for (size_t i = static_cast<size_t>(fv::kRewrittenBelow) * 4; i + 1 < floats; ++i)
            if (at(i)) {
                if (fogFactorIndex < 0)
                    fogFactorIndex = static_cast<int>(i);
                ++found;
            }
        if (!fogFactorLogged && eyes[0].valid && std::fabs(size[0] - eyes[0].eyeSize[0]) < 0.5f) {
            fogFactorLogged = true;
            simqvfr::logf("acc api focus: the View's fog factors (%.6g, %.6g = 1 / (froxels x 8)) %s float %d (%d place%s)",
                          fx, fy, found ? "at" : "NOT found: the focus views read the eye's fog volume as it is;", fogFactorIndex,
                          found, found == 1 ? "" : "s");
        }
    }
    if (fogFactorIndex >= 0) {
        out[fogFactorIndex] = 1.0f / static_cast<float>(focusW);
        out[fogFactorIndex + 1] = 1.0f / static_cast<float>(focusH);
        if (cutPhase && cutFogOn && focusW > 16) {  // the cut's own volume: UE's own form, over its grid
            out[fogFactorIndex] = 1.0f / static_cast<float>(8 * ((focusW + 7) / 8));
            out[fogFactorIndex + 1] = 1.0f / static_cast<float>(8 * ((focusH + 7) / 8));
        }
    }
}
std::unordered_map<ID3D11Buffer*, TwinView> twinViews;
std::unordered_map<ID3D11Buffer*, TwinView*> twinViewOf;  // a twin buffer's own entry
std::vector<float> scratch;
void clear_twin_views() {  // the batched draws executed first: they hold copies of these
    flush_batch(6);
    twinViews.clear();
    twinViewOf.clear();
}

// The focus twin of game View buffer `b`, current; null: not a View (or not seen written). `sh`: its shadow found by the
// caller (acc_rt_buffer_info: one lookup for the slot), else looked up here.
ID3D11Buffer* twin_view_of_shadow(ID3D11Buffer* b, Shadow* sh);
ID3D11Buffer* twin_view(ID3D11Buffer* b) {
    const auto s = shadows.find(b);
    return twin_view_of_shadow(b, s == shadows.end() ? nullptr : &s->second);
}
ID3D11Buffer* twin_view_of_shadow(ID3D11Buffer* b, Shadow* sh) {
    if (!sh || !shadow_view(*sh))
        return nullptr;
    struct {
        Shadow& second;
    } sv{*sh};
    const auto* s = &sv;
    EyeFocus* ef = cutPhase ? (eyes[eye_of(s->second.floats)].valid ? &eyes[eye_of(s->second.floats)] : nullptr)
                            : focus_for(s->second.floats);
    if (!ef)
        return nullptr;
    TwinView& t = twinViews[b];
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (t.buffer && t.generation == s->second.generation && t.frame == now)
        return t.buffer.Get();
    const unsigned bytes = static_cast<unsigned>(s->second.floats.size() * 4);
    if (!t.buffer) {
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
            return nullptr;
        twinViewOf[t.buffer.Get()] = &t;
        ++totals.twinsMade;
    }
    const int e = eye_of(s->second.floats);
    fv::Params p;
    p.now = cutPhase ? simqvfr::ClipRemap{} : ef->now;  // the cut keeps the eye's projection (only its pixels change)
    p.prev = cutPhase ? simqvfr::ClipRemap{} : ef->prev;
    p.rectMin[0] = static_cast<float>((e == 0 ? 0 : focusW + gap_now()) + (roomPhase ? mvr_room_x() : 0));
    p.rectMin[1] = 0;
    p.size[0] = static_cast<float>(focusW);
    p.size[1] = static_cast<float>(focusH);
    p.buffer[0] = static_cast<float>(pair_buffer_width());
    p.buffer[1] = static_cast<float>(pair_buffer_height());
    scratch.resize(s->second.floats.size());
    if (!fv::synthesize(s->second.floats.data(), scratch.size(), p, scratch.data()))
        return nullptr;
    // ACC's instanced stereo: each eye's share of the pair's viewport (UE's 2 x 3462 / 6926), the vertex shaders'
    // squeeze into their half.
    constexpr int kWidthShare = 195;
    scratch[kWidthShare * 4 + 1] = static_cast<float>(2.0 * focusW / pair_width());
    patch_fog_factors(s->second.floats.data(), scratch.data(), scratch.size());
    if (const float* size = vec(s->second.floats, fv::kViewSizeAndInvSize);
        !postPhase && !cutPhase && std::fabs(size[0] - ef->eyeSize[0]) < 0.5f && std::fabs(size[1] - ef->eyeSize[1]) < 0.5f) {
        std::memcpy(ef->focusClipToPrevClip, scratch.data() + fv::kClipToPrevClip * 4, sizeof(ef->focusClipToPrevClip));
        std::memcpy(ef->focusJitter, scratch.data() + fv::kTemporalAAJitter * 4, sizeof(ef->focusJitter));
        ef->viewRemap = fv::view_remap(s->second.floats.data(), scratch.data());
        ef->focusViewFrame = now;
    }
    if (!ab_no_uploads())
        context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, scratch.data(), 0, 0);
    t.data = scratch;
    ++t.version;
    ++twinViewWrites;
    t.generation = s->second.generation;
    t.frame = now;
    ++totals.syntheses;
    return t.buffer.Get();
}

// ---- Twins of UE's eye-size textures, and views made like the game's ----------------------------------------------

// The eye pair's target size (the Views' BufferSize): the largest side-by-side pair seen. ACC also draws two-eye at
// half size (3464x1392 targets, 1731x1391 per eye), and a half-size View taken for the left eye made its focus box
// half size in some frames (2026-11-15 08:56).
float eyeBuffer[2] = {0, 0};
int cut_buffer_dim(int axis) { return static_cast<int>(eyeBuffer[axis] + 0.5f); }
// ACC's DLSS writes an image no taller than the eyes' targets (periphery DLAA): its post chain runs at the eyes' size.
bool acc_output_eye_size() {
    const PeripheryDlaaEval ev = periphery_dlaa_last_eval();
    return ev.sequence && ev.outputSize[1] && eyeBuffer[1] > 0 && ev.outputSize[1] <= eyeBuffer[1] + 0.5f;
}

struct TwinTexture {
    ComPtr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC game{};  // the game texture's description when the twin was made
};
std::unordered_map<ID3D11Resource*, TwinTexture> twinTextures;

// UE's HZB (one 2048x2048 R16F chain of 11 mips per eye, built by compute from the eye depth between the prepass and
// the base pass, read by AO and SSR; 2026-11-15 10:39 census): game textures a per-eye dispatch with no View wrote,
// twinned at their own size and mips (the focus view's HZB in their top-left, at the eye's 2:1 scale), with the eye
// they belong to.
std::unordered_map<ID3D11Resource*, int> mipTwinEye;
UINT hzbSize[2] = {0, 0};  // the HZB's size (its UV factors: view size / (2 x size))

// The twin of game texture `r`, made at the pair's size if `r` is a texture of the eye pair's size (or at its own size
// and mips: an HZB). Null: not one.
ID3D11Texture2D* twin_texture(ID3D11Resource* r) {
    if (!r || !focusW || !(eyeBuffer[0] > 0))
        return nullptr;
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return nullptr;
    D3D11_TEXTURE2D_DESC d{};
    static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    bool full = std::fabs(static_cast<float>(d.Width) - eyeBuffer[0]) < 0.5f &&
                std::fabs(static_cast<float>(d.Height) - eyeBuffer[1]) < 0.5f;
    // At periphery DLAA ACC's post chain also draws into output-pair targets, two eyes side by side with no gap
    // (3114x1250 for 1557x1250 eyes in 3120x1252 eye targets, 2026-11-24 11:26 census): the eye pair's twin too.
    if (!full && acc_output_eye_size()) {
        const PeripheryDlaaEval ev = periphery_dlaa_last_eval();
        full = ev.eyeOutput[0] && d.Width == 2 * ev.eyeOutput[0] && d.Height == ev.eyeOutput[1];
    }
    // Without periphery DLAA too (acc_tone_no_gap_target): ACC's final image at two eyes' width with no gap (AA at TAA:
    // 6186x2484 for 3093x2484 eyes in 6192x2484 targets, 2026-12-02 accset2 capture 20327), from the eyes' own size.
    if (!full && fixToneNoGap.load(std::memory_order_relaxed) && eyes[0].valid)
        full = pc::no_gap_pair(d.Width, d.Height, eyes[0].eyeSize[0], eyes[0].eyeSize[1]);
    // UE's half-size targets (3464x1392 of 6928x2784) and the quarter and eighth ones (1732x696: ACC's AO works a
    // level lower in the pits and the garage, 2026-11-15 13:14): the per-eye passes' lower-resolution work.
    int level = 0;
    for (int k = 1; k <= 3 && config.eyePasses && !level; ++k)
        if (std::fabs(static_cast<float>(d.Width << k) - eyeBuffer[0]) < 0.5f &&
            std::fabs(static_cast<float>(d.Height << k) - eyeBuffer[1]) < 0.5f)
            level = k;
    const bool half = level > 0;
    const bool same = !full && !half && mipTwinEye.count(r) != 0;
    if ((!full && !half && !same) || d.SampleDesc.Count != 1)
        return nullptr;
    TwinTexture& t = twinTextures[r];
    if (t.texture && std::memcmp(&t.game, &d, sizeof(d)) == 0)
        return t.texture.Get();
    t = TwinTexture{};
    t.game = d;
    D3D11_TEXTURE2D_DESC td = d;
    if (!same) {
        td.Width = static_cast<UINT>((pair_buffer_width() + (1 << level) - 1) >> level);
        td.Height = static_cast<UINT>((pair_buffer_height() + (1 << level) - 1) >> level);
        td.MipLevels = 1;
    }
    td.MiscFlags &= ~static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                                       D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_GENERATE_MIPS);
    if (FAILED(device->CreateTexture2D(&td, nullptr, &t.texture))) {
        twinTextures.erase(r);
        return nullptr;
    }
    ++totals.twinTextures;
    if (const auto pc = pendingClears.find(r); pc != pendingClears.end()) {
        if (pc->second.frame == frame.load(std::memory_order_relaxed) && (td.BindFlags & D3D11_BIND_RENDER_TARGET)) {
            D3D11_RENDER_TARGET_VIEW_DESC vd = pc->second.view;
            vd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipSlice = 0;
            ComPtr<ID3D11RenderTargetView> v;
            if (SUCCEEDED(device->CreateRenderTargetView(t.texture.Get(), &vd, &v))) {
                context1->ClearRenderTargetView(v.Get(), pc->second.color);
                ++noteClearsReplayed;
                static unsigned clearLogged = 0;
                if (clearLogged++ < 8)
                    simqvfr::logf("acc api focus: frame %llu: a twin made after ACC cleared its texture (format %d): "
                                  "cleared now to %g %g %g %g",
                                  static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), static_cast<int>(vd.Format),
                                  pc->second.color[0], pc->second.color[1], pc->second.color[2], pc->second.color[3]);
            }
        }
        pendingClears.erase(pc);
    }
    simqvfr::logf("acc api focus: a twin %ux%u (format %d, bind 0x%x) of UE's %ux%u", td.Width, td.Height,
                  static_cast<int>(td.Format), td.BindFlags, d.Width, d.Height);
    return t.texture.Get();
}

bool has_twin(ID3D11Resource* r) {
    const auto it = twinTextures.find(r);
    return it != twinTextures.end() && it->second.texture;
}

template <typename V>
struct ViewTwin {
    ID3D11Resource* game = nullptr;  // compared only
    ID3D11Texture2D* twinOf = nullptr;
    ComPtr<V> twin;                  // null: the game view isn't one to swap
    bool outputPair = false;         // decided with ACC's output-pair targets twinned (acc_output_eye_size)
};
std::unordered_map<ID3D11RenderTargetView*, ViewTwin<ID3D11RenderTargetView>> rtvTwins;
std::unordered_map<ID3D11DepthStencilView*, ViewTwin<ID3D11DepthStencilView>> dsvTwins;
std::unordered_map<ID3D11ShaderResourceView*, ViewTwin<ID3D11ShaderResourceView>> srvTwins;

// The twin view of `view` (a view of an eye-size texture), made like it; null: not one, or not makeable.
template <typename V, typename Map, typename Make>
V* twin_view_of(V* view, Map& map, Make make) {
    if (!view)
        return nullptr;
    ComPtr<ID3D11Resource> r;
    view->GetResource(&r);
    // Known: the twin as made (or none: material textures, shadow maps), without describing the texture again.
    // A view found with no twin is looked at again once ACC's output-pair targets are twinned (periphery DLAA): the right
    // eye's tone pass target was first seen before ACC's first DLSS evaluation and kept no twin (2026-11-24 11:48).
    // (also with acc_tone_no_gap_target as it is now: the fixes' A/B takes a no-gap target's twin away and back)
    const bool pairs = acc_output_eye_size() || fixToneNoGap.load(std::memory_order_relaxed);
    if (const auto it = map.find(view); it != map.end() && it->second.game == r.Get() &&
                                        (!it->second.twinOf || has_twin(r.Get())) && it->second.outputPair == pairs)
        return it->second.twin.Get();
    ID3D11Texture2D* twinTex = twin_texture(r.Get());
    auto& t = map[view];
    t.outputPair = pairs;
    if (t.game == r.Get() && t.twinOf == twinTex && (t.twin || !twinTex))
        return t.twin.Get();
    t.game = r.Get();
    t.twinOf = twinTex;
    t.twin.Reset();
    if (twinTex)
        make(view, twinTex, t.twin);
    return t.twin.Get();
}

ID3D11RenderTargetView* twin_rtv(ID3D11RenderTargetView* v) {
    return twin_view_of(v, rtvTwins, [](ID3D11RenderTargetView* g, ID3D11Texture2D* tex, ComPtr<ID3D11RenderTargetView>& out) {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        g->GetDesc(&d);
        if (d.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D)
            return;
        d.Texture2D.MipSlice = 0;
        device->CreateRenderTargetView(tex, &d, &out);
    });
}

ID3D11DepthStencilView* twin_dsv(ID3D11DepthStencilView* v) {
    return twin_view_of(v, dsvTwins, [](ID3D11DepthStencilView* g, ID3D11Texture2D* tex, ComPtr<ID3D11DepthStencilView>& out) {
        D3D11_DEPTH_STENCIL_VIEW_DESC d{};
        g->GetDesc(&d);
        if (d.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D)
            return;
        d.Texture2D.MipSlice = 0;
        if (SUCCEEDED(device->CreateDepthStencilView(tex, &d, &out)) && !(d.Flags & D3D11_DSV_READ_ONLY_DEPTH)) {
            simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context1.Get(), kGpuClear);
            context1->ClearDepthStencilView(out.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);  // reversed Z
        }
    });
}

ID3D11ShaderResourceView* fog_twin(ID3D11Resource* game);

ID3D11ShaderResourceView* twin_srv_2d(ID3D11ShaderResourceView* v);

// The twin of an eye-size texture's view, or of a fog volume's (filled for this frame on its first use).
ID3D11ShaderResourceView* twin_srv(ID3D11ShaderResourceView* v) {
    ID3D11ShaderResourceView* t = twin_srv_2d(v);
    if (t || fogVolumes.empty() || !v)
        return t;
    const auto it = srvTwins.find(v);  // twin_srv_2d noted the view's texture
    return it != srvTwins.end() && fogVolumes.count(it->second.game) ? fog_twin(it->second.game) : nullptr;
}

ID3D11ShaderResourceView* twin_srv_2d(ID3D11ShaderResourceView* v) {
    return twin_view_of(v, srvTwins, [](ID3D11ShaderResourceView* g, ID3D11Texture2D* tex, ComPtr<ID3D11ShaderResourceView>& out) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        g->GetDesc(&d);
        if (d.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
            return;
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        if (td.MipLevels == 1) {  // an eye-size twin: one mip; an HZB twin keeps the view's mip range
            d.Texture2D.MostDetailedMip = 0;
            d.Texture2D.MipLevels = 1;
        }
        device->CreateShaderResourceView(tex, &d, &out);
    });
}

std::unordered_map<ID3D11UnorderedAccessView*, ViewTwin<ID3D11UnorderedAccessView>> uavTwins;

ID3D11UnorderedAccessView* twin_uav(ID3D11UnorderedAccessView* v) {
    return twin_view_of(v, uavTwins, [](ID3D11UnorderedAccessView* g, ID3D11Texture2D* tex, ComPtr<ID3D11UnorderedAccessView>& out) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        g->GetDesc(&d);
        if (d.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D)
            return;
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        if (td.MipLevels == 1)  // an HZB twin keeps the view's mip (UE writes its chain mip by mip)
            d.Texture2D.MipSlice = 0;
        device->CreateUnorderedAccessView(tex, &d, &out);
    });
}

ComPtr<ID3D11ComputeShader> fogResample;
ComPtr<ID3D11Buffer> fogResampleParams;
ComPtr<ID3D11SamplerState> fogSampler;

// A 3D texture a per-eye compute pass wrote (its View among the constant buffers): that eye's fog volume.
void note_fog_volume(ID3D11UnorderedAccessView* uav, int eye) {
    if (!uav || (eye != 0 && eye != 1))
        return;
    ComPtr<ID3D11Resource> r;
    uav->GetResource(&r);
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE3D)
        return;
    D3D11_TEXTURE3D_DESC d{};
    static_cast<ID3D11Texture3D*>(r.Get())->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE))
        return;
    const bool first = fogVolumes.empty();
    if (!fogVolumes.count(r.Get()))
        ++fogVolumesSerial;
    FogVolume& f = fogVolumes[r.Get()];
    if (f.twin && std::memcmp(&f.game, &d, sizeof(d)) != 0)
        f = FogVolume{};
    f.eye = eye;
    f.game = d;
    if (!cutPhase) {  // ACC's grid (the value map's fog pairs; the cut's are set by cut_fog)
        fogGrid[0] = d.Width;
        fogGrid[1] = d.Height;
    }
    if (first)
        simqvfr::logf("acc api focus: fog volumes %ux%ux%u (format %d): each focus view's a twin resampled from its eye's",
                      d.Width, d.Height, d.Depth, static_cast<int>(d.Format));
}

// The focus view's fog volume for game volume `game`, filled from it once a frame: the eye's froxels over the
// focus box, the same depth slices. Null: not makeable (the eye's own volume stays bound).
ID3D11ShaderResourceView* fog_twin(ID3D11Resource* game) {
    if (!fogVolumes.count(game))
        ++fogVolumesSerial;
    FogVolume& f = fogVolumes[game];
    const EyeFocus& ef = eyes[f.eye];
    if (!ef.valid || !focusW)
        return nullptr;
    if (!fogResample) {
        static const char kCs[] = R"(
Texture3D<float4> Source : register(t0);
RWTexture3D<float4> Target : register(u0);
SamplerState Linear : register(s0);
cbuffer Box : register(b0) { float4 UvScaleBias; float4 SizeAndInvSize; };  // eye volume UV = focus UV x scale + bias
[numthreads(4, 4, 4)] void main(uint3 id : SV_DispatchThreadID) {
    if (any(id >= (uint3)SizeAndInvSize.xyz))
        return;
    float3 uvw = (id + 0.5) / SizeAndInvSize.xyz;
    Target[id] = Source.SampleLevel(Linear, float3(uvw.xy * UvScaleBias.xy + UvScaleBias.zw, uvw.z), 0);
}
)";
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_fog_resample", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &fogResample)) ||
            FAILED(device->CreateBuffer(&bd, nullptr, &fogResampleParams)) || FAILED(device->CreateSamplerState(&sd, &fogSampler))) {
            fogResample.Reset();
            return nullptr;
        }
    }
    const UINT tw = static_cast<UINT>((focusW + 7) / 8), th = static_cast<UINT>((focusH + 7) / 8);
    // Made again when the focus size it was made for isn't this phase's: made at the shown size (the post set swapped
    // in on a level's first frame) and filled at the drawn size, the froxels beyond were never written and the fog
    // draw read them: the orange (left) and black (right) block on first load (dump 4053, 2026-11-25 analysis).
    if (f.twin) {
        D3D11_TEXTURE3D_DESC cur{};
        f.twin->GetDesc(&cur);
        if (cur.Width != tw || cur.Height != th) {
            simqvfr::logf("acc api focus: eye %d's fog twin %ux%u made again at %ux%u (focus %dx%d%s)", f.eye, cur.Width,
                          cur.Height, tw, th, focusW, focusH, postPhase ? ", post set in" : "");
            f.twin.Reset();
            f.twinSrv.Reset();
            f.twinUav.Reset();
            f.resampled = ~0ull;
        }
    }
    if (!f.twin) {
        D3D11_TEXTURE3D_DESC td = f.game;
        td.Width = tw;
        td.Height = th;
        td.MipLevels = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        if (FAILED(device->CreateTexture3D(&td, nullptr, &f.twin)) ||
            FAILED(device->CreateShaderResourceView(f.twin.Get(), nullptr, &f.twinSrv)) ||
            FAILED(device->CreateUnorderedAccessView(f.twin.Get(), nullptr, &f.twinUav)) ||
            FAILED(device->CreateShaderResourceView(game, nullptr, &f.gameSrv))) {
            f.twin.Reset();
            return nullptr;
        }
        ++totals.fogTwins;
    }
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (f.resampled == now)
        return f.twinSrv.Get();
    f.resampled = now;
    // Focus UV (0-1 over the focus view) to the eye's: the clip remap backwards; then onto the eye's volume, whose
    // froxels cover (froxels x 8) pixels, a little more than the view.
    // (R2's cut: the cut Views' fog factors are 1 / the cut's size, so the eye's volume spans the cut eye: 1 each way)
    // (d5619f6 leaves the fog whole under the cut: its volume follows the full eye again)
    // (2026-11-26: with the fog following the cut, ACC's volume isn't written: the cut's volume is the eye's fog, over the
    // cut eye's pixels at its own grid)
    const bool cutFog = f.cut && f.cutWritten == frame.load(std::memory_order_relaxed);
    const double ex = cutFog ? cutW_() / (cutFogGrid[0] * 8.0) : ef.eyeSize[0] / (f.game.Width * 8.0),
                 ey = cutFog ? cutH_() / (cutFogGrid[1] * 8.0) : ef.eyeSize[1] / (f.game.Height * 8.0);
    const float params[8] = {static_cast<float>(ex / ef.now.a), static_cast<float>(ey / ef.now.c),
                             static_cast<float>(ex * (0.5 - (1 + ef.now.b) / (2 * ef.now.a))),
                             static_cast<float>(ey * (0.5 - (1 - ef.now.d) / (2 * ef.now.c))),
                             static_cast<float>(tw), static_cast<float>(th), static_cast<float>(f.game.Depth), 0};
    if (!ab_no_uploads())
        context1->UpdateSubresource(fogResampleParams.Get(), 0, nullptr, params, 0, 0);
    // The game's compute state off around it (its volume may still be bound for writing there) and back after.
    ComPtr<ID3D11ComputeShader> oldCs;
    ID3D11ClassInstance* oldInstances[256] = {};
    UINT oldInstanceCount = 256;
    context1->CSGetShader(&oldCs, oldInstances, &oldInstanceCount);
    ID3D11ShaderResourceView* oldSrv = nullptr;
    ID3D11UnorderedAccessView* oldUavs[8] = {};
    ID3D11Buffer* oldCb = nullptr;
    ID3D11SamplerState* oldSampler = nullptr;
    context1->CSGetShaderResources(0, 1, &oldSrv);
    context1->CSGetUnorderedAccessViews(0, 8, oldUavs);
    context1->CSGetConstantBuffers(0, 1, &oldCb);
    context1->CSGetSamplers(0, 1, &oldSampler);
    ID3D11UnorderedAccessView* uavs[8] = {f.twinUav.Get()};
    ID3D11ShaderResourceView* s0 = cutFog ? f.cutSrv.Get() : f.gameSrv.Get();
    ID3D11Buffer* b0 = fogResampleParams.Get();
    ID3D11SamplerState* sm = fogSampler.Get();
    context1->CSSetShader(fogResample.Get(), nullptr, 0);
    context1->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
    context1->CSSetShaderResources(0, 1, &s0);
    context1->CSSetConstantBuffers(0, 1, &b0);
    context1->CSSetSamplers(0, 1, &sm);
    {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context1.Get(), kGpuFog);
        context1->Dispatch((tw + 3) / 4, (th + 3) / 4, (f.game.Depth + 3) / 4);
    }
    ID3D11UnorderedAccessView* none[8] = {};
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShader(oldCs.Get(), oldInstances, oldInstanceCount);
    context1->CSSetShaderResources(0, 1, &oldSrv);
    const UINT keep[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
    context1->CSSetUnorderedAccessViews(0, 8, oldUavs, keep);
    context1->CSSetConstantBuffers(0, 1, &oldCb);
    context1->CSSetSamplers(0, 1, &oldSampler);
    for (UINT i = 0; i < oldInstanceCount; ++i)
        if (oldInstances[i])
            oldInstances[i]->Release();
    if (oldSrv)
        oldSrv->Release();
    for (ID3D11UnorderedAccessView* u : oldUavs)
        if (u)
            u->Release();
    if (oldCb)
        oldCb->Release();
    if (oldSampler)
        oldSampler->Release();
    ++totals.fogResamples;
    return f.twinSrv.Get();
}

void on_clear_depth(ID3D11DeviceContext*, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil) {
    std::lock_guard guard(mutex);
    ObserverClock clock(windowObserverMs);
    new_frame_if_needed();
    sticky_flush(kStickyClear);
    struct BeginAtEnd {
        ID3D11DepthStencilView* v;
        ~BeginAtEnd() {
            if (config.gpuGame && gpuTimer.sampling())
                begin_game_piece(context1.Get(), kGpuGameClear, "depth " + target_label(v));
        }
    } beginAtEnd{dsv};
    flush_batch(2);
    if (frame_ab_off())
        return;
    ComPtr<ID3D11Resource> r;
    dsv->GetResource(&r);
    if (!has_twin(r.Get()))
        return;
    if (ID3D11DepthStencilView* t = twin_dsv(dsv)) {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context1.Get(), kGpuClear);
        context1->ClearDepthStencilView(t, flags, depth, stencil);
    }
}

void on_clear_target(ID3D11DeviceContext*, ID3D11RenderTargetView* rtv, const FLOAT* color) {
    std::lock_guard guard(mutex);
    ObserverClock clock(windowObserverMs);
    new_frame_if_needed();
    sticky_flush(kStickyClear);
    struct BeginAtEnd {
        ID3D11RenderTargetView* v;
        ~BeginAtEnd() {
            if (config.gpuGame && gpuTimer.sampling())
                begin_game_piece(context1.Get(), kGpuGameClear, "colour " + target_label(v));
        }
    } beginAtEnd{rtv};
    flush_batch(2);
    if (frame_ab_off())
        return;
    ComPtr<ID3D11Resource> r;
    rtv->GetResource(&r);
    if (!has_twin(r.Get())) {
        PendingClear& pc = pendingClears[r.Get()];
        pc.frame = frame.load(std::memory_order_relaxed);
        std::memcpy(pc.color, color, sizeof(pc.color));
        rtv->GetDesc(&pc.view);
        ++noteClearsNoTwin;
        if (pendingClears.size() > 256)
            pendingClears.clear();
        return;
    }
    if (ID3D11RenderTargetView* t = twin_rtv(rtv)) {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context1.Get(), kGpuClear);
        context1->ClearRenderTargetView(t, color);
    }
}

// ---- Read-backs and texel decoding ---------------------------------------------------------------------------------

struct Readback {
    std::vector<uint8_t> bytes;
    UINT rowPitch = 0, width = 0, height = 0;
    int left = 0, top = 0;  // where in the texture it starts
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// `box` of `tex` (all of it: null) through a staging texture of the box's size.
bool read_back(ID3D11Texture2D* tex, const D3D11_BOX* box, Readback& out) {
    flush_batch(4);
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    if (d.SampleDesc.Count != 1)
        return false;
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Width = box ? box->right - box->left : d.Width;
    sd.Height = box ? box->bottom - box->top : d.Height;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging)))
        return false;
    simqvfr::copy_region(context1, staging.Get(), 0, 0, 0, 0, tex, 0, box, "api_focus.cpp:1520");
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return false;
    out.rowPitch = m.RowPitch;
    out.width = sd.Width;
    out.height = sd.Height;
    out.left = box ? static_cast<int>(box->left) : 0;
    out.top = box ? static_cast<int>(box->top) : 0;
    out.format = d.Format;
    const auto* p = static_cast<const uint8_t*>(m.pData);
    out.bytes.assign(p, p + static_cast<size_t>(m.RowPitch) * sd.Height);
    context1->Unmap(staging.Get(), 0);
    return true;
}

// A depth texture can't be copied by box (Direct3D copies depth-stencil resources whole: 154 MB for UE's eye target),
// so its box goes through a compute shader that reads the depth through a shader resource view into an R32 texture of
// the box's size. The game's compute state is put back.
ComPtr<ID3D11ComputeShader> depthCopy;
ComPtr<ID3D11Buffer> depthCopyOrigin;

DXGI_FORMAT depth_srv_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool read_depth_box(ID3D11Texture2D* tex, const D3D11_BOX& box, Readback& out) {
    flush_batch(4);
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    const DXGI_FORMAT srvFormat = depth_srv_format(d.Format);
    if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) || srvFormat == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count != 1)
        return false;
    if (!depthCopy) {
        static const char kCs[] = R"(
Texture2D<float> Source : register(t0);
RWTexture2D<float> Target : register(u0);
cbuffer Origin : register(b0) { uint4 OriginAndSize; };
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x < OriginAndSize.z && id.y < OriginAndSize.w)
        Target[id.xy] = Source[id.xy + OriginAndSize.xy];
}
)";
        ComPtr<ID3DBlob> code, errors;
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_depth_box", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &depthCopy)))
            return false;
        const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&bd, nullptr, &depthCopyOrigin)))
            return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = srvFormat;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    const UINT w = box.right - box.left, h = box.bottom - box.top;
    const D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                     D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    ComPtr<ID3D11Texture2D> target;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (FAILED(device->CreateShaderResourceView(tex, &sd, &srv)) || FAILED(device->CreateTexture2D(&td, nullptr, &target)) ||
        FAILED(device->CreateUnorderedAccessView(target.Get(), nullptr, &uav)))
        return false;
    const UINT origin[4] = {box.left, box.top, w, h};
    context1->UpdateSubresource(depthCopyOrigin.Get(), 0, nullptr, origin, 0, 0);
    // The depth is the game's bound depth target here (the base pass's start): Direct3D won't read a texture bound for
    // writing, so the output targets come off around the copy and go back as they were.
    ID3D11RenderTargetView* omRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* omDsv = nullptr;
    context1->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, omRtvs, &omDsv);
    UINT omTop = 0;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (omRtvs[i])
            omTop = i + 1;
    context1->OMSetRenderTargets(0, nullptr, nullptr);
    // The game's compute state, put back after.
    ComPtr<ID3D11ComputeShader> oldCs;
    ID3D11ClassInstance* oldInstances[256] = {};
    UINT oldInstanceCount = 256;
    context1->CSGetShader(&oldCs, oldInstances, &oldInstanceCount);
    ID3D11ShaderResourceView* oldSrv = nullptr;
    ID3D11UnorderedAccessView* oldUav = nullptr;
    ID3D11Buffer* oldCb = nullptr;
    context1->CSGetShaderResources(0, 1, &oldSrv);
    context1->CSGetUnorderedAccessViews(0, 1, &oldUav);
    context1->CSGetConstantBuffers(0, 1, &oldCb);
    ID3D11ShaderResourceView* s0 = srv.Get();
    ID3D11UnorderedAccessView* u0 = uav.Get();
    ID3D11Buffer* b0 = depthCopyOrigin.Get();
    context1->CSSetShader(depthCopy.Get(), nullptr, 0);
    context1->CSSetShaderResources(0, 1, &s0);
    context1->CSSetUnorderedAccessViews(0, 1, &u0, nullptr);
    context1->CSSetConstantBuffers(0, 1, &b0);
    context1->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context1->CSSetShaderResources(0, 1, &nullSrv);
    context1->CSSetShader(oldCs.Get(), oldInstances, oldInstanceCount);
    context1->CSSetShaderResources(0, 1, &oldSrv);
    const UINT keep = static_cast<UINT>(-1);
    context1->CSSetUnorderedAccessViews(0, 1, &oldUav, &keep);
    context1->CSSetConstantBuffers(0, 1, &oldCb);
    context1->OMSetRenderTargets(omTop, omRtvs, omDsv);
    for (ID3D11RenderTargetView* v : omRtvs)
        if (v)
            v->Release();
    if (omDsv)
        omDsv->Release();
    for (UINT i = 0; i < oldInstanceCount; ++i)
        if (oldInstances[i])
            oldInstances[i]->Release();
    if (oldSrv)
        oldSrv->Release();
    if (oldUav)
        oldUav->Release();
    if (oldCb)
        oldCb->Release();
    if (!read_back(target.Get(), nullptr, out))
        return false;
    out.left = static_cast<int>(box.left);
    out.top = static_cast<int>(box.top);
    return true;
}

float half_to_float(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : e == 31 ? (m ? NAN : INFINITY)
                                                                        : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}

float small_float(uint32_t bits, int mantissa) {  // R11G11B10's: 5 exponent bits, no sign
    const uint32_t e = bits >> mantissa, m = bits & ((1u << mantissa) - 1);
    if (e == 0)
        return std::ldexp(static_cast<float>(m), -14 - mantissa);
    if (e == 31)
        return INFINITY;
    return std::ldexp(static_cast<float>(m | (1u << mantissa)), static_cast<int>(e) - 15 - mantissa);
}

// Texture coordinates (x, y) of the texture the read-back came from.
const uint8_t* texel_at(const Readback& r, int x, int y, int bytes) {
    x -= r.left;
    y -= r.top;
    if (x < 0 || y < 0 || x >= static_cast<int>(r.width) || y >= static_cast<int>(r.height))
        return nullptr;
    return r.bytes.data() + static_cast<size_t>(y) * r.rowPitch + static_cast<size_t>(x) * bytes;
}

bool depth_at(const Readback& r, int x, int y, float& out) {
    switch (r.format) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                std::memcpy(&out, p, 4);
                return true;
            }
            return false;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            if (const uint8_t* p = texel_at(r, x, y, 8)) {
                std::memcpy(&out, p, 4);
                return true;
            }
            return false;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                out = static_cast<float>(v & 0xFFFFFF) / 16777215.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 2)) {
                uint16_t v;
                std::memcpy(&v, p, 2);
                out = v / 65535.0f;
                return true;
            }
            return false;
        default:
            return false;
    }
}

bool colour_supported(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return true;
        default:
            return false;
    }
}

bool colour_at(const Readback& r, int x, int y, float (&c)[4]) {
    c[0] = c[1] = c[2] = 0;
    c[3] = 1;
    const auto u16 = [](const uint8_t* p, int i) {
        uint16_t v;
        std::memcpy(&v, p + 2 * i, 2);
        return v;
    };
    switch (r.format) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 8)) {
                for (int i = 0; i < 4; ++i)
                    c[i] = half_to_float(u16(p, i));
                return true;
            }
            return false;
        case DXGI_FORMAT_R16G16B16A16_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 8)) {
                for (int i = 0; i < 4; ++i)
                    c[i] = u16(p, i) / 65535.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            if (const uint8_t* p = texel_at(r, x, y, 16)) {
                std::memcpy(c, p, 16);
                return true;
            }
            return false;
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                c[0] = half_to_float(u16(p, 0));
                c[1] = half_to_float(u16(p, 1));
                return true;
            }
            return false;
        case DXGI_FORMAT_R16G16_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                c[0] = u16(p, 0) / 65535.0f;
                c[1] = u16(p, 1) / 65535.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R32_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                std::memcpy(c, p, 4);
                return true;
            }
            return false;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                c[0] = (v & 1023) / 1023.0f;
                c[1] = ((v >> 10) & 1023) / 1023.0f;
                c[2] = ((v >> 20) & 1023) / 1023.0f;
                c[3] = (v >> 30) / 3.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R11G11B10_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                c[0] = small_float(v & 2047, 6);
                c[1] = small_float((v >> 11) & 2047, 6);
                c[2] = small_float(v >> 22, 5);
                return true;
            }
            return false;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                for (int i = 0; i < 4; ++i)
                    c[i] = p[i] / 255.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R8G8_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 2)) {
                c[0] = p[0] / 255.0f;
                c[1] = p[1] / 255.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R8_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 1)) {
                c[0] = p[0] / 255.0f;
                return true;
            }
            return false;
        default:
            return false;
    }
}

// ---- Gates ---------------------------------------------------------------------------------------------------------

// The eye texel seen at focus pixel (x, y) of eye `e` (the NoAA clip remap backwards).
void eye_texel(int e, double x, double y, int& ex, int& ey) {
    const EyeFocus& ef = eyes[e];
    const double nfx = (x + 0.5) / focusW * 2 - 1, nfy = 1 - (y + 0.5) / focusH * 2;
    const double nex = (nfx - ef.now.b) / ef.now.a, ney = (nfy - ef.now.d) / ef.now.c;
    // The room's cut draws each eye at its output size in its targets' corner (eye 0 at 0, eye 1 at cutW + gap): the
    // dump's comparisons read the eye there, not at the View's rectangle (2026-11-26: every pass "differed" at 175%).
    if (roomScale > 1.001 && cutW > 0 && cutH > 0 && cutW < ef.eyeSize[0] - 0.5f) {
        ex = static_cast<int>(std::floor((e ? cutW + cutGap : 0) + (nex + 1) / 2 * cutW));
        ey = static_cast<int>(std::floor((1 - ney) / 2 * cutH));
        return;
    }
    ex = static_cast<int>(std::floor(ef.eyeRectMin[0] + (nex + 1) / 2 * ef.eyeSize[0]));
    ey = static_cast<int>(std::floor(ef.eyeRectMin[1] + (1 - ney) / 2 * ef.eyeSize[1]));
}

// The box of an eye texture covering eye `e`'s focus box, with a margin for the alignment search.
D3D11_BOX eye_box(int e, ID3D11Texture2D* tex) {
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    int x0, y0, x1, y1;
    eye_texel(e, -0.5, -0.5, x0, y0);
    eye_texel(e, focusW - 0.5, focusH - 0.5, x1, y1);
    const int m = 4;
    D3D11_BOX b{};
    b.left = static_cast<UINT>(std::clamp(std::min(x0, x1) - m, 0, static_cast<int>(d.Width) - 1));
    b.right = static_cast<UINT>(std::clamp(std::max(x0, x1) + m, static_cast<int>(b.left) + 1, static_cast<int>(d.Width)));
    b.top = static_cast<UINT>(std::clamp(std::min(y0, y1) - m, 0, static_cast<int>(d.Height) - 1));
    b.bottom = static_cast<UINT>(std::clamp(std::max(y0, y1) + m, static_cast<int>(b.top) + 1, static_cast<int>(d.Height)));
    b.back = 1;
    return b;
}

int focus_x0(int e) { return e == 0 ? 0 : focusW + kGap; }

uint8_t grey(float d) {  // depth (reversed Z) as grey, log scale from 1e-4 (far) to 1 (near); sky black
    if (!(d > 0))
        return 0;
    const double g = (std::log10(d) + 4.0) / 4.0;
    return static_cast<uint8_t>(std::clamp(g, 0.02, 1.0) * 255);
}

uint8_t tone(float v) {  // a colour channel for an image: floats tone-mapped
    if (!(v > 0))
        return 0;
    return static_cast<uint8_t>(std::clamp(v / (1 + v) * 2, 0.0f, 1.0f) * 255);
}

std::wstring captures_path(const std::wstring& name) {
    const std::filesystem::path dir = std::filesystem::path(simqvfr::log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / name).wstring();
}

// ---- The DLAA dump (development builds only: Ctrl+Alt+D) ------------------------------------------------------------
// RenderDoc can't replay NGX (2026-11-23: the focus DLAA output, and ACC's whole post chain, replay black), so a frame's
// DLAA inputs and output are saved from the live frame instead, when the user presses the key: the next frame's focus
// colour, depth, velocity and the vectors we made, each focus view's DLAA output, the eye's own DLSS output, both final
// images and the atlas, as DDS (logs\captures\acc-dump-<frame>-<name>.dds, rows packed: tools\dds_read.py), and each
// focus view's jitter and box in the log. Nothing is ever saved without the key.
bool dumpArmed = false, dumpNow = false, dumpKeyDown = false;
// Development A/B (Ctrl+Alt+R): the reflections' tracing pass recognised by the eye's HZB alone, without the taller
// previous-colour texture (2026-11-26 dumps 2586/2738: no resample in the frame, the focus views' reflections half the
// eye's and lost on the grandstand glass: was the pass not recognised?)
bool traceNoTall = true;  // (on since 2026-11-26: with ACC's DLSS off no taller texture is bound)
unsigned traceSeenLogged = 0;
unsigned dumpsTaken = 0;
uint64_t dumpFrame = 0;  // the frame being dumped

UINT format_bytes(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return 8;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            return 4;
        case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: return 2;
        case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: return 1;
        default: return 0;
    }
}

bool read_back(ID3D11Texture2D* tex, const D3D11_BOX* box, Readback& out);

// `tex` (all of it) to logs\captures\acc-dump-<frame>-<name>.dds, this frame being dumped.
void dump_texture(ID3D11Texture2D* tex, const std::string& name) {
    if (!dumpNow || !tex)
        return;
    Readback r;
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    const UINT bpp = format_bytes(d.Format);
    if (!bpp || d.SampleDesc.Count != 1 || !read_back(tex, nullptr, r)) {
        simqvfr::logf("acc api focus: dump: %s not saved (format %d, %u samples)", name.c_str(), static_cast<int>(d.Format),
                      d.SampleDesc.Count);
        return;
    }
    const std::wstring path = captures_path(L"acc-dump-" + std::to_wstring(dumpFrame) + L"-" +
                                            std::wstring(name.begin(), name.end()) + L".dds");
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f)
        return;
    uint32_t h[32] = {};
    h[0] = 124;                       // dwSize
    h[1] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x8;  // caps, height, width, pixel format, pitch
    h[2] = r.height;
    h[3] = r.width;
    h[4] = r.width * bpp;             // the rows as written: packed
    h[18] = 32;                       // DDS_PIXELFORMAT size
    h[19] = 0x4;                      // its FourCC
    h[20] = 0x30315844;               // 'DX10'
    h[26] = 0x1000;                   // caps: a texture
    const uint32_t dx10[5] = {static_cast<uint32_t>(d.Format), 3, 0, 1, 0};  // format, 2D, -, array 1, -
    std::fwrite("DDS ", 1, 4, f);
    std::fwrite(h, 4, 31, f);
    std::fwrite(dx10, 4, 5, f);
    for (UINT y = 0; y < r.height; ++y)
        std::fwrite(r.bytes.data() + static_cast<size_t>(y) * r.rowPitch, 1, static_cast<size_t>(r.width) * bpp, f);
    std::fclose(f);
    simqvfr::logf("acc api focus: dump: %s %ux%u (format %d) in %ls", name.c_str(), r.width, r.height,
                  static_cast<int>(d.Format), path.c_str());
}

// Three panels: the focus view | the eye at the same points | where they disagree.
template <typename Pixel>
void save_panels(const std::wstring& name, const char* what, double agree, Pixel pixel, bool asked = false) {
    if (!config.gateImages && !asked)  // no image captures unless asked for (acc_api_gate_images, or the dump key)
        return;
    const int w = focusW, h = focusH;
    std::vector<uint8_t> img(static_cast<size_t>(3 * w) * h * 4, 255);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t px[3][3];
            pixel(x, y, px);
            for (int p = 0; p < 3; ++p) {
                uint8_t* o = &img[(static_cast<size_t>(y) * 3 * w + static_cast<size_t>(p) * w + x) * 4];
                o[0] = px[p][2];
                o[1] = px[p][1];
                o[2] = px[p][0];
                o[3] = 255;
            }
        }
    const std::wstring path = captures_path(name);
    if (simqvfr::write_png_bgra(path, img, static_cast<unsigned>(3 * w), static_cast<unsigned>(h)))
        simqvfr::logf("acc api focus: %s (%.2f%%): images in %ls (focus | the eye at the same points | red only in the "
                      "focus, blue only in the eye, yellow apart)",
                      what, agree * 100, path.c_str());
}

struct FrameState {
    uint64_t frame = ~0ull;
    uint64_t prepass = 0, base = 0, velocity = 0, translucent = 0, eyeDraws = 0, eyeDispatches = 0, hzbDispatches = 0;
    double ms = 0;
    bool abOff = false;  // acc_api_focus_ab: this frame without the focus views' work (all of it)
    int abSkip = 0;      // 0: everything; 1 the scene draws, 2 the per-eye passes, 3 DLAA + tone + paste left out; 4 all
    int abGroup = 0;     // the A/B group this frame counts in; -1: none (a window's first frames, gates)
    int64_t abWindow = -1;  // its A/B window (-1: before the A/B)
    bool gateDue = false, depthDone = false, depthCounted = false, gbufferDone = false, velocityDone = false,
         lightDone = false, dlaaDone = false, dlaaGated[2] = {false, false}, toneDone[2] = {false, false};
} fs;
bool frame_ab_off() { return fs.abOff; }
// Levels 5-8 leave out more and more around the draws; 9 is everything on, the two-eye draws interleaved (run 7's
// windows of 9 were taken for levels by >= and left everything out, 2026-11-16).
bool ab_skips(int part) { return fs.abSkip == part || (fs.abSkip >= 5 && fs.abSkip <= 8); }
bool ab_no_uploads() { return fs.abSkip >= 6 && fs.abSkip <= 8; }
bool ab_no_targets() { return fs.abSkip == 7 || fs.abSkip == 8; }
bool ab_no_binds() { return fs.abSkip == 8; }
// This frame's focus scene colour and velocity (our twins): the focus views' DLAA takes them at the scene's end.
ComPtr<ID3D11Texture2D> frameColourTwin, frameVelocityTwin;
// The settings resilience fixes (api_focus_trace.inl), as in effect now: [experiment] acc_scene_colour_any_format and
// acc_tone_any_final_format, flipped together by acc_settings_ab_seconds. frameScene: the game's texture the base pass
// drew as its target 0 this frame (scene colour by identity, whatever its float format; any DLAA setting).
std::atomic<bool> fixSceneAny{true}, fixToneAny{true};
ComPtr<ID3D11Resource> frameScene;
bool is_frame_scene(ID3D11View* v) {
    if (!v || !frameScene)
        return false;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    return r.Get() == frameScene.Get();
}
ComPtr<ID3D11Texture2D> gameVectors;  // a gate frame's: the game's own vectors at output size, as last written
uint64_t windowDlaaRuns = 0;
double windowDlaaMs = 0;
int dlaaImages[2] = {0, 0};
uint64_t previousPrepass = 0, previousBase = 0, previousVelocity = 0;
uint64_t windowFrames = 0, windowPrepass = 0, windowBase = 0, windowNoView = 0, windowNoTwin = 0, windowOtherDepth = 0,
         windowSrvs = 0, windowVelocity = 0, windowTranslucent = 0, windowEyeDraws = 0, windowEyeDispatches = 0,
         windowEyeSkipped = 0, windowCbsRewritten = 0;
double windowMs = 0;
unsigned skyGates = 0;
int depthImages[2] = {0, 0}, targetImages[8] = {}, wholeEyeImages[2] = {0, 0};
ComPtr<ID3D11Texture2D> eyeDepth, twinDepth;  // this gate frame's
ComPtr<ID3D11Texture2D> eyeTargets[8], twinTargets[8];
ComPtr<ID3D11Texture2D> eyeVelocity, twinVelocity;  // this gate frame's
int velocityImages[2] = {0, 0};
// This gate frame's other eye-size targets the per-eye passes drawn again wrote (AO, reflections): the stage gate's.
struct StageTarget {
    ComPtr<ID3D11Texture2D> eye, twin;
    unsigned writes = 0;
    char last[40] = "";  // the last pass into it
};
std::vector<StageTarget> stageTargets;

uint64_t extraGates[2] = {~0ull, ~0ull};  // development builds: gates after a new size (new_frame's remake); with
                                          // acc_settings_trace any build: a capture's two (api_focus_trace.inl)
bool is_gate_frame(uint64_t f) {
    if ((simqvfr::kDevBuild || focus_trace::on) && (f == extraGates[0] || f == extraGates[1]))
        return true;
    return gatesTaken < config.gateSamples && f >= config.gateFirst && (f - config.gateFirst) % config.gateEvery == 0;
}

// A dump frame's pose check (development builds: Ctrl+Alt+D, pressed while the head MOVES): is the focus view drawn
// from the same head pose as its eye? At the base pass's start the focus view's depth is compared with the eye's depth
// moved about by up to 24 eye pixels each way. A focus view drawn from an older pose than its eye (a View buffer of
// ours behind the game's) agrees best at an offset that grows with the head's speed, and at none with the head still
// (a double image inside the fovea that settles: 2026-11-23, "the focus area or the periphery lags behind").
uint64_t poseCheckFrame = ~0ull;

void drawn_eye(int e, float (&min)[2], float (&size)[2]);
void dump_pose_check() {
    Readback focusR;
    if (!eyeDepth || !twinDepth || !read_back(twinDepth.Get(), nullptr, focusR)) {
        simqvfr::log_line("acc api focus: dump pose check: the focus depth couldn't be read");
        return;
    }
    constexpr int kReach = 24;
    for (int e = 0; e < 2; ++e) {
        if (!eyes[e].valid)
            continue;
        D3D11_TEXTURE2D_DESC d{};
        eyeDepth->GetDesc(&d);
        const EyeFocus& ef = eyes[e];
        float dmin[2], dsize[2];  // the eye where it is drawn (R2's cut: its corner, not its View's rectangle)
        drawn_eye(e, dmin, dsize);
        D3D11_BOX box{};
        box.left = static_cast<UINT>(std::clamp(static_cast<int>(dmin[0]), 0, static_cast<int>(d.Width) - 1));
        box.top = static_cast<UINT>(std::clamp(static_cast<int>(dmin[1]), 0, static_cast<int>(d.Height) - 1));
        box.right = static_cast<UINT>(std::clamp(static_cast<int>(dmin[0] + dsize[0]), static_cast<int>(box.left) + 1,
                                                 static_cast<int>(d.Width)));
        box.bottom = static_cast<UINT>(std::clamp(static_cast<int>(dmin[1] + dsize[1]), static_cast<int>(box.top) + 1,
                                                  static_cast<int>(d.Height)));
        box.front = 0;
        box.back = 1;
        Readback eyeR;
        if (!read_depth_box(eyeDepth.Get(), box, eyeR)) {
            simqvfr::logf("acc api focus: dump pose check eye %d: the eye depth couldn't be read", e);
            continue;
        }
        // The focus view's points once: its depth and the eye texel under it.
        struct Point {
            float depth;
            int ex, ey;
        };
        std::vector<Point> points;
        for (int y = 4; y < focusH - 4; y += 8)
            for (int x = 4; x < focusW - 4; x += 8) {
                Point p{};
                if (!depth_at(focusR, focus_x0(e) + x, y, p.depth))
                    continue;
                eye_texel(e, x, y, p.ex, p.ey);
                points.push_back(p);
            }
        int bestDx = 0, bestDy = 0;
        double best = -1, at0 = 0;
        for (int dy = -kReach; dy <= kReach; ++dy)
            for (int dx = -kReach; dx <= kReach; ++dx) {
                uint64_t n = 0, agree = 0;
                for (const Point& p : points) {
                    float de = 0;
                    if (!depth_at(eyeR, p.ex + dx, p.ey + dy, de))
                        continue;
                    ++n;
                    const bool fSky = !(p.depth > 0), eSky = !(de > 0);
                    agree += (fSky && eSky) || (!fSky && !eSky && std::fabs(p.depth - de) <= 0.02f * std::max(p.depth, de)) ? 1 : 0;
                }
                const double share = n >= points.size() / 2 ? static_cast<double>(agree) / static_cast<double>(n) : 0;
                if (dx == 0 && dy == 0)
                    at0 = share;
                if (share > best + 1e-9 || (std::fabs(share - best) <= 1e-9 && dx == 0 && dy == 0)) {
                    best = share;
                    bestDx = dx;
                    bestDy = dy;
                }
            }
        totals.lastPoseBest[e][0] = bestDx;
        totals.lastPoseBest[e][1] = bestDy;
        const double density = focusW / (ef.eyeSize[0] / ef.now.a);  // focus pixels per eye pixel
        simqvfr::logf("acc api focus: dump pose check frame %llu eye %d: the focus view's depth agrees with the eye's at %.2f%% "
                      "of %zu points as drawn, best %.2f%% with the eye moved %d,%d eye pixels (%.0f,%.0f focus pixels)%s",
                      static_cast<unsigned long long>(fs.frame), e, at0 * 100, points.size(), best * 100, bestDx, bestDy,
                      bestDx * density, bestDy * density,
                      (bestDx || bestDy) && best > at0 + 0.01 ? "  <-- the focus view is NOT at the eye's pose" : "");
    }
    ++totals.poseChecks;
}

// At the base pass's start: the twin's depth against the eye's. False: skipped (menus, loading) or failed.
bool depth_gate() {
    Readback focusR;
    if (!eyeDepth || !twinDepth || !read_back(twinDepth.Get(), nullptr, focusR)) {
        simqvfr::log_line("acc api focus: depth gate: read-back failed (multisampled depth?)");
        return false;
    }
    {
        uint64_t n = 0, sky = 0;
        for (int e = 0; e < 2; ++e)
            for (int y = 2; y < focusH - 2; y += 16)
                for (int x = 2; x < focusW - 2; x += 16) {
                    float df = 0;
                    if (!depth_at(focusR, focus_x0(e) + x, y, df))
                        continue;
                    ++n;
                    sky += df > 0 ? 0 : 1;
                }
        if (!n || sky * 10 >= n * 9) {
            if (skyGates++ % 20 == 0)
                simqvfr::logf("acc api focus: depth gate skipped at frame %llu: the focus boxes are %.0f%% empty (menus or "
                              "loading); %u skipped so far",
                              static_cast<unsigned long long>(fs.frame), n ? 100.0 * sky / n : 100.0, skyGates);
            return false;
        }
    }
    ++gatesTaken;
    ++totals.gates;
    for (int e = 0; e < 2; ++e) {
        if (!eyes[e].valid)
            continue;
        const D3D11_BOX box = eye_box(e, eyeDepth.Get());
        Readback eyeR;
        if (!read_depth_box(eyeDepth.Get(), box, eyeR)) {
            simqvfr::logf("acc api focus: depth gate eye %d: the eye depth's box couldn't be read", e);
            continue;
        }
        int best = -1, bestDx = 0, bestDy = 0;
        double agree0 = 0;
        uint64_t skyBoth = 0, focusOnly = 0, eyeOnly = 0, apart = 0, n0 = 0;
        for (int dy = -2; dy <= 2; ++dy)
            for (int dx = -2; dx <= 2; ++dx) {
                uint64_t n = 0, agree = 0;
                for (int y = 2; y < focusH - 2; y += 4)
                    for (int x = 2; x < focusW - 2; x += 4) {
                        int ex, ey;
                        eye_texel(e, x, y, ex, ey);
                        float df = 0, de = 0;
                        if (!depth_at(focusR, focus_x0(e) + x, y, df) || !depth_at(eyeR, ex + dx, ey + dy, de))
                            continue;
                        ++n;
                        const bool fs0 = !(df > 0), es0 = !(de > 0);
                        if (fs0 && es0) {
                            ++agree;
                            if (dx == 0 && dy == 0)
                                ++skyBoth;
                        } else if (!fs0 && !es0 && std::fabs(df - de) <= 0.02 * std::max(df, de)) {
                            ++agree;
                        } else if (dx == 0 && dy == 0) {
                            ++(fs0 ? eyeOnly : es0 ? focusOnly : apart);
                        }
                    }
                const int pct = n ? static_cast<int>(agree * 10000 / n) : 0;
                if (dx == 0 && dy == 0) {
                    agree0 = n ? static_cast<double>(agree) / n : 0;
                    n0 = n;
                }
                if (pct > best || (pct == best && dx == 0 && dy == 0)) {  // ties: no offset
                    best = pct;
                    bestDx = dx;
                    bestDy = dy;
                }
            }
        totals.lastAgree[e] = agree0;
        {
            const EyeFocus& ef = eyes[e];
            simqvfr::logf("acc api focus: depth gate %u eye %d used: remap a %.5f b %.5f c %.5f d %.5f, the eye at %g,%g "
                          "%gx%g, its box %u,%u-%u,%u of the eye depth",
                          gatesTaken, e, ef.now.a, ef.now.b, ef.now.c, ef.now.d, ef.eyeRectMin[0], ef.eyeRectMin[1],
                          ef.eyeSize[0], ef.eyeSize[1], box.left, box.top, box.right, box.bottom);
            simqvfr::logf("acc api focus: depth gate %u eye %d: its projection %.4f %.4f %.4f %.4f (xx yy zx zy); since "
                          "the last gate %u later Views of this eye with another projection or rect, in %u frames%s",
                          gatesTaken, e, ef.proj[0], ef.proj[5], ef.proj[8], ef.proj[9], ef.others, ef.otherFrames,
                          ef.others ? "" : " (none)");
            if (ef.others)
                simqvfr::logf("acc api focus: depth gate %u eye %d: the last other View at %g,%g %gx%g, buffer %gx%g, "
                              "projection %.4f %.4f %.4f %.4f",
                              gatesTaken, e, ef.otherRect[0], ef.otherRect[1], ef.otherSize[0], ef.otherSize[1],
                              ef.otherBuffer[0], ef.otherBuffer[1], ef.otherProj[0], ef.otherProj[1], ef.otherProj[2],
                              ef.otherProj[3]);
            eyes[e].others = eyes[e].otherFrames = 0;
        }
        // A failing eye: its whole depth as the eye depth holds it, quarter size, the box outlined in red: where the
        // gate looked (2026-11-15 09:05: eye 0 failing in gates 3-6, the box's eye panel a near surface).
        if (config.gateImages && agree0 < 0.5 && wholeEyeImages[e] < 1) {
            ++wholeEyeImages[e];
            const EyeFocus& ef = eyes[e];
            D3D11_TEXTURE2D_DESC dd{};
            eyeDepth->GetDesc(&dd);
            D3D11_BOX whole{};
            whole.left = static_cast<UINT>(ef.eyeRectMin[0]);
            whole.top = static_cast<UINT>(ef.eyeRectMin[1]);
            whole.right = std::min(dd.Width, static_cast<UINT>(ef.eyeRectMin[0] + ef.eyeSize[0]));
            whole.bottom = std::min(dd.Height, static_cast<UINT>(ef.eyeRectMin[1] + ef.eyeSize[1]));
            whole.back = 1;
            Readback all;
            if (read_depth_box(eyeDepth.Get(), whole, all)) {
                const int w = static_cast<int>(all.width) / 4, h = static_cast<int>(all.height) / 4;
                std::vector<uint8_t> img(static_cast<size_t>(w) * h * 4, 255);
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x) {
                        float d = 0;
                        depth_at(all, all.left + x * 4, all.top + y * 4, d);
                        const int tx = all.left + x * 4, ty = all.top + y * 4;
                        const bool edge = (std::abs(tx - static_cast<int>(box.left)) < 4 || std::abs(tx - static_cast<int>(box.right)) < 4) &&
                                              ty >= static_cast<int>(box.top) && ty <= static_cast<int>(box.bottom) ||
                                          (std::abs(ty - static_cast<int>(box.top)) < 4 || std::abs(ty - static_cast<int>(box.bottom)) < 4) &&
                                              tx >= static_cast<int>(box.left) && tx <= static_cast<int>(box.right);
                        uint8_t* o = &img[(static_cast<size_t>(y) * w + x) * 4];
                        o[0] = edge ? 0 : grey(d);
                        o[1] = edge ? 0 : grey(d);
                        o[2] = edge ? 255 : grey(d);
                        o[3] = 255;
                    }
                const std::wstring path = captures_path(L"acc-focus-depth-gate" + std::to_wstring(gatesTaken) + L"-eye" +
                                                        std::to_wstring(e) + L"-whole.png");
                if (simqvfr::write_png_bgra(path, img, static_cast<unsigned>(w), static_cast<unsigned>(h)))
                    simqvfr::logf("acc api focus: depth gate %u eye %d: the eye's whole depth (quarter size, the box in red) "
                                  "in %ls",
                                  gatesTaken, e, path.c_str());
            }
        }
        totals.lastBest[e][0] = bestDx;
        totals.lastBest[e][1] = bestDy;
        simqvfr::logf("acc api focus: depth gate %u frame %llu eye %d: %.2f%% of %llu points agree at 0,0 (best %.2f%% at "
                      "%d,%d eye px); sky in both %.1f%%, depth only in the focus %.2f%%, only in the eye %.2f%%, in both "
                      "but more than 2%% apart %.2f%%",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), e, agree0 * 100,
                      static_cast<unsigned long long>(n0), best / 100.0, bestDx, bestDy, n0 ? 100.0 * skyBoth / n0 : 0.0,
                      n0 ? 100.0 * focusOnly / n0 : 0.0, n0 ? 100.0 * eyeOnly / n0 : 0.0, n0 ? 100.0 * apart / n0 : 0.0);
        rt_gate_note(0, agree0);
        if (agree0 < 0.99 && depthImages[e] < 3) {
            ++depthImages[e];
            char what[64];
            std::snprintf(what, sizeof(what), "depth gate %u eye %d", gatesTaken, e);
            save_panels(L"acc-focus-depth-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what,
                        agree0, [&](int x, int y, uint8_t (&px)[3][3]) {
                            int ex, ey;
                            eye_texel(e, x, y, ex, ey);
                            float df = 0, de = 0;
                            depth_at(focusR, focus_x0(e) + x, y, df);
                            depth_at(eyeR, ex, ey, de);
                            for (int c = 0; c < 3; ++c) {
                                px[0][c] = grey(df);
                                px[1][c] = grey(de);
                            }
                            const bool fs0 = !(df > 0), es0 = !(de > 0);
                            const uint8_t base = static_cast<uint8_t>(grey(de) / 3);
                            const bool same = fs0 == es0 && (fs0 || std::fabs(df - de) <= 0.02 * std::max(df, de));
                            if (same) {
                                px[2][0] = px[2][1] = px[2][2] = base;
                            } else if (es0) {
                                px[2][0] = 255, px[2][1] = 0, px[2][2] = 0;  // only in the focus: red
                            } else if (fs0) {
                                px[2][0] = 0, px[2][1] = 0, px[2][2] = 255;  // only in the eye: blue
                            } else {
                                px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;  // apart: yellow
                            }
                        });
        }
    }
    return true;
}

// At the base pass's end: each GBuffer target's twin against the eye's at the same points.
void gbuffer_gate() {
    ++totals.gbufferGates;
    int compared = 0;
    for (int t = 0; t < 8; ++t) {
        if (!eyeTargets[t] || !twinTargets[t])
            continue;
        D3D11_TEXTURE2D_DESC d{};
        eyeTargets[t]->GetDesc(&d);
        if (!colour_supported(d.Format)) {
            simqvfr::logf("acc api focus: gbuffer gate %u target %d: format %d not compared", gatesTaken, t,
                          static_cast<int>(d.Format));
            continue;
        }
        Readback focusR;
        if (!read_back(twinTargets[t].Get(), nullptr, focusR))
            continue;
        ++compared;
        double agreeEye[2] = {0, 0};
        for (int e = 0; e < 2; ++e) {
            if (!eyes[e].valid)
                continue;
            const D3D11_BOX box = eye_box(e, eyeTargets[t].Get());
            Readback eyeR;
            if (!read_back(eyeTargets[t].Get(), &box, eyeR))
                continue;
            uint64_t n = 0, agree = 0;
            const auto close = [](const float (&a)[4], const float (&b)[4]) {
                for (int c = 0; c < 4; ++c) {
                    const float x = a[c], y = b[c];
                    if (!(std::fabs(x - y) <= 0.03f + 0.03f * std::max(std::fabs(x), std::fabs(y))))
                        return false;
                }
                return true;
            };
            for (int y = 2; y < focusH - 2; y += 4)
                for (int x = 2; x < focusW - 2; x += 4) {
                    int ex, ey;
                    eye_texel(e, x, y, ex, ey);
                    float cf[4], ce[4];
                    if (!colour_at(focusR, focus_x0(e) + x, y, cf) || !colour_at(eyeR, ex, ey, ce))
                        continue;
                    ++n;
                    agree += close(cf, ce) ? 1 : 0;
                }
            agreeEye[e] = n ? static_cast<double>(agree) / n : 0;
            totals.lastTargetAgree[t][e] = agreeEye[e];
            if (agreeEye[e] < 0.95 && targetImages[t] < 2) {
                ++targetImages[t];
                char what[80];
                std::snprintf(what, sizeof(what), "gbuffer gate %u target %d eye %d", gatesTaken, t, e);
                save_panels(L"acc-focus-gbuffer-gate" + std::to_wstring(gatesTaken) + L"-rt" + std::to_wstring(t) + L"-eye" +
                                std::to_wstring(e) + L".png",
                            what, agreeEye[e], [&](int x, int y, uint8_t (&px)[3][3]) {
                                int ex, ey;
                                eye_texel(e, x, y, ex, ey);
                                float cf[4] = {}, ce[4] = {};
                                colour_at(focusR, focus_x0(e) + x, y, cf);
                                colour_at(eyeR, ex, ey, ce);
                                for (int c = 0; c < 3; ++c) {
                                    px[0][c] = tone(cf[c]);
                                    px[1][c] = tone(ce[c]);
                                }
                                if (close(cf, ce)) {
                                    const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                                    px[2][0] = px[2][1] = px[2][2] = g;
                                } else {
                                    px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                                }
                            });
            }
        }
        simqvfr::logf("acc api focus: gbuffer gate %u frame %llu target %d (format %d): %.2f%% / %.2f%% of points agree "
                      "(eye 0 / eye 1, within 3%%)",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), t, static_cast<int>(d.Format),
                      agreeEye[0] * 100, agreeEye[1] * 100);
        rt_gate_note(1, agreeEye[0]);
        rt_gate_note(1, agreeEye[1]);
    }
    totals.gbufferTargets = compared;
}

// UE's velocity target: 0 where nothing moving was drawn (the clear), else the clip-space motion (current - previous,
// NDC) encoded as v * 0.2495 + 32767 / 65535 (4.26's EncodeVelocityToTexture). ACC's is RGBA16 UNORM (format 11):
// 4.26's VELOCITY_ENCODE_DEPTH, the pixel's device depth as a float's high and low 16 bits in .zw (2026-11-15 09:59:
// an R16G16-only rule matched none of ACC's 38 velocity draws). R16G16 (no depth) is UE's other layout.
bool is_velocity_format(DXGI_FORMAT f) { return pc::is_velocity_format(f); }

// depth: the .zw depth (NaN where the layout has none).
bool velocity_at(const Readback& r, int x, int y, bool& written, double (&v)[2], float& depth) {
    const bool four = r.format == DXGI_FORMAT_R16G16B16A16_UNORM || r.format == DXGI_FORMAT_R16G16B16A16_TYPELESS;
    const uint8_t* p = texel_at(r, x, y, four ? 8 : 4);
    if (!p)
        return false;
    uint16_t u[4] = {};
    std::memcpy(u, p, four ? 8 : 4);
    written = u[0] || u[1] || u[2] || u[3];
    for (int i = 0; i < 2; ++i)
        v[i] = (u[i] / 65535.0 - 32767.0 / 65535.0) / (0.499 * 0.5);
    depth = std::numeric_limits<float>::quiet_NaN();
    if (four) {
        const uint32_t bits = (static_cast<uint32_t>(u[2]) << 16) | u[3];  // saturate(k / 65535 + 0.1 / 65535): k back
        std::memcpy(&depth, &bits, 4);
    }
    return true;
}

// After the velocity pass: the twin's motion against the eye's at the same points. The focus view's clip is the eye's
// through the remap (x a, y c), so its motion is the eye's times a and c; the medians of the measured ratios check that
// (and the encoding: a square-root encoding would show sqrt(a)).
void velocity_gate() {
    if (!eyeVelocity || !twinVelocity)
        return;
    ++totals.velocityGates;
    Readback focusR;
    if (!read_back(twinVelocity.Get(), nullptr, focusR)) {
        simqvfr::log_line("acc api focus: velocity gate: read-back failed");
        return;
    }
    for (int e = 0; e < 2; ++e) {
        if (!eyes[e].valid)
            continue;
        const EyeFocus& ef = eyes[e];
        const D3D11_BOX box = eye_box(e, eyeVelocity.Get());
        Readback eyeR;
        if (!read_back(eyeVelocity.Get(), &box, eyeR))
            continue;
        const double tol = 2 * 2.0 / focusW;  // two focus pixels of motion, in NDC
        const auto close = [&](const double (&f)[2], const double (&g)[2]) {
            // The focus view's motion: the eye's through the remap, and the box's own move since the last frame.
            const double ex = ef.now.a * g[0] + (ef.now.b - ef.prev.b), ey = ef.now.c * g[1] + (ef.now.d - ef.prev.d);
            return std::fabs(f[0] - ex) <= tol + 0.05 * std::fabs(ex) && std::fabs(f[1] - ey) <= tol + 0.05 * std::fabs(ey);
        };
        uint64_t n = 0, neither = 0, both = 0, bothClose = 0, onlyFocus = 0, onlyEye = 0, depthN = 0, depthClose = 0;
        std::vector<double> rx, ry;
        for (int y = 2; y < focusH - 2; y += 4)
            for (int x = 2; x < focusW - 2; x += 4) {
                int ex, ey;
                eye_texel(e, x, y, ex, ey);
                bool wf = false, we = false;
                double vf[2], ve[2];
                float zf, ze;
                if (!velocity_at(focusR, focus_x0(e) + x, y, wf, vf, zf) || !velocity_at(eyeR, ex, ey, we, ve, ze))
                    continue;
                ++n;
                if (!wf && !we) {
                    ++neither;
                } else if (wf && we) {
                    ++both;
                    bothClose += close(vf, ve) ? 1 : 0;
                    if (zf == zf && ze == ze) {
                        ++depthN;
                        depthClose += std::fabs(zf - ze) <= 0.02f * std::max(std::fabs(zf), std::fabs(ze)) ? 1 : 0;
                    }
                    const double minMotion = 8.0 / ef.eyeSize[0];  // 4 eye pixels
                    if (std::fabs(ve[0]) > minMotion)
                        rx.push_back(vf[0] / ve[0]);
                    if (std::fabs(ve[1]) > minMotion)
                        ry.push_back(vf[1] / ve[1]);
                } else {
                    ++(wf ? onlyFocus : onlyEye);
                }
            }
        const auto median = [](std::vector<double>& v) {
            if (v.empty())
                return 0.0;
            std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
            return v[v.size() / 2];
        };
        const double agree = n ? static_cast<double>(neither + bothClose) / n : 0;
        const double mx = median(rx), my = median(ry);
        totals.lastVelocityAgree[e] = agree;
        totals.lastVelocityWritten[e] = n ? static_cast<double>(both + onlyEye) / n : 0;
        totals.lastVelocityRatio[e][0] = mx;
        totals.lastVelocityRatio[e][1] = my;
        totals.lastVelocityDepthAgree[e] = depthN ? static_cast<double>(depthClose) / depthN : 0;
        const auto pct = [&](uint64_t k) { return n ? 100.0 * static_cast<double>(k) / n : 0.0; };
        simqvfr::logf("acc api focus: velocity gate %u frame %llu eye %d: %.2f%% of %llu points agree (nothing moving in "
                      "both %.1f%%, moving in both %.1f%% of which %.1f%% within 2 focus px + 5%%, only in the focus %.2f%%, "
                      "only in the eye %.2f%%); median focus/eye motion x %.3f (%zu points, expected %.3f) y %.3f (%zu, "
                      "expected %.3f); format %d, its depth (.zw) within 2%% at %.1f%% of %llu points moving in both",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), e, agree * 100,
                      static_cast<unsigned long long>(n), pct(neither), pct(both),
                      both ? 100.0 * static_cast<double>(bothClose) / both : 0.0, pct(onlyFocus), pct(onlyEye), mx,
                      rx.size(), ef.now.a, my, ry.size(), ef.now.c, static_cast<int>(eyeR.format),
                      depthN ? 100.0 * static_cast<double>(depthClose) / depthN : 0.0,
                      static_cast<unsigned long long>(depthN));
        rt_gate_note(2, agree);
        if (agree < 0.95 && velocityImages[e] < 2) {
            ++velocityImages[e];
            char what[80];
            std::snprintf(what, sizeof(what), "velocity gate %u eye %d", gatesTaken, e);
            const auto shade = [](bool w, const double (&v)[2], double scale, uint8_t (&px)[3]) {
                if (!w) {
                    px[0] = px[1] = px[2] = 0;
                    return;
                }
                px[0] = static_cast<uint8_t>(std::clamp(128 + v[0] * scale * 2000, 0.0, 255.0));
                px[1] = static_cast<uint8_t>(std::clamp(128 + v[1] * scale * 2000, 0.0, 255.0));
                px[2] = 128;
            };
            save_panels(L"acc-focus-velocity-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png",
                        what, agree, [&](int x, int y, uint8_t (&px)[3][3]) {
                            int ex, ey;
                            eye_texel(e, x, y, ex, ey);
                            bool wf = false, we = false;
                            double vf[2] = {}, ve[2] = {};
                            float zf, ze;
                            velocity_at(focusR, focus_x0(e) + x, y, wf, vf, zf);
                            velocity_at(eyeR, ex, ey, we, ve, ze);
                            shade(wf, vf, 1.0 / ef.now.a, px[0]);
                            shade(we, ve, 1.0, px[1]);
                            if (!wf && !we) {
                                px[2][0] = px[2][1] = px[2][2] = 40;
                            } else if (wf && we && close(vf, ve)) {
                                px[2][0] = px[2][1] = px[2][2] = 110;
                            } else if (wf && !we) {
                                px[2][0] = 255, px[2][1] = 0, px[2][2] = 0;
                            } else if (we && !wf) {
                                px[2][0] = 0, px[2][1] = 0, px[2][2] = 255;
                            } else {
                                px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                            }
                        });
        }
    }
}

// ---- The per-eye pass census (log only) ---------------------------------------------------------------------------

// Every draw and dispatch of a census frame from the base pass on: what each binds (an eye's View, other constant
// buffers holding the eye's rectangle, targets, UAVs and screen inputs by size class), for the per-eye passes' design.
// logs\acc-focus-eye-census-<frame>.txt; summary `acc api focus: eye census`.
void release_all(ID3D11View* const* v, int n);
void new_frame_if_needed();
void reissue_eye_dispatch(ID3D11DeviceContext* context, UINT x, UINT y, UINT z);
void light_gate_if_due(ID3D11View* output);
void dump_pass(int e, ID3D11View* game, ID3D11View* twin, const char* kind, UINT a, UINT b);
void dump_dispatch(ID3D11DeviceContext* context, int e, UINT x, UINT y, ID3D11Buffer* const* game, ID3D11Buffer* const* focus,
                   ID3D11ShaderResourceView* const* srvs, ID3D11ShaderResourceView* const* srvTwin, int nSrv = 32,
                   bool pixel = false);  // (below)

// A development switch flipped (under `mutex`): 1 the AO resample, 2 the reflections' resample, 3 the reflection filter
// from the unfiltered tracing image.
void flip_switch(int which) {
    if (which == 2) {  // the reflections: hybrid -> the eye's image alone -> traced again in the eye's screen -> hybrid
        if (config.traceUpscale && config.traceHybrid) {
            config.traceHybrid = false;
        } else if (config.traceUpscale) {
            config.traceUpscale = false;
        } else {
            config.traceUpscale = config.traceHybrid = true;
        }
    } else {
        if (which == 3 && config.traceUpscale && config.traceHybrid) {
            // The hybrid's filter: the game's own -> our blur 6 -> 12 -> none -> the game's own.
            if (config.hybridGameFilter) {
                config.hybridGameFilter = false;
                config.reflectionBlur = 6;
            } else if (config.reflectionBlur == 0) {
                config.hybridGameFilter = true;
                config.reflectionBlur = 6;
            } else {
                config.reflectionBlur = config.reflectionBlur < 12 ? 12 : 0;
            }
        } else {
            bool* value = which == 1 ? &config.aoUpscale : which == 3 ? &config.filterFromTrace : nullptr;
            if (!value)
                return;
            *value = !*value;
        }
    }
    simqvfr::logf("acc api focus: switch %d: the hybrid reflections' filter: %s (blur %u focus pixels each way)", which,
                  config.hybridGameFilter ? "the GAME'S OWN, dispatched for the focus view" : "our blur", config.reflectionBlur);
    simqvfr::logf("acc api focus: switch %d (frame %llu): the AO from the eye's image %s; the reflections %s; the reflection "
                  "filter from the eye's %s image", which, static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                  config.aoUpscale ? "ON" : "off",
                  !config.traceUpscale ? "TRACED AGAIN in the eye's screen (the old way)"
                  : config.traceHybrid ? "HYBRID (the focus view's own over the eye's image)" : "the EYE'S IMAGE alone",
                  config.filterFromTrace ? "UNFILTERED" : "filtered");
}
bool past_scene(ID3D11View* v);
int scene_end_rule(ID3D11View* v);  // which rule past_scene answered by (pass_classify.h SceneEnd)
void run_focus_dlaa(ID3D11DeviceContext* context);
void copy_dlaa_into_outputs(ID3D11DeviceContext* context);
void clear_resample_views();
void log_vram(const char* when);
ID3D11Texture2D* texture_of(ID3D11View* v, ComPtr<ID3D11Resource>& hold);
int eye_of_viewport(const D3D11_VIEWPORT& vp, bool& half);
double halved(double v, int level);

struct Census {
    uint64_t frame = ~0ull;
    std::string text;
    unsigned lines = 0, records = 0, withView[2] = {}, eyeViewport[2] = {}, withRect = 0, half = 0, compute = 0,
             unknownCbs = 0;
} census;

// Size class of a texture against the eye pair's targets: E (their size), H (half: UE's 3464x1392), "" other.
const char* size_class(UINT w, UINT h) {
    if (std::fabs(w - eyeBuffer[0]) < 0.5f && std::fabs(h - eyeBuffer[1]) < 0.5f)
        return "E";
    if (std::fabs(2.0f * w - eyeBuffer[0]) <= 2.5f && std::fabs(2.0f * h - eyeBuffer[1]) <= 2.5f)
        return "H";
    return "";
}

void describe_resource(ID3D11View* v, std::string& out) {
    char b[96];
    if (!v) {
        out += "-";
        return;
    }
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
        // The view's mip (HZB-style chains are built and read mip by mip): @n a target's/UAV's slice, v<first>+<count>
        // a shader resource's range; m<n> / a<n> the texture's mips and array size when not 1.
        char mip[48] = "";
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11UnorderedAccessView> uav;
        if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&srv)))) {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            srv->GetDesc(&vd);
            if (vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && d.MipLevels > 1)
                std::snprintf(mip, sizeof(mip), " v%u+%d", vd.Texture2D.MostDetailedMip,
                              static_cast<int>(vd.Texture2D.MipLevels));
        } else if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&rtv)))) {
            D3D11_RENDER_TARGET_VIEW_DESC vd{};
            rtv->GetDesc(&vd);
            if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && vd.Texture2D.MipSlice)
                std::snprintf(mip, sizeof(mip), " @%u", vd.Texture2D.MipSlice);
        } else if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&uav)))) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC vd{};
            uav->GetDesc(&vd);
            if (vd.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D && vd.Texture2D.MipSlice)
                std::snprintf(mip, sizeof(mip), " @%u", vd.Texture2D.MipSlice);
        }
        char shape[32] = "";
        if (d.MipLevels > 1 || d.ArraySize > 1)
            std::snprintf(shape, sizeof(shape), "%s%u%s%u", d.MipLevels > 1 ? " m" : "", d.MipLevels > 1 ? d.MipLevels : 0,
                          d.ArraySize > 1 ? " a" : "", d.ArraySize > 1 ? d.ArraySize : 0);
        std::snprintf(b, sizeof(b), "%ux%u f%d%s%s%s%s%s", d.Width, d.Height, static_cast<int>(d.Format), shape, mip,
                      d.SampleDesc.Count > 1 ? " ms" : "", *size_class(d.Width, d.Height) ? " " : "",
                      size_class(d.Width, d.Height));
    } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
        D3D11_TEXTURE3D_DESC d{};
        static_cast<ID3D11Texture3D*>(r.Get())->GetDesc(&d);
        std::snprintf(b, sizeof(b), "3d %ux%ux%u f%d", d.Width, d.Height, d.Depth, static_cast<int>(d.Format));
    } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d{};
        static_cast<ID3D11Buffer*>(r.Get())->GetDesc(&d);
        std::snprintf(b, sizeof(b), "buf %u", d.ByteWidth);
    } else {
        std::snprintf(b, sizeof(b), "dim %d", static_cast<int>(dim));
    }
    out += b;
}

// The eye geometry values looked for in a constant buffer's floats (and as integers).
struct GeomValue {
    double v;
    const char* name;
    bool integer;
};
std::vector<GeomValue> geom_values() {
    const double w = eyes[0].eyeSize[0], h = eyes[0].eyeSize[1], x1 = eyes[1].eyeRectMin[0], bw = eyeBuffer[0],
                 bh = eyeBuffer[1];
    std::vector<GeomValue> v = {
        {w, "W", true},          {h, "H", true},          {x1, "X1", true},          {bw, "BW", true},
        {bh, "BH", true},        {std::floor(w / 2), "W/2", true}, {std::ceil(h / 2), "H/2", true},
        {1 / bw, "1/BW", false}, {1 / bh, "1/BH", false}, {1 / w, "1/W", false},     {1 / h, "1/H", false},
        {w / bw, "W/BW", false}, {h / bh, "H/BH", false}, {(x1 + w) / bw, "(X1+W)/BW", false},
        {2 / bw, "2/BW", false}, {2 / bh, "2/BH", false}, {w / 2 / bw, "W/2BW", false}};
    // X1/BW (0.5) left out: it is everywhere. The HZB's UV factors once its size is known.
    if (hzbSize[0] && hzbSize[1]) {
        const double hw = 2.0 * hzbSize[0], hh = 2.0 * hzbSize[1];
        v.push_back({w / hw, "W/2HZB", false});
        v.push_back({h / hh, "H/2HZB", false});
        v.push_back({hw / w, "2HZB/W", false});
        v.push_back({hh / h, "2HZB/H", false});
        v.push_back({w / (2 * hw), "W/4HZB", false});  // UE's AO: HZBRemapping, half the UV factor
        v.push_back({h / (2 * hh), "H/4HZB", false});
    }
    // UE's AO again: the projection's x scale (InvTanHalfFov), the noise texture's UV scale (extent / 64).
    if (eyes[0].valid && std::fabs(eyes[0].proj[0] - 1.0f) > 1e-3f)
        v.push_back({eyes[0].proj[0], "Pxx", false});
    v.push_back({bw / 64, "BW/64", false});
    v.push_back({bh / 64, "BH/64", false});
    v.push_back({bw / 128, "BW/128", false});
    v.push_back({bh / 128, "BH/128", false});
    v.push_back({w / 64, "W/64", false});
    v.push_back({h / 64, "H/64", false});
    v.push_back({w / h, "W/H", false});
    v.push_back({bw / w, "BW/W", false});
    v.push_back({bh / h, "BH/H", false});
    v.push_back({h / (2 * bh), "H/2BH", false});
    v.push_back({(x1 + w / 2) / bw, "(X1+W/2)/BW", false});
    return v;
}

// A census frame's parameter buffers written out once each (their first floats: every value of the eye's a pass's
// own parameters hold shows, known to the value map or not). Keyed by buffer and its copy's generation.
std::unordered_map<ID3D11Buffer*, std::pair<uint64_t, unsigned>> censusDumped;
unsigned censusDumps = 0;

void dump_cb(const char* stage, int slot, ID3D11Buffer* b, std::string& out) {
    const auto s = shadows.find(b);
    if (s == shadows.end() || shadow_view(s->second) || s->second.floats.size() * 4 != buffer_bytes(b))
        return;
    char t[64];
    auto& seen = censusDumped[b];
    if (seen.second && seen.first == s->second.generation) {
        std::snprintf(t, sizeof(t), "    ~ %s%d = #%u\n", stage, slot, seen.second);
        out += t;
        return;
    }
    seen = {s->second.generation, ++censusDumps};
    std::snprintf(t, sizeof(t), "    ~ %s%d #%u:", stage, slot, censusDumps);
    out += t;
    size_t n = std::min<size_t>(s->second.floats.size(), 192);
    while (n > 0 && s->second.floats[n - 1] == 0)
        --n;
    for (size_t i = 0; i < n; ++i) {
        const float f = s->second.floats[i];
        uint32_t u;
        std::memcpy(&u, &f, 4);
        if (u != 0 && u < 0x00800000u)  // a small integer, not a float
            std::snprintf(t, sizeof(t), " i%u", u);
        else
            std::snprintf(t, sizeof(t), " %.7g", f);
        out += t;
    }
    out += "\n";
}

void describe_cb(const char* stage, int slot, ID3D11Buffer* b, std::string& out, bool& hasRect) {
    const unsigned bytes = buffer_bytes(b);
    char t[160];
    const auto s = shadows.find(b);
    if (s != shadows.end() && shadow_view(s->second)) {
        const float* rect = vec(s->second.floats, fv::kViewRectMin);
        const float* size = vec(s->second.floats, fv::kViewSizeAndInvSize);
        std::snprintf(t, sizeof(t), " %s%d:View(%g,%g %gx%g)", stage, slot, rect[0], rect[1], size[0], size[1]);
        out += t;
        return;
    }
    if (s == shadows.end() || s->second.floats.size() * 4 != bytes) {
        std::snprintf(t, sizeof(t), " %s%d:%uB?", stage, slot, bytes);
        out += t;
        ++census.unknownCbs;
        return;
    }
    std::snprintf(t, sizeof(t), " %s%d:%uB", stage, slot, bytes);
    out += t;
    const std::vector<GeomValue> values = geom_values();
    int found = 0;
    std::string hits;
    for (size_t i = 0; i < s->second.floats.size() && found < 16; ++i) {
        const float f = s->second.floats[i];
        uint32_t u;
        std::memcpy(&u, &f, 4);
        for (const GeomValue& g : values) {
            const bool asFloat = f != 0 && std::fabs(f - g.v) <= 1e-4 * std::fabs(g.v);
            const bool asInt = g.integer && u != 0 && static_cast<double>(u) == g.v;
            if (asFloat || asInt) {
                std::snprintf(t, sizeof(t), "%s%zu=%s%s", found ? "," : "[", i, g.name, asInt ? "i" : "");
                hits += t;
                ++found;
                break;
            }
        }
    }
    if (found) {
        out += hits + "]";
        hasRect = true;
    }
}


// ---- The cut's trace (development builds: the cut's census frames, Ctrl+Alt+D while cut) ----------------------------
// Each census line says whether the cut took the call (and the viewport or groups it gave it); every eye-size or
// half-size target or UAV the frame writes before ACC's DLSS is copied at ACC's first evaluation and written at the
// frame's end: logs\captures\acctrace-<frame>-<n>.raw (n in the order first written; the census line that first wrote
// it in the index acctrace-<frame>.txt). One run shows which pass leaves an eye's corner wrong.
std::string cutNote;  // the cut's decision for the draw being recorded (on_draw_before -> census_record)
struct TraceTarget {
    ComPtr<ID3D11Texture2D> texture;
    unsigned firstRecord = 0;
    ComPtr<ID3D11Texture2D> staging;
    D3D11_TEXTURE2D_DESC desc{};
};
std::vector<TraceTarget> traceTargets;
uint64_t traceFrame = 0;
bool traceCopied = false;
bool trace_frame() { return censusNow && fs.frame && (fs.frame == cutCensusAt[0] || fs.frame == cutCensusAt[1]); }
void trace_note(ID3D11View* v) {
    if (!v || !trace_frame() || traceCopied)
        return;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(r.As(&t)))
        return;
    for (const TraceTarget& x : traceTargets)
        if (x.texture.Get() == t.Get())
            return;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    // The eye pair's targets and their halves, quarters (UE's lower levels), and the per-eye ones (motion vectors)
    bool eyeish = false;
    for (int k = 0; k <= 2 && !eyeish; ++k) {
        const double bw = halved(eyeBuffer[0], k), bh = halved(eyeBuffer[1], k);
        const double ew = halved(eyes[0].eyeSize[0], k), eh = halved(eyes[0].eyeSize[1], k);
        eyeish = (std::fabs(d.Width - bw) < 1.5 && std::fabs(d.Height - bh) < 1.5) ||
                 (std::fabs(d.Width - ew) < 1.5 && std::fabs(d.Height - eh) < 1.5);
    }
    eyeish = eyeish || mipTwinEye.count(t.Get()) != 0;  // and the eyes' HZBs (mip 0 is copied)
    if (!eyeish || d.SampleDesc.Count != 1 || traceTargets.size() >= 40)
        return;
    traceFrame = fs.frame;
    traceTargets.push_back({t, census.records, nullptr, d});
}
// At ACC's first DLSS evaluation of a trace frame: copies (no waits here).
void trace_copy(ID3D11DeviceContext* c) {
    if (traceCopied || traceTargets.empty() || traceFrame != fs.frame)
        return;
    traceCopied = true;
    hooks::Bypass through;
    size_t bytes = 0;
    for (TraceTarget& x : traceTargets) {
        D3D11_TEXTURE2D_DESC sd = x.desc;
        const UINT bpp = format_bytes(sd.Format);
        if (!bpp)
            continue;
        bytes += static_cast<size_t>(sd.Width) * sd.Height * bpp;
        if (bytes > (900u << 20))
            break;  // (system memory: a cap)
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        if (SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &x.staging)))
            simqvfr::copy_region(c, x.staging.Get(), 0, 0, 0, 0, x.texture.Get(), 0, nullptr, "api_focus.cpp:2852");
    }
}
// At the trace frame's end: written out.
void trace_write() {
    if (!traceTargets.empty() && !traceCopied && traceFrame != fs.frame) {
        traceTargets.clear();  // its frame had no DLSS evaluation: nothing copied
        return;
    }
    if (traceTargets.empty() || !traceCopied)
        return;
    hooks::Bypass through;
    const std::wstring dir = std::wstring(simqvfr::log_directory()) + L"\\captures\\";
    std::string index;
    int n = 0;
    for (TraceTarget& x : traceTargets) {
        ++n;
        char line[160];
        std::snprintf(line, sizeof(line), "%d first written by census line %u: %ux%u format %d%s\n", n, x.firstRecord,
                      x.desc.Width, x.desc.Height, static_cast<int>(x.desc.Format), x.staging ? "" : " (not copied)");
        index += line;
        if (!x.staging)
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context1->Map(x.staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            const std::wstring path = dir + L"acctrace-" + std::to_wstring(traceFrame) + L"-" + std::to_wstring(n) + L".raw";
            FILE* f = nullptr;
            if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
                const uint32_t head[5] = {0x57525651u, x.desc.Width, x.desc.Height, static_cast<uint32_t>(x.desc.Format),
                                          m.RowPitch};
                std::fwrite(head, sizeof(head), 1, f);
                std::fwrite(m.pData, m.RowPitch, x.desc.Height, f);
                std::fclose(f);
            }
            context1->Unmap(x.staging.Get(), 0);
        }
    }
    const std::wstring ipath = dir + L"acctrace-" + std::to_wstring(traceFrame) + L".txt";
    FILE* f = nullptr;
    if (_wfopen_s(&f, ipath.c_str(), L"wb") == 0 && f) {
        std::fwrite(index.data(), 1, index.size(), f);
        std::fclose(f);
    }
    simqvfr::logf("acc api focus: the cut's trace frame %llu: %zu targets written (index %ls)",
                  static_cast<unsigned long long>(traceFrame), traceTargets.size(), ipath.c_str());
    traceTargets.clear();
    traceCopied = false;
}

void census_record(ID3D11DeviceContext* c, const char* kind, UINT a, UINT b, UINT d, bool compute) {
    // From the prepass on (UE builds the HZB and other per-eye inputs between the prepass and the base pass).
    if (!censusNow || !(fs.prepass > 0 || fs.base > 0) || !focusW || census.lines >= 8000)
        return;
    census.frame = fs.frame;
    ++census.records;
    std::string line;
    char t[200];
    std::snprintf(t, sizeof(t), "%u %s %u %u %u |", census.records, kind, a, b, d);
    line += t;
    bool hasRect = false;
    int viewEye = -1;
    const auto cbs = [&](const char* stage, ID3D11Buffer* const (&in)[kSlots]) {
        for (int i = 0; i < kSlots; ++i)
            if (in[i]) {
                const auto s = shadows.find(in[i]);
                if (s != shadows.end() && shadow_view(s->second)) {
                    const float* rect = vec(s->second.floats, fv::kViewRectMin);
                    const float* size = vec(s->second.floats, fv::kViewSizeAndInvSize);
                    for (int e = 0; e < 2; ++e)
                        if (eyes[e].valid && std::fabs(rect[0] - eyes[e].eyeRectMin[0]) < 0.5f &&
                            std::fabs(size[0] - eyes[e].eyeSize[0]) < 0.5f && std::fabs(size[1] - eyes[e].eyeSize[1]) < 0.5f)
                            viewEye = viewEye == -1 || viewEye == e ? e : 2;  // 2: both (a two-eye draw)
                }
                describe_cb(stage, i, in[i], line, hasRect);
            }
    };
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    ID3D11Buffer* cs[kSlots] = {};
    ID3D11ShaderResourceView* srvs[32] = {};
    bool dump = compute;  // parameter values: compute passes and draws at an eye's rectangle
    if (compute) {
        c->CSGetConstantBuffers(0, kSlots, cs);
        c->CSGetShaderResources(0, 32, srvs);
        cbs("CS", cs);
        ID3D11UnorderedAccessView* uavs[8] = {};
        c->CSGetUnorderedAccessViews(0, 8, uavs);
        line += " | uav";
        for (int i = 0; i < 8; ++i)
            if (uavs[i]) {
                std::snprintf(t, sizeof(t), " u%d:", i);
                line += t;
                describe_resource(uavs[i], line);
                trace_note(uavs[i]);
                if (line.size() >= 2 && line.compare(line.size() - 2, 2, " H") == 0)
                    ++census.half;
            }
        release_all(reinterpret_cast<ID3D11View* const*>(uavs), 8);
        ++census.compute;
    } else {
        c->VSGetConstantBuffers(0, kSlots, vs);
        c->PSGetConstantBuffers(0, kSlots, ps);
        c->PSGetShaderResources(0, 32, srvs);
        cbs("VS", vs);
        cbs("PS", ps);
        D3D11_VIEWPORT vp{};
        UINT n = 1;
        c->RSGetViewports(&n, &vp);
        std::snprintf(t, sizeof(t), " | vp %g,%g %gx%g | rt", vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height);
        line += t;
        bool halfVp = false;
        // ... and every pass after the scene (the post chain at output resolution: tone mapping, bloom).
        dump = n && fs.base > 0 && (eye_of_viewport(vp, halfVp) >= 0 || fs.lightDone);
        for (int e = 0; e < 2; ++e)
            if (n && eyes[e].valid && std::fabs(vp.TopLeftX - eyes[e].eyeRectMin[0]) < 0.5f &&
                std::fabs(vp.Width - eyes[e].eyeSize[0]) < 0.5f)
                ++census.eyeViewport[e];
        ID3D11RenderTargetView* rtvs[8] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        c->OMGetRenderTargets(8, rtvs, &dsv);
        for (int i = 0; i < 8; ++i)
            if (rtvs[i]) {
                std::snprintf(t, sizeof(t), " %d:", i);
                line += t;
                describe_resource(rtvs[i], line);
                trace_note(rtvs[i]);
                if (line.size() >= 2 && line.compare(line.size() - 2, 2, " H") == 0)
                    ++census.half;
            }
        line += " ds:";
        describe_resource(dsv, line);
        release_all(reinterpret_cast<ID3D11View* const*>(rtvs), 8);
        if (dsv)
            dsv->Release();
    }
    line += " | srv";
    int eyeSrvs = 0, halfSrvs = 0, otherSrvs = 0;
    for (int i = 0; i < 32; ++i)
        if (srvs[i]) {
            std::string d2;
            describe_resource(srvs[i], d2);
            const bool e = d2.size() >= 2 && d2.compare(d2.size() - 2, 2, " E") == 0;
            const bool h = d2.size() >= 2 && d2.compare(d2.size() - 2, 2, " H") == 0;
            eyeSrvs += e;
            halfSrvs += h;
            otherSrvs += !e && !h;
            std::snprintf(t, sizeof(t), " t%d:", i);  // every input (2026-11-15 10:32: the light gate's misses read others)
            line += t + d2;
        }
    std::snprintf(t, sizeof(t), " (+%d others)", otherSrvs);
    line += t;
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), 32);
    std::string dumps;
    if (dump && census.text.size() < 3u << 20)
        for (int i = 0; i < kSlots; ++i) {
            if (vs[i])
                dump_cb("VS", i, vs[i], dumps);
            if (ps[i])
                dump_cb("PS", i, ps[i], dumps);
            if (cs[i])
                dump_cb("CS", i, cs[i], dumps);
        }
    for (ID3D11Buffer* x : vs)
        if (x)
            x->Release();
    for (ID3D11Buffer* x : ps)
        if (x)
            x->Release();
    for (ID3D11Buffer* x : cs)
        if (x)
            x->Release();
    if (viewEye == 0 || viewEye == 1)
        ++census.withView[viewEye];
    if (hasRect)
        ++census.withRect;
    std::snprintf(t, sizeof(t), " | eye %s%s", viewEye == -1 ? "-" : viewEye == 2 ? "both" : viewEye == 0 ? "0" : "1",
                  hasRect ? " RECT" : "");
    line += t;
    if (!compute && trace_frame()) {  // the cut's decision for this draw
        line += " | " + (cutNote.empty() ? std::string("cut ?") : cutNote);
        cutNote.clear();
    }
    census.text += line + "\n" + dumps;
    ++census.lines;
}

void census_write() {
    if (census.text.empty())
        return;
    const std::filesystem::path path =
        std::filesystem::path(simqvfr::log_directory()) / (L"acc-focus-eye-census-" + std::to_wstring(census.frame) + L".txt");
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
        const char* head =
            "# ACC per-eye pass census (acc api focus): every single-eye draw and dispatch of the frame from the prepass on.\n"
            "# n kind count/x instances/y start/z | constant buffers: stage+slot: View(rect size) or size, [float index="
            "eye value (i: as an integer)] (W/H the eye's size, X1 the right eye's x, BW/BH the targets') | viewport | "
            "targets (E eye pair size, H half) ds: depth | srv (eye/half-size ones) | eye: whose View it binds; RECT: "
            "another buffer holds the eye's geometry\n"
            "# ~ lines: a compute pass's, eye-rectangle draw's or post pass's parameter buffers, their first 192 floats (iN: an "
            "integer), each written once (#id; = #id: the same contents as before)\n";
        std::fwrite(head, 1, std::strlen(head), f);
        std::fwrite(census.text.data(), 1, census.text.size(), f);
        std::fclose(f);
    }
    simqvfr::logf("acc api focus: eye census frame %llu: %u single-eye draws/dispatches from the prepass on (%u compute); eye 0's "
                  "View %u, eye 1's %u; at eye 0's viewport %u, eye 1's %u; %u with the eye's geometry in another "
                  "constant buffer, %u targets/UAVs half size, %u constant buffers not seen written; in %ls",
                  static_cast<unsigned long long>(census.frame), census.records, census.compute, census.withView[0],
                  census.withView[1], census.eyeViewport[0], census.eyeViewport[1], census.withRect, census.half,
                  census.unknownCbs, path.c_str());
    ++censusesWritten;
    totals.censusRecords += census.records;
    totals.censusWithRect += census.withRect;
    census = Census{};
    censusDumped.clear();
    censusDumps = 0;
    // The other constant buffers' copies were for the census only.
    for (auto it = shadows.begin(); it != shadows.end();)
        it = shadowed_size(static_cast<unsigned>(it->second.floats.size() * 4)) ? std::next(it) : shadows.erase(it);
}

void on_dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) {
    simqvfr::gpu_marks::mark(c, "before game dispatch", ++marksDispatches);
    if (periphery_dlaa_in_eval())
        return;  // NGX's own calls inside ACC's DLSS
    std::lock_guard guard(mutex);
    ObserverClock clock(windowObserverMs);
    new_frame_if_needed();
    if (focus_trace::on)
        focus_trace::pass_begin(c, true, x, y, z, -1);
    room_post_geometry();
    if (mvrActive)
        room_to_twins();
    flush_batch(3);
    if (fs.abOff)
        return;
    copy_dlaa_into_outputs(c);  // after ACC's DLSS for the right eye
    census_record(c, x || y || z ? "CS" : "CSind", x, y, z, true);
    if ((!fs.dlaaDone || fs.gateDue) && config.dlaa && fs.base > 0 && fs.eyeDraws + fs.eyeDispatches >= 2) {
        ID3D11UnorderedAccessView* u = nullptr;
        c->CSGetUnorderedAccessViews(0, 1, &u);
        if (past_scene(u)) {
            if (!fs.dlaaDone && focus_trace::on)
                focus_trace::scene_end(scene_end_rule(u));
            if (!fs.dlaaDone)
                run_focus_dlaa(c);
            if (fs.gateDue) {  // the game's own output-size vectors (RG16F), for the gate
                ComPtr<ID3D11Resource> hold;
                D3D11_TEXTURE2D_DESC d{};
                if (ID3D11Texture2D* t = texture_of(u, hold)) {
                    t->GetDesc(&d);
                    if (d.Format == DXGI_FORMAT_R16G16_FLOAT)
                        gameVectors = t;
                }
            }
        }
        if (u)
            u->Release();
    }
    if (fs.gateDue && !fs.lightDone) {
        ID3D11UnorderedAccessView* u = nullptr;
        c->CSGetUnorderedAccessViews(0, 1, &u);
        light_gate_if_due(u);
        if (u)
            u->Release();
    }
    reissue_eye_dispatch(c, x, y, z);
}

// ---- The re-issue --------------------------------------------------------------------------------------------------

constexpr int kSrvSlots = 24;  // pixel shader resources looked at per base pass draw

// ---- The per-eye passes (step 4, acc_api_focus_eye) ---------------------------------------------------------------

// UE's per-eye passes after the base pass (lighting, shadow projection, AO, reflections, fog; 2026-11-15 census) carry
// the eye's geometry in their own parameter buffers besides the View: the full-screen rectangle's (64 B: sizes, the
// right eye's x, inverse texture sizes), the post-process viewport's (extent, inverse extent, viewport min/max in
// pixels and UV) and the compute passes' (128 B). The value map takes every such value of the eye pair to the focus
// pair's: pixels (eye size, the right eye's x, the targets' size, their halves), their reciprocals, UV ratios and
// half-texel bilinear clamps. The focus pair is laid out as UE lays out its eyes (2 px gap, 2 px padding), so the
// right eye's UV minimum (0.5) is the same in both and needs no entry (it would be ambiguous: 0.5 is everywhere).
struct ValueMap {
    std::vector<std::pair<double, double>> entries;  // eye value -> focus value, sorted, positive
    std::vector<std::pair<double, double>> pixels;   // the pixel ones (viewports, scissors, integers)
    // The cut only: the targets' own values (sizes and inverse sizes at each level: the cut keeps the targets), sorted.
    // One of them equal to an eye value is ambiguous (UE's buffers are the eye rounded up to 4 or 8, so the quarter
    // level's eye size is the buffer's quarter: 1/(H/4) = 4/BH at every launch size, 2026-11-25 root-cause analysis):
    // focus_cb decides by its float2 partner.
    std::vector<double> buffers;
    // Eye values standing for two focus values (clean, below): outside the cut, a float2 holding one is mapped as a pair
    // (eyePairMaps) when it is one. ACC's room at exactly 200% makes the eye's H the targets' BH/2 (1250 of 2500), so a
    // single value can't tell the eye's height (the focus view's 1237) from the half target's (624), sorted.
    std::vector<double> ambiguous;
    // The cut only: width/height pairs (as UE stores them, x then y) of the targets' sizes at each level and of the
    // eye's, each as is, inverse, twice inverse and half inverse. A pair matching the targets' alone is the targets'
    // even where each of its values alone is also an eye value (2076, 834 at a 40% launch).
    std::vector<std::array<double, 2>> bufferPairs, eyePairs;
    // The cut only: the eye's pairs with their cut values (eye x, y -> cut x, y): sizes and their inverses at each
    // level, and the eye-over-target UV scales (W/BW, H/BH: 0.5 and 0.9994 at a 40% launch, which single values never
    // map: 0.5 is everywhere, 0.9994 met (H-1)/H; the reflections' temporal pass read 1.6x too far, 2026-11-25).
    std::vector<std::array<double, 4>> eyePairMaps;
    // Values too round to map alone (43.5, 21.75): mapped only as an x, y pair in two floats side by side.
    struct Pair {
        double eye[2], focus[2];
    };
    std::vector<Pair> pairs;
    int focusW = 0, focusH = 0;
    float eyeBuffer[2] = {};
    UINT hzb[2] = {};
    float projX = 0;
    double remapA = 0;
    float eyeGeom[3] = {};  // eye 0's size, eye 1's x: what the map was built for (the room's post geometry differs)
    bool post = false;      // built for the room's post chain (the output's geometry)
    UINT fog[2] = {};       // the cut's fog grid it was built with
    bool cutUv = false;     // built with acc_cut_uv_rewrite's entries (the cut: fixCutUv)
    float cutOut[2] = {};   // ... for this output size (cutOutput)
    uint64_t stamp = 0;  // which build: rewrites cached for one build hold for it alone
    // [experiment] acc_rt_scan_prefilter (2026-12-02, accfg9): which of the sets above may hold a value near a float, by
    // the float's magnitude (its bits >> 15: the exponent and the mantissa's top 8 bits, a bucket 1/256 to 1/128 of the
    // value wide), so focus_cb's full scan tests a float against a set only when the set has a value in its bucket or
    // the next. Each value is marked over (1 +- 1e-5) of itself, five times the widest tolerance a test uses (2e-6): a
    // float any test would match is always in a marked bucket, so the scan rewrites exactly the same floats (the test
    // acc_scan_prefilter_test compares the two scans bit for bit). Built when a scan first needs it.
    struct Filter {
        static constexpr uint8_t kEntries = 1, kPairs = 2, kEyePairs = 4, kCutPairs = 8, kBuffers = 16;
        std::vector<uint8_t> flags;  // by bucket
        uint8_t off = 0;             // sets holding a value no bucket stands for (not finite): always tested
        bool built = false;
        static uint32_t bucket(uint32_t bits) { return (bits & 0x7fffffffu) >> 15; }
        static uint32_t bucket(float v) {
            uint32_t u;
            std::memcpy(&u, &v, 4);
            return bucket(u);
        }
        // The sets a float with these bits (or this value) may match
        uint8_t may(uint32_t bits) const { return static_cast<uint8_t>(flags[bucket(bits)] | off); }
        uint8_t may(float v) const { return static_cast<uint8_t>(flags[bucket(v)] | off); }
    } filter;
} valueMap;
uint64_t scanFilterBuilds = 0;

// valueMap's prefilter from its sets (ValueMap::Filter).
void build_scan_filter(ValueMap& m) {
    using F = ValueMap::Filter;
    F& f = m.filter;
    f.flags.assign(65536, 0);
    f.off = 0;
    for (uint32_t k = F::bucket(std::numeric_limits<float>::infinity()); k < 65536; ++k)
        f.flags[k] = 0xff;  // infinity and NaN: always tested
    const float inf = std::numeric_limits<float>::infinity();
    const auto mark = [&](uint8_t bit, double t) {
        if (!std::isfinite(t)) {
            f.off |= bit;
            return;
        }
        if (t < 0)  // (no test matches a negative value in the sets: each compares a magnitude within a share of it)
            return;
        if (t == 0) {
            f.flags[0] |= bit;
            return;
        }
        const double lo = t * (1 - 1e-5), hi = t * (1 + 1e-5);
        const double fmax = static_cast<double>(std::numeric_limits<float>::max());
        float flo = lo >= fmax ? std::numeric_limits<float>::max() : static_cast<float>(lo);
        if (static_cast<double>(flo) > lo)
            flo = std::nextafter(flo, 0.0f);
        float fhi = inf;
        if (hi < fmax) {
            fhi = static_cast<float>(hi);
            if (static_cast<double>(fhi) < hi)
                fhi = std::nextafter(fhi, inf);
        }
        for (uint32_t k = F::bucket(flo), end = F::bucket(fhi); k <= end; ++k)
            f.flags[k] |= bit;
    };
    for (const auto& e : m.entries)
        mark(F::kEntries, e.first);
    for (const auto& p : m.pairs)
        mark(F::kPairs, p.eye[0]);
    for (const auto& e : m.eyePairMaps)
        mark(F::kEyePairs, e[0]);
    for (const auto* v : {&m.bufferPairs, &m.eyePairs})
        for (const auto& e : *v)
            mark(F::kCutPairs, e[0]);
    for (const double b : m.buffers)
        mark(F::kBuffers, b);
    f.built = true;
    ++scanFilterBuilds;
}
uint64_t valueMapBuilds = 0;

void build_value_map() {
    // The eye geometry the map is for (R2's room: the Views' before an eye's DLSS and in the cut; the output's for a
    // redraw of an eye's pass after its DLSS, whichever eye's DLSS has run then: ACC runs each eye's MV, DLSS and post
    // chain in turn, so the right eye's pre-DLSS passes come after the left eye's post chain)
    const bool mapPost = roomScale > 1.001 && !cutPhase && mapEye >= 0 && acc_dlss_done(mapEye) && preGeometry[mapEye].post;
    float mapGeom[3];
    if (mapPost) {
        const PeripheryDlaaEval ev = periphery_dlaa_last_eval();
        mapGeom[0] = static_cast<float>(ev.eyeOutput[0]);
        mapGeom[1] = static_cast<float>(ev.eyeOutput[1]);
        mapGeom[2] = static_cast<float>(ev.eyeOutput[0]);  // the output pair: the right eye right after the left
    } else {
        mapGeom[0] = preGeometry[0].post ? preGeometry[0].size[0] : eyes[0].eyeSize[0];
        mapGeom[1] = preGeometry[0].post ? preGeometry[0].size[1] : eyes[0].eyeSize[1];
        mapGeom[2] = preGeometry[1].post ? preGeometry[1].rectMin[0] : eyes[1].eyeRectMin[0];
    }
    if (valueMap.focusW == focusW && valueMap.focusH == focusH && valueMap.eyeBuffer[0] == eyeBuffer[0] &&
        valueMap.eyeBuffer[1] == eyeBuffer[1] && valueMap.hzb[0] == hzbSize[0] && valueMap.hzb[1] == hzbSize[1] &&
        valueMap.projX == eyes[0].proj[0] && valueMap.remapA == (cutPhase ? 1.0 : eyes[0].now.a) &&
        valueMap.eyeGeom[0] == mapGeom[0] && valueMap.eyeGeom[1] == mapGeom[1] && valueMap.eyeGeom[2] == mapGeom[2] &&
        valueMap.post == mapPost && valueMap.fog[0] == (cutPhase ? cutFogGrid[0] : fogGrid[0]) &&
        valueMap.fog[1] == (cutPhase ? cutFogGrid[1] : fogGrid[1]) &&
        valueMap.cutUv == (cutPhase && fixCutUv.load(std::memory_order_relaxed)) &&
        valueMap.cutOut[0] == cutOutput[0] && valueMap.cutOut[1] == cutOutput[1])
        return;
    valueMap = ValueMap{};
    valueMap.stamp = ++valueMapBuilds;
    valueMap.focusW = focusW;
    valueMap.focusH = focusH;
    valueMap.eyeBuffer[0] = eyeBuffer[0];
    valueMap.eyeBuffer[1] = eyeBuffer[1];
    valueMap.hzb[0] = hzbSize[0];
    valueMap.hzb[1] = hzbSize[1];
    valueMap.projX = eyes[0].proj[0];
    valueMap.remapA = cutPhase ? 1.0 : eyes[0].now.a;
    valueMap.eyeGeom[0] = mapGeom[0];
    valueMap.eyeGeom[1] = mapGeom[1];
    valueMap.eyeGeom[2] = mapGeom[2];
    valueMap.post = mapPost;
    valueMap.fog[0] = cutPhase ? cutFogGrid[0] : fogGrid[0];
    valueMap.fog[1] = cutPhase ? cutFogGrid[1] : fogGrid[1];
    valueMap.cutUv = cutPhase && fixCutUv.load(std::memory_order_relaxed);
    valueMap.cutOut[0] = cutOutput[0];
    valueMap.cutOut[1] = cutOutput[1];
    const auto up2 = [](double v) { return std::ceil(v / 2); };  // UE's DivideAndRoundUp(x, 2)
    const double w = mapGeom[0], h = mapGeom[1], x1 = mapGeom[2], bw = eyeBuffer[0],
                 bh = eyeBuffer[1];
    const double fw = focusW, fh = focusH, fx1 = focusW + gap_now(), fbw = pair_buffer_width(), fbh = pair_buffer_height();
    const double wh = up2(w), hh = up2(h), x1h = up2(x1), bwh = bw / 2, bhh = bh / 2;
    const double fwh = up2(fw), fhh = up2(fh), fx1h = up2(fx1), fbwh = fbw / 2, fbhh = fbh / 2;
    std::vector<std::pair<double, double>> px = {{w, fw},   {h, fh},     {x1, fx1},   {bw, fbw},          {bh, fbh},
                                                 {wh, fwh}, {hh, fhh},   {x1h, fx1h}, {bhh, fbhh},        {x1 + w, fx1 + fw},
                                                 {x1h + wh, fx1h + fwh},
                                                 // A view's last pixel (UE's compute passes clamp to ViewportMax as
                                                 // integers: i3116 i1249 for the right eye at 1560, 1557x1250 in the
                                                 // 2026-11-23 20:02 census, CS0 floats 86-87).
                                                 {w - 1, fw - 1}, {h - 1, fh - 1}, {x1 + w - 1, fx1 + fw - 1}};
    if (mapPost)  // the post chain's own targets: the two outputs side by side (the DLSS output it reads is bw)
        px.push_back({2 * w, fbw});
    // bwh (3464) is x1 (3464) in UE's layout and fbwh is fx1 in ours: one entry.
    // (the cut with the fog following it: ACC's fog grid onto the cut's, and its UV factor 1 / (froxels x 8))
    const bool fogPairs = cutPhase && cutFogOn && fogGrid[0] && cutFogGrid[0];
    if (fogPairs) {
        px.push_back({static_cast<double>(fogGrid[0]), static_cast<double>(cutFogGrid[0])});
        px.push_back({static_cast<double>(fogGrid[1]), static_cast<double>(cutFogGrid[1])});
    }
    std::vector<std::pair<double, double>> all = px;
    const auto add = [&](double e, double f) { all.push_back({e, f}); };
    if (fogPairs) {
        for (int k = 0; k < 2; ++k) {
            add(1.0 / fogGrid[k], 1.0 / cutFogGrid[k]);
            add(1.0 / (8.0 * fogGrid[k]), 1.0 / (8.0 * cutFogGrid[k]));
        }
    } else if (!cutPhase && fogGrid[0] && fogGrid[1]) {
        // The fog's own parameters (VolumetricFog's SVPosToVolumeUV = 1 / (froxels x 8), outside the View: ACC's
        // compute pass after the reflections, cb2/cb4 [3].xy; 2026-11-26 dump 1494): the focus view's pixels onto its
        // twin volume's whole extent, as the View's (patch_fog_factors). Left as the eye's they read the first 70% of
        // the twin volume: the fog's light shifted in the focus views (the grandstand glass).
        add(1.0 / (8.0 * fogGrid[0]), 1.0 / fw);
        add(1.0 / (8.0 * fogGrid[1]), 1.0 / fh);
    }
    for (const auto& [e, f] : std::vector<std::pair<double, double>>{{w, fw}, {h, fh}, {bw, fbw}, {bh, fbh}, {wh, fwh},
                                                                     {hh, fhh}, {bwh, fbwh}, {bhh, fbhh}}) {
        add(1 / e, 1 / f);
        add(2 / e, 2 / f);
        add(0.5 / e, 0.5 / f);
    }
    add(w / bw, fw / fbw);
    add(h / bh, fh / fbh);
    // Their inverses (viewport UV from buffer UV: ACC's AO, 2.001155 and 1.000719 in the 2026-11-15 11:14 census).
    add(bw / w, fbw / fw);
    add(bh / h, fbh / fh);
    add(bwh / wh, fbwh / fwh);
    add(bhh / hh, fbhh / fhh);
    // Screen position to buffer UV (UE's ScreenPositionScaleBias outside the View: the temporal compute pass):
    // W/2BW is below; H/2BH, the right eye's offset, and the exact half sizes in pixels.
    add(h / (2 * bh), fh / (2 * fbh));
    add((x1 + w / 2) / bw, (fx1 + fw / 2) / fbw);
    add(w / 2, fw / 2);
    add(h / 2, fh / 2);
    add(w / (2 * bw), fw / (2 * fbw));  // the HZB build's (W/2 over the buffer)
    add((x1 + w) / bw, (fx1 + fw) / fbw);
    // The HZB's UV factors (view size / (2 x HZB size)) and their inverses: the focus HZB sits in the twin's corner
    // at the eye's 2:1 scale, so the factors scale with the view.
    if (hzbSize[0] && hzbSize[1]) {
        const double hw = 2.0 * hzbSize[0], hh2 = 2.0 * hzbSize[1];
        add(w / hw, fw / hw);
        add(h / hh2, fh / hh2);
        add(hw / w, hw / fw);
        add(hh2 / h, hh2 / fh);
        // UE's AO reads it through HZBRemapping (screen position -1..1 to HZB UV): half the factor.
        add(w / (2 * hw), fw / (2 * hw));
        add(h / (2 * hh2), fh / (2 * hh2));
    }
    // UE's AO scales its radius by the projection's x scale (InvTanHalfFov = ViewToClip[0][0]) and takes the
    // view's aspect ratio; its noise repeats every 64 pixels of the buffer (ViewportUVToRandomUV = extent / 64).
    // The x scale is the same in both eyes (their projections differ in the centre only); 1.0 would be ambiguous.
    if (std::fabs(eyes[0].proj[0] - 1.0f) > 1e-3f && std::fabs(eyes[0].proj[0] - eyes[1].proj[0]) < 1e-6f)
        add(eyes[0].proj[0], eyes[0].proj[0] * (cutPhase ? 1.0 : eyes[0].now.a));
    add(w / h, fw / fh);
    for (const auto& [ex, ey, fx, fy] : std::vector<std::array<double, 4>>{{bw, bh, fbw, fbh}, {bwh, bhh, fbwh, fbhh},
                                                                          {w, h, fw, fh}, {wh, hh, fwh, fhh}})
        valueMap.pairs.push_back({{ex / 64, ey / 64}, {fx / 64, fy / 64}});
    add(wh / bwh, fwh / fbwh);
    add(hh / bhh, fhh / fbhh);
    add((x1h + wh) / bwh, (fx1h + fwh) / fbwh);
    for (int k = 2; k <= 3; ++k) {  // the quarter- and eighth-size passes' values, as the half-size ones
        const double wk = halved(w, k), hk = halved(h, k), x1k = halved(x1, k), bwk = bw / (1 << k), bhk = bh / (1 << k);
        // (the cut keeps the targets: their levels as the eye's, not rounded, or BH/8 = 130.5 mapped to 131 shadowed
        // 1/(H/4), 2026-11-25 analysis)
        const double fbwk = cutPhase ? bwk : std::ceil(fbw / (1 << k)), fbhk = cutPhase ? bhk : std::ceil(fbh / (1 << k));
        const double fwk = halved(fw, k), fhk = halved(fh, k), fx1k = halved(fx1, k);
        for (const auto& [ev, fv2] : std::vector<std::pair<double, double>>{{wk, fwk}, {hk, fhk}, {x1k, fx1k}, {bhk, fbhk},
                                                                           {x1k + wk, fx1k + fwk}}) {
            px.push_back({ev, fv2});
            add(ev, fv2);
        }
        for (const auto& [ev, fv2] : std::vector<std::pair<double, double>>{{wk, fwk}, {hk, fhk}, {bwk, fbwk}, {bhk, fbhk}}) {
            add(1 / ev, 1 / fv2);
            add(2 / ev, 2 / fv2);
            add(0.5 / ev, 0.5 / fv2);
        }
        add(wk / bwk, fwk / fbwk);
        add(hk / bhk, fhk / fbhk);
        add(bwk / wk, fbwk / fwk);
        add(bhk / hk, fbhk / fhk);
        add((x1k + wk) / bwk, (fx1k + fwk) / fbwk);
        add((wk - 0.5) / bwk, (fwk - 0.5) / fbwk);
        add((hk - 0.5) / bhk, (fhk - 0.5) / fbhk);
        add((x1k + 0.5) / bwk, (fx1k + 0.5) / fbwk);
        add((x1k + wk - 0.5) / bwk, (fx1k + fwk - 0.5) / fbwk);
        valueMap.pairs.push_back({{bwk / 64, bhk / 64}, {fbwk / 64, fbhk / 64}});
    }
    if (valueMap.cutUv) {
        // acc_cut_uv_rewrite (phase 6): the right eye's centre in pixels at each level (UE's ScreenPosToViewportBias,
        // X1 + W/2: 4750.5 for ACC's 3165-wide eyes at 3168, mapped by no entry before) ...
        std::string said;
        for (int k = 0; k <= 3; ++k) {
            const double e = halved(x1, k) + halved(w, k) / 2, f = halved(fx1, k) + halved(fw, k) / 2;
            px.push_back({e, f});
            add(e, f);
            if (k > 0) {  // (phase 7, the audit: the left eye's centre at each level, W/2 and H/2, ACC's tone pass's vertex
                          // buffer at level 2 under FSR: 349.5 of a 699-wide quarter)
                add(halved(w, k) / 2, halved(fw, k) / 2);
                add(halved(h, k) / 2, halved(fh, k) / 2);
            }
            if (k == 0) {
                char t[96];
                std::snprintf(t, sizeof(t), "the right eye's centre x %.7g -> %.7g", e, f);
                said = t;
            }
        }
        // ... and the ratios to the eye's output where ACC upscales after the cut (FSR's EASU constants, AMD's
        // FsrEasuCon: con0 = input viewport / output, 0.5 x that - 0.5 (+ the input's offset X1); the RCAS's output over
        // input): the cut's corner is the input then
        const double ow = valueMap.cutOut[0], oh = valueMap.cutOut[1];
        if (ow > 16 && oh > 16 && (std::fabs(ow - w) > 1.5 || std::fabs(oh - h) > 1.5)) {
            add(w / ow, fw / ow);
            add(h / oh, fh / oh);
            add(std::fabs(0.5 * w / ow - 0.5), std::fabs(0.5 * fw / ow - 0.5));
            add(std::fabs(0.5 * h / oh - 0.5), std::fabs(0.5 * fh / oh - 0.5));
            add(0.5 * w / ow - 0.5 + x1, 0.5 * fw / ow - 0.5 + fx1);
            add(ow / w, ow / fw);
            add(oh / h, oh / fh);
            char t[200];
            std::snprintf(t, sizeof(t), "; output ratios W/O %.6g -> %.6g, 0.5 W/O - 0.5 %.6g -> %.6g, the right eye's + X1 %.7g "
                          "-> %.7g (output %gx%g)", w / ow, fw / ow, 0.5 * w / ow - 0.5, 0.5 * fw / ow - 0.5,
                          0.5 * w / ow - 0.5 + x1, 0.5 * fw / ow - 0.5 + fx1, ow, oh);
            said += t;
        } else {
            said += "; no output ratios (the eyes are handed over at the size drawn, or the output not known yet)";
        }
        static unsigned cutUvLogged = 0;
        if (cutUvLogged++ < 4)
            simqvfr::logf("acc api focus: the cut's normalised values (acc_cut_uv_rewrite, map %llu): %s; the right eye's UV "
                          "minimum %.6g -> %.6g where its maximum is beside it", static_cast<unsigned long long>(valueMap.stamp),
                          said.c_str(), bw > 0 ? x1 / bw : 0.0, bw > 0 ? fx1 / bw : 0.0);
    }
    add((w - 1) / w, (fw - 1) / fw);  // the same pass's (W-1)/W, (H-1)/H (floats 72-73)
    add((h - 1) / h, (fh - 1) / fh);
    add((w - 0.5) / bw, (fw - 0.5) / fbw);
    add((h - 0.5) / bh, (fh - 0.5) / fbh);
    add((x1 + 0.5) / bw, (fx1 + 0.5) / fbw);
    add((x1 + w - 0.5) / bw, (fx1 + fw - 0.5) / fbw);
    add((wh - 0.5) / bwh, (fwh - 0.5) / fbwh);
    add((hh - 0.5) / bhh, (fhh - 0.5) / fbhh);
    add((x1h + 0.5) / bwh, (fx1h + 0.5) / fbwh);
    add((x1h + wh - 0.5) / bwh, (fx1h + fwh - 0.5) / fbwh);
    valueMap.ambiguous.clear();
    const auto clean = [](std::vector<std::pair<double, double>>& v) {
        // (ambiguity first: an eye value that is also one the focus view keeps, its own, still stands for two)
        v.erase(std::remove_if(v.begin(), v.end(), [](const auto& e) { return !(e.first > 0); }), v.end());
        std::sort(v.begin(), v.end());
        for (size_t k = 1; k < v.size(); ++k)
            if (std::fabs(v[k].first - v[k - 1].first) <= 1e-7 * v[k].first &&
                std::fabs(v[k].second - v[k - 1].second) > 1e-6 * std::fabs(v[k].second))
                valueMap.ambiguous.push_back(v[k].first);
        v.erase(std::remove_if(v.begin(), v.end(), [](const auto& e) { return e.first == e.second; }), v.end());
        v.erase(std::unique(v.begin(), v.end(), [](const auto& a, const auto& b) {
                    const bool same = std::fabs(a.first - b.first) <= 1e-7 * a.first;
                    // Two of the eye's values equal with different focus values: only the first is mapped alone (a
                    // float2 holding it outside the cut by its pair: map_round_pair).
                    // (logged for the first builds only: the map is built again at every geometry change, several a
                    // frame with the room's per-eye post geometry; 24,000 lines a run before)
                    if (same && std::fabs(a.second - b.second) > 1e-6 * std::fabs(a.second) && valueMapBuilds <= 4)
                        simqvfr::logf("acc api focus: value map: the eye's %.7g stands for two values (focus %.7g and "
                                      "%.7g); the first is used",
                                      a.first, a.second, b.second);
                    return same;
                }),
                v.end());
    };
    // Round eye values aren't the eye's geometry alone: ACC's buffers hold 1, 2, 0.5 as weights, flags and transform
    // rows. With the eye at a 30% periphery the eighth level's (h8 - 0.5) / bh8 is exactly 1 and the half level's
    // bw/2 : w/2 exactly 2, so every 1.0 and 2.0 was rewritten to the focus view's value (2026-11-23 captures: reflection
    // captures 1% darker; the cars' AO volumes, their transform rows' w at 0.99, drawn as black wedges on the cage).
    // Exact small integers (to 16) and 0.5, 0.25, 0.125 are not mapped.
    all.erase(std::remove_if(all.begin(), all.end(),
                             [](const auto& e) {
                                 const double v = e.first;
                                 const bool integer = v <= 16 && std::fabs(v - std::round(v)) < 1e-7 * std::max(1.0, v);
                                 const bool fraction = std::fabs(v - 0.5) < 1e-9 || std::fabs(v - 0.25) < 1e-9 ||
                                                       std::fabs(v - 0.125) < 1e-9;
                                 return integer || fraction;
                             }),
              all.end());
    valueMap.buffers.clear();
    valueMap.bufferPairs.clear();
    valueMap.eyePairs.clear();
    valueMap.eyePairMaps.clear();
    {
        // The eye's float2s (sizes, inverse sizes, eye-over-target UV scales) as pairs. In the cut the targets keep
        // their size; outside it the focus view's twins have their own. Outside the cut a pair maps only where one of
        // its values is too round to map alone (focus_cb): ACC's room at exactly 200% makes the post chain's H/BH 0.5
        // and its screen rule's H/2BH 0.25, which single values never map (2026-11-28 run at 250% x 30%: the focus
        // view's tonemap read the top half of its input, the image stretched 2x down).
        auto& m = valueMap.eyePairMaps;
        for (int k = 0; k <= 3; ++k) {
            const double ex = halved(w, k), ey = halved(h, k), cx = halved(fw, k), cy = halved(fh, k);
            const double bx = bw / (1 << k), by = bh / (1 << k);
            const double fbx = cutPhase ? bx : (k == 0 ? fbw : std::ceil(fbw / (1 << k))),
                         fby = cutPhase ? by : (k == 0 ? fbh : std::ceil(fbh / (1 << k)));
            m.push_back({ex, ey, cx, cy});
            for (const double s2 : {1.0, 2.0, 0.5})
                m.push_back({s2 / ex, s2 / ey, s2 / cx, s2 / cy});
            m.push_back({ex / bx, ey / by, cx / fbx, cy / fby});
            m.push_back({bx / ex, by / ey, fbx / cx, fby / cy});
        }
        if (!cutPhase) {  // UE's ScreenPositionScaleBias (W/2BW, -H/2BH, offset x, H/2BH): scale and offset pairs
            m.push_back({w / (2 * bw), h / (2 * bh), fw / (2 * fbw), fh / (2 * fbh)});
            m.push_back({(x1 + w / 2) / bw, h / (2 * bh), (fx1 + fw / 2) / fbw, fh / (2 * fbh)});
            // and the targets' own pairs at each level (sizes, inverse sizes): the other reading of an ambiguous value
            for (int k = 0; k <= 4; ++k)
                for (const bool up : {false, true}) {
                    const double bx = up ? std::ceil(bw / (1 << k)) : bw / (1 << k), by = up ? std::ceil(bh / (1 << k)) : bh / (1 << k);
                    const double fbx = k == 0 ? fbw : std::ceil(fbw / (1 << k)), fby = k == 0 ? fbh : std::ceil(fbh / (1 << k));
                    m.push_back({bx, by, fbx, fby});
                    for (const double s2 : {1.0, 2.0, 0.5})
                        m.push_back({s2 / bx, s2 / by, s2 / fbx, s2 / fby});
                }
        }
        if (cutPhase)
            for (const auto& e : valueMap.eyePairMaps)
                valueMap.eyePairs.push_back({e[0], e[1]});
    }
    if (cutPhase) {
        const auto forms = [](std::vector<std::array<double, 2>>& out, double x, double y) {
            out.push_back({x, y});
            for (const double k : {1.0, 2.0, 0.5})
                out.push_back({k / x, k / y});
        };
        for (int k = 0; k <= 4; ++k) {
            forms(valueMap.bufferPairs, bw / (1 << k), bh / (1 << k));
            forms(valueMap.bufferPairs, std::ceil(bw / (1 << k)), std::ceil(bh / (1 << k)));
            forms(valueMap.eyePairs, halved(w, k), halved(h, k));
        }
        std::sort(valueMap.bufferPairs.begin(), valueMap.bufferPairs.end());  // pair_class searches them by x
        std::sort(valueMap.eyePairs.begin(), valueMap.eyePairs.end());
    }
    if (cutPhase) {
        for (const auto* v : {&all, &px})
            for (const auto& e : *v)
                if (e.first > 0 && std::fabs(e.first - e.second) <= 1e-9 * e.first)
                    valueMap.buffers.push_back(e.first);
        std::sort(valueMap.buffers.begin(), valueMap.buffers.end());
    }
    // In the cut ACC's targets keep their size, so their own values (sizes, inverse sizes) must stay. When the eye pair
    // fills its targets exactly (4152 = 2 x 2076) eye values coincide with them (0.5/W = 1/BW, BW = X1 + W): mapped as
    // the eye's, the passes read 1.6x too far (seams at the predicted places, 2026-11-25 root-cause analysis).
    if (cutPhase) {
        // Only the targets' own size and inverse size (the analysis's proven cases: inverse texture sizes 1/4152,
        // 1/1668 and 4152 rewritten); halves are left to the map (BW/2 = W is the eye's width there, and must map).
        const std::vector<double> bufferValues = {bw, bh, 1 / bw, 1 / bh};
        const auto buffer_value = [&](double v) {
            for (const double b : bufferValues)
                if (std::fabs(v - b) <= 1e-7 * std::fabs(b))
                    return true;
            return false;
        };
        const auto keep = [&](std::vector<std::pair<double, double>>& v) {
            v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& e) { return buffer_value(e.first); }), v.end());
        };
        keep(all);
        keep(px);
    }
    clean(all);
    clean(px);
    std::sort(valueMap.ambiguous.begin(), valueMap.ambiguous.end());
    valueMap.entries = std::move(all);
    valueMap.pixels = std::move(px);
}

// The focus value for eye value `v` (either sign); false: not one of the eye's.
// A float as UE may store a pixel count: itself, or its bits as an integer (i1300).
double as_number(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u >= 16 && u <= 65536 ? static_cast<double>(u) : static_cast<double>(f);
}
// 1: (x, y) is one of the targets' pairs and none of the eye's; 2: the eye's alone; 0: neither or both.
int pair_class(float fx, float fy) {
    const double x = std::fabs(as_number(fx)), y = std::fabs(as_number(fy));
    if (!(x > 0) || !(y > 0))
        return 0;
    const auto in = [&](const std::vector<std::array<double, 2>>& v) {  // sorted by x (build_value_map)
        auto it = std::lower_bound(v.begin(), v.end(), x * (1 - 1e-6),
                                   [](const std::array<double, 2>& p, double k) { return p[0] < k; });
        for (; it != v.end() && (*it)[0] <= x * (1 + 1e-6); ++it)
            if (std::fabs(y - (*it)[1]) <= 1e-6 * (*it)[1])
                return true;
        return false;
    };
    const bool b = in(valueMap.bufferPairs), e = in(valueMap.eyePairs);
    return b && !e ? 1 : e && !b ? 2 : 0;
}
// Too round to map alone (build_value_map): small integers, 0.5, 0.25, 0.125.
bool round_value(double v) {
    v = std::fabs(v);
    return (v <= 16 && std::fabs(v - std::round(v)) < 1e-7 * std::max(1.0, v)) || std::fabs(v - 0.5) < 1e-9 ||
           std::fabs(v - 0.25) < 1e-9 || std::fabs(v - 0.125) < 1e-9;
}
// The focus value of an eye pair (x, y) (valueMap.eyePairMaps), false: none.
bool eye_pair_map(float fx, float fy, double& mx, double& my) {
    const double x = std::fabs(as_number(fx)), y = std::fabs(as_number(fy));
    // Round pairs ((0.5, 1), (2, 1): weights and settings in many passes, 2026-11-25 offline check) are never the
    // eye's, even where the quarter level's W/BW is exactly 0.5 and H/BH exactly 1.
    if (round_value(x) && round_value(y))
        return false;
    for (const auto& e : valueMap.eyePairMaps)
        if (std::fabs(x - e[0]) <= 1e-6 * e[0] && std::fabs(y - e[1]) <= 1e-6 * e[1]) {
            mx = e[2];
            my = e[3];
            return true;
        }
    return false;
}
// `v` written as `like` is stored: an integer's bits stay an integer, a float keeps its sign.
void set_like(float like, double v, float& out) {
    uint32_t u;
    std::memcpy(&u, &like, 4);
    if (u >= 16 && u <= 65536) {
        const uint32_t n = static_cast<uint32_t>(std::lround(v));
        std::memcpy(&out, &n, 4);
        return;
    }
    out = static_cast<float>(like < 0 ? -v : v);
}
// acc_cut_uv_rewrite (phase 7, 2026-12-02 accset5 dumps), the cut, either eye: a rectangle of the eye at a level of
// the targets (min x, min y, max x, max y), normalised by the targets at that level or in pixels, each edge within
// kEdgeSlack px of the eye's own edge (UE's UVViewportMin/Max, its bilinear clamps, and ACC's tone pass's inset clamps:
// (X1+1, 1, X1+W, H-1) and (X1+2, 2, X1+W+1, H) over (BW, BH), floats 132 and 160 of its 2048-byte buffer) -> the cut's
// edges with the same offsets. The four values together are the guard: a lone value near an edge is left to the map.
// Left uncut the right eye's clamp ran from about 0.5 to the cut's 0.33 (min above max): the right eye read one column,
// dark (accset4/5 launch 2). out[i..i+3] set; false: not such a rectangle.
constexpr double kEdgeSlack = 4.0;
bool cut_edge_rect(const float* src, size_t i, size_t n, int eye, float* out) {
    if (i + 3 >= n || (eye != 0 && eye != 1) || eyeBuffer[0] <= 0 || eyeBuffer[1] <= 0 || !eyes[eye].valid || focusW <= 0)
        return false;
    for (size_t j = 0; j < 4; ++j)
        if (!std::isfinite(src[i + j]))
            return false;
    const double w = eyes[eye].eyeSize[0], h = eyes[eye].eyeSize[1], x0 = eyes[eye].eyeRectMin[0];
    for (const bool norm : {true, false})
        for (int k = 0; k <= 3; ++k) {
            const double bwk = eyeBuffer[0] / (1 << k), bhk = eyeBuffer[1] / (1 << k);
            const double sx = norm ? bwk : 1.0, sy = norm ? bhk : 1.0;
            const double x0k = halved(x0, k), wk = halved(w, k), hk = halved(h, k);
            const double p0 = src[i] * sx, p1 = src[i + 1] * sy, p2 = src[i + 2] * sx, p3 = src[i + 3] * sy;
            const double d0 = p0 - x0k, d1 = p1, d2 = p2 - (x0k + wk), d3 = p3 - hk;
            if (std::fabs(d0) > kEdgeSlack || std::fabs(d1) > kEdgeSlack || std::fabs(d2) > kEdgeSlack ||
                std::fabs(d3) > kEdgeSlack || !(p2 > p0) || !(p3 > p1) || wk < 4 * kEdgeSlack || hk < 4 * kEdgeSlack)
                continue;
            const double cx0 = eye == 1 ? halved(focusW + gap_now(), k) : 0.0, cw = halved(focusW, k), ch = halved(focusH, k);
            out[i] = static_cast<float>((cx0 + d0) / sx);
            out[i + 1] = src[i + 1];
            out[i + 2] = static_cast<float>((cx0 + cw + d2) / sx);
            out[i + 3] = static_cast<float>((ch + d3) / sy);
            return true;
        }
    return false;
}
bool is_ambiguous(double v) {
    const double a = std::fabs(v);
    if (!(a > 0))
        return false;
    const auto it = std::lower_bound(valueMap.ambiguous.begin(), valueMap.ambiguous.end(), a * (1 - 1e-6));
    return it != valueMap.ambiguous.end() && std::fabs(*it - a) <= 1e-6 * a;
}
// Outside the cut: an eye float2 (x, y) that single values can't map right (one value too round to map alone and the
// other not, or either standing for two focus values), mapped as a pair into (ox, oy); false: not one of the eye's pairs
// (left to the single values).
bool map_round_pair(float x, float y, float& ox, float& oy) {
    const double nx = as_number(x), ny = as_number(y);
    if (round_value(nx) == round_value(ny) && !is_ambiguous(nx) && !is_ambiguous(ny))
        return false;
    double mx, my;
    if (!eye_pair_map(x, y, mx, my))
        return false;
    set_like(x, mx, ox);
    set_like(y, my, oy);
    return true;
}
bool is_buffer_value(double v) {
    const double a = std::fabs(v);
    const auto it = std::lower_bound(valueMap.buffers.begin(), valueMap.buffers.end(), a * (1 - 1e-6));
    return it != valueMap.buffers.end() && std::fabs(*it - a) <= 1e-6 * a;
}
bool map_value(const std::vector<std::pair<double, double>>& m, double v, double& out, double rel) {
    const double a = std::fabs(v);
    if (!(a > 0))
        return false;
    auto it = std::lower_bound(m.begin(), m.end(), std::make_pair(a * (1 - rel), -1e300));
    if (it == m.end() || std::fabs(it->first - a) > rel * a)
        return false;
    out = v < 0 ? -it->second : it->second;
    return true;
}

// UE's translucency parameters in a two-eye draw (TranslucentBasePass: HZBUvFactorAndInvFactor, then
// PrevScreenPositionScaleBias): the glass's own screen-space reflection marches the HZB and reads last frame's scene
// colour through them. A two-eye draw swapped only its Views, so these stayed the eye's: the focus views' glass marched
// the focus HZB with the eye's UV scale (dark streaks moving with the head, focus only), and in the cut the eyes' glass
// marched the cut's HZB and colour with the full eye's scale (a hard dark band when looking low, both views; stock ACC
// smooth: 2026-11-27, dump 4516's separate translucency composite and the stock capture). The buffer's copy with those
// two vectors through the value map (the current set's: the focus pair's or the cut's). `b` itself when it holds none.
struct PairParams {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull, stamp = ~0ull, prevKey = 0;
    bool patched = false;
    std::vector<float> data;  // as converted (dump_dispatch)
};
std::unordered_map<ID3D11Buffer*, PairParams> pairParams[2];  // [0] the focus pair's, [1] the cut's
unsigned long long pairParamsSwaps[2] = {0, 0};
unsigned pairParamsLogged = 0;
bool pairParamsOn = true;  // Ctrl+Alt+B (development builds): off for the A/B
std::vector<float> pairParamsScratch;
// `prev` (the focus pair): PrevScreenPositionScaleBias as given (the focus views' place in last frame's colour twin),
// not through the value map (2026-11-27 07:29 run: ACC's is the cut's, 2076 px of 7272, which the map doesn't hold:
// "0 of 4 mapped", the focus glass "frosted" where the eyes' is glossy).
float pairPrev[4] = {};
bool pairPrevSet = false;
// The previous frame's rule's key (the box's place moves with the room)
uint64_t pair_prev_key() {
    return pairPrevSet && !cutPhase ? static_cast<uint64_t>(std::lround(pairPrev[2] * 1e7)) * 131 +
                                          static_cast<uint64_t>(std::lround(pairPrev[0] * 1e7))
                                    : 0;
}
// pair_params_cb's switches and the HZB's size, packed (acc_rt_buffer_info: part of a slot's "nothing to do")
uint32_t pair_params_inputs() {
    return (pairParamsOn ? 1u : 0u) | (valueMap.entries.empty() ? 2u : 0u) |
           ((static_cast<uint32_t>(hzbSize[0]) & 0x7fffu) << 2) | ((static_cast<uint32_t>(hzbSize[1]) & 0x7fffu) << 17);
}
// `sh`: the buffer's shadow found by the caller (acc_rt_buffer_info), else looked up here. `computed`: the answer came
// from the parameters' own scan of contents that matched the buffer's size (a "nothing to do" that may be kept).
ID3D11Buffer* pair_params_cb_of_shadow(ID3D11Buffer* b, Shadow* sh, bool lookedUp, bool* computed);
ID3D11Buffer* pair_params_cb(ID3D11Buffer* b) { return pair_params_cb_of_shadow(b, nullptr, false, nullptr); }
ID3D11Buffer* pair_params_cb_of_shadow(ID3D11Buffer* b, Shadow* sh, bool lookedUp, bool* computed) {
    if (computed)
        *computed = false;
    if (!pairParamsOn || !b || !hzbSize[0] || !hzbSize[1] || valueMap.entries.empty())
        return b;
    if (!lookedUp) {
        const auto found = shadows.find(b);
        sh = found == shadows.end() ? nullptr : &found->second;
    }
    if (!sh || sh->floats.size() * 4 != buffer_bytes(b) || shadow_view(*sh))
        return b;
    struct {
        Shadow& second;
    } sv{*sh};
    const auto* s = &sv;
    if (computed)
        *computed = true;
    PairParams& t = pairParams[cutPhase ? 1 : 0][b];
    // (the prev rule's own key: the box's place moves with the room)
    const uint64_t prevKey = pair_prev_key();
    if (t.generation != s->second.generation || t.stamp != valueMap.stamp || t.prevKey != prevKey) {
        t.generation = s->second.generation;
        t.stamp = valueMap.stamp;
        t.prevKey = prevKey;
        t.patched = false;
        const std::vector<float>& src = s->second.floats;
        std::vector<float>& f = pairParamsScratch;
        f = src;
        const double hw = 2.0 * hzbSize[0], hh = 2.0 * hzbSize[1];
        for (size_t i = 0; i + 8 <= src.size(); i += 4) {
            // HZBUvFactorAndInvFactor: the eye's view size over twice the HZB's (a whole number of pixels), inverses
            if (!(src[i] > 0 && src[i + 1] > 0) || std::fabs(src[i] * src[i + 2] - 1) > 1e-4f ||
                std::fabs(src[i + 1] * src[i + 3] - 1) > 1e-4f)
                continue;
            double mx = 0, my = 0;
            if (std::fabs(src[i] * hw - std::round(src[i] * hw)) > 0.02 || std::fabs(src[i + 1] * hh - std::round(src[i + 1] * hh)) > 0.02 ||
                !map_value(valueMap.entries, src[i], mx, 2e-6) || !map_value(valueMap.entries, src[i + 1], my, 2e-6))
                continue;
            f[i] = static_cast<float>(mx);
            f[i + 1] = static_cast<float>(my);
            f[i + 2] = static_cast<float>(1 / mx);
            f[i + 3] = static_cast<float>(1 / my);
            // PrevScreenPositionScaleBias right after it: screen position to last frame's buffer UV
            int mapped = 0;
            if (pairPrevSet && !cutPhase) {
                for (int k = 0; k < 4; ++k)
                    f[i + 4 + k] = src[i + 4 + k] < 0 ? -std::fabs(pairPrev[k]) : std::fabs(pairPrev[k]);
                mapped = 4;
            } else if (cutPhase && outputSize[0] > 0 && eyes[0].valid && eyes[0].eyeSize[0] > 0) {
                // the cut: last frame's colour is ACC's DLSS output, at the output size whatever the cut (room_plan.h)
                const float prev[4] = {src[i + 4], src[i + 5], src[i + 6], src[i + 7]};
                float rule[4];
                cut_prev_screen_rule(prev, outputSize[0], eyes[0].eyeSize[0], rule);
                for (int k = 0; k < 4; ++k)
                    f[i + 4 + k] = rule[k];
                mapped = 4;
            } else {
                for (size_t k = i + 4; k < i + 8; ++k) {
                    double m = 0;
                    if (src[k] != 0 && map_value(valueMap.entries, src[k], m, 2e-6)) {
                        f[k] = static_cast<float>(m);
                        ++mapped;
                    }
                }
            }
            t.patched = true;
            if (pairParamsLogged < 4) {
                ++pairParamsLogged;
                simqvfr::logf("acc api focus: %s: translucency parameters at [%zu]: HZB UV factors %.6f %.6f -> %.6f %.6f; "
                              "previous screen %.6f %.6f %.6f %.6f -> %.6f %.6f %.6f %.6f (%d of 4 mapped)",
                              cutPhase ? "the cut" : "the focus pair", i / 4, src[i], src[i + 1], f[i], f[i + 1], src[i + 4],
                              src[i + 5], src[i + 6], src[i + 7], f[i + 4], f[i + 5], f[i + 6], f[i + 7], mapped);
            }
            break;
        }
        if (t.patched) {
            const UINT bytes = static_cast<UINT>(f.size() * 4);
            D3D11_BUFFER_DESC have{};
            if (t.buffer)
                t.buffer->GetDesc(&have);
            if (!t.buffer || have.ByteWidth != bytes) {
                t.buffer.Reset();
                const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
                if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
                    t.patched = false;
            }
            if (t.buffer && t.patched) {
                context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, f.data(), 0, 0);
                t.data = f;
                ++pairParamsWrites;
            }
        }
    }
    if (!t.patched || !t.buffer)
        return b;
    ++pairParamsSwaps[cutPhase ? 1 : 0];
    return t.buffer.Get();
}

// The focus pair's glass history: a copy of the focus views' scene colour (frameColourTwin), made once a frame at the
// first two-eye draw reading ACC's previous DLSS output, laid out as pairPrev assumes (the pair from 0).
ComPtr<ID3D11Texture2D> pairHistory;
ComPtr<ID3D11ShaderResourceView> pairHistorySrv;
uint64_t pairHistoryFrame = ~0ull;
unsigned long long pairHistoryUses = 0;
unsigned pairHistoryLogged = 0;
ID3D11Texture2D* pairPostHistory = nullptr;  // this two-eye draw's: the post set's twin of ACC's DLSS output
std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>> postHistorySrvs;
unsigned long long postHistoryUses = 0;
ID3D11ShaderResourceView* post_history_srv(ID3D11Texture2D* t) {
    ComPtr<ID3D11ShaderResourceView>& v = postHistorySrvs[t];
    if (!v) {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) || FAILED(device->CreateShaderResourceView(t, nullptr, &v)))
            return nullptr;
        static unsigned logged = 0;
        if (logged++ < 2)
            simqvfr::logf("acc api focus: the focus pair's glass history: the focus views' previous DLSS output %ux%u "
                          "(format %d), the shown size %dx%d from 0", d.Width, d.Height, static_cast<int>(d.Format), outW, outH);
    }
    ++postHistoryUses;
    return v.Get();
}
ID3D11ShaderResourceView* pair_history_srv() {
    if (!frameColourTwin)
        return nullptr;
    D3D11_TEXTURE2D_DESC d{};
    frameColourTwin->GetDesc(&d);
    D3D11_TEXTURE2D_DESC have{};
    if (pairHistory)
        pairHistory->GetDesc(&have);
    if (!pairHistory || have.Width != d.Width || have.Height != d.Height || have.Format != d.Format) {
        pairHistory.Reset();
        pairHistorySrv.Reset();
        D3D11_TEXTURE2D_DESC td = d;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.SampleDesc = {1, 0};
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        if (d.SampleDesc.Count != 1 || FAILED(device->CreateTexture2D(&td, nullptr, &pairHistory)) ||
            FAILED(device->CreateShaderResourceView(pairHistory.Get(), nullptr, &pairHistorySrv))) {
            pairHistory.Reset();
            pairHistorySrv.Reset();
            return nullptr;
        }
        pairHistoryFrame = ~0ull;
    }
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (pairHistoryFrame != now) {
        pairHistoryFrame = now;
        flush_batch(4);  // the focus views' recorded draws into it first
        hooks::Bypass through;
        simqvfr::copy_region(context1, pairHistory.Get(), 0, 0, 0, 0, frameColourTwin.Get(), 0, nullptr, "api_focus.cpp:3699");
        if (pairHistoryLogged++ < 2)
            simqvfr::logf("acc api focus: the focus pair's glass history: the focus views' scene colour %ux%u (format %d) "
                          "in place of ACC's previous DLSS output's twin", d.Width, d.Height, static_cast<int>(d.Format));
    }
    ++pairHistoryUses;
    return pairHistorySrv.Get();
}

// UE's light grid in a parameter buffer (patch_light_grid, below)
struct LightGrid {
    bool found = false;
    uint32_t shift = 0, eye[3] = {}, focus[2] = {};  // cells across the eye and the focus view; depth slices in eye[2]
    uint32_t focusShift = 0;  // the focus view's own cells: 2^focusShift focus pixels
    int blocks = 0;           // ForwardLightData copies patched in the buffer (instanced stereo: the eyes' two)
};
// [experiment] acc_rt_layout_ops (2026-12-02, accfg11): a game buffer's last full scan for an eye, kept by its layout
// (size, eye, value map, cut state, box): a car's buffer changes every frame (its transform), so the ops cache, keyed by
// the contents, missed ~825 times a frame at ~8.7 us each (accfg10). The next scan of that buffer runs again only the
// steps whose window holds a changed float (ScanStep), until it is back on a step of the last scan; the rest of the
// last scan's output stands. The same output as the full scan, bit for bit (acc_layout_ops_test).
struct LayoutScan {
    std::vector<float> src, out;    // the contents last scanned, the scan's output (before the grid's and the fog's)
    std::vector<uint8_t> steps;     // scan_step_byte at each step's first float, 0 at the rest
    std::vector<uint32_t> screens;  // the screen-to-UV rules' first floats
    std::vector<uint32_t> dirty;    // (scratch: the floats changed since)
    int changed = 0;                // the floats the scan changed (as scan_floats returns)
    uint64_t stamp = ~0ull;
    int eye = -9, toClipAt = -1, fromSvAt = -1, rectAt = -1;
    bool cutPhase = false, cutLast = false, valid = false;
    bool lastHit = false;  // acc_rt_layout_fast: this entry answered the last scan of the buffer for this eye
};
struct TwinCb {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull, frame = ~0ull;
    uint64_t stamp = ~0ull;  // the value map it was made with (acc_rt_same_frame_exact)
    int eye = -1;            // the eye it was rewritten for (the screen-to-UV rule is the eye's)
    int toClipAt = -1, fromSvAt = -1;  // the draw's own box matrices in it (BoxDraw), as it was rewritten
    int rectAt = -1;                   // and its DrawRectangle's UV rule
    bool rewritten = false;  // false: nothing of the eye's in it (the game's buffer is bound)
    // [experiment] acc_rt_cb_memo, by eye (0, 1, other): the copy made for these contents (generation), this value map
    // (stamp), this ops cache (epoch), this box and the cut's state; bound again without the hash, the ops and the pool
    struct Memo {
        ComPtr<ID3D11Buffer> out;  // the copy (held: it may leave the pool); null when nothing was rewritten
        uint64_t generation = ~0ull, stamp = ~0ull;
        uint64_t key = 0, opsId = 0;  // the ops cache's entry it was made from (its key and number)
        int toClipAt = -1, fromSvAt = -1, rectAt = -1;
        bool cutPhase = false, cutLast = false, rewritten = false, valid = false;
        LightGrid grid;  // the grid it came with (the hit path's cbGrids / drawGrid)
    } memo[3];
    rt::PlainStreak plain[3];  // the skip asked for, counted (rt_cpu.h)
    LayoutScan layout[3];      // by eye (0, 1, other): [experiment] acc_rt_layout_ops
};
std::unordered_map<ID3D11Buffer*, TwinCb> twinCbs;
std::vector<float> cbScratch;

// Step 8, CPU (2026-11-16): a parameter buffer's rewrite worked out once per content, eye and value map, then replayed:
// the floats it sets, and where a screen-to-UV rule sits (those follow the box as it moves, so they are made again from
// the eye's remap each time). Run 7 had the per-eye passes at ~25 us a draw, most of it the float-by-float search.
// UE's light grid (ForwardLightData: the lights and reflection captures culled into cells of 2^shift pixels of the
// eye's screen, `depth` slices): a pass reading it with the focus view's pixels needs a grid of the focus view's cells
// (2026-11-23 capture: the eye's 17 x 14 grid read with 25 x 20 cells' worth of focus pixels: blocky, wrong or black
// reflections).
// (struct LightGrid: above TwinCb)
struct RewriteOps {
    std::vector<std::pair<uint32_t, uint32_t>> sets;  // index, the float's new bits
    std::vector<uint32_t> screens;                    // first index of each screen-to-UV rule (4 floats)
    LightGrid grid;                                   // the buffer holds ForwardLightData's grid (patched in `sets`)
    uint64_t lastFrame = 0;                           // last used (acc_rt_cache_age)
    uint64_t id = 0;                                  // its number (rewriteIds): a memo of it holds while it is there
};
LightGrid drawGrid;  // the draw being made again binds a light grid's parameters (focus_cb sets it)
// The grid each game parameter buffer held when last rewritten for an eye: a buffer rewritten earlier in the frame for
// that eye is bound again as it was (focus_cb's early return), and its grid must come with it (2026-11-24 14:35: the
// right eye's reflection environment pass found "no grid in its parameters" and kept the eye's grid; its pit-wall posts
// lit as in no other view).
std::unordered_map<ID3D11Buffer*, LightGrid> cbGrids[2];
unsigned gridLogged = 0;

// ForwardLightData's grid in `src` (eye `e`'s, as the game wrote it: NumGridCells at .w of one vector, CulledGridSize
// x, y, z in the next, LightGridPixelSizeShift in the one after): the focus view's grid written into `f` (the rewritten
// copy) at the same place. Each focus cell takes one eye cell's lists (the one under its centre), so the focus cells
// are small against the eye's (about a quarter of one in eye pixels, at least 4 px): few pixels near an eye cell's
// edge get its neighbour's. False: none in it.
bool patch_light_grid(const std::vector<float>& src, std::vector<float>& f, int e, LightGrid& g) {
    if (cutPhase || e < 0 || e > 1 || !focusW || !focusH || src.size() != f.size())
        return false;
    const double ew = eyes[e].eyeSize[0], eh = eyes[e].eyeSize[1];
    // Every copy: a two-eye (instanced) draw holds both eyes' (UE's Shared.Forward at float 0, ForwardISR at 160, each
    // eye's shader picking its own: 2026-11-27, the right focus view read the eye's grid sizes against our focus grid,
    // the glass's reflection-capture lists from the wrong cells).
    g.blocks = 0;
    for (size_t i = 0; i + 12 <= src.size(); i += 4) {
        uint32_t u[12];
        std::memcpy(u, &src[i], sizeof(u));
        const uint32_t cells = u[3], gx = u[4], gy = u[5], gz = u[6], shift = u[8];
        if (shift < 3 || shift > 8 || gx < 1 || gx > 512 || gy < 1 || gy > 512 || gz < 1 || gz > 128 ||
            cells != gx * gy * gz)
            continue;
        const uint32_t cellPx = 1u << shift;
        if (gx != static_cast<uint32_t>(std::ceil(ew / cellPx)) || gy != static_cast<uint32_t>(std::ceil(eh / cellPx)))
            continue;
        g.found = true;
        g.shift = shift;
        g.eye[0] = gx;
        g.eye[1] = gy;
        g.eye[2] = gz;
        const double density = focusW / (ew * config.box);  // focus pixels per eye pixel
        uint32_t focusBits = shift;
        while (focusBits > 2 && (1u << focusBits) > density * cellPx / 4)
            --focusBits;
        g.focusShift = focusBits;
        const uint32_t focusCell = 1u << focusBits;
        g.focus[0] = (static_cast<uint32_t>(focusW) + focusCell - 1) / focusCell;
        g.focus[1] = (static_cast<uint32_t>(focusH) + focusCell - 1) / focusCell;
        uint32_t o[12];
        std::memcpy(o, &f[i], sizeof(o));
        std::memcpy(o, u, sizeof(o));  // the grid's three vectors as the game wrote them, then the focus view's values
        o[3] = g.focus[0] * g.focus[1] * gz;
        o[4] = g.focus[0];
        o[5] = g.focus[1];
        o[8] = focusBits;
        std::memcpy(&f[i], o, sizeof(o));
        ++g.blocks;
        i += 8;  // (past this copy's three vectors)
    }
    return g.blocks > 0;
}

struct FocusGrid {
    ComPtr<ID3D11Buffer> buffer;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11ShaderResourceView> eyeSrv;  // the game's, kept alive while we read it
    uint32_t cells = 0, stride = 2;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t frame = ~0ull;
};
std::unordered_map<ID3D11Resource*, FocusGrid> focusGrids[2];  // per eye, by the game's grid buffer
ComPtr<ID3D11ComputeShader> gridCs;
ComPtr<ID3D11Buffer> gridParams;
unsigned long long gridRemaps = 0;
// Development A/B (Ctrl+Alt+G): the focus grid made again at every use, not once a frame per eye and buffer (the left
// focus view's glass reflections, dump 4363: is a grid buffer refilled between our first use and the reflection pass?)
bool gridEveryUse = false;
unsigned gridUseLogged = 0;
LightGrid lastGrid;  // the last grid remapped (tests)

void focus_to_eye_uv(int e, double& sx, double& sy, double& bx, double& by);
void eye_size_tone_made(int e, ID3D11RenderTargetView* twin);

// Eye `e`'s NumCulledLightsGrid (the game's view `eyeGrid`, 2 entries a cell) as the focus view's grid of `g.focus`
// cells: each focus cell takes the eye cell under its centre (the lists themselves, CulledLightDataGrid, are the eye's).
// Made once a frame. Null: not a buffer we can remap (the game's then stays).
void drawn_eye(int e, float (&min)[2], float (&size)[2]);
ID3D11ShaderResourceView* focus_grid_srv(ID3D11ShaderResourceView* eyeGrid, int e, const LightGrid& g) {
    float gridMin[2], gridEye[2];
    drawn_eye(e, gridMin, gridEye);  // the eye's pixels its grid was culled for (R2's cut: the cut's)
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    eyeGrid->GetDesc(&vd);
    if (vd.ViewDimension != D3D11_SRV_DIMENSION_BUFFER && vd.ViewDimension != D3D11_SRV_DIMENSION_BUFFEREX)
        return nullptr;
    const UINT elements = vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER ? vd.Buffer.NumElements : vd.BufferEx.NumElements;
    UINT bytes = 0;
    switch (vd.Format) {
        case DXGI_FORMAT_R32_UINT: bytes = 4; break;
        case DXGI_FORMAT_R16_UINT: bytes = 2; break;
        default: break;
    }
    // Diagnostics: a grid found in the parameters but its buffer not taken (the focus views then index the eye's grid
    // with their own pixels: the wrong cells; 2026-11-24 13:30, the pit-wall posts lit white in the focus views)
    // Entries a cell: UE's two (count, offset), or four with the reflection captures' section after the lights' (2026-11-24
    // 13:58: 64000 R32_UINT for 16000 cells; two sections, not interleaved: the dumped grid, 2026-11-25). The
    // light lists themselves (128 a cell) are not the grid.
    const UINT eyeCells = g.eye[0] * g.eye[1] * g.eye[2];
    const UINT stride = eyeCells && elements % eyeCells == 0 ? elements / eyeCells : 0;
    if ((stride != 2 && stride != 4) || !bytes) {
        static unsigned refusedLogged = 0;
        if (refusedLogged++ < 4)
            simqvfr::logf("acc api focus: eye %d's light grid %ux%ux%u found in the parameters, but the bound buffer view has "
                          "%u elements (format %d), not %u: the eye's grid stays", e, g.eye[0], g.eye[1], g.eye[2], elements,
                          static_cast<int>(vd.Format), eyeCells * 2);
        return nullptr;
    }
    ComPtr<ID3D11Resource> res;
    eyeGrid->GetResource(&res);
    // Development (Ctrl+Alt+D): the eye's grid buffer as it is, raw, once per eye a dump frame: its layout (two entries
    // a cell for both eyes, or four for one) read from the numbers, offline.
    static uint64_t gridDumped[2] = {~0ull, ~0ull};
    if (dumpNow && gridDumped[e] != fs.frame && res) {
        gridDumped[e] = fs.frame;
        D3D11_BUFFER_DESC bd{};
        static_cast<ID3D11Buffer*>(res.Get())->GetDesc(&bd);
        D3D11_BUFFER_DESC sd = bd;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.StructureByteStride = 0;
        ComPtr<ID3D11Buffer> staging;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(device->CreateBuffer(&sd, nullptr, &staging))) {
            context1->CopyResource(staging.Get(), res.Get());
            if (SUCCEEDED(context1->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                const std::wstring path = captures_path(L"acc-dump-" + std::to_wstring(fs.frame) + L"-grid-eye" +
                                                        std::to_wstring(e) + L".bin");
                if (FILE* f = open_write(path.c_str(), L"wb")) {
                    fwrite(m.pData, 1, bd.ByteWidth, f);
                    fclose(f);
                }
                context1->Unmap(staging.Get(), 0);
                simqvfr::logf("acc api focus: dump: eye %d's light grid buffer %u bytes (view: first element %u, %u elements, "
                              "format %d; the parameters' grid %ux%ux%u, cells of %u px)", e, bd.ByteWidth,
                              vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER ? vd.Buffer.FirstElement : vd.BufferEx.FirstElement,
                              elements, static_cast<int>(vd.Format), g.eye[0], g.eye[1], g.eye[2], 1u << g.shift);
            }
        }
    }
    FocusGrid& fg = focusGrids[e][res.Get()];
    const uint32_t cells = g.focus[0] * g.focus[1] * g.eye[2];
    if (!fg.buffer || fg.cells != cells || fg.format != vd.Format || fg.stride != stride) {
        fg = FocusGrid{};
        fg.stride = stride;
        const D3D11_BUFFER_DESC bd = {cells * stride * bytes, D3D11_USAGE_DEFAULT,
                                      D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = vd.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = cells * stride;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = vd.Format;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = cells * stride;
        if (FAILED(device->CreateBuffer(&bd, nullptr, &fg.buffer)) ||
            FAILED(device->CreateShaderResourceView(fg.buffer.Get(), &sd, &fg.srv)) ||
            FAILED(device->CreateUnorderedAccessView(fg.buffer.Get(), &ud, &fg.uav))) {
            fg = FocusGrid{};
            return nullptr;
        }
        fg.cells = cells;
        fg.format = vd.Format;
        if (gridLogged < 2) {
            ++gridLogged;
            simqvfr::logf("acc api focus: eye %d's light grid %ux%ux%u (cells of %u px) given to the focus view as %ux%ux%u "
                          "(cells of %u px)", e, g.eye[0], g.eye[1], g.eye[2], 1u << g.shift, g.focus[0], g.focus[1], g.eye[2],
                          1u << g.focusShift);
        }
    }
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (gridUseLogged < 24) {  // which buffer each eye's passes read, in order, the first frames: shared or not
        ++gridUseLogged;
        simqvfr::logf("acc api focus: grid use: frame %llu eye %d buffer %p%s", static_cast<unsigned long long>(now), e,
                      static_cast<void*>(res.Get()), fg.frame == now ? " (made already this frame)" : "");
    }
    if (fg.frame == now && !gridEveryUse)
        return fg.srv.Get();
    if (!gridCs) {
        static const char kCs[] = R"(
Buffer<uint> EyeGrid : register(t0);
RWBuffer<uint> FocusGrid : register(u0);
cbuffer P : register(b0) { uint4 Focus; uint4 Eye; float4 Map; float4 Size; };  // focus x, y, z, shift; eye x, y, shift, stride
[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint n = Focus.x * Focus.y * Focus.z;
    if (id.x >= n)
        return;
    uint fx = id.x % Focus.x, fy = (id.x / Focus.x) % Focus.y, z = id.x / (Focus.x * Focus.y);
    float cellPx = (float)(1u << Focus.w);
    float2 p = min((float2(fx, fy) + 0.5) * cellPx, Size.xy - 0.5);  // the focus cell's centre, focus pixels
    float2 eye = clamp((p / Size.xy * Map.xy + Map.zw) * Size.zw, 0, Size.zw - 1);  // the eye pixel there
    uint2 ec = min((uint2)eye >> Eye.z, Eye.xy - 1);
    uint ei = (z * Eye.y + ec.y) * Eye.x + ec.x;
    // UE's layout, two entries (count, start) a cell, in sections of NumGridCells cells: the lights', then (four
    // entries a cell in all) the reflection captures', read at (NumGridCells + cell) * 2. Not four a cell interleaved
    // (2026-11-25: read that way the reflection pass's lists were scrambled in 32-px tiles in the focus views).
    uint eyeN = Eye.x * Eye.y * Focus.z;
    for (uint s = 0; s < Eye.w / 2; ++s) {
        FocusGrid[(s * n + id.x) * 2] = EyeGrid[(s * eyeN + ei) * 2];
        FocusGrid[(s * n + id.x) * 2 + 1] = EyeGrid[(s * eyeN + ei) * 2 + 1];
    }
}
)";
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC pd = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_focus_grid", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &gridCs)) ||
            FAILED(device->CreateBuffer(&pd, nullptr, &gridParams))) {
            gridCs.Reset();
            return nullptr;
        }
    }
    double sx, sy, bx, by;
    focus_to_eye_uv(e, sx, sy, bx, by);
    struct {
        uint32_t focus[4], eye[4];
        float map[4], size[4];
    } prm = {{g.focus[0], g.focus[1], g.eye[2], g.focusShift},
             {g.eye[0], g.eye[1], g.shift, stride},
             {static_cast<float>(sx), static_cast<float>(sy), static_cast<float>(bx), static_cast<float>(by)},
             {static_cast<float>(focusW), static_cast<float>(focusH), gridEye[0], gridEye[1]}};
    context1->UpdateSubresource(gridParams.Get(), 0, nullptr, &prm, 0, 0);
    simqvfr::StateGuard guard(context1.Get());  // the game's compute state back
    ID3D11ShaderResourceView* in = eyeGrid;
    ID3D11UnorderedAccessView* none[8] = {};
    ID3D11UnorderedAccessView* out[8] = {fg.uav.Get()};
    ID3D11Buffer* cb = gridParams.Get();
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShader(gridCs.Get(), nullptr, 0);
    context1->CSSetShaderResources(0, 1, &in);
    context1->CSSetUnorderedAccessViews(0, 8, out, nullptr);
    context1->CSSetConstantBuffers(0, 1, &cb);
    context1->Dispatch((cells + 63) / 64, 1, 1);
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    fg.eyeSrv = eyeGrid;
    fg.frame = now;
    lastGrid = g;
    ++gridRemaps;
    ++totals.gridRemaps;
    return fg.srv.Get();
}

// The draw's shader inputs `srvs` (n of them, twins already in `out`): the eye's light grid replaced by the focus view's.
void swap_light_grid(ID3D11ShaderResourceView* const* srvs, ID3D11ShaderResourceView** out, int n, int e) {
    // Diagnostics (the right focus view's pit-wall posts, 2026-11-24: only the left eye's grid was ever taken): per eye,
    // a few draws binding a grid-sized buffer (64000 or 32000 entries), with what the redraw made of them.
    static unsigned probeLogged[2] = {0, 0};
    if ((e == 0 || e == 1) && probeLogged[e] < 4) {
        std::string list;
        for (int i = 0; i < n; ++i) {
            if (!srvs[i])
                continue;
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            srvs[i]->GetDesc(&vd);
            if (vd.ViewDimension != D3D11_SRV_DIMENSION_BUFFER && vd.ViewDimension != D3D11_SRV_DIMENSION_BUFFEREX)
                continue;
            const UINT el = vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER ? vd.Buffer.NumElements : vd.BufferEx.NumElements;
            if (el != 64000 && el != 32000)
                continue;
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            char one[96];
            std::snprintf(one, sizeof(one), " t%d %u elements f%d buffer %p;", i, el, static_cast<int>(vd.Format), r.Get());
            list += one;
        }
        if (!list.empty()) {
            ++probeLogged[e];
            simqvfr::logf("acc api focus: grid probe eye %d frame %llu: grid in the parameters %s; grid-sized buffers:%s", e,
                          static_cast<unsigned long long>(fs.frame), drawGrid.found ? "yes" : "NO", list.c_str());
        }
    }
    if (!drawGrid.found)
        return;
    for (int i = 0; i < n; ++i)
        if (srvs[i] && out[i] == srvs[i])
            if (ID3D11ShaderResourceView* t = focus_grid_srv(srvs[i], e, drawGrid))
                out[i] = t;
}
// The two-eye draws (UE's instanced stereo: the translucency, lit forward) bind both eyes' ForwardLightData and grids;
// only their Views were made the focus views' (2026-11-26: the grandstand glass, translucent, black and changing in the
// focus views alone, whatever the reflections' mode). Each parameter buffer holding a grid gets the focus views' grid
// (both eyes' focus views are the same size) and each eye's grid buffer the focus grid made from it.
struct PairGridCb {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull;
    bool grid = false;  // the buffer holds a grid (else the game's stays)
    LightGrid g;
};
std::unordered_map<ID3D11Buffer*, PairGridCb> pairGridCbs;
bool pairGridOn = true;  // Ctrl+Alt+Y (development builds): off for the A/B
unsigned long long pairGridSwaps = 0;
unsigned pairGridLogged = 0;
// The focus views' copy of parameter buffer `b` when it holds a light grid (its grid in `g`), else `b`.
ID3D11Buffer* pair_grid_cb(ID3D11Buffer* b, LightGrid* g) {
    if (!pairGridOn || cutPhase || !b)
        return b;
    const auto sh = shadows.find(b);
    if (sh == shadows.end())
        return b;
    PairGridCb& t = pairGridCbs[b];
    if (t.generation != sh->second.generation) {
        t.generation = sh->second.generation;
        std::vector<float> f = sh->second.floats;
        t.grid = patch_light_grid(sh->second.floats, f, 0, t.g);
        if (t.grid) {
            const UINT bytes = static_cast<UINT>(f.size() * 4);
            D3D11_BUFFER_DESC have{};
            if (t.buffer)
                t.buffer->GetDesc(&have);
            if (!t.buffer || have.ByteWidth != bytes) {
                t.buffer.Reset();
                const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
                if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
                    t.grid = false;
            }
            if (t.buffer)
                context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, f.data(), 0, 0);
        }
    }
    if (!t.grid || !t.buffer)
        return b;
    if (g)
        *g = t.g;
    return t.buffer.Get();
}
int pairGridSlot = -1;  // the slot the last two-eye draw's grid parameters were in (logged)
void pair_light_grid(ID3D11Buffer* const* game, ID3D11Buffer** out, int nCb, ID3D11ShaderResourceView* const* srvs,
                     ID3D11ShaderResourceView** srvOut, int nSrv) {
    if (!pairGridOn || cutPhase)
        return;
    LightGrid found;
    {  // slots 8-13 (the batched draws bind them from the game's context: stage_cbs swaps them by pair_grid_cb)
        ID3D11Buffer* rest[6] = {};
        context1->PSGetConstantBuffers(8, 6, rest);
        for (int i = 0; i < 6; ++i)
            if (rest[i]) {
                LightGrid g;
                if (pair_grid_cb(rest[i], &g) != rest[i]) {
                    found = g;
                    pairGridSlot = 8 + i;
                }
                rest[i]->Release();
            }
    }
    for (int i = 0; i < nCb; ++i) {
        if (!game[i] || out[i] != game[i])  // (a View already twinned)
            continue;
        LightGrid g;
        if (ID3D11Buffer* t = pair_grid_cb(game[i], &g); t != game[i]) {
            out[i] = t;
            found = g;
            pairGridSlot = i;
        }
    }
    if (!found.found)
        return;
    int swapped = 0;
    for (int i = 0; i < nSrv; ++i) {
        if (!srvs[i] || srvOut[i] != srvs[i])
            continue;
        ComPtr<ID3D11Resource> r;
        srvs[i]->GetResource(&r);
        for (int e = 0; e < 2; ++e)
            if (focusGrids[e].count(r.Get()))  // this eye's grid, as its per-eye passes bound it
                if (ID3D11ShaderResourceView* t = focus_grid_srv(srvs[i], e, found)) {
                    srvOut[i] = t;
                    ++swapped;
                    break;
                }
    }
    pairGridSwaps += swapped;
    if (pairGridLogged < 3) {
        ++pairGridLogged;
        simqvfr::logf("acc api focus: a two-eye draw binding a light grid (%ux%u, cells of %u px; parameters in b%d, %d "
                      "copies): the focus views' %ux%u, %d grid buffer%s given the focus grid", found.eye[0], found.eye[1],
                      1u << found.shift, pairGridSlot, found.blocks, found.focus[0], found.focus[1], swapped,
                      swapped == 1 ? "" : "s");
    }
}

std::unordered_map<uint64_t, RewriteOps> rewriteCache;
// The rewritten buffers themselves, by content: one already holding it is bound again, nothing uploaded.
struct PooledCb {
    ComPtr<ID3D11Buffer> buffer;
    std::vector<float> data;
    uint64_t lastFrame = 0;  // last bound (acc_rt_cache_age)
};
std::unordered_map<uint64_t, PooledCb> cbPool;
size_t cbPoolBytes = 0;  // the pool's contents (each held twice: our copy and the buffer)
uint64_t windowRewriteHits = 0, windowRewriteMisses = 0, windowPoolHits = 0, windowPoolUploads = 0;
double windowRewriteMs = 0, windowRecordMs = 0, windowExecuteMs = 0;

uint64_t hash_words(const void* data, size_t bytes, uint64_t seed) {
    uint64_t h = 1469598103934665603ull ^ seed;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t i = 0;
    for (; i + 8 <= bytes; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 1099511628211ull;
        h ^= h >> 29;
    }
    for (; i < bytes; ++i)
        h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// The screen-to-UV rule at `i` of `src` through eye `eye`'s clip remap backwards, into `out`.
void screen_rule(const float* src, size_t i, int eye, float* out) {
    const simqvfr::ClipRemap r = cutPhase ? simqvfr::ClipRemap{} : eyes[eye].now;
    const double sx = src[i], sy = src[i + 1], ox = src[i + 2], oy = src[i + 3];
    out[i] = static_cast<float>(sx / r.a);
    out[i + 1] = static_cast<float>(sy / r.c);
    out[i + 2] = static_cast<float>(ox - sx * r.b / r.a);
    out[i + 3] = static_cast<float>(oy - sy * r.d / r.c);
}

// A per-eye draw's own matrices composed by the game with the eye's projection and pixels (focus_view.h: UE's deferred
// decals, ACC's AO volumes): a box -> clip in one of the vertex shader's parameter buffers and its inverse through the
// eye's pixels, (SV_Position x, y, depth, 1) -> box, in one of the pixel shader's. Found by content (the pair take each
// other back), so no shader is named. The value map can't make these: each is a product with the eye's projection.
struct BoxDraw {
    ID3D11Buffer* toClip = nullptr;  // not held: the draw's own bindings, for the length of its re-issue
    ID3D11Buffer* fromSv = nullptr;
    int toClipAt = -1, fromSvAt = -1;  // first float of each
    // UE's DrawRectangle in one of the draw's buffers whose UV scale and bias (4 floats at rectAt) are set to rectUv:
    // the eye-size tone mapping pass drawn over the whole eye's screen (reissue_eye_draw).
    ID3D11Buffer* rect = nullptr;
    int rectAt = -1;
    float rectUv[4] = {};
};
BoxDraw drawBox;  // the draw being made again (reissue_eye_draw sets it, focus_cb reads it)
// The DrawRectangle's UV rule at `at` (UVScaleBias) written into `dst`, and its position scale (PosScaleBias.xy, at - 4)
// and InvTargetSize.xy (at + 4) put back as ACC wrote them, so the rectangle covers the viewport we set, whole. The
// value map took the eye's width (2076) to the focus view's (1454) in one and, as half the eye-pair buffer (4152 / 2),
// to half the focus pair's (2912 / 2 = 1456) in the other: the rectangle covered 1454/1456 of the viewport, the colour
// was read 1456/1454 too far along it, 4-7 px at the focus views (2026-11-25 dump 5583, measured against the tone
// pass's input), and their right edge showed the gap and the next view's left edge: the thin line of another picture.
void set_rect_rule(const float* src, float* dst, int at) {
    std::memcpy(&dst[at], drawBox.rectUv, sizeof(drawBox.rectUv));
    if (at >= 4) {
        dst[at - 4] = src[at - 4];
        dst[at - 3] = src[at - 3];
        dst[at + 4] = src[at + 4];
        dst[at + 5] = src[at + 5];
    }
}
unsigned boxLogged = 0;
int eyeScreenLogged = -1;  // -1: not yet; else what was last logged

bool find_box_draw(ID3D11Buffer* const* vs, ID3D11Buffer* const* ps, int n, int e, BoxDraw& out) {
    const double nearPlane = eyes[e].proj[14];
    struct At {
        ID3D11Buffer* buffer;
        const float* m;
        int at;
    };
    At toClip[8], fromSv[8];
    int nClip = 0, nSv = 0;
    for (int stage = 0; stage < 2; ++stage)
        for (int k = 0; k < n; ++k) {
            ID3D11Buffer* b = (stage == 0 ? vs : ps)[k];
            const auto s = b ? shadows.find(b) : shadows.end();
            if (s == shadows.end() || s->second.floats.size() < 16 || shadow_view(s->second))
                continue;
            const std::vector<float>& f = s->second.floats;
            for (size_t i = 0; i + 16 <= f.size(); i += 4) {
                if (stage == 0 && nClip < 8 && fv::to_clip_shape(&f[i], nearPlane))
                    toClip[nClip++] = {b, &f[i], static_cast<int>(i)};
                else if (stage == 1 && nSv < 8 && fv::from_sv_depth_shape(&f[i], nearPlane))
                    fromSv[nSv++] = {b, &f[i], static_cast<int>(i)};
            }
        }
    for (int i = 0; i < nClip; ++i)
        for (int j = 0; j < nSv; ++j)
            if (fv::box_matrices_pair(toClip[i].m, fromSv[j].m, eyes[e].eyeRectMin, eyes[e].eyeSize)) {
                out.toClip = toClip[i].buffer;
                out.fromSv = fromSv[j].buffer;
                out.toClipAt = toClip[i].at;
                out.fromSvAt = fromSv[j].at;
                return true;
            }
    return false;
}

// The box matrices of `src` (at `toClipAt` / `fromSvAt`, -1: none) for eye `eye`'s focus view, into `out`.
void apply_box_matrices(const float* src, float* out, int eye, int toClipAt, int fromSvAt) {
    const EyeFocus& ef = eyes[eye];
    const simqvfr::ClipRemap remap = cutPhase ? simqvfr::ClipRemap{} : ef.viewRemap;
    if (toClipAt >= 0)
        fv::to_clip_for_focus(src + toClipAt, remap, out + toClipAt);
    if (fromSvAt >= 0) {
        const float fmin[2] = {static_cast<float>(focus_x0(eye)), 0};
        const float fsize[2] = {static_cast<float>(focusW), static_cast<float>(focusH)};
        fv::from_sv_depth_for_focus(src + fromSvAt, remap, ef.eyeRectMin, ef.eyeSize, fmin, fsize, out + fromSvAt);
    }
}

// The constant buffer a per-eye pass's focus re-issue binds in place of `b`: a View's focus twin, a parameter buffer
// with the eye's geometry mapped to the focus pair's, or `b` itself.
// The eye's View for a pixel shader that works from SV_Position with parameters made for the EYE's screen (UE's
// shadow projection: its screen-to-shadow matrix; 2026-11-15 the garage's shadows lay in the focus box as dark shapes,
// the whole eye's shadow picture shrunk into it). The eye's matrices as they are, and its pixels laid out as the whole
// eye would lie around the focus view in the twins (a rectangle larger than the focus view, its corner outside the
// target): every screen position the shader derives from a focus pixel is then the eye's, and the eye's own
// parameters hold. Rasterising is the vertex shader's, which keeps the focus View.
struct EyeLayoutView {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull, frame = ~0ull;
    int eye = -1;
};
std::unordered_map<ID3D11Buffer*, EyeLayoutView> eyeLayoutViews;
bool depth_format(DXGI_FORMAT f);
std::vector<float> eyeLayoutScratch;
std::unordered_set<ID3D11Resource*> maskTextures;  // this frame's mask passes' targets (the shadow mask)
// The deferred light's twin whose contact-shadow march reads the EYE's depth and GBuffer through the eye's own View
// (dxbc::add_eye_march; 2026-11-26 dumps 5393/5761: inside the focus twin the march could not reach occluders outside
// the box, the roof header over the dash, and crossed into the other focus view's depth). Null: none (code not kept,
// or the patch refused).
std::unordered_map<ID3D11PixelShader*, ComPtr<ID3D11PixelShader>> eyeMarchPs;
unsigned eyeMarchLogged = 0;
ID3D11PixelShader* eye_march_ps(ID3D11PixelShader* ps);
// The focus views' leaf edges, percent of the eye's coarseness (leaf_twin below), by kind of draw: [0] instanced
// foliage (ACC's trees: many copies a draw), [1] the rest (fences, grilles: single meshes)
int leafMipPercent[2] = {110, 0};
inline int leaf_class(UINT instances, UINT count, bool pair) {  // indirect draws (count 0): foliage
    return count == 0 || instances > (pair ? 2u : 1u) ? 0 : 1;
}
// The leaf-edge twin and its bias's buffer (whole target) bound, the game's buffer in that slot kept; false: none
bool leaf_bind(ID3D11PixelShader* game, int cls, UINT& slot, Microsoft::WRL::ComPtr<ID3D11Buffer>& gameCb);
uint64_t maskTexturesFrame = ~0ull;
unsigned screenLightLogged = 0;

// The focus views' DLSS below DLAA on the eye-size path (periphery DLAA, or ACC without DLSS upscaling): the scene is
// drawn into twins at the drawn size (focusW x focusH), our DLSS upscales each view to the shown size (outW x outH), and
// ACC's post chain after its own DLSS is drawn again into twins at the shown size. Every twin, View twin, parameter
// rewrite and the value map depend on the size, so the post chain has its own set, swapped in for it ("the post
// phase", from our DLSS run to the frame's end), with focusW x focusH the shown size while it lasts.
struct PhaseSet {
    std::unordered_map<ID3D11Resource*, TwinTexture> twinTextures;
    std::unordered_map<ID3D11Resource*, int> mipTwinEye;
    std::unordered_map<ID3D11RenderTargetView*, ViewTwin<ID3D11RenderTargetView>> rtvTwins;
    std::unordered_map<ID3D11DepthStencilView*, ViewTwin<ID3D11DepthStencilView>> dsvTwins;
    std::unordered_map<ID3D11ShaderResourceView*, ViewTwin<ID3D11ShaderResourceView>> srvTwins;
    std::unordered_map<ID3D11UnorderedAccessView*, ViewTwin<ID3D11UnorderedAccessView>> uavTwins;
    std::unordered_map<ID3D11Buffer*, TwinView> twinViews;
    std::unordered_map<ID3D11Buffer*, TwinView*> twinViewOf;
    std::unordered_map<ID3D11Buffer*, EyeLayoutView> eyeLayoutViews;
    std::unordered_map<ID3D11Buffer*, TwinCb> twinCbs;
    ValueMap valueMap;
    int w = 0, h = 0;
} otherPhase;
unsigned postPhaseLogged = 0;

void swap_set(PhaseSet& o, bool flush = true) {
    if (flush)
        flush_batch(4);  // recorded draws hold the views being swapped
    std::swap(twinTextures, o.twinTextures);
    std::swap(mipTwinEye, o.mipTwinEye);
    std::swap(rtvTwins, o.rtvTwins);
    std::swap(dsvTwins, o.dsvTwins);
    std::swap(srvTwins, o.srvTwins);
    std::swap(uavTwins, o.uavTwins);
    std::swap(twinViews, o.twinViews);
    std::swap(twinViewOf, o.twinViewOf);
    std::swap(eyeLayoutViews, o.eyeLayoutViews);
    std::swap(twinCbs, o.twinCbs);
    std::swap(valueMap, o.valueMap);
    std::swap(focusW, o.w);
    std::swap(focusH, o.h);
}
void swap_phase() {
    swap_set(otherPhase);
    postPhase = !postPhase;
}

// ---- R2: the cut (the eyes at the live periphery's share, in their own targets' corner) ----------------------------
PhaseSet cutSet;
unsigned long long cutDraws = 0, cutDispatches = 0, cutSkipped = 0;
// The cut applies until ACC's DLSS evaluates (it upscales the cut eyes to their output); without ACC's DLSS: never
// (its post chain would need the cut too).
int gap_now() { return cutPhase ? cutGap : kGap; }
bool cut_now() {
    return config.composed && (cutScale < 0.999 || roomScale > 1.001) && cutW > 16 && cutH > 16 && eyes[0].valid && eyes[1].valid &&
           eyeBuffer[0] > 0 && cut_runs() && !postPhase && !cutSuppressed && !cutHeldOff &&
           !(acc_dlss_done(0) && acc_dlss_done(1));
}
// The cut for one eye's pass (-1: a two-eye draw): until that eye's own DLSS (both eyes': until the first).
bool cut_for(int e) { return e < 0 ? !acc_dlss_now() : !acc_dlss_done(e); }
void enter_cut() {
    cutSet.w = cutW;
    cutSet.h = cutH;
    // No flush: the focus views' recorded draws keep their own resources alive and the cut only rewrites the game's
    // own calls (flushing at each one made 11 command lists a frame 235: the cut cost frames, 2026-11-25 analysis).
    swap_set(cutSet, false);
    cutPhase = true;
}
void leave_cut() {
    if (!cutPhase)
        return;
    swap_set(cutSet, false);
    cutPhase = false;
}
// Where eye `e`'s image is in its targets this frame (the cut's corner, or the eye's own rectangle): what resamples
// of the eye's images read from.
void drawn_eye(int e, float (&min)[2], float (&size)[2]) {
    if (config.composed && (cutScale < 0.999 || roomScale > 1.001) && cutW > 16 && cut_runs() && !cutSuppressed &&
        !cutHeldOff) {
        min[0] = static_cast<float>(e == 0 ? 0 : cutW + cutGap);
        min[1] = 0;
        size[0] = static_cast<float>(cutW);
        size[1] = static_cast<float>(cutH);
        return;
    }
    min[0] = eyes[e].eyeRectMin[0];
    min[1] = eyes[e].eyeRectMin[1];
    size[0] = eyes[e].eyeSize[0];
    size[1] = eyes[e].eyeSize[1];
}

// Into the post phase (our DLSS has run this frame), when the views are shown larger than drawn.
void enter_post_phase() {
    if (postPhase || !config.composed || outW == focusW && outH == focusH || !acc_output_eye_size())
        return;
    otherPhase.w = outW;
    otherPhase.h = outH;
    swap_phase();
    if (postPhaseLogged++ < 2)
        simqvfr::logf("acc api focus: the focus views drawn at %dx%d, upscaled to %dx%d by our DLSS; ACC's post chain "
                      "drawn again for them at %dx%d", otherPhase.w, otherPhase.h, focusW, focusH, focusW, focusH);
}

// Back to the scene's set (a frame's start, before anything else).
void leave_post_phase() {
    if (postPhase)
        swap_phase();
}

// Every twin of both sets gone (a new layout, the session's end).
void clear_post_set() {
    otherPhase = PhaseSet{};
}

// Every texture twin and the views on them gone (made again at the next sizes), the capacity with them.
void drop_twins() {
    clear_post_set();
    rtvTwins.clear();
    dsvTwins.clear();
    srvTwins.clear();
    uavTwins.clear();
    twinTextures.clear();
    mipTwinEye.clear();
    fog_volumes_clear();
    eyeDepth.Reset();
    twinDepth.Reset();
    valueMap = ValueMap{};
    capW = capH = capOutW = capOutH = 0;
}

// Eye `e`'s View as the eye is actually drawn (R2's cut and the room: in its targets' corner at the cut's size, not
// where and how large the game's View says): for a focus pass reading the EYE's own textures through it (the deferred
// light's contact-shadow march, add_eye_march's cb12). Without the cut it is the game's View. 2026-11-26 MVR run: the
// right focus view's dark shadow-like patches, the dump's pose check for eye 1 at 0%.
std::unordered_map<ID3D11Buffer*, EyeLayoutView> eyeDrawnViews;
bool eyeDrawnViewOn = true;  // Ctrl+Alt+U (development builds): the game's View instead, for the A/B
unsigned eyeDrawnLogged = 0;
ID3D11Buffer* eye_drawn_view(ID3D11Buffer* b, int e) {
    const auto s = shadows.find(b);
    if (!eyeDrawnViewOn || s == shadows.end() || !shadow_view(s->second) || (e != 0 && e != 1) || !eyes[e].valid)
        return b;
    float dmin[2], dsize[2];
    drawn_eye(e, dmin, dsize);
    const float* gameRect = vec(s->second.floats, fv::kViewSizeAndInvSize);
    if (std::fabs(dsize[0] - gameRect[0]) < 0.5f && std::fabs(dsize[1] - gameRect[1]) < 0.5f &&
        std::fabs(dmin[0] - eyes[e].eyeRectMin[0]) < 0.5f)
        return b;  // drawn where the game's View says
    EyeLayoutView& t = eyeDrawnViews[b];
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (t.buffer && t.generation == s->second.generation && t.frame == now && t.eye == e)
        return t.buffer.Get();
    const unsigned bytes = static_cast<unsigned>(s->second.floats.size() * 4);
    if (!t.buffer) {
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
            return b;
    }
    fv::Params p;  // no remap: the eye's own projection, at the drawn rectangle
    p.rectMin[0] = dmin[0];
    p.rectMin[1] = dmin[1];
    p.size[0] = dsize[0];
    p.size[1] = dsize[1];
    p.buffer[0] = eyeBuffer[0];
    p.buffer[1] = eyeBuffer[1];
    std::vector<float> f(s->second.floats.size());
    if (!fv::synthesize(s->second.floats.data(), f.size(), p, f.data()))
        return b;
    std::memcpy(f.data() + fv::kTemporalAAJitter * 4, s->second.floats.data() + fv::kTemporalAAJitter * 4, 16);
    context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, f.data(), 0, 0);
    t.generation = s->second.generation;
    t.frame = now;
    t.eye = e;
    if (eyeDrawnLogged < 4) {
        ++eyeDrawnLogged;
        simqvfr::logf("acc api focus: eye %d's View as drawn: %.0fx%.0f at %.0f,%.0f in %.0fx%.0f (the game's says %.0fx%.0f at "
                      "%.0f,%.0f)", e, dsize[0], dsize[1], dmin[0], dmin[1], eyeBuffer[0], eyeBuffer[1], gameRect[0],
                      gameRect[1], eyes[e].eyeRectMin[0], eyes[e].eyeRectMin[1]);
    }
    return t.buffer.Get();
}

// Development A/Bs for the shadows rendering in and wobbling with the head (2026-11-27 analysis: the contact-shadow
// march's jitter misregistration, and the march itself): Ctrl+Alt+J the eye-layout View's jitter as drawn (default on),
// Ctrl+Alt+H the march twin off (the light pass as ACC drew it, over the focus view's own depth).
bool eyeLayoutJitterDrawn = true;
ID3D11Buffer* eye_layout_view(ID3D11Buffer* b, int e) {
    const auto s = shadows.find(b);
    if (s == shadows.end() || !shadow_view(s->second) || (e != 0 && e != 1) || !eyes[e].valid)
        return nullptr;
    EyeLayoutView& t = eyeLayoutViews[b];
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (t.buffer && t.generation == s->second.generation && t.frame == now && t.eye == e)
        return t.buffer.Get();
    const unsigned bytes = static_cast<unsigned>(s->second.floats.size() * 4);
    if (!t.buffer) {
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
            return nullptr;
    }
    const simqvfr::ClipRemap& r = eyes[e].now;
    const double wv = focusW * r.a, hv = focusH * r.c;  // the eye at the focus view's density
    const double left = (0.5 - (1 + r.b) / (2 * r.a)) * wv, top = (0.5 - (1 - r.d) / (2 * r.c)) * hv;  // the focus view in it
    fv::Params p;  // no remap: the eye's own projection
    if (eyeLayoutJitterDrawn) {  // its matrices' jitter the eye's as drawn (the march reads the eye's depth: 2026-11-27)
        float dmin[2], dsize[2];
        drawn_eye(e, dmin, dsize);
        p.jitterSize[0] = dsize[0];
        p.jitterSize[1] = dsize[1];
    }
    p.rectMin[0] = static_cast<float>(focus_x0(e) - left);
    p.rectMin[1] = static_cast<float>(-top);
    p.size[0] = static_cast<float>(wv);
    p.size[1] = static_cast<float>(hv);
    p.buffer[0] = static_cast<float>(pair_buffer_width());
    p.buffer[1] = static_cast<float>(pair_buffer_height());
    eyeLayoutScratch.resize(s->second.floats.size());
    if (!fv::synthesize(s->second.floats.data(), eyeLayoutScratch.size(), p, eyeLayoutScratch.data()))
        return nullptr;
    // Its jitter stays the eye's (synthesize scaled it to the larger rectangle), and reads stay inside the focus view.
    std::memcpy(eyeLayoutScratch.data() + fv::kTemporalAAJitter * 4, s->second.floats.data() + fv::kTemporalAAJitter * 4, 16);
    const double bw = p.buffer[0], bh = p.buffer[1], x0 = focus_x0(e);
    fv::detail::set4(eyeLayoutScratch.data(), fv::kBufferBilinearUVMinMax, (x0 + 0.5) / bw, 0.5 / bh, (x0 + focusW - 0.5) / bw,
                     (focusH - 0.5) / bh);
    if (!ab_no_uploads())
        context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, eyeLayoutScratch.data(), 0, 0);
    t.generation = s->second.generation;
    t.frame = now;
    t.eye = e;
    ++totals.eyeLayoutViews;
    return t.buffer.Get();
}

// cbScratch (a rewritten buffer's contents) bound from the pool: a buffer of ours already holding exactly that, or a new
// one uploaded once. Null back to `game` if none could be made.
// The pool at its bound (4096): acc_rt_cache_age lets go of what wasn't bound this frame or the last (all of it when
// that isn't enough); without it, all of it. A buffer bound now stays alive while bound or recorded (d3d11 holds it) and
// in the TwinCb / SlotCut / memo that hold it, so either way no draw sees other contents.
// (acc_rt_cache_size: 16384 buffers or 32 MB of contents, else 4096 buffers)
// [experiment] acc_rt_upload_reuse: the buffers the pool let go of, by byte size (rt::pool_reusable decides each use)
struct FreeCb {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t lastFrame = 0;  // last bound from the pool
};
std::unordered_map<unsigned, std::vector<FreeCb>> cbFree;
size_t cbFreeCount = 0, cbFreeBytes = 0;
constexpr size_t kFreeBound = 8192;
constexpr size_t kFreeByteBound = size_t(16) << 20;  // acc_rt_upload_topup: the free list by bytes
void pool_let_go(PooledCb& p) {
    const size_t bytes = p.data.size() * 4;
    if (!rt_upload_reuse() || !p.buffer ||
        (rt_upload_topup() ? cbFreeBytes + bytes > kFreeByteBound : cbFreeCount >= kFreeBound))
        return;
    cbFree[static_cast<unsigned>(bytes)].push_back({std::move(p.buffer), p.lastFrame});
    ++cbFreeCount;
    cbFreeBytes += bytes;
}
// [experiment] acc_rt_upload_topup: every 8 frames the pool's copies unused for 8 frames go to the free list (a copy
// bound since stays: its lastFrame is recent), so new contents find a buffer of their size to fill again. The pool's
// own bound and pool_reusable's rule (not used this frame or the last, held by the free list alone, in no open list) as
// before: a buffer is filled again only when nothing can read its old contents.
void pool_topup(uint64_t now) {
    if (!rt_upload_topup() || now % 8 != 0)
        return;
    for (auto it = cbPool.begin(); it != cbPool.end();) {
        if (it->second.lastFrame + 8 < now) {
            cbPoolBytes -= std::min(cbPoolBytes, it->second.data.size() * 4);
            pool_let_go(it->second);
            it = cbPool.erase(it);
            ++rtw.topupLetGo;
        } else {
            ++it;
        }
    }
    phase5_use(3);
}
std::unordered_set<ID3D11Buffer*> poolRefilled;  // buffers pool_reuse filled again ("acc rt exact:" names the path)
void trim_pool() {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (rt_age()) {
        if (rt_upload_reuse()) {  // (as evict_older, the buffers kept for reuse)
            for (auto it = cbPool.begin(); it != cbPool.end();) {
                if (it->second.lastFrame + 1 < now) {
                    pool_let_go(it->second);
                    it = cbPool.erase(it);
                    ++rtw.poolEvicted;
                } else {
                    ++it;
                }
            }
        } else {
            rtw.poolEvicted += rt::evict_older(cbPool, now, 1, [](const PooledCb& p) { return p.lastFrame; });
        }
        cbPoolBytes = 0;
        for (const auto& [h, p] : cbPool)
            cbPoolBytes += p.data.size() * 4;
        if (cbPool.size() <= pool_bound() * 3 / 4 && cbPoolBytes <= pool_byte_bound() / 4 * 3)
            return;
    }
    if (rt_upload_reuse())
        for (auto& [h, p] : cbPool)
            pool_let_go(p);
    cbPool.clear();
    cbPoolBytes = 0;
    ++rtw.poolCleared;
}
// A let-go buffer of `bytes` filled with cbScratch for its new contents, or null (none may be filled now)
struct ReuseCheck {  // acc_rt_check: a refilled buffer read back a few frames later and compared with what it was given
    ComPtr<ID3D11Buffer> staging;
    std::vector<float> want;
    uint64_t frame = 0;
    bool pending = false;
};
ReuseCheck reuseChecks[4];
ComPtr<ID3D11Buffer> pool_reuse(unsigned bytes) {
    const auto fl = cbFree.find(bytes);
    if (fl == cbFree.end())
        return nullptr;
    const uint64_t now = frame.load(std::memory_order_relaxed);
    std::vector<FreeCb>& list = fl->second;
    for (int tries = 0; tries < 4 && !list.empty(); ++tries) {
        FreeCb& c = list.back();
        c.buffer->AddRef();
        const ULONG refs = c.buffer->Release();
        const bool inList = batch_reads(c.buffer.Get());
        if (rt::pool_reusable(c.lastFrame, now, refs, inList)) {
            ComPtr<ID3D11Buffer> out = std::move(c.buffer);
            list.pop_back();
            --cbFreeCount;
            cbFreeBytes -= std::min<size_t>(cbFreeBytes, bytes);
            hooks::Bypass through;
            context1->UpdateSubresource(out.Get(), 0, nullptr, cbScratch.data(), 0, 0);
            if (rtExactOn) {
                if (poolRefilled.size() > 65536)
                    poolRefilled.clear();
                poolRefilled.insert(out.Get());
            }
            if (rt_check_now(3))
                for (ReuseCheck& k : reuseChecks)
                    if (!k.pending) {
                        const D3D11_BUFFER_DESC sd = {bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
                        if (SUCCEEDED(device->CreateBuffer(&sd, nullptr, k.staging.ReleaseAndGetAddressOf()))) {
                            context1->CopyResource(k.staging.Get(), out.Get());
                            k.want = cbScratch;
                            k.frame = now;
                            k.pending = true;
                        }
                        break;
                    }
            return out;
        }
        ++rtw.reuseRefused;
        if (refs != 1) {  // still held by a copy of ours (its holder keeps it): not ours to fill
            list.pop_back();
            --cbFreeCount;
            cbFreeBytes -= std::min<size_t>(cbFreeBytes, bytes);
            continue;
        }
        break;  // (in the open list, or too new: later)
    }
    return nullptr;
}
// acc_rt_check: the refilled buffers' contents read back without waiting (DO_NOT_WAIT), at the frame's end
void pool_reuse_checks() {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    for (ReuseCheck& k : reuseChecks) {
        if (!k.pending || k.frame + 2 > now)
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = context1->Map(k.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && k.frame + 30 > now)
            continue;
        bool same = false;
        if (SUCCEEDED(hr)) {
            same = std::memcmp(m.pData, k.want.data(), k.want.size() * 4) == 0;
            context1->Unmap(k.staging.Get(), 0);
        }
        char what[120];
        std::snprintf(what, sizeof(what), "a refilled pool buffer (%zu bytes, frame %llu): %s", k.want.size() * 4,
                      static_cast<unsigned long long>(k.frame), SUCCEEDED(hr) ? "other contents read back" : "not read back");
        rtCheckUpload.note(same, what);
        k.pending = false;
        k.staging.Reset();
    }
}

ID3D11Buffer* pooled_cb(TwinCb& t, bool& rewritten, ID3D11Buffer* game) {
    const uint64_t t0 = rt::ticks();
    uint64_t uploadSpent = 0;
    ++rtw.poolCalls;
    const unsigned bytes = static_cast<unsigned>(cbScratch.size() * 4);
    const uint64_t h = hash_words(cbScratch.data(), bytes, bytes);
    auto found = cbPool.find(h);
    if (found == cbPool.end() && (cbPool.size() > pool_bound() || cbPoolBytes > pool_byte_bound())) {  // bounded
        trim_pool();
        found = cbPool.end();
    }
    PooledCb& p = found != cbPool.end() ? found->second : cbPool[h];
    p.lastFrame = frame.load(std::memory_order_relaxed);
    if (p.buffer && p.data.size() == cbScratch.size() && std::memcmp(p.data.data(), cbScratch.data(), bytes) == 0) {
        ++windowPoolHits;
        ++totals.poolHits;
    } else {
        const uint64_t u0 = rt::ticks();
        p.buffer.Reset();
        if (rt_upload_reuse()) {  // acc_rt_upload_reuse: a let-go buffer of this size filled again
            if (ComPtr<ID3D11Buffer> again = pool_reuse(bytes)) {
                p.buffer = std::move(again);
                cbPoolBytes = cbPoolBytes - p.data.size() * 4 + cbScratch.size() * 4;
                p.data = cbScratch;
                ++windowPoolUploads;
                ++rtw.reuses;
                phase_use(3);
                uploadSpent = rt::ticks() - u0;
                rtw.reuseTicks += uploadSpent;
                t.buffer = p.buffer;
                rewritten = true;
                rtw.poolTicks += rt::ticks() - t0 - uploadSpent;
                return t.buffer.Get();
            }
        }
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {cbScratch.data(), 0, 0};
        if (FAILED(device->CreateBuffer(&d, &init, &p.buffer))) {
            cbPoolBytes -= p.data.size() * 4;
            cbPool.erase(h);
            t.rewritten = false;
            rtw.poolTicks += rt::ticks() - t0;
            return game;
        }
        cbPoolBytes = cbPoolBytes - p.data.size() * 4 + cbScratch.size() * 4;
        p.data = cbScratch;
        ++windowPoolUploads;
        ++rtw.uploads;
        uploadSpent = rt::ticks() - u0;
        rtw.uploadTicks += uploadSpent;
    }
    t.buffer = p.buffer;
    rewritten = true;
    rtw.poolTicks += rt::ticks() - t0 - uploadSpent;  // (the upload counted apart)
    return t.buffer.Get();
}

// The full scan of a parameter buffer's rewrite (focus_cb's cache miss), float by float: `out` (a copy of `src`) with
// the eye's values taken to the focus view's (or the cut's), the screen-to-UV rules' first floats into `screens`;
// returns how many floats it changed. Floats of the draw's box matrices (`toClipAt`, `fromSvAt`, `rectAt`; -1: none)
// are left to the caller. `prefilter` ([experiment] acc_rt_scan_prefilter): each set tested only where valueMap.filter
// says a float may match it; the same result either way (acc_scan_prefilter_test).
struct ScanCounts {
    uint64_t screenRules = 0, cutRulesKept = 0, cutBufferKept = 0, cutPairsMapped = 0, roundPairsMapped = 0;
    uint64_t floats = 0, tested = 0, cutUvRects = 0;
};
// One step of the full scan at float `i` (the scan's state is only where its steps start): the floats it took (1, 2 or
// 4: a rule takes its whole pair or rectangle), what it set into `out` from them, whether they were a screen-to-UV rule.
// Each step reads src[i - 2 .. i + 3] and out[i .. i + 3] (still src's there: no step writes past what it takes), so a
// step whose window holds no changed float takes and sets the same again ([experiment] acc_rt_layout_ops).
struct ScanStep {
    const std::vector<float>& src;
    std::vector<float>& out;
    int eye, toClipAt, fromSvAt, rectAt;
    const ValueMap::Filter* filter;
    std::vector<uint32_t>& screens;
    ScanCounts& counts;
    uint64_t tested = 0;
    bool in_box(size_t i) const {
        return (rectAt >= 0 && i >= static_cast<size_t>(rectAt) && i < static_cast<size_t>(rectAt) + 4) ||
               (toClipAt >= 0 && i >= static_cast<size_t>(toClipAt) && i < static_cast<size_t>(toClipAt) + 16) ||
               (fromSvAt >= 0 && i >= static_cast<size_t>(fromSvAt) && i < static_cast<size_t>(fromSvAt) + 16);
    }
    size_t step(size_t i, int& changed, bool& screen);
};
size_t ScanStep::step(size_t i, int& changed, bool& screen) {
    using F = ValueMap::Filter;
    changed = 0;
    screen = false;
    if (in_box(i))  // the draw's own box matrices: taken to the focus view whole, below
        return 1;
    float& f = out[i];
    double m;
    uint32_t u;
    std::memcpy(&u, &f, 4);
    // The sets this float may match (ValueMap::Filter; all of them without the prefilter). `f` is src[i] here (a
    // test that rewrites a float steps past it), so the bits are src[i]'s; `number`: as as_number reads it (a pixel
    // count stored as an integer: its bits' value)
    const uint8_t may = filter ? filter->may(u) : 0xff;
    const uint8_t number = filter && u >= 16 && u <= 65536 ? filter->may(static_cast<float>(u)) : may;
    tested += may != 0 ? 1 : 0;
    // A screen position to UV rule (scale x, -scale y, offset x, offset y with offset = scale: the whole view
    // onto a rectangle from 0, 0) into a texture that is not one of the eye pair's, so has no twin: SSR's
    // previous-frame colour (0.3746, -0.5, 0.3746, 0.5 of the 6928x4168 history) and ACC's own shadow input
    // (0.0739, -0.0988, ...) in the 2026-11-15 11:14 census. The focus view reads the eye's texture where its
    // own screen positions fall in the eye: the rule after the clip remap backwards. Rules into the eye
    // pair's own targets hold values the map knows (W/2BW, H/2BH) and are mapped below instead.
    if ((eye == 0 || eye == 1) && f > 0 && f < 8 && i + 3 < out.size()) {
        const float sy = out[i + 1], ox = out[i + 2], oy = out[i + 3];
        double known;
        // The cut, a call that binds last frame's DLSS output (full size, each eye at its origin of a target the
        // pair's size): a screen-to-UV rule of the full eye over that size (W/2BW, H/2BH, offset = scale) is that
        // texture's and stays as ACC wrote it (the reflections fetched from 60% of their place, 2026-11-25
        // analysis). Values alone can't tell it from the left eye's rule into the pair's own targets (the same
        // numbers), nor HZB rules (their own form, mapped): the bound texture decides.
        if (cutPhase && cutReadsLastOutput && sy < 0 && std::fabs(ox - f) <= 1e-6f * f &&
            std::fabs(oy + sy) <= 1e-6f * -sy && eyeBuffer[0] > 0 &&
            std::fabs(f - eyes[0].eyeSize[0] / (2.0 * eyeBuffer[0])) <= 1e-5 * f &&
            std::fabs(-sy - eyes[0].eyeSize[1] / (2.0 * eyeBuffer[1])) <= 1e-5 * -sy) {
            ++counts.cutRulesKept;
            return 4;
        }
        if (sy < 0 && sy > -8 && std::fabs(ox - f) <= 1e-6f * f && std::fabs(oy + sy) <= 1e-6f * -sy &&
            !((may & F::kEntries) && map_value(valueMap.entries, f, known, 2e-6)) &&
            !map_value(valueMap.entries, sy, known, 2e-6)) {
            screen_rule(src.data(), i, eye, out.data());
            screens.push_back(static_cast<uint32_t>(i));
            changed += 4;
            ++counts.screenRules;
            screen = true;
            return 4;
        }
    }
    if (f > 1 && i + 1 < out.size() && (may & F::kPairs)) {
        bool paired = false;
        for (const ValueMap::Pair& p : valueMap.pairs)
            if (std::fabs(f - p.eye[0]) <= 2e-6 * p.eye[0] && std::fabs(out[i + 1] - p.eye[1]) <= 2e-6 * p.eye[1]) {
                f = static_cast<float>(p.focus[0]);
                out[i + 1] = static_cast<float>(p.focus[1]);
                changed += 2;
                paired = true;
                break;
            }
        if (paired)
            return 2;
    }
    // Outside the cut: an eye float2 with one value too round to map alone (H/BH 0.5 in ACC's room at 200%), both.
    if (!cutPhase && (i & 1) == 0 && i + 1 < src.size() && (number & F::kEyePairs) &&
        map_round_pair(src[i], src[i + 1], out[i], out[i + 1])) {
        changed += 2;
        ++counts.roundPairsMapped;
        return 2;
    }
    // The cut: a width/height pair that is the targets' alone (pair_class) is left as ACC wrote it, both values.
    if (cutPhase && (i & 1) == 0 && i + 1 < src.size() && (number & F::kCutPairs)) {  // (else pair_class is 0)
        const int cls = pair_class(src[i], src[i + 1]);
        if (cls == 1) {
            counts.cutBufferKept += 2;
            return 2;
        }
        double mx, my;
        if (cls == 2 && eye_pair_map(src[i], src[i + 1], mx, my)) {
            set_like(src[i], mx, out[i]);
            set_like(src[i + 1], my, out[i + 1]);
            changed += 2;
            ++counts.cutPairsMapped;
            return 2;
        }
    }
    // acc_cut_uv_rewrite: an eye's rectangle with its edges (cut_edge_rect; not prefiltered: tested at every even float)
    if (cutPhase && valueMap.cutUv && (i & 1) == 0 && cut_edge_rect(src.data(), i, src.size(), eye, out.data())) {
        changed += 4;
        ++counts.cutUvRects;
        return 4;
    }
    // The cut, the right eye: a UV transform of the eye in its target, (scale x, y) one of the targets' pairs then
    // (offset x, 0) with offset x the right eye's start X1/BW (0.5: never mapped alone). UE's HZB build of the right
    // eye read depth from the old right eye's place (x 2076 to the clamp), so the right eye's AO and reflections
    // went dark (2026-11-25 analysis: the right-eye shades).
    if (cutPhase && eye == 1 && (i & 3) == 2 && i + 1 < src.size() && src[i + 1] == 0 && eyeBuffer[0] > 0 &&
        std::fabs(src[i] - eyes[1].eyeRectMin[0] / eyeBuffer[0]) <= 1e-6 &&
        (pair_class(src[i - 2], src[i - 1]) == 1 ||
         (std::fabs(src[i - 2] - eyes[1].eyeSize[0] / eyeBuffer[0]) <= 1e-6 &&
          std::fabs(src[i - 1] - eyes[1].eyeSize[1] / eyeBuffer[1]) <= 1e-6))) {  // (or the eye's W/BW, H/BH)
        out[i] = static_cast<float>((focusW + gap_now()) / static_cast<double>(eyeBuffer[0]));
        ++changed;
        ++counts.cutPairsMapped;
        return 2;
    }
    // The cut: a value that is both one of the targets' own and the eye's is the targets' when its float2 partner
    // is (2/BW beside 2/BH: the AO pass's inverse half-target size, read 1.66x too far when mapped, 2026-11-25).
    if (cutPhase && f != 0 && std::isfinite(f) && (may & F::kBuffers) && (may & F::kEntries) && is_buffer_value(f) &&
        map_value(valueMap.entries, f, m, 2e-6)) {
        const size_t q = (i & 1) ? i - 1 : i + 1;
        if (q < src.size()) {
            double mq;
            const float g = src[q];
            const bool gb = g != 0 && is_buffer_value(g), ge = g != 0 && map_value(valueMap.entries, g, mq, 2e-6);
            if (gb && !ge) {
                ++counts.cutBufferKept;
                return 1;  // left as ACC wrote it
            }
        }
    }
    if (f != 0 && std::isfinite(f) && (may & F::kEntries) && map_value(valueMap.entries, f, m, 2e-6)) {
        f = static_cast<float>(m);
        ++changed;
    } else if (u >= 16 && u <= 65536 && map_value(valueMap.pixels, static_cast<double>(u), m, 1e-9)) {
        const uint32_t n = static_cast<uint32_t>(std::lround(m));  // a pixel count stored as an integer
        std::memcpy(&f, &n, 4);
        ++changed;
    }
    return 1;
}
// A step as the layout entry keeps it (one byte at the float it started at, 0 at the floats it took after it): bits 0-2
// the floats taken, bit 3 a screen-to-UV rule, bits 4-6 the floats it changed
inline uint8_t scan_step_byte(size_t len, bool screen, int changed) {
    return static_cast<uint8_t>(len | (screen ? 8u : 0u) | (static_cast<unsigned>(changed) << 4));
}
int scan_floats(const std::vector<float>& src, std::vector<float>& out, int eye, int toClipAt, int fromSvAt, int rectAt,
                std::vector<uint32_t>& screens, ScanCounts& counts, bool prefilter, uint8_t* steps = nullptr) {
    if (prefilter && !valueMap.filter.built)
        build_scan_filter(valueMap);
    ScanStep s{src, out, eye, toClipAt, fromSvAt, rectAt, prefilter ? &valueMap.filter : nullptr, screens, counts};
    int changed = 0;
    for (size_t i = 0; i < out.size();) {
        int c;
        bool screen;
        const size_t len = s.step(i, c, screen);
        changed += c;
        if (steps) {
            steps[i] = scan_step_byte(len, screen, c);
            for (size_t k = 1; k < len; ++k)
                steps[i + k] = 0;
        }
        i += len;
    }
    counts.floats += out.size();
    counts.tested += s.tested;
    return changed;
}

// [experiment] acc_rt_layout_ops: `src` scanned again from layout entry `L` (made by scan_floats for the same size, eye,
// value map, cut state and box): the steps whose window (src[i - 2 .. i + 3]) holds a float changed since are run again,
// from the last step before the first such window until the scan is back on a step of the last scan with a window that
// holds none; every screen-to-UV rule made again (they follow the gaze). `out` gets the scan's output, `screens` its
// rules, `L` the new scan; returns the floats changed, as scan_floats would. -1 (L untouched): more than a quarter of the
// floats changed (another layout in the same buffer: the full scan is cheaper). `rerun`: the floats the steps run again
// took.
int scan_layout(LayoutScan& L, const std::vector<float>& src, std::vector<float>& out, int eye, int toClipAt, int fromSvAt,
                int rectAt, std::vector<uint32_t>& screens, ScanCounts& counts, bool prefilter, size_t& rerun,
                bool fast = false) {
    const size_t n = src.size();
    rerun = 0;
    if (L.src.size() != n || L.out.size() != n || L.steps.size() != n)
        return -1;
    L.dirty.clear();
    if (fast) {  // acc_rt_layout_fast: four words at a time, the same indices (rt::dirty_words)
        if (rt::dirty_words(reinterpret_cast<const uint32_t*>(src.data()), reinterpret_cast<const uint32_t*>(L.src.data()), n,
                            n / 4, L.dirty) < 0)
            return -1;
    } else {
        const uint32_t* a = reinterpret_cast<const uint32_t*>(src.data());
        const uint32_t* b = reinterpret_cast<const uint32_t*>(L.src.data());
        const size_t most = n / 4;
        for (size_t i = 0; i < n; ++i)
            if (a[i] != b[i]) {
                if (L.dirty.size() >= most)
                    return -1;
                L.dirty.push_back(static_cast<uint32_t>(i));
            }
    }
    if (!L.dirty.empty()) {
        if (prefilter && !valueMap.filter.built)
            build_scan_filter(valueMap);
        std::vector<uint32_t> ignored;  // (the screens are read from the steps below)
        ScanStep s{src, L.out, eye, toClipAt, fromSvAt, rectAt, prefilter ? &valueMap.filter : nullptr, ignored, counts};
        uint8_t* const st = L.steps.data();
        const std::vector<uint32_t>& d = L.dirty;
        size_t p = 0, k = 0;  // p: a step of both scans
        for (;;) {
            while (k < d.size() && d[k] + 2 < p)  // (changed floats no window from p on holds)
                ++k;
            if (k == d.size())
                break;
            if (d[k] > p + 3) {  // the next window with a changed float: the step that holds float d[k] - 3, or later
                size_t t = d[k] - 3;
                while (st[t] == 0)
                    --t;
                p = t;
            }
            // Run again until on a step of the last scan whose window holds no changed float
            bool more = true;
            while (more) {
                const size_t end = std::min(p + 4, n);
                float kept[4];
                for (size_t q = p; q < end; ++q) {  // the step reads src's at out[p .. p + 3]
                    kept[q - p] = L.out[q];
                    L.out[q] = src[q];
                }
                int c;
                bool screen;
                const size_t len = s.step(p, c, screen);
                for (size_t q = p + len; q < end; ++q)  // the floats after it: the last scan's until a step takes them
                    L.out[q] = kept[q - p];
                st[p] = scan_step_byte(len, screen, c);
                for (size_t q = 1; q < len; ++q)
                    st[p + q] = 0;
                rerun += len;
                p += len;
                if (p >= n)
                    break;
                while (k < d.size() && d[k] + 2 < p)
                    ++k;
                more = (k < d.size() && d[k] <= p + 3) || st[p] == 0;
            }
            if (p >= n)
                break;
        }
        counts.tested += s.tested;
        std::memcpy(L.src.data(), src.data(), n * 4);
        if (rerun) {
            L.screens.clear();
            int changed = 0;
            for (size_t i = 0; i < n; ++i)
                if (st[i]) {
                    changed += st[i] >> 4;
                    if (st[i] & 8)
                        L.screens.push_back(static_cast<uint32_t>(i));
                }
            L.changed = changed;
        }
    }
    for (const uint32_t i : L.screens)  // (through this frame's remap, as the full scan makes them)
        screen_rule(src.data(), i, eye, L.out.data());
    out.assign(L.out.begin(), L.out.end());
    screens = L.screens;
    return L.changed;
}
// The layout entry from a full scan (`steps` filled by it)
void layout_keep(LayoutScan& L, const std::vector<float>& src, const std::vector<float>& out,
                 const std::vector<uint32_t>& screens, int changed, int eye, int toClipAt, int fromSvAt, int rectAt) {
    L.src.assign(src.begin(), src.end());
    L.out.assign(out.begin(), out.end());
    L.screens = screens;
    L.changed = changed;
    L.stamp = valueMap.stamp;
    L.eye = eye;
    L.toClipAt = toClipAt;
    L.fromSvAt = fromSvAt;
    L.rectAt = rectAt;
    L.cutPhase = cutPhase;
    L.cutLast = cutPhase && cutReadsLastOutput;
    L.valid = true;
}
// The entry fits this scan: the same size, eye, value map, cut state and box
bool layout_fits(const LayoutScan& L, size_t n, int eye, int toClipAt, int fromSvAt, int rectAt) {
    return L.valid && L.src.size() == n && L.eye == eye && L.stamp == valueMap.stamp && L.toClipAt == toClipAt &&
           L.fromSvAt == fromSvAt && L.rectAt == rectAt && L.cutPhase == cutPhase &&
           L.cutLast == (cutPhase && cutReadsLastOutput);
}

struct RtCbCall {  // a focus_cb call's whole time (rtw.cbTicks)
    const uint64_t t0 = rt::ticks();
    ~RtCbCall() {
        rtw.cbTicks += rt::ticks() - t0;
        ++rtw.cbCalls;
    }
};

// Phase 7 (P2): on the constant dumps' frame, each game buffer as a rewrite left it (the cut's for ACC's own eye passes,
// the focus views' for their redraws): focus_trace prints the floats that differ beside ACC's own.
struct RewriteNote {
    uint64_t frame = ~0ull;
    uint64_t generation = ~0ull;  // the game buffer's contents version it was made from (phase 8: compared only with it)
    int eye = -1;
    std::vector<float> data;
};
std::unordered_map<ID3D11Buffer*, RewriteNote> rewriteNotes[2];  // [0] the focus views', [1] the cut's
void note_rewrite(ID3D11Buffer* b, int eye) {
    if (!focus_trace::cb_dump_now())
        return;
    RewriteNote& n = rewriteNotes[cutPhase ? 1 : 0][b];
    n.frame = fs.frame;
    n.eye = eye;
    n.data = cbScratch;
    const auto sh = shadows.find(b);
    n.generation = sh != shadows.end() ? sh->second.generation : ~0ull;
}
// The path focus_cb_fast took for its last call ("acc rt exact:" names it with a buffer that differs)
enum CbPath { kCbPathNone, kCbPathSame, kCbPathMemo, kCbPathOps, kCbPathLayout, kCbPathFull, kCbPathCount };
const char* const kCbPathNames[kCbPathCount] = {"none", "same frame", "memo", "ops", "layout", "worked out"};
int cbPathNow = kCbPathNone;
// [experiment] acc_rt_same_frame_exact (round 5, item 1's review; not phase-switched): a buffer's copy made earlier in
// the frame for the same contents, eye and box is bound again only for the same value map too. Before, a value map made
// again within the frame (an eye's post geometry after its DLSS: mapEye) still got the copy made with the earlier one.
bool rtSameFrameExactOn = true;
uint64_t sameFrameStampMisses = 0;
ID3D11Buffer* focus_cb_fast(ID3D11Buffer* b, bool& rewritten, int eye, bool eyeLayout, bool eyeParameters) {
    const RtCbCall call;
    rewritten = false;
    cbPathNow = kCbPathNone;
    if (!b)
        return nullptr;
    const auto s = shadows.find(b);
    if (s == shadows.end() || s->second.floats.size() * 4 != buffer_bytes(b))
        return b;
    if (shadow_view(s->second)) {
        ID3D11Buffer* t = eyeLayout ? eye_layout_view(b, eye) : nullptr;
        if (!t)
            t = twin_view(b);
        return t ? t : b;
    }
    if (eyeParameters)  // the pass works in the eye's screen: its own parameters as the game wrote them
        return b;
    TwinCb& t = twinCbs[b];
    const bool boxEye = eye == 0 || eye == 1;
    const int toClipAt = boxEye && drawBox.toClip == b ? drawBox.toClipAt : -1;
    const int fromSvAt = boxEye && drawBox.fromSv == b ? drawBox.fromSvAt : -1;
    const int rectAt = boxEye && drawBox.rect == b && drawBox.rectAt >= 0 &&
                               static_cast<size_t>(drawBox.rectAt) + 6 <= s->second.floats.size()
                           ? drawBox.rectAt
                           : -1;
    const bool inBox = toClipAt >= 0 || fromSvAt >= 0 || rectAt >= 0;
    const uint64_t now = frame.load(std::memory_order_relaxed);
    const bool sameStamp = !rtSameFrameExactOn || t.stamp == valueMap.stamp;
    if (t.generation == s->second.generation && t.frame == now && t.eye == eye && t.toClipAt == toClipAt &&
        t.fromSvAt == fromSvAt && t.rectAt == rectAt && !sameStamp)
        ++sameFrameStampMisses;
    if (t.generation == s->second.generation && t.frame == now && t.eye == eye && t.toClipAt == toClipAt &&
        t.fromSvAt == fromSvAt && t.rectAt == rectAt && sameStamp) {
        cbPathNow = kCbPathSame;
        rewritten = t.rewritten;
        if (eye == 0 || eye == 1)
            if (const auto g = cbGrids[eye].find(b); g != cbGrids[eye].end() && g->second.found)
                drawGrid = g->second;
        ++rtw.sameFrame;
        return t.rewritten ? t.buffer.Get() : b;
    }
    t.generation = s->second.generation;
    t.frame = now;
    t.stamp = valueMap.stamp;
    t.eye = eye;
    t.toClipAt = toClipAt;
    t.fromSvAt = fromSvAt;
    t.rectAt = rectAt;
    // [experiment] acc_rt_cb_memo: these contents (the shadow's generation: unique over the session), for this eye, box,
    // value map (its stamp) and cut state, made from the ops cache's entry that is still there (its key and number:
    // the very entry the replay below would use): the replay would make that same copy again, so it is bound as it is.
    // Only copies that are a function of the contents and that entry alone are kept: none with box matrices (they follow the box), none with a screen-to-UV rule outside the cut
    // (it follows the gaze's remap; in the cut it is the identity's). The grid it came with goes where the replay puts it.
    const int memoAt = eye == 0 ? 0 : eye == 1 ? 1 : 2;
    TwinCb::Memo& memo = t.memo[memoAt];
    const bool cutLast = cutPhase && cutReadsLastOutput;
    const uint64_t m0 = rt::ticks();
    const auto memoEntry =
        rt_memo() && memo.valid && memo.generation == s->second.generation && memo.stamp == valueMap.stamp &&
                memo.toClipAt == toClipAt && memo.fromSvAt == fromSvAt && memo.rectAt == rectAt &&
                memo.cutPhase == cutPhase && memo.cutLast == cutLast
            ? rewriteCache.find(memo.key)
            : rewriteCache.end();
    // (its entry gone, or made again since: the replay or the scan below, as without the memo)
    if (memoEntry != rewriteCache.end() && memoEntry->second.id == memo.opsId) {
        memoEntry->second.lastFrame = now;  // (used: kept by the age bound, as a replay keeps it)
        if (memo.grid.found)
            drawGrid = memo.grid;
        if (eye == 0 || eye == 1)
            cbGrids[eye][b] = memo.grid;
        t.rewritten = memo.rewritten;
        if (memo.rewritten)
            t.buffer = memo.out;
        rewritten = memo.rewritten;
        cbPathNow = kCbPathMemo;
        ++rtw.memoHits;
        rtw.memoTicks += rt::ticks() - m0;
        return memo.rewritten ? memo.out.Get() : b;
    }
    const unsigned memoBytes = static_cast<unsigned>(s->second.floats.size() * 4);
    rt::PlainStreak& plain = t.plain[memoAt];
    const bool skipWould = plain.would_skip(memoBytes, now);
    const uint64_t scanT0 = rt::ticks();
    // The copy made below kept for the memo (after the pool gave it)
    // (`wanted`: the scan or replay rewrote something; the copy is then the pool's, unless it couldn't be made: kept for
    // nothing, the next call tries again as before)
    const auto keep = [&](ID3D11Buffer* out, bool memoable, bool wanted, const LightGrid& grid, uint64_t key,
                          uint64_t opsId) {
        plain.scanned(memoBytes, now, wanted, skipWould);
        ++rtw.plainScans;
        if (skipWould) {
            ++rtw.skipScans;
            rtw.skipTicks += rt::ticks() - scanT0;
            rtw.skipWrong += wanted ? 1 : 0;
        }
        memo.valid = memoable && (!wanted || (t.rewritten && out != b));
        if (!memo.valid) {
            memo.out.Reset();
            return out;
        }
        memo.out = t.rewritten ? t.buffer : nullptr;
        memo.generation = s->second.generation;
        memo.stamp = valueMap.stamp;
        memo.key = key;
        memo.opsId = opsId;
        memo.toClipAt = toClipAt;
        memo.fromSvAt = fromSvAt;
        memo.rectAt = rectAt;
        memo.cutPhase = cutPhase;
        memo.cutLast = cutLast;
        memo.rewritten = t.rewritten;
        memo.grid = grid;
        return out;
    };
    rt::Laps laps;
    const double rewriteT0 = qpc_ms();
    const std::vector<float>& src = s->second.floats;
    // [experiment] acc_rt_layout_ops: the last scan of this buffer for this eye, size, value map, cut state and box, run
    // again only near the floats changed since (scan_layout: the full scan's output); its copy isn't memoed (no ops
    // cache entry stands for it)
    LayoutScan& layout = t.layout[memoAt];
    const bool layoutOn = rt_layout() && src.size() <= 16384;
    // [experiment] acc_rt_layout_fast: the layout entry answered this buffer's last scan for this eye (its contents change
    // each time: the ops cache misses) and still fits: it goes first, without the key's hash and the scratch copy (the
    // same output: a layout scan is the full scan's, bit for bit; the ops entry it would have found is the same too)
    const bool layoutFirst =
        layoutOn && rt_layout_fast() && layout.lastHit && layout_fits(layout, src.size(), eye, toClipAt, fromSvAt, rectAt);
    const auto key_of = [&] {
        return hash_words(src.data(), src.size() * 4,
                          (static_cast<uint64_t>(eye + 2) << 48) ^ valueMap.stamp ^
                              (cutPhase && cutReadsLastOutput ? 0x5bd1e995ull << 20 : 0) ^
                              (static_cast<uint64_t>(toClipAt + 1) * 0x9E3779B97F4A7C15ull) ^
                              (static_cast<uint64_t>(fromSvAt + 1) * 0xC2B2AE3D27D4EB4Full) ^
                              (static_cast<uint64_t>(rectAt + 1) * 0x165667B19E3779F9ull));
    };
    uint64_t key = layoutFirst ? 0 : key_of();
    const auto in_box = [&](size_t i) {
        return (rectAt >= 0 && i >= static_cast<size_t>(rectAt) && i < static_cast<size_t>(rectAt) + 4) ||
               (toClipAt >= 0 && i >= static_cast<size_t>(toClipAt) && i < static_cast<size_t>(toClipAt) + 16) ||
               (fromSvAt >= 0 && i >= static_cast<size_t>(fromSvAt) && i < static_cast<size_t>(fromSvAt) + 16);
    };
    if (!layoutFirst) {
        laps.lap(rtw.hashTicks);
        rtw.hashBytes += src.size() * 4;
        cbScratch.assign(src.begin(), src.end());
    }
    if (const auto hit = layoutFirst ? rewriteCache.end() : rewriteCache.find(key); hit != rewriteCache.end()) {
        cbPathNow = kCbPathOps;
        layout.lastHit = false;
        ++windowRewriteHits;
        ++totals.rewriteHits;
        hit->second.lastFrame = now;
        if (hit->second.grid.found)
            drawGrid = hit->second.grid;
        if (eye == 0 || eye == 1)
            cbGrids[eye][b] = hit->second.grid;
        for (const auto& [i, bits] : hit->second.sets)
            std::memcpy(&cbScratch[i], &bits, 4);
        for (const uint32_t i : hit->second.screens) {
            screen_rule(src.data(), i, eye, cbScratch.data());
            ++totals.screenRules;
        }
        if (inBox) {  // made again each time, like the screen rules: they follow the box and the jitter
            apply_box_matrices(src.data(), cbScratch.data(), eye, toClipAt, fromSvAt);
            if (rectAt >= 0)
                set_rect_rule(src.data(), cbScratch.data(), rectAt);
        }
        windowRewriteMs += qpc_ms() - rewriteT0;
        t.rewritten = inBox || !hit->second.sets.empty() || !hit->second.screens.empty();
        laps.lap(rtw.hitTicks);
        const bool memoable = !inBox && (cutPhase || hit->second.screens.empty());
        const bool wanted = t.rewritten;
        note_rewrite(b, eye);
        if (!t.rewritten)
            return keep(b, memoable, wanted, hit->second.grid, key, hit->second.id);
        ID3D11Buffer* out = pooled_cb(t, rewritten, b);
        return keep(out, memoable, wanted, hit->second.grid, key, hit->second.id);
    }
    RewriteOps ops;
    ScanCounts sc;
    int changed = -1;
    bool fromLayout = false;
    if (layoutOn && (layoutFirst || layout_fits(layout, src.size(), eye, toClipAt, fromSvAt, rectAt))) {
        const uint64_t l0 = rt::ticks();
        size_t rerun = 0;
        changed = scan_layout(layout, src, cbScratch, eye, toClipAt, fromSvAt, rectAt, ops.screens, sc, rt_prefilter(),
                              rerun, rt_layout_fast());
        if (changed >= 0) {
            fromLayout = true;
            if (layoutFirst) {
                ++rtw.layoutFirstHits;
                phase5_use(4);
            }
            ++rtw.layoutHits;
            rtw.layoutTicks += rt::ticks() - l0;
            rtw.layoutRerun += rerun;
            rtw.layoutFloats += src.size();
        } else {
            ++rtw.layoutFails;
            {  // "acc rt layout verify failures:" why, by size (the share of floats changed since its last scan)
                const size_t n = src.size();
                int reason = 0;
                if (layout.src.size() == n && layout.out.size() == n && layout.steps.size() == n && n) {
                    size_t diff = 0;
                    const uint32_t* a = reinterpret_cast<const uint32_t*>(src.data());
                    const uint32_t* b2 = reinterpret_cast<const uint32_t*>(layout.src.data());
                    for (size_t i = 0; i < n; ++i)
                        diff += a[i] != b2[i] ? 1 : 0;
                    reason = diff * 10 > n * 9 ? 3 : diff * 2 > n ? 2 : 1;
                }
                const size_t bytes = n * 4;
                int cls = 0;
                for (size_t lim = 256; cls < 7 && bytes > lim; lim *= 4)
                    ++cls;
                ++rtw.layoutFailBy[reason][cls];
            }
            cbScratch.assign(src.begin(), src.end());  // (untouched; as the full scan starts)
            rtw.layoutTicks += rt::ticks() - l0;
        }
    }
    layout.lastHit = fromLayout;
    cbPathNow = fromLayout ? kCbPathLayout : kCbPathFull;
    if (!fromLayout) {
        if (layoutFirst) {  // (the entry didn't hold: the key for the ops cache's entry made below, the scratch as before)
            key = key_of();
            ++rtw.layoutFirstFails;
        }
        ++windowRewriteMisses;
        ++totals.rewriteMisses;
        if (layoutOn)
            layout.steps.resize(src.size());
        changed = scan_floats(src, cbScratch, eye, toClipAt, fromSvAt, rectAt, ops.screens, sc, rt_prefilter(),
                              layoutOn ? layout.steps.data() : nullptr);
        if (layoutOn)
            layout_keep(layout, src, cbScratch, ops.screens, changed, eye, toClipAt, fromSvAt, rectAt);
        else
            layout.valid = false;
    }
    totals.screenRules += sc.screenRules;
    totals.cutRulesKept += sc.cutRulesKept;
    totals.cutBufferKept += sc.cutBufferKept;
    totals.cutPairsMapped += sc.cutPairsMapped;
    totals.roundPairsMapped += sc.roundPairsMapped;
    totals.cutUvRects += sc.cutUvRects;
    rtw.scanFloats += sc.floats;
    rtw.scanTested += sc.tested;
    // UE's light grid in it: the focus view's cells (after the value map, which leaves these integers alone).
    if (eye == 0 || eye == 1)
        cbGrids[eye][b] = LightGrid{};
    const bool gridPatched = patch_light_grid(src, cbScratch, eye, ops.grid);
    if (gridPatched) {
        drawGrid = ops.grid;
        if (eye == 0 || eye == 1)
            cbGrids[eye][b] = ops.grid;
        ++changed;
        static unsigned foundLogged = 0;
        if (foundLogged++ < 2)
            simqvfr::logf("acc api focus: eye %d: a light grid %ux%ux%u (cells of %u px) in a parameter buffer; the focus "
                          "view's %ux%u (cells of %u px)", eye, ops.grid.eye[0], ops.grid.eye[1], ops.grid.eye[2],
                          1u << ops.grid.shift, ops.grid.focus[0], ops.grid.focus[1], 1u << ops.grid.focusShift);
    }
    // UE's FVolumetricFogGlobalData in it (GridSizeInt, GridSize, GridZParams, SVPosToVolumeUV ...): its SVPosToVolumeUV
    // the focus view's (1 / its size: the twin volume over the focus view), set here rather than by the value map, whose
    // 1 / (froxels x 8) can equal 1 / the eye buffer's height (2026-11-26 dump 3812: 1/2920 both, the focus views got
    // 1/912, their buffer's, not 1/899).
    if (!cutPhase && fogGrid[0] && fogGrid[1] && focusW && focusH)
        for (size_t i = 0; i + 16 <= src.size(); i += 4) {
            uint32_t gi[3];
            std::memcpy(gi, &src[i], sizeof(gi));
            if (gi[0] != fogGrid[0] || gi[1] != fogGrid[1] || src[i + 4] != static_cast<float>(fogGrid[0]) ||
                src[i + 5] != static_cast<float>(fogGrid[1]))
                continue;
            const double ux = 1.0 / (8.0 * fogGrid[0]), uy = 1.0 / (8.0 * fogGrid[1]);
            if (std::fabs(src[i + 12] - ux) > 1e-6 * ux || std::fabs(src[i + 13] - uy) > 1e-6 * uy)
                continue;
            cbScratch[i + 12] = 1.0f / static_cast<float>(focusW);
            cbScratch[i + 13] = 1.0f / static_cast<float>(focusH);
            ++changed;
        }
    if (fromLayout) {  // (no ops cache entry: the next contents differ again)
        if (inBox) {
            apply_box_matrices(src.data(), cbScratch.data(), eye, toClipAt, fromSvAt);
            if (rectAt >= 0)
                set_rect_rule(src.data(), cbScratch.data(), rectAt);
            changed += 16;
        }
        windowRewriteMs += qpc_ms() - rewriteT0;
        t.rewritten = changed > 0;
        laps.lap(rtw.layoutLapTicks);
        const LightGrid grid = gridPatched ? ops.grid : LightGrid{};
        note_rewrite(b, eye);
        if (!t.rewritten)
            return keep(b, false, false, grid, 0, 0);
        ID3D11Buffer* out = pooled_cb(t, rewritten, b);
        return keep(out, false, true, grid, 0, 0);
    }
    // What it set, for the next buffer with this content (the screen rules' spans aside: they follow the box).
    {
        size_t span = 0;
        std::sort(ops.screens.begin(), ops.screens.end());
        for (size_t i = 0; i < cbScratch.size(); ++i) {
            while (span < ops.screens.size() && ops.screens[span] + 3 < i)
                ++span;
            if ((span < ops.screens.size() && i >= ops.screens[span] && i <= ops.screens[span] + 3) || in_box(i))
                continue;
            uint32_t a, b2;
            std::memcpy(&a, &cbScratch[i], 4);
            std::memcpy(&b2, &src[i], 4);
            if (a != b2)
                ops.sets.push_back({static_cast<uint32_t>(i), a});
        }
    }
    if (rewriteCache.size() > ops_bound()) {
        // acc_rt_cache_age: what wasn't used this frame or the last goes (all of it when that isn't enough); the ops of
        // a content are the same whenever worked out again (the key holds every input), so only time changes
        // (acc_rt_cache_size: 32768, else 8192)
        if (rt_age())
            rtw.opsEvicted += rt::evict_older(rewriteCache, now, 1, [](const RewriteOps& o) { return o.lastFrame; });
        if (!rt_age() || rewriteCache.size() > ops_bound() * 3 / 4) {
            rewriteCache.clear();
            ++rtw.opsCleared;
        }
    }
    const bool memoable = !inBox && (cutPhase || ops.screens.empty());
    const LightGrid memoGrid = gridPatched ? ops.grid : LightGrid{};
    ops.lastFrame = now;
    const uint64_t opsId = ops.id = ++rewriteIds;
    rewriteCache.emplace(key, std::move(ops));
    if (inBox) {
        apply_box_matrices(src.data(), cbScratch.data(), eye, toClipAt, fromSvAt);
        if (rectAt >= 0)
            set_rect_rule(src.data(), cbScratch.data(), rectAt);
        changed += 16;
    }
    windowRewriteMs += qpc_ms() - rewriteT0;
    t.rewritten = changed > 0;
    rtw.missBytes += src.size() * 4;
    laps.lap(rtw.missTicks);
    const bool wanted = t.rewritten;
    note_rewrite(b, eye);
    if (!t.rewritten)
        return keep(b, memoable, wanted, memoGrid, key, opsId);
    ID3D11Buffer* out = pooled_cb(t, rewritten, b);
    return keep(out, memoable, wanted, memoGrid, key, opsId);
}

// ---- "acc rt exact:" (round 5, acccpu2): the rewritten parameter buffers worked out again from nothing --------------
// On an exact frame (acc_rt_exact: every 300th, 150 after the gates'), each focus_cb answer (cut and focus views) is
// made again with no memo, no layout entry, no ops cache, no slot keep and no pool: the full scan, the light grid, the
// fog's UV and the box, into a fresh vector. A copy bound is read back from the GPU (one staging buffer, read two or
// more frames later without waiting) and compared byte for byte; the game's own buffer bound is compared with its
// contents as written. Differences are tallied by round 5's phase and by the path that made the answer.
int exact_rewrite(const std::vector<float>& src, std::vector<float>& out, int eye, int toClipAt, int fromSvAt, int rectAt) {
    out.assign(src.begin(), src.end());
    std::vector<uint32_t> screens;
    ScanCounts sc;
    int changed = scan_floats(src, out, eye, toClipAt, fromSvAt, rectAt, screens, sc, false, nullptr);
    LightGrid grid;
    if (patch_light_grid(src, out, eye, grid))
        ++changed;
    if (!cutPhase && fogGrid[0] && fogGrid[1] && focusW && focusH)  // (focus_cb's fog rule, as it is there)
        for (size_t i = 0; i + 16 <= src.size(); i += 4) {
            uint32_t gi[3];
            std::memcpy(gi, &src[i], sizeof(gi));
            if (gi[0] != fogGrid[0] || gi[1] != fogGrid[1] || src[i + 4] != static_cast<float>(fogGrid[0]) ||
                src[i + 5] != static_cast<float>(fogGrid[1]))
                continue;
            const double ux = 1.0 / (8.0 * fogGrid[0]), uy = 1.0 / (8.0 * fogGrid[1]);
            if (std::fabs(src[i + 12] - ux) > 1e-6 * ux || std::fabs(src[i + 13] - uy) > 1e-6 * uy)
                continue;
            out[i + 12] = 1.0f / static_cast<float>(focusW);
            out[i + 13] = 1.0f / static_cast<float>(focusH);
            ++changed;
        }
    if (toClipAt >= 0 || fromSvAt >= 0 || rectAt >= 0) {
        apply_box_matrices(src.data(), out.data(), eye, toClipAt, fromSvAt);
        if (rectAt >= 0)
            set_rect_rule(src.data(), out.data(), rectAt);
        changed += 16;
    }
    return changed;
}
struct RtExactTally {
    uint64_t frames = 0, compared = 0, differ = 0, gpu = 0, notRead = 0;
    uint64_t byPath[kCbPathCount] = {}, differByPath[kCbPathCount] = {}, refills = 0, refillDiffer = 0;
    uint64_t keepChecked = 0, keepDiffer = 0, noneChecked = 0, noneDiffer = 0;
};
RtExactTally rtExact[4];  // by round 5's phase, [3] outside the A/B
std::vector<std::string> rtExactFirst;  // the session's first 10 that differ
unsigned rtExactPrinted = 0;
// The kind of pass this focus_cb call is for (the per-eye redraw sets it; the cut's draws and dispatches: none)
int passKindNow = -1;
const char* const kPassKinds[6] = {"lights", "shadow masks", "reflections", "AO", "post", "other"};
std::string exact_where(int eye, int path, bool refill, unsigned bytes) {
    char t[200];
    std::snprintf(t, sizeof(t), "%s%s%s, eye %d, %u bytes, path %s%s", cutPhase ? "the cut" : "a focus view",
                  passKindNow >= 0 ? ", " : "", passKindNow >= 0 ? kPassKinds[passKindNow] : "", eye, bytes,
                  kCbPathNames[path], refill ? " (a refilled pool buffer)" : "");
    return t;
}
void exact_differ(int slot, int path, bool refill, const std::string& where, const float* want, const float* got, size_t n) {
    RtExactTally& x = rtExact[slot];
    ++x.differ;
    ++x.differByPath[path];
    x.refillDiffer += refill ? 1 : 0;
    if (rtExactFirst.size() >= 10)
        return;
    std::string floats;
    unsigned shown = 0, total = 0;
    for (size_t i = 0; i < n; ++i)
        if (std::memcmp(&want[i], &got[i], 4) != 0) {
            ++total;
            if (shown < 6) {
                char p[96];
                std::snprintf(p, sizeof(p), "%s[%zu] exact %.9g bound %.9g", shown ? ", " : "", i, want[i], got[i]);
                floats += p;
                ++shown;
            }
        }
    char head[64];
    std::snprintf(head, sizeof(head), " (%s): %u floats differ: ", rt::round5_phase_name(slot < 3 ? slot : 2), total);
    rtExactFirst.push_back(where + (slot < 3 ? head : std::string(" (outside the A/B): ") + std::to_string(total) +
                                                          " floats differ: ") +
                           floats);
}
struct ExactGpu {
    ComPtr<ID3D11Buffer> staging;
    struct Item {
        UINT offset = 0;
        std::vector<float> want;
        std::string where;
        int slot = 3, path = 0;
        bool refill = false;
    };
    std::vector<Item> items;
    UINT used = 0;
    uint64_t frame = ~0ull;
    bool waiting = false;  // copied, not read back yet
} exactGpu;
constexpr UINT kExactStagingBytes = 8u << 20;
void exact_check(ID3D11Buffer* b, ID3D11Buffer* out, int eye) {
    const auto s = shadows.find(b);
    if (s == shadows.end())
        return;
    const std::vector<float>& src = s->second.floats;
    const bool boxEye = eye == 0 || eye == 1;
    const int toClipAt = boxEye && drawBox.toClip == b ? drawBox.toClipAt : -1;
    const int fromSvAt = boxEye && drawBox.fromSv == b ? drawBox.fromSvAt : -1;
    const int rectAt = boxEye && drawBox.rect == b && drawBox.rectAt >= 0 && static_cast<size_t>(drawBox.rectAt) + 6 <= src.size()
                           ? drawBox.rectAt
                           : -1;
    std::vector<float> fresh;
    const bool want = exact_rewrite(src, fresh, eye, toClipAt, fromSvAt, rectAt) > 0;
    const int slot = rt5_slot();
    const int path = cbPathNow;
    RtExactTally& x = rtExact[slot];
    ++x.byPath[path];
    const bool refill = out != b && poolRefilled.count(out) != 0;
    x.refills += refill ? 1 : 0;
    const unsigned bytes = static_cast<unsigned>(src.size() * 4);
    const std::vector<float>& expect = want ? fresh : src;
    if (out == b) {  // the game's own buffer bound: its contents as written
        ++x.compared;
        if (std::memcmp(expect.data(), src.data(), bytes) != 0)
            exact_differ(slot, path, refill, exact_where(eye, path, refill, bytes) + " (bound as the game's; a rewrite was due)",
                         expect.data(), src.data(), src.size());
        return;
    }
    ExactGpu& g = exactGpu;
    if (g.waiting || g.used + ((bytes + 255) & ~255u) > kExactStagingBytes) {
        ++x.notRead;
        return;
    }
    if (!g.staging) {
        const D3D11_BUFFER_DESC sd = {kExactStagingBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (FAILED(device->CreateBuffer(&sd, nullptr, &g.staging))) {
            ++x.notRead;
            return;
        }
    }
    D3D11_BUFFER_DESC od{};
    out->GetDesc(&od);
    if (od.ByteWidth < bytes) {  // (a copy of another size bound: differs whatever its contents)
        ++x.compared;
        exact_differ(slot, path, refill, exact_where(eye, path, refill, bytes) + " (the copy bound is " +
                                             std::to_string(od.ByteWidth) + " bytes)", expect.data(), src.data(), src.size());
        return;
    }
    hooks::Bypass through;
    const D3D11_BOX box = {0, 0, 0, bytes, 1, 1};
    context1->CopySubresourceRegion(g.staging.Get(), 0, g.used, 0, 0, out, 0, &box);
    ExactGpu::Item it;
    it.offset = g.used;
    it.want = expect;
    it.where = exact_where(eye, path, refill, bytes);
    it.slot = slot;
    it.path = path;
    it.refill = refill;
    g.items.push_back(std::move(it));
    g.used += (bytes + 255) & ~255u;
    g.frame = frame.load(std::memory_order_relaxed);
}
// At each frame's end: an exact frame's copies read back once the GPU has them (without waiting; 30 frames at most)
void exact_read_back() {
    ExactGpu& g = exactGpu;
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (!g.waiting) {  // (called at the frame's end: an exact frame's copies are all made)
        if (!g.items.empty()) {
            g.waiting = true;
            g.frame = now;
        }
        return;
    }
    if (now < g.frame + 2)
        return;
    hooks::Bypass through;
    D3D11_MAPPED_SUBRESOURCE m{};
    const HRESULT hr = context1->Map(g.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING && now < g.frame + 30)
        return;
    for (const ExactGpu::Item& it : g.items) {
        RtExactTally& x = rtExact[it.slot];
        if (FAILED(hr)) {
            ++x.notRead;
            continue;
        }
        ++x.compared;
        ++x.gpu;
        const float* got = reinterpret_cast<const float*>(static_cast<const uint8_t*>(m.pData) + it.offset);
        if (std::memcmp(got, it.want.data(), it.want.size() * 4) != 0)
            exact_differ(it.slot, it.path, it.refill, it.where, it.want.data(), got, it.want.size());
    }
    if (SUCCEEDED(hr))
        context1->Unmap(g.staging.Get(), 0);
    g.items.clear();
    g.used = 0;
    g.waiting = false;
}
ID3D11Buffer* focus_cb(ID3D11Buffer* b, bool& rewritten, int eye, bool eyeLayout = false, bool eyeParameters = false) {
    ID3D11Buffer* out = focus_cb_fast(b, rewritten, eye, eyeLayout, eyeParameters);
    ++rtw.cbByPath[cbPathNow];
    if (exactFrameNow && b && cbPathNow != kCbPathNone)
        exact_check(b, out ? out : b, eye);
    return out;
}

// The eye whose rectangle (full or half size) `vp` is, or -1.
// A size halved `level` times as UE halves its (each time rounded up).
double halved(double v, int level) {
    for (int k = 0; k < level; ++k)
        v = std::ceil(v / 2);
    return v;
}

// The eye whose rectangle `vp` is at full size or halved `level` times (1 to 3), or -1.
int eye_of_viewport_level(const D3D11_VIEWPORT& vp, int& level) {
    level = 0;
    if (std::fabs(vp.TopLeftY) > 0.5f)
        return -1;
    for (int e = 0; e < 2; ++e) {
        const EyeFocus& ef = eyes[e];
        if (!ef.valid)
            continue;
        for (int k = 0; k <= 3; ++k) {
            // The right eye at its View's place, or (periphery DLAA: ACC's output-pair targets) right after the left.
            // (acc_tone_no_gap_target: the same without periphery DLAA, ACC's final image at two eyes' width)
            const bool at = std::fabs(vp.TopLeftX - halved(ef.eyeRectMin[0], k)) < 0.5f ||
                            (e == 1 && (acc_output_eye_size() || fixToneNoGap.load(std::memory_order_relaxed)) &&
                             std::fabs(vp.TopLeftX - halved(ef.eyeSize[0], k)) < 0.5f);
            if (at && std::fabs(vp.Width - halved(ef.eyeSize[0], k)) < 0.5f && std::fabs(vp.Height - halved(ef.eyeSize[1], k)) < 0.5f) {
                level = k;
                return e;
            }
        }
    }
    return -1;
}

int eye_of_viewport(const D3D11_VIEWPORT& vp, bool& half) {
    int level = 0;
    const int e = eye_of_viewport_level(vp, level);
    half = level > 0;
    return e;
}

float map_pixel(float v) {
    double m;
    return v == 0 ? 0.0f : map_value(valueMap.pixels, v, m, 1e-6) ? static_cast<float>(m) : -1.0f;
}

// Stage constant buffers swapped for their focus versions; counts the rewritten parameter buffers.
int focus_cbs(ID3D11Buffer* const (&in)[kSlots], ID3D11Buffer* (&out)[kSlots], int eye, bool eyeLayout = false,
              bool eyeParameters = false) {
    int rewritten = 0;
    for (int i = 0; i < kSlots; ++i) {
        bool r = false;
        out[i] = focus_cb(in[i], r, eye, eyeLayout, eyeParameters);
        rewritten += r ? 1 : 0;
    }
    return rewritten;
}

void release_buffers(ID3D11Buffer* const* b, int n) {
    for (int i = 0; i < n; ++i)
        if (b[i])
            b[i]->Release();
}

// On a gate frame: an eye-size target (other than scene colour, the light gate's) a per-eye pass drawn again wrote.
void note_stage_target(ID3D11View* game, ID3D11View* twin, const char* kind, UINT a, UINT b) {
    if (!fs.gateDue || fs.lightDone || !game || !twin)
        return;
    ComPtr<ID3D11Resource> gr, tr;
    game->GetResource(&gr);
    twin->GetResource(&tr);
    ComPtr<ID3D11Texture2D> gt, tt;
    if (!gr || !tr || FAILED(gr.As(&gt)) || FAILED(tr.As(&tt)))
        return;
    D3D11_TEXTURE2D_DESC d{};
    gt->GetDesc(&d);
    if (*size_class(d.Width, d.Height) != 'E' || gt == eyeTargets[0])
        return;
    auto it = std::find_if(stageTargets.begin(), stageTargets.end(), [&](const StageTarget& s) { return s.eye == gt; });
    if (it == stageTargets.end()) {
        if (stageTargets.size() >= 12)
            return;
        stageTargets.push_back({gt, tt});
        it = std::prev(stageTargets.end());
    }
    it->twin = tt;
    ++it->writes;
    std::snprintf(it->last, sizeof(it->last), "%s %u %u", kind, a, b);
}

// A tracing pass's image for eye `e`'s focus view (config.traceUpscale): the eye's own, just drawn into `game`, resampled
// smoothly into the focus view's region of `twin` through the two views' tangents. False: not done (the pass is then
// drawn again as before).
simqvfr::D3D11ViewResample traceResample;
bool traceResampleTried = false;
unsigned traceResampleLogged = 0, aoResampleLogged = 0, traceComputeLogged = 0;

std::unordered_set<ID3D11Resource*> tracedTextures;  // the game's tracing targets resampled this frame (compared only)

// The eye's image of a screen-space effect into its focus view's, by depth: the eye is the low-resolution periphery, so
// its image laid smoothly over a focus view several times denser has edges an eye texel wide that sit beside the focus
// view's own sharp edges (AO: an outline of a beam next to the beam, moving as the eye's texel grid moves over it).
// Here each focus pixel takes the four eye texels around it weighted by bilinear weight and by how close each one's
// depth is to the focus pixel's own, so an effect stays on the surface it belongs to.
ComPtr<ID3D11ComputeShader> depthResampleCs;
ComPtr<ID3D11Buffer> depthResampleParams;
bool depthResampleTried = false;
struct DepthResampleView {
    ComPtr<ID3D11Texture2D> texture;  // held: the key stays this texture's
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
};
std::unordered_map<ID3D11Texture2D*, DepthResampleView> depthResampleViews;
void clear_resample_views() { depthResampleViews.clear(); }

DepthResampleView* depth_resample_view(ID3D11Texture2D* t, bool write) {
    if (depthResampleViews.size() > 48)
        depthResampleViews.clear();
    DepthResampleView& v = depthResampleViews[t];
    if (v.texture.Get() != t)
        v = DepthResampleView{};
    v.texture = t;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    if (d.SampleDesc.Count != 1)
        return nullptr;
    if (write && !v.uav) {
        if (!(d.BindFlags & D3D11_BIND_UNORDERED_ACCESS) || FAILED(device->CreateUnorderedAccessView(t, nullptr, &v.uav)))
            return nullptr;
    }
    if (!write && !v.srv) {
        if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE))
            return nullptr;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        const DXGI_FORMAT depthFormat = depth_srv_format(d.Format);
        sd.Format = depthFormat != DXGI_FORMAT_UNKNOWN ? depthFormat : d.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(t, &sd, &v.srv)))
            return nullptr;
    }
    return &v;
}

// The hybrid reflection image's grain: eye `e`'s focus region of `from` blurred into `to`, across then down, each texel
// weighted by a Gaussian and by how far its depth lies off the plane through the centre texel (device depth, near /
// distance, is linear across the screen on a flat surface). False: not done (the caller copies).
ComPtr<ID3D11ComputeShader> reflectionBlurCs;
ComPtr<ID3D11Buffer> reflectionBlurParams;
ComPtr<ID3D11Texture2D> reflectionBlurScratch;
bool reflectionBlurTried = false;

DepthResampleView* depth_resample_view(ID3D11Texture2D* t, bool write);

bool blur_reflections(int e, ID3D11Texture2D* from, ID3D11Texture2D* to) {
    if (!config.reflectionBlur || !twinDepth || (e != 0 && e != 1) || from == to)
        return false;
    if (!reflectionBlurTried) {
        reflectionBlurTried = true;
        static const char kCs[] = R"(
Texture2D<float4> Source : register(t0);
Texture2D<float> Depth : register(t1);
RWTexture2D<float4> Target : register(u0);
cbuffer P : register(b0) { int4 Rect; int4 Step; };  // x0, y0, width, height; step x, step y, radius
float depth_at(int2 p) { return Depth.Load(int3(clamp(p, Rect.xy, Rect.xy + Rect.zw - 1), 0)); }
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if ((int)id.x >= Rect.z || (int)id.y >= Rect.w)
        return;
    int2 p = Rect.xy + (int2)id.xy;
    float own = depth_at(p);
    float ahead = depth_at(p + Step.xy) - own, behind = own - depth_at(p - Step.xy);
    float slope = abs(ahead) < abs(behind) ? ahead : behind;  // the side that stays on the surface
    float allowed = 0.01 * own + 1e-7;
    float sigma = max(1.0, Step.z * 0.5);
    float4 sum = 0;
    float weights = 0;
    for (int i = -Step.z; i <= Step.z; ++i) {
        int2 q = clamp(p + Step.xy * i, Rect.xy, Rect.xy + Rect.zw - 1);
        float off = (Depth.Load(int3(q, 0)) - (own + slope * i)) / allowed;
        float w = exp(-0.5 * (i * i) / (sigma * sigma)) * exp(-0.5 * off * off);
        sum += Source.Load(int3(q, 0)) * w;
        weights += w;
    }
    Target[p] = weights > 1e-6 ? sum / weights : Source.Load(int3(p, 0));
}
)";
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC pd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_reflection_blur", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &reflectionBlurCs)) ||
            FAILED(device->CreateBuffer(&pd, nullptr, &reflectionBlurParams))) {
            reflectionBlurCs.Reset();
            simqvfr::log_line("acc api focus: the reflections' blur couldn't be made: the hybrid image is used as traced");
        }
    }
    if (!reflectionBlurCs)
        return false;
    D3D11_TEXTURE2D_DESC td{}, sd{};
    to->GetDesc(&td);
    if (td.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && td.Format != DXGI_FORMAT_R11G11B10_FLOAT)
        return false;
    if (reflectionBlurScratch)
        reflectionBlurScratch->GetDesc(&sd);
    if (!reflectionBlurScratch || sd.Width != td.Width || sd.Height != td.Height || sd.Format != td.Format) {
        D3D11_TEXTURE2D_DESC nd = td;
        nd.MipLevels = nd.ArraySize = 1;
        nd.Usage = D3D11_USAGE_DEFAULT;
        nd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        nd.CPUAccessFlags = nd.MiscFlags = 0;
        reflectionBlurScratch.Reset();
        if (FAILED(device->CreateTexture2D(&nd, nullptr, &reflectionBlurScratch)))
            return false;
    }
    ID3D11Texture2D* const blurMid = reflectionBlurScratch.Get();
    if (!depth_resample_view(from, false) || !depth_resample_view(twinDepth.Get(), false) || !depth_resample_view(blurMid, false) ||
        !depth_resample_view(blurMid, true) || !depth_resample_view(to, true))
        return false;
    ID3D11ShaderResourceView* const source = depthResampleViews[from].srv.Get();
    ID3D11ShaderResourceView* const depth = depthResampleViews[twinDepth.Get()].srv.Get();
    ID3D11ShaderResourceView* const mid = depthResampleViews[blurMid].srv.Get();
    ID3D11UnorderedAccessView* const midOut = depthResampleViews[blurMid].uav.Get();
    ID3D11UnorderedAccessView* const out = depthResampleViews[to].uav.Get();
    if (!source || !depth || !mid || !midOut || !out)
        return false;
    simqvfr::StateGuard guard(context1.Get());  // the game's state back, its targets and compute outputs included
    ID3D11UnorderedAccessView* none[8] = {};
    ID3D11ShaderResourceView* noIn[2] = {};
    ID3D11Buffer* cb = reflectionBlurParams.Get();
    context1->OMSetRenderTargets(0, nullptr, nullptr);
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShader(reflectionBlurCs.Get(), nullptr, 0);
    context1->CSSetConstantBuffers(0, 1, &cb);
    const UINT gx = (static_cast<UINT>(focusW) + 7) / 8, gy = (static_cast<UINT>(focusH) + 7) / 8;
    const int radius = static_cast<int>(std::min(config.reflectionBlur, 16u));
    for (int pass = 0; pass < 2; ++pass) {
        const int prm[8] = {focus_x0(e), 0, focusW, focusH, pass == 0 ? 1 : 0, pass == 0 ? 0 : 1, radius, 0};
        context1->UpdateSubresource(reflectionBlurParams.Get(), 0, nullptr, prm, 0, 0);
        ID3D11ShaderResourceView* in[2] = {pass == 0 ? source : mid, depth};
        ID3D11UnorderedAccessView* target = pass == 0 ? midOut : out;
        context1->CSSetShaderResources(0, 2, noIn);
        context1->CSSetUnorderedAccessViews(0, 1, none, nullptr);
        context1->CSSetShaderResources(0, 2, in);
        context1->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
        context1->Dispatch(gx, gy, 1);
    }
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShaderResources(0, 2, noIn);
    ++totals.reflectionBlurs;
    return true;
}

// Eye `e`'s region of `game` into its focus view's region of `twin`, by depth. False: not done (no depth this frame, a
// texture that can't be read or written this way): the caller resamples plainly.
bool depth_resample(int e, ID3D11Texture2D* game, ID3D11Texture2D* twin) {
    if (!config.upscaleByDepth || !eyeDepth || !twinDepth || (e != 0 && e != 1) || game == eyeDepth.Get())
        return false;
    if (!depthResampleTried) {
        depthResampleTried = true;
        static const char kCs[] = R"(
Texture2D<float4> Source : register(t0);
Texture2D<float> EyeDepth : register(t1);
Texture2D<float> FocusDepth : register(t2);
RWTexture2D<float4> Target : register(u0);
cbuffer P : register(b0) { float4 Map; float4 EyeRect; float4 FocusRect; };  // eye UV = focus UV x Map.xy + Map.zw
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)FocusRect.z || id.y >= (uint)FocusRect.w)
        return;
    float2 uv = (float2(id.xy) + 0.5) / FocusRect.zw;
    float2 at = (uv * Map.xy + Map.zw) * EyeRect.zw - 0.5;  // in eye texels, centres on whole numbers
    float2 f = frac(at);
    int2 base = (int2)floor(at);
    int2 focusTexel = (int2)FocusRect.xy + (int2)id.xy;
    float own = FocusDepth.Load(int3(focusTexel, 0));
    float4 sum = 0, plain = 0;
    float weights = 0;
    for (int i = 0; i < 4; ++i) {
        int2 o = int2(i & 1, i >> 1);
        int2 q = clamp(base + o, int2(0, 0), (int2)EyeRect.zw - 1) + (int2)EyeRect.xy;
        float bilinear = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y);
        float theirs = EyeDepth.Load(int3(q, 0));
        float apart = abs(theirs - own) / max(max(theirs, own), 1e-9);  // device depth is near / distance: relative
        float w = bilinear / (0.01 + apart);
        float4 c = Source.Load(int3(q, 0));
        sum += c * w;
        plain += c * bilinear;
        weights += w;
    }
    Target[focusTexel] = weights > 1e-6 ? sum / weights : plain;
}
)";
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC pd = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_depth_resample", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &depthResampleCs)) ||
            FAILED(device->CreateBuffer(&pd, nullptr, &depthResampleParams))) {
            depthResampleCs.Reset();
            simqvfr::log_line("acc api focus: the resample by depth couldn't be made: the plain one is used");
        }
    }
    if (!depthResampleCs)
        return false;
    D3D11_TEXTURE2D_DESC gd{};
    game->GetDesc(&gd);
    switch (gd.Format) {  // formats read and written as they are
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R8G8B8A8_UNORM: break;
        default: return false;
    }
    // Views of the depths first: the map's entries don't move while no other is added (all four exist after the first).
    if (!depth_resample_view(game, false) || !depth_resample_view(eyeDepth.Get(), false) ||
        !depth_resample_view(twinDepth.Get(), false) || !depth_resample_view(twin, true))
        return false;
    ID3D11ShaderResourceView* in[3] = {depthResampleViews[game].srv.Get(), depthResampleViews[eyeDepth.Get()].srv.Get(),
                                       depthResampleViews[twinDepth.Get()].srv.Get()};
    ID3D11UnorderedAccessView* out = depthResampleViews[twin].uav.Get();
    if (!in[0] || !in[1] || !in[2] || !out)
        return false;
    double sx, sy, bx, by;
    focus_to_eye_uv(e, sx, sy, bx, by);
    float dmin[2], dsize[2];
    drawn_eye(e, dmin, dsize);  // (R2's cut: the eye's corner)
    const float prm[12] = {static_cast<float>(sx), static_cast<float>(sy), static_cast<float>(bx), static_cast<float>(by),
                           dmin[0], dmin[1], dsize[0], dsize[1],
                           static_cast<float>(focus_x0(e)), 0, static_cast<float>(focusW), static_cast<float>(focusH)};
    context1->UpdateSubresource(depthResampleParams.Get(), 0, nullptr, prm, 0, 0);
    simqvfr::StateGuard guard(context1.Get());  // the game's state back, its targets and compute outputs included
    ID3D11UnorderedAccessView* none[8] = {};
    ID3D11ShaderResourceView* noIn[3] = {};
    ID3D11Buffer* cb = depthResampleParams.Get();
    context1->OMSetRenderTargets(0, nullptr, nullptr);  // the game's image is bound for writing: read as unbound otherwise
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShader(depthResampleCs.Get(), nullptr, 0);
    context1->CSSetConstantBuffers(0, 1, &cb);
    context1->CSSetShaderResources(0, 3, in);
    context1->CSSetUnorderedAccessViews(0, 1, &out, nullptr);
    context1->Dispatch((static_cast<UINT>(focusW) + 7) / 8, (static_cast<UINT>(focusH) + 7) / 8, 1);
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShaderResources(0, 3, noIn);
    ++totals.depthResamples;
    return true;
}

// Eye `e`'s region of the game's targets, its focus view's of the twins, and the two views' tangents.
bool trace_mapping(int e, simqvfr::ViewMapping& m, simqvfr::ViewRegion& src, simqvfr::ViewRegion& dst) {
    if (!traceResampleTried) {
        traceResampleTried = true;
        if (!traceResample.initialize(device.Get()))
            simqvfr::log_line("acc api focus: the reflection resample couldn't be made: tracing passes drawn again as before");
    }
    if (!traceResample.ready())
        return false;
    const EyeFocus& ef = eyes[e];
    const simqvfr::ClipRemap& r = ef.now;
    const double xx = ef.proj[0], yy = ef.proj[5], zx = ef.proj[8], zy = ef.proj[9];
    if (!(xx > 0) || !(yy > 0) || !(r.a > 0) || !(r.c > 0))
        return false;
    m = simqvfr::ViewMapping{};
    const double eyeNdc[4] = {-1, 1, 1, -1};  // left, right, up, down
    for (int i = 0; i < 4; ++i) {
        const bool x = i < 2;
        m.eyeTan[i] = static_cast<float>(x ? (eyeNdc[i] - zx) / xx : (eyeNdc[i] - zy) / yy);
        m.focusTan[i] = static_cast<float>(x ? ((eyeNdc[i] - r.b) / r.a - zx) / xx : ((eyeNdc[i] - r.d) / r.c - zy) / yy);
    }
    m.rotation[0] = m.rotation[4] = m.rotation[8] = 1;
    float dmin[2], dsize[2];
    drawn_eye(e, dmin, dsize);  // (R2's cut: the eye's corner)
    src = {static_cast<int>(dmin[0]), static_cast<int>(dmin[1]), static_cast<int>(dsize[0]), static_cast<int>(dsize[1])};
    dst = {focus_x0(e), 0, focusW, focusH};
    return true;
}

// A compute pass fed by a tracing pass's image (UE's reflection filter over time: 2026-11-23 19:21 dumps, a hard-edged
// block and streaks in the focus view's output alone, 80% of points agreeing): its outputs for eye `e`'s focus view
// are the eye's own too, resampled. False: not done (dispatched again as before).
// A filter pass fed by the reflections whose output is resampled after ACC's dispatch (on_dispatch_after_cut).
struct PendingFilter {
    bool active = false;
    int e = -1;
    UINT x = 0, y = 0;
    ComPtr<ID3D11UnorderedAccessView> game[8], twin[8];
    ComPtr<ID3D11Texture2D> unfiltered;
} pendingFilter;
unsigned long long pendingFilterFailed = 0;
bool trace_mapping(int e, simqvfr::ViewMapping& m, simqvfr::ViewRegion& src, simqvfr::ViewRegion& dst);
bool trace_ready_for(int e) {
    simqvfr::ViewMapping m{};
    simqvfr::ViewRegion src, dst;
    return traceResample.ready() && trace_mapping(e, m, src, dst);
}
bool resample_traced_compute(int e, ID3D11UnorderedAccessView* const* game, ID3D11UnorderedAccessView* const* twin, int n,
                             ID3D11Texture2D* unfiltered) {
    simqvfr::ViewMapping m{};
    simqvfr::ViewRegion src, dst;
    if (!trace_mapping(e, m, src, dst))
        return false;
    int done = 0;
    for (int i = 0; i < n; ++i) {
        if (!game[i])
            continue;
        ComPtr<ID3D11Resource> gr, tr;
        game[i]->GetResource(&gr);
        if (twin[i])
            twin[i]->GetResource(&tr);
        ComPtr<ID3D11Texture2D> gt, tt;
        if (!gr || !tr || FAILED(gr.As(&gt)) || FAILED(tr.As(&tt)))
            return false;
        D3D11_TEXTURE2D_DESC gd{};
        gt->GetDesc(&gd);
        if (*size_class(gd.Width, gd.Height) != 'E' || !(gd.BindFlags & D3D11_BIND_SHADER_RESOURCE) || gd.SampleDesc.Count != 1 ||
            gt == eyeTargets[0])
            return false;
        // The eye's filtered image, or (config.filterFromTrace) the tracing pass's own image of this frame, when it is of
        // the same format: the filter keeps a history, and what a history holds trails behind a moving head.
        if (config.traceHybrid && unfiltered) {
            const auto traceTwin = twinTextures.find(unfiltered);
            D3D11_TEXTURE2D_DESC a{}, b{};
            if (traceTwin != twinTextures.end() && traceTwin->second.texture) {
                traceTwin->second.texture->GetDesc(&a);
                tt->GetDesc(&b);
                if (a.Format == b.Format && a.Width == b.Width && a.Height == b.Height && traceTwin->second.texture != tt) {
                    const D3D11_BOX region = {static_cast<UINT>(focus_x0(e)), 0, 0, static_cast<UINT>(focus_x0(e) + focusW),
                                              static_cast<UINT>(focusH), 1};
                    if (!blur_reflections(e, traceTwin->second.texture.Get(), tt.Get())) {
                        simqvfr::copy_region(context1, tt.Get(), 0, region.left, 0, 0, traceTwin->second.texture.Get(), 0, &region, "api_focus.cpp:5198");
                        ++totals.filterCopies;
                    }
                    ++done;
                    continue;
                }
            }
        }
        ID3D11Texture2D* from = gt.Get();
        if (config.filterFromTrace && unfiltered) {
            D3D11_TEXTURE2D_DESC ud{};
            unfiltered->GetDesc(&ud);
            if (ud.Format == gd.Format && ud.Width == gd.Width && ud.Height == gd.Height) {
                from = unfiltered;
                ++totals.filterFromTrace;
            }
        }
        if (!depth_resample(e, from, tt.Get()) && !traceResample.resample(from, src, tt.Get(), dst, m))
            return false;
        ++done;
    }
    totals.traceComputeResamples += done ? 1 : 0;
    return done > 0;
}

bool resample_trace(int e, ID3D11RenderTargetView* game, ID3D11RenderTargetView* twin, bool ambient = false) {
    ComPtr<ID3D11Resource> gr, tr;
    game->GetResource(&gr);
    twin->GetResource(&tr);
    ComPtr<ID3D11Texture2D> gt, tt;
    if (!gr || !tr || FAILED(gr.As(&gt)) || FAILED(tr.As(&tt)))
        return false;
    D3D11_TEXTURE2D_DESC gd{};
    gt->GetDesc(&gd);
    if (!(gd.BindFlags & D3D11_BIND_SHADER_RESOURCE) || gd.SampleDesc.Count != 1)
        return false;
    simqvfr::ViewMapping m{};
    simqvfr::ViewRegion src, dst;
    if (!trace_mapping(e, m, src, dst) ||
        (!depth_resample(e, gt.Get(), tt.Get()) && !traceResample.resample_target(gt.Get(), src, tt.Get(), dst, m)))
        return false;
    if (ambient) {
        ++totals.aoResamples;
        if (aoResampleLogged < 2) {
            ++aoResampleLogged;
            simqvfr::logf("acc api focus: eye %d: the ambient occlusion pass not drawn again: the eye's image %dx%d resampled "
                          "into the focus view's %dx%d", e, src.width, src.height, dst.width, dst.height);
        }
        return true;
    }
    tracedTextures.insert(gr.Get());
    ++totals.traceResamples;
    if (traceResampleLogged < 2) {
        ++traceResampleLogged;
        simqvfr::logf("acc api focus: eye %d: a tracing pass (reflections) not traced again: the eye's image %dx%d resampled "
                      "into the focus view's %dx%d (tangents %.4f..%.4f x %.4f..%.4f of the eye's %.4f..%.4f x %.4f..%.4f)",
                      e, src.width, src.height, dst.width, dst.height, m.focusTan[0], m.focusTan[1], m.focusTan[3],
                      m.focusTan[2], m.eyeTan[0], m.eyeTan[1], m.eyeTan[3], m.eyeTan[2]);
    }
    return true;
}

// Colour x coverage over what is there: source + destination x (1 - source alpha).
ComPtr<ID3D11BlendState> overBlend;
ID3D11BlendState* over_blend() {
    if (!overBlend) {
        D3D11_BLEND_DESC d{};
        d.RenderTarget[0].BlendEnable = TRUE;
        d.RenderTarget[0].SrcBlend = d.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        d.RenderTarget[0].DestBlend = d.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        d.RenderTarget[0].BlendOp = d.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        d.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&d, &overBlend)))
            return nullptr;
    }
    return overBlend.Get();
}

// Eye `e`'s half-size bloom image (`game`, a float image half the eye pair's size) into its focus view's half-size
// region of the twin, smoothly. Other inputs are left alone.
unsigned bloomLogged = 0;
void resample_bloom(int e, ID3D11ShaderResourceView* game, ID3D11ShaderResourceView* twin) {
    ComPtr<ID3D11Resource> gr, tr;
    game->GetResource(&gr);
    twin->GetResource(&tr);
    ComPtr<ID3D11Texture2D> gt, tt;
    if (!gr || !tr || FAILED(gr.As(&gt)) || FAILED(tr.As(&tt)))
        return;
    D3D11_TEXTURE2D_DESC gd{}, td{};
    gt->GetDesc(&gd);
    tt->GetDesc(&td);
    if (*size_class(gd.Width, gd.Height) != 'H' || gd.Format != DXGI_FORMAT_R11G11B10_FLOAT || gd.SampleDesc.Count != 1 ||
        !(td.BindFlags & D3D11_BIND_RENDER_TARGET))
        return;
    simqvfr::ViewMapping m{};
    simqvfr::ViewRegion src, dst;
    if (!trace_mapping(e, m, src, dst))
        return;
    const EyeFocus& ef = eyes[e];
    // At periphery DLAA ACC's post chain works per eye in textures of its own, the right eye's at the corner too
    // (2026-11-24 12:36 dump: the right eye's bloom at 0 of its 1560x626 texture, and its tone pass reading the twin's
    // left slot): then the right eye's bloom is read and written at the corner.
    // Told apart by the textures themselves (with or without ACC's DLSS): the right eye's bloom in another texture than
    // the left's this frame is at its corner (DLSS off 12:40: the extra lights back in the right eye).
    static ID3D11Resource* leftBloom = nullptr;
    static uint64_t leftBloomFrame = ~0ull;
    if (e == 0) {
        leftBloom = gr.Get();
        leftBloomFrame = fs.frame;
    }
    // With ACC's DLSS on, the right eye's bloom reuses the left's pooled texture, at its corner as well (bb2d0cd held, and
    // baefe7e's texture test alone lost it, 12:49): per-eye DLSS outputs say the same.
    PeripheryDlaaEval two[2];
    periphery_dlaa_last_two(two);
    const bool perEyeDlss = acc_output_eye_size() && accDlssRunning && two[0].sequence && two[0].output != two[1].output;
    const bool corner = e == 1 && (perEyeDlss || (leftBloomFrame == fs.frame && leftBloom && leftBloom != gr.Get()));
    src = {corner ? 0 : static_cast<int>(halved(ef.eyeRectMin[0], 1)), 0, static_cast<int>(halved(ef.eyeSize[0], 1)),
           static_cast<int>(halved(ef.eyeSize[1], 1))};
    dst = {corner ? 0 : static_cast<int>(halved(focus_x0(e), 1)), 0, static_cast<int>(halved(focusW, 1)),
           static_cast<int>(halved(focusH, 1))};
    if (!traceResample.resample_target(gt.Get(), src, tt.Get(), dst, m))
        return;
    ++totals.bloomResamples;
    if (bloomLogged < 2) {
        ++bloomLogged;
        simqvfr::logf("acc api focus: eye %d: the tone mapping pass's bloom for the focus view from the eye's bloom image "
                      "(%dx%d at %d of a %ux%u texture) resampled into %dx%d", e, src.width, src.height, src.x, gd.Width, gd.Height,
                      dst.width, dst.height);
    }
}

// A per-eye draw (not two-eye) at an eye's rectangle into targets of the eye pair's or half size: drawn again for that
// eye's focus view. True: drawn again.
bool reissue_eye_draw(ID3D11DeviceContext* context, const hooks::DrawCall& call, ID3D11RenderTargetView* const* rtvs,
                      int rtTop, ID3D11DepthStencilView* dsv) {
    ObserverClock clock(windowEyeCpuMs);
    simqvfr::gpu_marks::mark(context, "before our eye draw (frame's eye draws)", fs.eyeDraws);
    // After the base pass started: UE's occlusion boxes (per-eye depth-only draws before it) stay the eye's alone.
    if (!config.eyePasses || !focusW || !eyes[0].valid || !eyes[1].valid || fs.base == 0)
        return false;
    D3D11_VIEWPORT oldVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&nVp, oldVp);
    int level = 0;
    const int e = nVp >= 1 ? eye_of_viewport_level(oldVp[0], level) : -1;
    const bool half = level > 0;
    if (e < 0 || (rtTop == 0 && !dsv))
        return false;
    // "acc rt per-eye redraw:" this redraw's pieces (ticks into rtw.eye*), its kind once known
    const uint64_t redraw0 = rt::ticks();
    rt::Laps el;
    struct KindNow {  // (passKindNow: "acc rt exact:" names the kind of a buffer that differs)
        ~KindNow() { passKindNow = -1; }
    } kindNow;
    flush_batch(4);
    el.lap(rtw.eyeFlush);
    mapEye = e;  // (the room: its post geometry after its DLSS)
    build_value_map();
    el.lap(rtw.eyeMap);
    ID3D11RenderTargetView* rtvTwin[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    for (int i = 0; i < rtTop; ++i)
        if (rtvs[i] && !(rtvTwin[i] = twin_rtv(rtvs[i]))) {
            ++windowEyeSkipped;
            focus_trace::skip(focus_trace::kSkipEye);
            if (focus_trace::on)
                focus_trace::no_twin("eye pass", rtvs[i]);
            return false;
        }
    ID3D11DepthStencilView* dsvTwin = dsv ? twin_dsv(dsv) : nullptr;
    if (dsv && !dsvTwin) {
        ++windowEyeSkipped;
        focus_trace::skip(focus_trace::kSkipEye);
        return false;
    }
    el.lap(rtw.eyeTwins);
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    UINT vsFirst[kSlots] = {}, vsNum[kSlots] = {}, psFirst[kSlots] = {}, psNum[kSlots] = {};
    context1->VSGetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
    context1->PSGetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
    ID3D11Buffer* vsF[kSlots], * psF[kSlots];
    // A mask pass: geometry on the eye depth into one 8-bit target of the eye pair's size (UE's shadow projection into
    // its light attenuation target; scene colour is 16-bit float). Its pixel shader works from SV_Position with the
    // eye's screen-to-shadow matrix: it gets the eye's View laid out around the focus view (eye_layout_view).
    // The recognisers below decide by pass_classify.h from target 0's format (read once here).
    D3D11_RENDER_TARGET_VIEW_DESC rt0Desc{};
    if (rtvs[0])
        rtvs[0]->GetDesc(&rt0Desc);
    const int rt0Format = static_cast<int>(rt0Desc.Format);
    const pc::Verdict maskVerdict = pc::mask({config.maskEyeLayout, dsv != nullptr, rtTop, rtvs[0] != nullptr, half, rt0Format}, focus_trace::on);
    const bool mask = maskVerdict.yes;
    if (focus_trace::on)
        focus_trace::near_miss("mask", maskVerdict);
    totals.maskDraws += mask ? 1 : 0;
    if (mask) {
        ComPtr<ID3D11Resource> mr;
        rtvs[0]->GetResource(&mr);
        if (maskTexturesFrame != fs.frame) {
            maskTexturesFrame = fs.frame;
            maskTextures.clear();
        }
        maskTextures.insert(mr.Get());
    }
    ID3D11ShaderResourceView* srvs[kSrvSlots] = {};
    ID3D11ShaderResourceView* srvTwin[kSrvSlots] = {};
    context->PSGetShaderResources(0, kSrvSlots, srvs);
    // A pass tracing through the eye's screen (UE's screen-space reflections: it reads the eye's HZB and the previous
    // frame's upscaled colour, a texture taller than the eye targets). Traced inside the focus view alone, a ray that
    // leaves the box finds nothing and the reflection is lost (2026-11-15 13:20, the garage: the focus views'
    // reflections 30% weaker than the eyes', scene colour 3% darker). So its pixel shader works in the EYE's screen:
    // the eye's View laid out around the focus view, the eye's own parameters and the eye's own HZB; what it reads at
    // its own pixel (depth, the GBuffer) and what it writes are the focus view's twins.
    // Recognised by its own output as well: one 16-bit float target of the eye pair's size that is not scene colour
    // (UE binds inputs it no longer reads: the AO pass, into an 8-bit target, still has both textures bound, and was
    // taken for one at 13:22).
    bool traces = false;
    pc::TraceFacts traceFacts;
    traceFacts.enabled = config.traceInEye;
    traceFacts.level = level;
    traceFacts.dsv = dsv != nullptr;
    traceFacts.rtTop = rtTop;
    traceFacts.rt0 = rtvs[0] != nullptr;
    traceFacts.rt0Format = rt0Format;
    traceFacts.noTall = traceNoTall;
    traceFacts.anyFormat = fixSceneAny.load(std::memory_order_relaxed);
    if (config.traceInEye && level == 0 && !dsv && rtTop == 1 && rtvs[0]) {
        ComPtr<ID3D11Resource> target;
        rtvTwin[0]->GetResource(&target);
        traceFacts.targetIsSceneColour = target.Get() == frameColourTwin.Get() ||
                                         (traceFacts.anyFormat && is_frame_scene(rtvs[0]));
    }
    const bool ownFloatTarget = pc::own_float_target(traceFacts);
    // (with the trace on, the inputs are looked at for every candidate: its near miss)
    if (ownFloatTarget || (focus_trace::on && config.traceInEye && level == 0 && !dsv && rtTop == 1 && rtvs[0])) {
        bool hzb = false, tall = false;
        UINT tallest[2] = {};
        for (int i = 0; i < kSrvSlots; ++i) {
            if (!srvs[i])
                continue;
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            if (mipTwinEye.count(r.Get()))
                hzb = true;
            else if (!tall) {
                D3D11_RESOURCE_DIMENSION dim{};
                r->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                    D3D11_TEXTURE2D_DESC td{};
                    static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&td);
                    tall = td.Height > eyeBuffer[1] + 0.5f && td.Width >= eyeBuffer[0] * 0.5f;
                    if (td.Height > tallest[1]) {
                        tallest[0] = td.Width;
                        tallest[1] = td.Height;
                    }
                }
            }
        }
        traceFacts.hzbInput = hzb;
        traceFacts.tallInput = tall;
        const pc::Verdict traceVerdict = pc::traces(traceFacts, focus_trace::on);
        traces = traceVerdict.yes;  // (ownFloatTarget && hzb && (tall || traceNoTall))
        if (focus_trace::on)
            focus_trace::near_miss("traces", traceVerdict);
        if (ownFloatTarget && hzb && (traceSeenLogged < 6 || dumpNow)) {  // which float-target passes with the eye's HZB were taken
            ++traceSeenLogged;
            simqvfr::logf("acc api focus: eye %d frame %llu: a float pass reading the eye's HZB (%u vertices): %s (tallest "
                          "input %ux%u, the eye buffer %.0fx%.0f%s)", e, static_cast<unsigned long long>(fs.frame), call.count,
                          traces ? "the reflections' tracing pass" : "NOT taken for the tracing pass", tallest[0],
                          tallest[1], eyeBuffer[0], eyeBuffer[1], traceNoTall ? "; Ctrl+Alt+R on" : "");
        }
    }
    totals.traceDraws += traces ? 1 : 0;
    // The screen-space ambient occlusion pass: a full-screen draw into one 8-bit single-channel target of the eye pair's
    // size, no depth bound, the eye's HZB among its inputs.
    pc::AmbientFacts ambientFacts{config.aoUpscale, level, dsv != nullptr, rtTop, rtvs[0] != nullptr, call.count, rt0Format, false};
    if (config.aoUpscale && level == 0 && !dsv && rtTop == 1 && rtvs[0] && call.count <= 6 &&
        (rt0Format == DXGI_FORMAT_R8_UNORM || focus_trace::on))
        for (int i = 0; i < kSrvSlots && !ambientFacts.hzbInput; ++i)
            if (srvs[i]) {
                ComPtr<ID3D11Resource> r;
                srvs[i]->GetResource(&r);
                ambientFacts.hzbInput = mipTwinEye.count(r.Get()) != 0;
            }
    const pc::Verdict ambientVerdict = pc::ambient(ambientFacts, focus_trace::on);
    const bool ambient = ambientVerdict.yes;
    if (focus_trace::on) {
        focus_trace::near_miss("ambient", ambientVerdict);
        if (ambient || traces)
            focus_trace::role(ambient ? "ao" : config.traceUpscale && config.traceHybrid ? "hybrid" : "trace");
    }
    bool resampled = false;
    if (((traces && config.traceUpscale) || ambient) && !ab_skips(2))
        resampled = resample_trace(e, rtvs[0], rtvTwin[0], ambient);
    const bool hybrid = resampled && traces && !ambient && config.traceHybrid && over_blend() != nullptr;
    if (hybrid) {
        // Drawn again below in the focus view's own screen (not the eye's: its own depth pyramid, the value map's
        // parameters), blended over the eye's resampled image by its own coverage (UE's reflections are colour x
        // coverage, coverage): its hits show, the eye's reflection where it has none.
        traces = false;
        dump_pass(e, rtvs[0], rtvTwin[0], "resample", call.count, call.instances);
        ++totals.traceHybrids;
    } else if (resampled) {
        release_all(reinterpret_cast<ID3D11View* const*>(srvs), kSrvSlots);
        release_buffers(vs, kSlots);
        release_buffers(ps, kSlots);
        note_stage_target(rtvs[0], rtvTwin[0], "draw", call.count, call.instances);
        dump_pass(e, rtvs[0], rtvTwin[0], "resample", call.count, call.instances);
        ++fs.eyeDraws;
        ++totals.eyeDrawsReissued;
        return true;
    }
    drawGrid = LightGrid{};
    // The draw's own box matrices (decals, AO volumes), once this eye's focus View of the frame is known.
    drawBox = BoxDraw{};
    if (config.boxMatrices && level == 0 && !traces &&
        eyes[e].focusViewFrame == frame.load(std::memory_order_relaxed) && find_box_draw(vs, ps, kSlots, e, drawBox)) {
        ++totals.boxDraws;
        if (boxLogged < 4) {
            ++boxLogged;
            const simqvfr::ClipRemap& r = eyes[e].viewRemap;
            simqvfr::logf("acc api focus: eye %d: a draw with its own box matrices (%u x %u%s): box -> clip at float %d of a "
                          "vertex shader buffer, pixel -> box at float %d of a pixel shader buffer; both taken to the focus "
                          "view (clip remap with jitter a %.5f b %.5f c %.5f d %.5f)", e, call.count, call.instances,
                          dsv ? ", on depth" : "", drawBox.toClipAt, drawBox.fromSvAt, r.a, r.b, r.c, r.d);
        }
    }
    // ACC without DLSS (2026-11-23 capture acc_nodlss_frame2329: eyes rendered at the output size): its whole post chain
    // runs at the eye's size, so the per-eye passes drawn again include its tone mapping, into a twin of the eye's
    // 8-bit target. That pass (the eye's rectangle, one 8-bit target, no depth, a 3D colour table among its inputs) is
    // the focus view's final image when the layer composes.
    // With ACC's DLSS running, only a pass after its evaluation can be the tone mapping pass: scene passes also draw into
    // 8-bit eye targets with a 3D texture bound (11:48: four a frame per eye, the right focus view taken from one).
    pc::ToneFacts toneFacts{config.composed, level, dsv != nullptr, rtTop, rtvs[0] != nullptr, rtTop >= 1 && rtvTwin[0] != nullptr,
                            rt0Format, false, accDlssRunning, false, fixToneAny.load(std::memory_order_relaxed),
                            fixToneSingle.load(std::memory_order_relaxed)};
    if (config.composed && level == 0 && !dsv && rtTop == 1 && rtvs[0] && rtvTwin[0] &&
        (pc::is_final_format(rt0Format, toneFacts.anyFinal) || focus_trace::on)) {
        for (int i = 0; i < kSrvSlots && !toneFacts.lut3d; ++i)
            if (srvs[i]) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                srvs[i]->GetDesc(&sd);
                toneFacts.lut3d = sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE3D;
            }
        if (srvs[0]) {  // (acc_tone_single_claim: an 8-bit first input other than scene colour is a pass over the final image)
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            srvs[0]->GetDesc(&sd);
            toneFacts.input8bit = pc::is_tone_format(sd.Format) && !is_frame_scene(srvs[0]);
        }
        toneFacts.accDlssNow = accDlssRunning && acc_dlss_now();
    }
    const pc::Verdict toneVerdict = pc::tone_like(toneFacts, focus_trace::on);
    const bool toneLike = toneVerdict.yes;
    // An eye's second tone pass in a frame, counted (the trace's cost line; 2026-12-02 FSR: two a frame per eye, the
    // second ACC's FXAA over the tone pass's image, refused above by acc_tone_single_claim's input test). Not refused by
    // order: the first isn't always the tone mapper (acc_api_focus_test's frame has another before it).
    if (toneLike && e >= 0 && e < 2) {
        if (toneClaimFrame[e] == fs.frame)
            ++totals.toneSecondClaims;
        toneClaimFrame[e] = fs.frame;
    }
    if (focus_trace::on)
        focus_trace::near_miss("toneLike", toneVerdict);
    // Drawn over the whole eye's screen: UE's tone mapper makes its vignette (and ACC its own in VR) from the pass's
    // screen position, so drawn over the focus view alone the focus view got a whole eye's vignette of its own
    // (2026-11-23 17:18 dumps: the focus image 0.75 of the eye's at its border, 0.98 at its centre). The viewport is the
    // eye at the focus view's density, laid around the focus view and cut to it; the pass's DrawRectangle then reads the
    // twins where the focus view is (its UV rule set here, everything else by the value map as before).
    bool eyeScreen = false;
    double eyeScreenView[4] = {};  // the viewport: left, top, width, height
    double eyeScreenRect[2] = {};  // the game's DrawRectangle origin (0, or the eye's place)
    if (toneLike && config.toneEyeScreen) {
        double sx, sy, bx, by;
        focus_to_eye_uv(e, sx, sy, bx, by);
        const double vw = focusW / sx, vh = focusH / sy, left = bx * vw, top = by * vh;
        // The pass's own size: its viewport (the eye's, or at periphery DLAA the DLSS output's: 1557x1250 for an eye
        // drawn at 1556x1249, 2026-11-24 11:17); the rectangle's place 0 or the eye's.
        const float W = nVp ? oldVp[0].Width : eyes[e].eyeSize[0], H = nVp ? oldVp[0].Height : eyes[e].eyeSize[1],
                    X = eyes[e].eyeRectMin[0], Y = eyes[e].eyeRectMin[1];
        for (int stage = 0; stage < 2 && !eyeScreen; ++stage)
            for (int k = 0; k < kSlots && !eyeScreen; ++k) {
                ID3D11Buffer* b = (stage == 0 ? vs : ps)[k];
                const auto sh = b ? shadows.find(b) : shadows.end();
                if (sh == shadows.end() || sh->second.floats.size() < 12 || sh->second.floats.size() * 4 != buffer_bytes(b))
                    continue;
                const float* r = sh->second.floats.data();
                // The rectangle at the eye's own place, or at 0 with the right eye's offset added in the pixel shader
                // (X1 in its parameters, mapped to the focus pair's by the value map): then the UV rule leaves the
                // offset out, or the right eye's colour is read past its slot (2026-11-24 11:32 / 12:04)
                // (the right eye's place in ACC's own final image can be a few pixels off its View's: an eye drawn
                // 1453 wide lies at 1453 in a 2907-wide final image while its View says 1456, the scene targets
                // being 2912 wide; 2026-11-26, the right focus view darker with a vignette border of its own)
                if (pc::eye_screen_rect(r, W, H, X, Y, e)) {
                    const bool placed = std::fabs(r[6]) >= 0.5f;
                    eyeScreenRect[0] = r[6];
                    eyeScreenRect[1] = r[7];
                    drawBox.rect = b;
                    drawBox.rectAt = 4;
                    drawBox.rectUv[0] = static_cast<float>(vw);
                    drawBox.rectUv[1] = static_cast<float>(vh);
                    drawBox.rectUv[2] = static_cast<float>((placed ? focus_x0(e) : 0) - left);
                    drawBox.rectUv[3] = static_cast<float>(-top);
                    eyeScreenView[0] = focus_x0(e) - left;
                    eyeScreenView[1] = -top;
                    eyeScreenView[2] = vw;
                    eyeScreenView[3] = vh;
                    eyeScreen = true;
                }
            }
        // Why not (2026-11-26: with ACC's DLSS off one eye's tone pass went unrecognised every frame, its focus view
        // darker): each candidate buffer's first ten floats against what the rule wants, a few times per eye.
        static int whyLogged[2] = {};
        if (!eyeScreen && e >= 0 && e < 2 && whyLogged[e] < 3) {
            ++whyLogged[e];
            simqvfr::logf("acc api focus: tone pass eye %d not recognised: want W %g H %g X %g Y %g (viewports %u)", e, W, H,
                          X, Y, nVp);
            for (int stage = 0; stage < 2; ++stage)
                for (int k = 0; k < kSlots; ++k) {
                    ID3D11Buffer* b = (stage == 0 ? vs : ps)[k];
                    const auto sh = b ? shadows.find(b) : shadows.end();
                    if (sh == shadows.end() || sh->second.floats.size() < 12)
                        continue;
                    const float* r = sh->second.floats.data();
                    simqvfr::logf("acc api focus:   %s cb%d (%zu floats%s): %g %g %g %g | %g %g %g %g | %g %g", stage ? "PS" : "VS",
                                  k, sh->second.floats.size(),
                                  sh->second.floats.size() * 4 != buffer_bytes(b) ? ", shadow size differs" : "", r[0], r[1],
                                  r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9]);
                }
        }
        if (static_cast<int>(eyeScreen) != eyeScreenLogged) {
            eyeScreenLogged = eyeScreen;
            simqvfr::logf("acc api focus: the eye-size tone mapping pass's DrawRectangle %s", eyeScreen
                              ? "recognised: drawn for the focus views over the whole eye's screen (the eye's vignette)"
                              : "NOT recognised: drawn over the focus view alone (a vignette of its own)");
        }
        totals.toneEyeScreens += eyeScreen ? 1 : 0;
        if (focus_trace::on && !eyeScreen) {
            pc::Verdict v;
            v.coarse = v.explain = true;
            char want[96];
            std::snprintf(want, sizeof(want), "a buffer W %g H %g 0 0 W H X %g Y %g 1/W 1/H", W, H, X, Y);
            v.fail("eyeScreen rule", [&] { return pc::Why{want, "none of the bound buffers"}; });
            focus_trace::near_miss("eyeScreen", v);
        }
    }
    if (focus_trace::on && toneLike)  // (the trace: tone passes claimed per eye and frame, a second one a double claim)
        focus_trace::tone_claim("eye-size", e, nVp ? &oldVp[0] : nullptr, rtvs[0],
                                config.toneEyeScreen ? (eyeScreen ? 1 : 0) : -1);
    // UE's deferred directional light (2026-11-26 captures 11184/11975/12469, pass 49): a full-screen draw into scene
    // colour that reads the eye's depth and this frame's shadow mask, and ray-marches its contact shadows in screen space
    // from the eye's depth: their length is scene depth x the View's ClipToView y (cb0[37].y), so with the focus View
    // (5x the zoom) they were a fifth of the eye's (the dash's shadow shallower), and marched in the focus screen alone
    // (the grandstand's "moving" shadows). The shadow mask itself matched. So, as the mask passes: the pixel shader gets
    // the eye's View laid out around the focus view, every screen-space step the eye's.
    pc::ScreenLightFacts lightFacts;
    lightFacts.enabled = config.lightEyeLayout;
    lightFacts.level = level;
    lightFacts.dsv = dsv != nullptr;
    lightFacts.rtTop = rtTop;
    lightFacts.rt0 = rtvs[0] != nullptr;
    lightFacts.half = half;
    lightFacts.mask = mask;
    lightFacts.count = call.count;
    lightFacts.instances = call.instances;
    lightFacts.maskThisFrame = maskTexturesFrame == fs.frame && !maskTextures.empty();
    lightFacts.rt0Format = rt0Format;
    lightFacts.anyFormat = fixSceneAny.load(std::memory_order_relaxed);
    if (lightFacts.anyFormat && pc::is_scene_float_format(rt0Format))
        lightFacts.targetIsScene = is_frame_scene(rtvs[0]);
    if (config.lightEyeLayout && level == 0 && dsv && rtTop == 1 && rtvs[0] && !half && !mask &&
        ((call.count == 3 && call.instances == 1 && lightFacts.maskThisFrame && pc::screen_light_format(lightFacts)) ||
         focus_trace::on)) {
        for (int i = 0; i < kSrvSlots; ++i) {
            if (!srvs[i])
                continue;
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            lightFacts.maskInput = lightFacts.maskInput || (lightFacts.maskThisFrame && maskTextures.count(r.Get()) != 0);
            if (ComPtr<ID3D11Texture2D> t; SUCCEEDED(r.As(&t))) {
                D3D11_TEXTURE2D_DESC td{};
                t->GetDesc(&td);
                lightFacts.depthInput = lightFacts.depthInput || (depth_format(td.Format) && *size_class(td.Width, td.Height) == 'E');
            }
        }
    }
    const pc::Verdict lightVerdict = pc::screen_light(lightFacts, focus_trace::on);
    const bool screenLight = lightVerdict.yes;
    if (focus_trace::on) {
        focus_trace::near_miss("screenLight", lightVerdict);
        focus_trace::role(mask ? "mask" : screenLight ? "sunlight" : toneLike ? "tone" : "eye");
    }
    if (screenLight) {
        ++totals.screenLights;
        if (screenLightLogged++ == 0)
            simqvfr::logf("acc api focus: eye %d: the deferred light (full-screen into scene colour, reading depth and the "
                          "shadow mask) drawn with the eye's View laid out around the focus view (its contact shadows the "
                          "eye's)", e);
    }
    const int kind = screenLight ? 0 : mask ? 1 : traces ? 2 : ambient ? 3 : toneLike ? 4 : 5;
    passKindNow = kind;
    el.lap(rtw.eyeReads);
    uint64_t pathBefore[kCbPathCount];
    std::memcpy(pathBefore, rtw.cbByPath, sizeof(pathBefore));
    const uint64_t upsBefore = rtw.uploads + rtw.reuses;
    int rewritten = focus_cbs(vs, vsF, e, false, toneEyeVs && toneLike) +
                    focus_cbs(ps, psF, e, mask || traces || screenLight, traces);
    for (int k = 0; k < kCbPathCount; ++k)
        rtw.eyePath[k] += rtw.cbByPath[k] - pathBefore[k];
    rtw.eyeUploads += rtw.uploads + rtw.reuses - upsBefore;
    el.lap(rtw.eyeCbs);
    if (call.count == 36 && call.instances == 1) {
        ++note36;
        if (drawBox.toClipAt >= 0 || drawBox.fromSvAt >= 0)
            ++note36Box;
    }
    if (toneLike && toneKeepBigVs && !toneEyeVs)
        for (int i = 0; i < kSlots; ++i)
            if (vs[i] && vsF[i] != vs[i] && buffer_bytes(vs[i]) >= 1024) {
                const auto sh = shadows.find(vs[i]);
                if (sh == shadows.end() || !shadow_view(sh->second))
                    vsF[i] = vs[i];
            }
    if (toneLike && toneVignetteFix && eyeScreen && !toneEyeVs && (e == 0 || e == 1))
        for (int i = 0; i < kSlots; ++i) {
            const auto sh = vs[i] && buffer_bytes(vs[i]) >= 1024 ? shadows.find(vs[i]) : shadows.end();
            if (sh == shadows.end() || shadow_view(sh->second))
                continue;
            const std::vector<float>& src = sh->second.floats;
            const double hw = eyes[e].eyeSize[0] / 2, hh = eyes[e].eyeSize[1] / 2;
            const auto is = [](float f, double v) { return std::fabs(f - v) <= 1e-5 * std::fabs(v); };
            size_t at = 0;
            for (size_t k = 5; k + 3 < src.size() && !at; ++k)
                // (the bias the eye's own pixels: hw, or hw + the rectangle's origin when ACC drew the right eye at its
                // View's place, 2182.5 = 726.5 + 1456 for eyes 1453 wide: its focus view went without the eye's
                // vignette, darker with a border of its own, 2026-11-26 dumps 1232/5393)
                if (is(src[k], hw) && is(src[k + 1], -hh) &&
                    (is(src[k + 2], hw) || std::fabs(src[k + 2] - (hw + eyeScreenRect[0])) < 0.5) &&
                    (is(src[k + 3], hh) || std::fabs(src[k + 3] - (hh + eyeScreenRect[1])) < 0.5) &&
                    src[k - 5] > 16 && src[k - 4] > 16 && is(src[k - 2], 1.0 / src[k - 5]) && is(src[k - 1], 1.0 / src[k - 4]))
                    at = k;
            if (!at)
                continue;
            std::vector<float> f = src;
            const double tw = pair_buffer_width(), th = pair_buffer_height();
            const double vw = eyeScreenView[2], vh = eyeScreenView[3];
            f[at - 5] = static_cast<float>(tw);
            f[at - 4] = static_cast<float>(th);
            f[at - 2] = static_cast<float>(1 / tw);
            f[at - 1] = static_cast<float>(1 / th);
            f[at] = static_cast<float>(vw / 2);
            f[at + 1] = static_cast<float>(-vh / 2);
            // (the rectangle's own x offset, as rectUv: at the slot's place when ACC drew it at the eye's place, at 0
            // when the right eye's pass works from its own image's origin; the right view's vignette was taken far to
            // the left, 2026-11-25 analysis of dump 7974)
            f[at + 2] = static_cast<float>(vw / 2 + drawBox.rectUv[2]);
            f[at + 3] = static_cast<float>(vh / 2 + eyeScreenView[1]);
            const UINT bytes = static_cast<UINT>(f.size() * 4);
            if (!toneVsFixed[e] || toneVsFixedBytes[e] != bytes) {
                const D3D11_BUFFER_DESC bd = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
                toneVsFixed[e].Reset();
                device->CreateBuffer(&bd, nullptr, &toneVsFixed[e]);
                toneVsFixedBytes[e] = bytes;
            }
            if (toneVsFixed[e]) {
                context->UpdateSubresource(toneVsFixed[e].Get(), 0, nullptr, f.data(), 0, 0);
                vsF[i] = toneVsFixed[e].Get();
                static unsigned vigLogged[2] = {};
                if (vigLogged[e]++ < 2)
                    simqvfr::logf("acc api focus: the tone pass's vignette for focus view %d: VS%d [%zu..%zu] extent %gx%g, rule "
                                  "%g %g %g %g (the eye's %g %g)", e, i, at - 5, at + 3, tw, th, f[at], f[at + 1],
                                  f[at + 2], f[at + 3], hw, -hh);
            }
            break;
        }
    drawBox = BoxDraw{};
    for (int i = 0; i < kSrvSlots; ++i) {
        srvTwin[i] = srvs[i];
        if (!srvs[i])
            continue;
        if (traces) {  // the eye's own HZB stays
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            if (mipTwinEye.count(r.Get()))
                continue;
            // and the eye's previous frame (ACC's DLSS output at periphery DLAA, the eye's size: its twin holds the focus
            // views' images laid out as ours, or nothing yet in the scene's set): the eye's, through the clip remap as
            // before (2026-11-24 13:30 dumps: the focus view's reflections 40% brighter than the eye's at DLAA)
            if (periphery_dlaa_is_output(r.Get()))
                continue;
        }
        if (ID3D11ShaderResourceView* t = twin_srv(srvs[i]))
            srvTwin[i] = t;
    }
    if (!traces)
        swap_light_grid(srvs, srvTwin, kSrvSlots, e);
    if (toneLike && toneWhiteInputs)
        for (int i = 0; i < kSrvSlots; ++i)
            if (srvs[i] && srvTwin[i] == srvs[i]) {
                ComPtr<ID3D11Resource> r;
                srvs[i]->GetResource(&r);
                D3D11_RESOURCE_DIMENSION dim{};
                r->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
                    if (ID3D11ShaderResourceView* w = white_srv())
                        srvTwin[i] = w;
            }
    D3D11_RECT oldSc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nSc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&nSc, oldSc);
    const float fx = static_cast<float>(halved(e == 0 ? 0 : focusW + kGap, level));
    const float fwv = static_cast<float>(halved(focusW, level));
    const float fhv = static_cast<float>(halved(focusH, level));
    D3D11_VIEWPORT vp = {fx, 0, fwv, fhv, oldVp[0].MinDepth, oldVp[0].MaxDepth};
    D3D11_RECT sc = {static_cast<LONG>(fx), 0, static_cast<LONG>(fx + fwv), static_cast<LONG>(fhv)};
    ComPtr<ID3D11RasterizerState> gameRaster, cutRaster;
    ComPtr<ID3D11BlendState> gameBlend;
    FLOAT gameBlendFactor[4] = {};
    UINT gameSampleMask = 0xffffffff;
    // Without DLSS: the tone mapping pass's bloom for the focus view from the eye's bloom image (half size), resampled
    // into the bloom's twin just before the pass is drawn again.
    if (toneLike && config.bloomUpscale && !ab_skips(2))
        for (int i = 0; i < kSrvSlots; ++i)
            if (srvs[i] && srvTwin[i] && srvTwin[i] != srvs[i])
                resample_bloom(e, srvs[i], srvTwin[i]);
    if (eyeScreen) {  // the eye's screen around the focus view, cut to the focus view by the scissor
        vp.TopLeftX = static_cast<float>(eyeScreenView[0]);
        vp.TopLeftY = static_cast<float>(eyeScreenView[1]);
        vp.Width = static_cast<float>(eyeScreenView[2]);
        vp.Height = static_cast<float>(eyeScreenView[3]);
        context->RSGetState(&gameRaster);
        D3D11_RASTERIZER_DESC rsd = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, TRUE, FALSE, FALSE};
        if (gameRaster)
            gameRaster->GetDesc(&rsd);
        rsd.ScissorEnable = TRUE;
        device->CreateRasterizerState(&rsd, &cutRaster);  // the device hands back the same object for the same state
    } else if (nSc >= 1) {  // the game's scissor through the map where it is the eye's geometry, else the focus rectangle
        const float l = map_pixel(static_cast<float>(oldSc[0].left)), t = map_pixel(static_cast<float>(oldSc[0].top)),
                    r = map_pixel(static_cast<float>(oldSc[0].right)), b = map_pixel(static_cast<float>(oldSc[0].bottom));
        if (l >= 0 && t >= 0 && r > l && b > t)
            sc = {static_cast<LONG>(l), static_cast<LONG>(t), static_cast<LONG>(r), static_cast<LONG>(b)};
    }
    const bool bindTargets = !ab_no_targets(), bindRest = !ab_no_binds();  // the A/B's levels
    if (bindTargets)
        context->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvTwin, dsvTwin);
    if (bindRest) {
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        if (cutRaster)
            context->RSSetState(cutRaster.Get());
        if (hybrid) {
            context->OMGetBlendState(&gameBlend, gameBlendFactor, &gameSampleMask);
            context->OMSetBlendState(over_blend(), nullptr, 0xffffffff);
        }
        context1->VSSetConstantBuffers1(0, kSlots, vsF, vsFirst, vsNum);
        context1->PSSetConstantBuffers1(0, kSlots, psF, psFirst, psNum);
        context->PSSetShaderResources(0, kSrvSlots, srvTwin);
    }
    // The deferred light's march over the eye's own depth and GBuffer (t20-22 the game's t2-4, cb12 the game's View)
    ComPtr<ID3D11PixelShader> marchGamePs;
    bool marching = false;
    if (screenLight && bindRest && config.lightEyeMarch) {
        context->PSGetShader(&marchGamePs, nullptr, nullptr);
        ID3D11Buffer* view = nullptr;
        for (int i = 0; i < kSlots && !view; ++i)
            if (ps[i]) {
                const auto sh = shadows.find(ps[i]);
                if (sh != shadows.end() && shadow_view(sh->second))
                    view = ps[i];
            }
        if (ID3D11PixelShader* twinPs = view ? eye_march_ps(marchGamePs.Get()) : nullptr) {
            context->PSSetShader(twinPs, nullptr, 0);
            view = eye_drawn_view(view, e);  // (the eye where it is drawn: R2's cut)
            context->PSSetConstantBuffers(12, 1, &view);
            ID3D11ShaderResourceView* eyeTex[3] = {srvs[2], srvs[3], srvs[4]};
            context->PSSetShaderResources(20, 3, eyeTex);
            marching = true;
            ++totals.eyeMarches;
        }
    }
    // The focus views' leaf edges at the eye's coarseness (the opacity mask's discard twin)
    ComPtr<ID3D11PixelShader> leafGamePs;
    bool leafing = false;
    ComPtr<ID3D11Buffer> leafGameCb;
    UINT leafSlot = 13;
    if (!marching && bindRest) {
        context->PSGetShader(&leafGamePs, nullptr, nullptr);
        leafing = leaf_bind(leafGamePs.Get(), leaf_class(call.instances, call.count, false), leafSlot, leafGameCb);
    }
    {
        std::string label;
        if (gpuTimer.sampling()) {
            D3D11_RENDER_TARGET_VIEW_DESC ld{};
            if (rtvs[0])
                rtvs[0]->GetDesc(&ld);
            label = gpu_label("level %d, %d target%s (format %d)%s, %u x %u", level, rtTop, rtTop == 1 ? "" : "s",
                              static_cast<int>(ld.Format), dsv ? " on depth" : "", call.count, call.instances);
        }
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, mask ? kGpuEyeMask : traces ? kGpuEyeTrace : kGpuEyeDraw,
                                                label);
        el.lap(rtw.eyeSets);
        switch (ab_skips(2) ? -1 : static_cast<int>(call.entry)) {
            case -1: break;  // the A/B: the per-eye passes left out
            case hooks::kDrawIndexed: context->DrawIndexed(call.count, call.start, call.baseVertex); break;
            case hooks::kDraw: context->Draw(call.count, call.start); break;
            case hooks::kDrawIndexedInstanced:
                context->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
                break;
            default: context->DrawInstanced(call.count, call.instances, call.start, call.startInstance); break;
        }
        el.lap(rtw.eyeDraw);
    }
    if (leafing) {
        context->PSSetShader(leafGamePs.Get(), nullptr, 0);
        ID3D11Buffer* old = leafGameCb.Get();
        context->PSSetConstantBuffers(leafSlot, 1, &old);
    }
    if (marching) {
        context->PSSetShader(marchGamePs.Get(), nullptr, 0);
        ID3D11Buffer* none = nullptr;
        context->PSSetConstantBuffers(12, 1, &none);
        ID3D11ShaderResourceView* noTex[3] = {};
        context->PSSetShaderResources(20, 3, noTex);
    }
    if (bindRest) {
        context->PSSetShaderResources(0, kSrvSlots, srvs);
        context1->VSSetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
        context1->PSSetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
        context->RSSetViewports(nVp, oldVp);
        context->RSSetScissorRects(nSc, oldSc);
        if (cutRaster)
            context->RSSetState(gameRaster.Get());
        if (hybrid)
            context->OMSetBlendState(gameBlend.Get(), gameBlendFactor, gameSampleMask);
    }
    if (bindTargets)
        context->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvs, dsv);
    static uint64_t toneDumped[2] = {~0ull, ~0ull};
    // development: the tone pass's inputs as the focus view's redraw read them (once per eye a dump frame: saving
    // every input of every candidate stalled ACC past the hang watch, 12:40)
    if (toneLike && dumpNow && toneDumped[e] != fs.frame) {
        toneDumped[e] = fs.frame;
        for (int stage = 0; stage < 2; ++stage)
            for (int i = 0; i < kSlots; ++i) {
                ID3D11Buffer* b = stage == 0 ? vs[i] : ps[i];
                const auto sh = b ? shadows.find(b) : shadows.end();
                if (sh == shadows.end())
                    continue;
                std::string line;
                char num[32];
                for (size_t k = 0; k < sh->second.floats.size(); ++k) {
                    std::snprintf(num, sizeof(num), "%s%.7g", k ? " " : "", sh->second.floats[k]);
                    line += num;
                }
                simqvfr::logf("acc api focus: dump: tone pass eye %d %s%d (%zu floats, as ACC wrote them%s): %s", e,
                              stage == 0 ? "VS" : "PS", i, sh->second.floats.size(),
                              (stage == 0 ? vsF[i] : psF[i]) != b ? "; rewritten for the focus view" : "; bound as is",
                              line.c_str());
            }
        std::string list;
        for (int i = 0; i < kSrvSlots; ++i) {
            if (!srvs[i])
                continue;
            ComPtr<ID3D11Resource> gr;
            srvs[i]->GetResource(&gr);
            D3D11_RESOURCE_DIMENSION dim{};
            gr->GetType(&dim);
            char one[96];
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                D3D11_TEXTURE2D_DESC gd{};
                static_cast<ID3D11Texture2D*>(gr.Get())->GetDesc(&gd);
                std::snprintf(one, sizeof(one), " t%d %ux%u f%d%s;", i, gd.Width, gd.Height, static_cast<int>(gd.Format),
                              srvTwin[i] != srvs[i] ? " twin" : "");
                if (srvTwin[i] != srvs[i]) {
                    ComPtr<ID3D11Resource> tr;
                    srvTwin[i]->GetResource(&tr);
                    dump_texture(static_cast<ID3D11Texture2D*>(tr.Get()),
                                 "tone-" + std::to_string(e) + "-t" + std::to_string(i) + "-twin");
                }
                dump_texture(static_cast<ID3D11Texture2D*>(gr.Get()), "tone-" + std::to_string(e) + "-t" + std::to_string(i));
            } else {
                std::snprintf(one, sizeof(one), " t%d dim %d;", i, static_cast<int>(dim));
            }
            list += one;
        }
        simqvfr::logf("acc api focus: dump: eye %d's tone pass inputs:%s", e, list.c_str());
    }
    if (toneLike) {  // the focus view's final image when the layer composes
        static unsigned toneDraws[2] = {0, 0};
        if (toneDraws[e]++ < 4 || fs.frame % 600 == 0)
            simqvfr::logf("acc api focus: tone pass eye %d (frame %llu): the game's viewport %.0f,%.0f %.0fx%.0f; ours %.1f,%.1f "
                          "%.1fx%.1f, %s; the scissor's left %.0f",
                          e, static_cast<unsigned long long>(fs.frame), oldVp[0].TopLeftX, oldVp[0].TopLeftY, oldVp[0].Width,
                          oldVp[0].Height, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height,
                          eyeScreen ? "over the eye's screen" : "over the focus view alone", static_cast<double>(sc.left));
        eye_size_tone_made(e, rtvTwin[0]);
        focus_trace::final_format(rt0Format);
    }
    if constexpr (simqvfr::kDevBuild) {
        if ((call.count == 2376 || call.count == 1296) && rtTop >= 1 && rtvTwin[0]) {
            ++noteLights;
            noteLightCbs += static_cast<uint64_t>(rewritten);
            ComPtr<ID3D11Resource> t;
            rtvTwin[0]->GetResource(&t);
            t.As(&afterLightsNow);
            if (srvs[8] && srvTwin[8] && srvTwin[8] != srvs[8]) {  // the mask the light reads
                ComPtr<ID3D11Resource> g, tw;
                srvs[8]->GetResource(&g);
                srvTwin[8]->GetResource(&tw);
                g.As(&maskGameNow);
                tw.As(&maskTwinNow);
            }
        }
        // The focus scene colour right after this light draw.
        if (afterLightsNow) {  // copied right after each light draw: the last one's result stays
            D3D11_TEXTURE2D_DESC d{};
            afterLightsNow->GetDesc(&d);
            D3D11_TEXTURE2D_DESC have{};
            if (afterLights)
                afterLights->GetDesc(&have);
            if (!afterLights || have.Width != d.Width || have.Height != d.Height || have.Format != d.Format) {
                afterLights.Reset();
                D3D11_TEXTURE2D_DESC td = d;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                td.CPUAccessFlags = 0;
                td.MiscFlags = 0;
                td.Usage = D3D11_USAGE_DEFAULT;
                if (FAILED(device->CreateTexture2D(&td, nullptr, &afterLights)))
                    afterLightsNow.Reset();
            }
            if (afterLights) {
            hooks::Bypass through;
            simqvfr::copy_region(context1, afterLights.Get(), 0, 0, 0, 0, afterLightsNow.Get(), 0, nullptr, "api_focus.cpp:5948");
            }
            afterLightsNow.Reset();
        }
        if (call.count == 4 && call.instances == 1 && rtTop == 1 && !dsv && rtvs[0]) {
            D3D11_RENDER_TARGET_VIEW_DESC md{};
            rtvs[0]->GetDesc(&md);
            if (md.Format == DXGI_FORMAT_B8G8R8A8_UNORM || md.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
                ++noteMaskClear;
        }
    }
    if (dumpNow && call.count <= 4 && call.instances == 1)  // full-screen passes: their parameters, the game's and the focus view's
        dump_dispatch(context, e, call.count, call.instances, ps, psF, srvs, srvTwin, kSrvSlots, true);
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), kSrvSlots);
    release_buffers(vs, kSlots);
    release_buffers(ps, kSlots);
    for (int i = 0; i < rtTop; ++i) {
        note_stage_target(rtvs[i], rtvTwin[i], "draw", call.count, call.instances);
        dump_pass(e, rtvs[i], rtvTwin[i], "draw", call.count, call.instances);
    }
    if (mask && rtvs[0] && rtvTwin[0]) {
        ++noteMask;
        ComPtr<ID3D11Resource> g, t;
        rtvs[0]->GetResource(&g);
        rtvTwin[0]->GetResource(&t);
        g.As(&maskGameNow);
        t.As(&maskTwinNow);
    }
    ++fs.eyeDraws;
    ++totals.eyeDrawsReissued;
    windowCbsRewritten += static_cast<uint64_t>(rewritten);
    totals.cbsRewritten += static_cast<uint64_t>(rewritten);
    el.lap(rtw.eyeRestore);
    ++rtw.eyeRedraws;
    ++rtw.kindCount[kind];
    rtw.kindTicks[kind] += rt::ticks() - redraw0;
    return true;
}

constexpr int kCsSrvSlots = 32, kCsUavSlots = 8;

// A per-eye dispatch (one eye's View, every UAV of the eye pair's or half size): dispatched again for that eye's focus
// view, its groups scaled by the focus/eye size (8x8 groups over 3462x2781 = 433x348 -> 195x157 over 1558x1251).
// A dispatch with no View building an eye's HZB (2026-11-15 10:39 census): every UAV a 2D texture of neither eye-pair
// size, reading an HZB already known (its later mips: that HZB's eye) or the eye depth (its first mip: the eye from the
// view's UV maximum in its parameters, (X1+W)/BW for eye 1, W/BW for eye 0). Its UAV textures are marked as that eye's
// HZB (twinned at their own size and mips). -1: not one.
int hzb_eye(ID3D11Buffer* const (&cs)[kSlots], ID3D11ShaderResourceView* const* srvs, int nSrvs,
            ID3D11UnorderedAccessView* const* uavs, int nUavs) {
    const auto tex2d = [](ID3D11View* v, ComPtr<ID3D11Resource>& r, D3D11_TEXTURE2D_DESC& d) {
        v->GetResource(&r);
        D3D11_RESOURCE_DIMENSION dim{};
        r->GetType(&dim);
        if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
            return false;
        static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
        return true;
    };
    bool anyUav = false;
    for (int i = 0; i < nUavs; ++i)
        if (uavs[i]) {
            ComPtr<ID3D11Resource> r;
            D3D11_TEXTURE2D_DESC d{};
            const bool isTex2d = tex2d(uavs[i], r, d);
            if (!pc::hzb_uav_shape(isTex2d, isTex2d && *size_class(d.Width, d.Height), d.MipLevels))
                return -1;
            anyUav = true;
        }
    if (!anyUav)
        return -1;
    int e = -1;
    bool readsEyeDepth = false;
    for (int i = 0; i < nSrvs; ++i)
        if (srvs[i]) {
            ComPtr<ID3D11Resource> r;
            D3D11_TEXTURE2D_DESC d{};
            if (!tex2d(srvs[i], r, d))
                continue;
            if (const auto it = mipTwinEye.find(r.Get()); it != mipTwinEye.end())
                e = it->second;
            else if (*size_class(d.Width, d.Height) == 'E' && eyeDepth && r.Get() == eyeDepth.Get())
                readsEyeDepth = true;
        }
    if (e < 0 && readsEyeDepth) {
        // The view's UV maximum, as it is or half a texel in (UE's InputViewportMaxBound). The pass's own parameters
        // are the buffer's first floats; the rest of a pooled 4096-byte buffer is whatever a pass before it left
        // (2026-11-15 10:54: both eyes' HZBs were taken for eye 1's from such a leftover), so those decide, and the
        // whole buffer only when they don't.
        const double bw = eyeBuffer[0], end1 = eyes[1].eyeRectMin[0] + eyes[1].eyeSize[0], end0 = eyes[0].eyeSize[0];
        const auto is = [](float f, double v) { return std::fabs(f - v) <= 2e-6 * v; };
        for (const size_t reach : {size_t{32}, size_t{1} << 20}) {
            bool has1 = false, has0 = false, round1 = false;
            for (ID3D11Buffer* b : cs) {
                const auto s = b ? shadows.find(b) : shadows.end();
                if (s == shadows.end() || shadow_view(s->second))
                    continue;
                const size_t n = std::min(reach, s->second.floats.size());
                // When the right eye ends exactly at the targets' edge (a 40% launch: (2076 + 2076) / 4152), its UV
                // maximum is 1.0, a value found in many buffers: it says nothing (both eyes' HZBs were taken for eye
                // 1's on first load at 40%, until a rebuild; 2026-11-25 analysis of the orange block).
                const bool roundEnd1 = std::fabs(end1 / bw - 1.0) < 1e-9;
                for (size_t i = 0; i < n; ++i) {
                    const float f = s->second.floats[i];
                    has1 = has1 || (!roundEnd1 && is(f, end1 / bw)) || is(f, (end1 - 0.5) / bw);
                    round1 = round1 || (roundEnd1 && is(f, 1.0));
                    has0 = has0 || is(f, end0 / bw) || is(f, (end0 - 0.5) / bw);
                }
            }
            if (!has1 && !has0 && round1)
                has1 = true;  // the 1.0 alone (no left-eye value beside it): the right eye's, as before
            e = has1 && !has0 ? 1 : has0 && !has1 ? 0 : -1;
            if (e >= 0 || has1 || has0) {
                if (e < 0)
                    e = has1 ? 1 : 0;  // both: as before this rule
                break;
            }
        }
    }
    if (e < 0)
        return -1;
    for (int i = 0; i < nUavs; ++i)
        if (uavs[i]) {
            ComPtr<ID3D11Resource> r;
            D3D11_TEXTURE2D_DESC d{};
            tex2d(uavs[i], r, d);
            if (mipTwinEye.emplace(r.Get(), e).second) {
                srvTwins.clear();  // views of it looked at before it was known (no twin then): made again
                uavTwins.clear();
                simqvfr::logf("acc api focus: eye %d's HZB: %ux%u, %u mips (format %d), twinned at its own size", e, d.Width,
                              d.Height, d.MipLevels, static_cast<int>(d.Format));
            } else {
                mipTwinEye[r.Get()] = e;
            }
            hzbSize[0] = d.Width;
            hzbSize[1] = d.Height;
            // The focus pair's HZB sits in its twin at half its size: a pair too big for the main HZB (the largest
            // chain: ACC has smaller ones too, 512x512, whose consumers work at their own scale) is made again within
            // it, once per size of it (focus_for's sizing). (2026-11-28: the small chain taken for it remade the focus
            // views every frame.)
            if (d.Width * d.Height > mainHzb[0] * mainHzb[1]) {
                mainHzb[0] = d.Width;
                mainHzb[1] = d.Height;
                if (focusW && (focusW > static_cast<int>(mainHzb[0]) - 2 || focusH > 2 * static_cast<int>(mainHzb[1]))) {
                    simqvfr::logf("acc api focus: the focus views (%dx%d) past the HZB's %ux%u: made again within it", focusW,
                                  focusH, mainHzb[0], mainHzb[1]);
                    outputSizeChanged = true;
                }
            }
        }
    return e;
}


void reissue_eye_dispatch(ID3D11DeviceContext* context, UINT x, UINT y, UINT z) {
    simqvfr::gpu_marks::mark(context, "before our eye dispatch (groups x)", x);
    ObserverClock clock(windowEyeCpuMs);
    // From the prepass on: UE builds the HZB between the prepass and the base pass.
    if (!config.eyePasses || !focusW || !eyes[0].valid || !eyes[1].valid || !x || !y || (fs.base == 0 && fs.prepass == 0))
        return;
    ID3D11Buffer* cs[kSlots] = {};
    UINT csFirst[kSlots] = {}, csNum[kSlots] = {};
    context1->CSGetConstantBuffers1(0, kSlots, cs, csFirst, csNum);
    int e = -1;
    for (ID3D11Buffer* b : cs) {
        const auto s = b ? shadows.find(b) : shadows.end();
        if (s == shadows.end() || !shadow_view(s->second))
            continue;
        const int ve = eye_of(s->second.floats);
        const float* size = vec(s->second.floats, fv::kViewSizeAndInvSize);
        if (std::fabs(size[0] - eyes[ve].eyeSize[0]) > 0.5f || std::fabs(size[1] - eyes[ve].eyeSize[1]) > 0.5f)
            continue;
        e = e == -1 || e == ve ? ve : 2;
    }
    ID3D11UnorderedAccessView* uavs[kCsUavSlots] = {};
    context->CSGetUnorderedAccessViews(0, kCsUavSlots, uavs);
    // Before the base pass only HZB builds are drawn again, whatever View a stale binding still holds; after it, a
    // dispatch with no eye View may be one too.
    // UE computes its fog volumes before the base pass, each eye's with its View bound: noted with their eye, not
    // dispatched again (the focus view's volume is resampled from the eye's).
    for (ID3D11UnorderedAccessView* u : uavs)
        note_fog_volume(u, e);
    bool isHzb = false;
    if (e == -1 || fs.base == 0) {
        ID3D11ShaderResourceView* in[kCsSrvSlots] = {};
        context->CSGetShaderResources(0, kCsSrvSlots, in);
        const int he = hzb_eye(cs, in, kCsSrvSlots, uavs, kCsUavSlots);
        if (focus_trace::on)
            focus_trace::hzb_seen(in, kCsSrvSlots, uavs, kCsUavSlots, he);
        release_all(reinterpret_cast<ID3D11View* const*>(in), kCsSrvSlots);
        if (he >= 0) {
            e = he;
            isHzb = true;
            ++fs.hzbDispatches;
        } else if (fs.base == 0) {
            e = -1;
        }
    }
    ID3D11UnorderedAccessView* uavTwin[kCsUavSlots] = {};
    bool any = false, ok = e == 0 || e == 1;
    for (int i = 0; ok && i < kCsUavSlots; ++i)
        if (uavs[i]) {
            any = true;
            ok = (uavTwin[i] = twin_uav(uavs[i])) != nullptr;
        }
    if (focus_trace::on && ok && any)
        focus_trace::role(isHzb ? "hzb" : "eye-dispatch");
    if (!ok || !any) {
        if ((e == 0 || e == 1) && any) {
            ++windowEyeSkipped;
            focus_trace::skip(focus_trace::kSkipEye);
        }
        release_all(reinterpret_cast<ID3D11View* const*>(uavs), kCsUavSlots);
        release_buffers(cs, kSlots);
        return;
    }
    flush_batch(4);
    mapEye = e;  // (the room: its post geometry after its DLSS)
    build_value_map();
    ID3D11Buffer* csF[kSlots];
    drawGrid = LightGrid{};
    const int rewritten = focus_cbs(cs, csF, e);
    ID3D11ShaderResourceView* srvs[kCsSrvSlots] = {};
    ID3D11ShaderResourceView* srvTwin[kCsSrvSlots] = {};
    context->CSGetShaderResources(0, kCsSrvSlots, srvs);
    for (int i = 0; i < kCsSrvSlots; ++i) {
        srvTwin[i] = srvs[i];
        if (srvs[i])
            if (ID3D11ShaderResourceView* t = twin_srv(srvs[i]))
                srvTwin[i] = t;
    }
    // Fed by a tracing pass whose image was resampled from the eye: its outputs are resampled from the eye's as well.
    // (The hybrid with the game's own filter: dispatched again below like any per-eye pass, on the hybrid image.)
    if (config.traceUpscale && !(config.traceHybrid && config.hybridGameFilter) && !isHzb && !tracedTextures.empty() &&
        !ab_skips(2)) {
        bool fed = false;
        ComPtr<ID3D11Texture2D> unfiltered;
        for (int i = 0; i < kCsSrvSlots && !fed; ++i)
            if (srvs[i]) {
                ComPtr<ID3D11Resource> r;
                srvs[i]->GetResource(&r);
                fed = tracedTextures.count(r.Get()) != 0;
                if (fed)
                    r.As(&unfiltered);
            }
        // The eye's own output is read after ACC's dispatch has written it (pendingFilter, on_dispatch_after_cut):
        // resampled here, before it, the focus views got an older frame's filter image from ACC's pool, displaced by
        // the head's motion since (2026-11-27 dump 6006: the ambulance's reflection jumping with the head, left and
        // right focus views apart). This frame's own inputs (the trace, the hybrid) are ready now.
        const bool readsOutput = !config.traceHybrid && !config.filterFromTrace;
        if (fed && readsOutput && trace_ready_for(e)) {
            PendingFilter& pf = pendingFilter;
            pf = PendingFilter{};
            pf.active = true;
            pf.e = e;
            pf.x = x;
            pf.y = y;
            pf.unfiltered = unfiltered;
            for (int i = 0; i < kCsUavSlots; ++i) {
                pf.game[i] = uavs[i];
                pf.twin[i] = uavTwin[i];
            }
            if (traceComputeLogged < 2) {
                ++traceComputeLogged;
                simqvfr::logf("acc api focus: eye %d: a compute pass fed by the reflections (%u x %u groups) not dispatched again: "
                              "the eye's output resampled into the focus view's once ACC has written it", e, x, y);
            }
            release_all(reinterpret_cast<ID3D11View* const*>(srvs), kCsSrvSlots);
            release_all(reinterpret_cast<ID3D11View* const*>(uavs), kCsUavSlots);
            release_buffers(cs, kSlots);
            ++fs.eyeDispatches;
            ++totals.eyeDispatchesReissued;
            return;
        }
        if (fed && resample_traced_compute(e, uavs, uavTwin, kCsUavSlots, unfiltered.Get())) {
            if (traceComputeLogged < 2) {
                ++traceComputeLogged;
                simqvfr::logf("acc api focus: eye %d: a compute pass fed by the reflections (%u x %u groups) not dispatched again: "
                              "the eye's output resampled into the focus view's", e, x, y);
            }
            for (int i = 0; i < kCsUavSlots; ++i) {
                note_stage_target(uavs[i], uavTwin[i], "compute", x, y);
                dump_pass(e, uavs[i], uavTwin[i], "resample", x, y);
            }
            release_all(reinterpret_cast<ID3D11View* const*>(srvs), kCsSrvSlots);
            release_all(reinterpret_cast<ID3D11View* const*>(uavs), kCsUavSlots);
            release_buffers(cs, kSlots);
            ++fs.eyeDispatches;
            ++totals.eyeDispatchesReissued;
            return;
        }
    }
    swap_light_grid(srvs, srvTwin, kCsSrvSlots, e);
    if (dumpNow)  // Ctrl+Alt+D: the compute shader and its parameters, the game's and the focus view's (offline look)
        dump_dispatch(context, e, x, y, cs, csF, srvs, srvTwin);
    // A texture bound for writing reads as unbound: the game's UAVs off first, its SRVs back after.
    ID3D11UnorderedAccessView* none[kCsUavSlots] = {};
    const bool bindTargets = !ab_no_targets(), bindRest = !ab_no_binds();  // the A/B's levels
    if (bindTargets)
        context->CSSetUnorderedAccessViews(0, kCsUavSlots, none, nullptr);
    if (bindRest)
        context->CSSetShaderResources(0, kCsSrvSlots, srvTwin);
    if (bindTargets)
        context->CSSetUnorderedAccessViews(0, kCsUavSlots, uavTwin, nullptr);
    if (bindRest)
        context1->CSSetConstantBuffers1(0, kSlots, csF, csFirst, csNum);
    const double sx = static_cast<double>(focusW) / eyes[e].eyeSize[0], sy = static_cast<double>(focusH) / eyes[e].eyeSize[1];
    {
        const UINT gx = static_cast<UINT>(std::ceil(x * sx - 1e-6)), gy = static_cast<UINT>(std::ceil(y * sy - 1e-6));
        std::string label;
        if (gpuTimer.sampling()) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            if (uavs[0])
                uavs[0]->GetDesc(&ud);
            label = gpu_label("%ux%ux%u groups (the eye's %ux%u), UAV format %d", gx, gy, z, x, y, static_cast<int>(ud.Format));
        }
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, isHzb ? kGpuHzb : kGpuEyeDispatch, label);
        if (!ab_skips(2))
            context->Dispatch(gx, gy, z);
    }
    if (bindTargets)
        context->CSSetUnorderedAccessViews(0, kCsUavSlots, none, nullptr);
    if (bindRest)
        context->CSSetShaderResources(0, kCsSrvSlots, srvs);
    if (bindTargets)
        context->CSSetUnorderedAccessViews(0, kCsUavSlots, uavs, nullptr);
    if (bindRest)
        context1->CSSetConstantBuffers1(0, kSlots, cs, csFirst, csNum);
    for (int i = 0; i < kCsUavSlots; ++i) {
        note_stage_target(uavs[i], uavTwin[i], "compute", x, y);
        dump_pass(e, uavs[i], uavTwin[i], "compute", x, y);
    }
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), kCsSrvSlots);
    release_all(reinterpret_cast<ID3D11View* const*>(uavs), kCsUavSlots);
    release_buffers(cs, kSlots);
    ++fs.eyeDispatches;
    ++totals.eyeDispatchesReissued;
    windowCbsRewritten += static_cast<uint64_t>(rewritten);
    totals.cbsRewritten += static_cast<uint64_t>(rewritten);
}

// After the per-eye passes, at the first pass at output resolution (DLSS: taller than the eye targets) or the frame's
// end: the lit scene colour (the base pass's target 0, lighting added into it) twin against the eye's.
// With the light gate: every other eye-size target the per-eye passes drawn again wrote this frame (AO, reflections),
// twin against eye, as it stands now (UE reuses its targets: the last pass into each is named). Which stage a
// difference in the light comes from.
std::unordered_map<int, int> stageImages;  // per format and eye
// ---- The pass comparison of a dump frame (development builds only: Ctrl+Alt+D) ---------------------------------------
// RenderDoc can't be used with ACC's DLSS on, so the frame's own passes are compared live instead: after every per-eye
// pass drawn again for a focus view, what it wrote for the focus view against what the game wrote for the eye at the
// same scene points (the gates' comparison), pass by pass, in the log (`acc api focus: dump pass`). The first pass where
// a target's agreement falls is where an artefact comes in: such passes are marked, and for up to 8 of them the three
// panels (focus | eye | where they differ), the pass's inputs and its shaders' disassembly are saved. Nothing without
// the key.
void dump_bound_shaders(ID3D11DeviceContext* context, const wchar_t* name);
// MVR's census (MV1, acc_api_focus_shaders): the vertex shaders of ACC's two-eye scene draws, how many of them were
// made after the session (their code kept: a twin can be made), each one's code written once to logs\shaders (local
// only: the game's code) for the offline twin tests (sim_qvfr_tests nvapi_stereo_check / dxbc_patch_test <folder>).
void mvr_census_draw(ID3D11DeviceContext* context, int kind);
struct DumpTarget {
    double agree[2] = {-1, -1};  // as the last pass left it, per eye (-1: not compared yet)
    int id = 0;
};
std::unordered_map<ID3D11Texture2D*, DumpTarget> dumpTargets;  // by the game's texture, for the dump frame
uint64_t dumpTargetsFrame = ~0ull;
unsigned dumpPass = 0, dumpMarked = 0;

void dump_pass(int e, ID3D11View* game, ID3D11View* twin, const char* kind, UINT a, UINT b) {
    if (!dumpNow || !game || !twin || (e != 0 && e != 1) || !eyes[e].valid || !focusW)
        return;
    ComPtr<ID3D11Resource> gr, tr;
    game->GetResource(&gr);
    twin->GetResource(&tr);
    ComPtr<ID3D11Texture2D> gt, tt;
    if (!gr || !tr || FAILED(gr.As(&gt)) || FAILED(tr.As(&tt)))
        return;
    D3D11_TEXTURE2D_DESC d{};
    gt->GetDesc(&d);
    if (*size_class(d.Width, d.Height) != 'E' || !colour_supported(d.Format))
        return;
    if (dumpTargetsFrame != fs.frame) {
        dumpTargetsFrame = fs.frame;
        dumpTargets.clear();
        dumpPass = dumpMarked = 0;
    }
    const unsigned pass = ++dumpPass;
    ++totals.dumpPasses;
    DumpTarget& target = dumpTargets[gt.Get()];
    if (!target.id)
        target.id = static_cast<int>(dumpTargets.size());
    const D3D11_BOX focusBox = {static_cast<UINT>(focus_x0(e)), 0, 0, static_cast<UINT>(focus_x0(e) + focusW),
                                static_cast<UINT>(focusH), 1};
    const D3D11_BOX box = eye_box(e, gt.Get());
    Readback focusR, eyeR;
    if (!read_back(tt.Get(), &focusBox, focusR) || !read_back(gt.Get(), &box, eyeR)) {
        simqvfr::logf("acc api focus: dump pass %u (%s %u %u) eye %d target %d (format %d): not read back", pass, kind, a, b, e,
                      target.id, static_cast<int>(d.Format));
        return;
    }
    const auto close = [](const float (&p)[4], const float (&q)[4]) {
        for (int c = 0; c < 3; ++c)
            if (!(std::fabs(p[c] - q[c]) <= 0.03f + 0.05f * std::max(std::fabs(p[c]), std::fabs(q[c]))))
                return false;
        return true;
    };
    // Points 4 pixels apart, and blocks of an eighth of the view: the block that differs most says where to look.
    constexpr int kBlocks = 8;
    uint64_t n = 0, agree = 0, blockN[kBlocks][kBlocks] = {}, blockBad[kBlocks][kBlocks] = {};
    double sumF = 0, sumE = 0;
    for (int y = 2; y < focusH - 2; y += 4)
        for (int x = 2; x < focusW - 2; x += 4) {
            int ex, ey;
            eye_texel(e, x, y, ex, ey);
            float cf[4], ce[4];
            if (!colour_at(focusR, focus_x0(e) + x, y, cf) || !colour_at(eyeR, ex, ey, ce))
                continue;
            const bool same = close(cf, ce);
            ++n;
            agree += same ? 1 : 0;
            sumF += cf[0] + cf[1] + cf[2];
            sumE += ce[0] + ce[1] + ce[2];
            const int bx = std::min(kBlocks - 1, x * kBlocks / focusW), by = std::min(kBlocks - 1, y * kBlocks / focusH);
            ++blockN[by][bx];
            blockBad[by][bx] += same ? 0 : 1;
        }
    if (!n)
        return;
    const double share = static_cast<double>(agree) / static_cast<double>(n);
    int wx = 0, wy = 0;
    double worst = 0;
    for (int by = 0; by < kBlocks; ++by)
        for (int bx = 0; bx < kBlocks; ++bx) {
            const double bad = blockN[by][bx] ? static_cast<double>(blockBad[by][bx]) / static_cast<double>(blockN[by][bx]) : 0;
            if (bad > worst) {
                worst = bad;
                wx = bx;
                wy = by;
            }
        }
    const double before = target.agree[e];
    // Marked: the target's agreement fell by 2 points or more in this pass, or its first pass left it under 97%.
    const bool marked = before < 0 ? share < 0.97 : share < before - 0.02;
    target.agree[e] = share;
    char was[48] = "its first pass";
    if (before >= 0)
        std::snprintf(was, sizeof(was), "was %.2f%%", before * 100);
    simqvfr::logf("acc api focus: dump pass %u (%s %u %u) eye %d target %d (format %d): %.2f%% of points agree (%s); mean focus "
                  "| eye %.4f | %.4f; the block that differs most %d,%d of %dx%d (%.0f%% of its points)%s",
                  pass, kind, a, b, e, target.id, static_cast<int>(d.Format), share * 100, was, sumF / static_cast<double>(n),
                  sumE / static_cast<double>(n), wx, wy, kBlocks, kBlocks, worst * 100, marked ? "  <-- MARKED" : "");
    // (images also of the resampled passes that differ at all: 2026-11-27, the reflections' filtered image under the
    // reflection pass, 98% overall but the place that matters unseen)
    if (!marked && !(kind[0] == 'r' && share < 0.995))
        return;
    if (marked)
        ++totals.dumpPassesMarked;
    if (dumpMarked++ >= 40)
        return;
    const std::wstring name = L"acc-dump-" + std::to_wstring(dumpFrame) + L"-pass" + std::to_wstring(pass) + L"-eye" +
                              std::to_wstring(e);
    char what[96];
    std::snprintf(what, sizeof(what), "dump pass %u eye %d target %d", pass, e, target.id);
    save_panels(name + L".png", what, share, [&](int x, int y, uint8_t (&px)[3][3]) {
        int ex, ey;
        eye_texel(e, x, y, ex, ey);
        float cf[4] = {}, ce[4] = {};
        colour_at(focusR, focus_x0(e) + x, y, cf);
        colour_at(eyeR, ex, ey, ce);
        for (int c = 0; c < 3; ++c) {
            px[0][c] = tone(cf[c]);
            px[1][c] = tone(ce[c]);
        }
        if (close(cf, ce)) {
            const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
            px[2][0] = px[2][1] = px[2][2] = g;
        } else {
            px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
        }
    }, true);
    // The pass's inputs as the game bound them (its state is back by now), and its shaders.
    const bool compute = kind[0] == 'c';
    ID3D11ShaderResourceView* srvs[16] = {};
    if (compute)
        context1->CSGetShaderResources(0, 16, srvs);
    else
        context1->PSGetShaderResources(0, 16, srvs);
    std::string inputs;
    for (int i = 0; i < 16; ++i)
        if (srvs[i]) {
            std::string one;
            describe_resource(srvs[i], one);
            inputs += " t" + std::to_string(i) + " " + one + ";";
            srvs[i]->Release();
        }
    simqvfr::logf("acc api focus: dump pass %u inputs:%s", pass, inputs.empty() ? " none" : inputs.c_str());
    if (!compute)
        dump_bound_shaders(context1.Get(), name.c_str());
}

void stage_gate() {
    int compared = 0;
    double worst = 1;
    for (size_t t = 0; t < stageTargets.size(); ++t) {
        const StageTarget& st = stageTargets[t];
        D3D11_TEXTURE2D_DESC d{};
        st.eye->GetDesc(&d);
        Readback focusR;
        if (!colour_supported(d.Format) || !read_back(st.twin.Get(), nullptr, focusR))
            continue;
        ++compared;
        double agreeEye[2] = {0, 0}, meanF[2] = {0, 0}, meanE[2] = {0, 0};
        for (int e = 0; e < 2; ++e) {
            if (!eyes[e].valid)
                continue;
            const D3D11_BOX box = eye_box(e, st.eye.Get());
            Readback eyeR;
            if (!read_back(st.eye.Get(), &box, eyeR))
                continue;
            const auto close = [](const float (&a)[4], const float (&b)[4]) {
                for (int c = 0; c < 3; ++c)
                    if (!(std::fabs(a[c] - b[c]) <= 0.03f + 0.05f * std::max(std::fabs(a[c]), std::fabs(b[c]))))
                        return false;
                return true;
            };
            uint64_t n = 0, agree = 0;
            double sumF = 0, sumE = 0;
            for (int y = 2; y < focusH - 2; y += 4)
                for (int x = 2; x < focusW - 2; x += 4) {
                    int ex, ey;
                    eye_texel(e, x, y, ex, ey);
                    float cf[4], ce[4];
                    if (!colour_at(focusR, focus_x0(e) + x, y, cf) || !colour_at(eyeR, ex, ey, ce))
                        continue;
                    ++n;
                    agree += close(cf, ce) ? 1 : 0;
                    sumF += cf[0] + cf[1] + cf[2];
                    sumE += ce[0] + ce[1] + ce[2];
                }
            agreeEye[e] = n ? static_cast<double>(agree) / n : 0;
            meanF[e] = n ? sumF / n : 0;
            meanE[e] = n ? sumE / n : 0;
            worst = std::min(worst, agreeEye[e]);
            int& images = stageImages[static_cast<int>(d.Format) * 2 + e];
            if (agreeEye[e] < 0.95 && images < (gatesTaken >= 4 ? 4 : 2)) {  // the first gates are often the garage's
                ++images;
                char what[80];
                std::snprintf(what, sizeof(what), "stage gate %u target %zu (format %d) eye %d", gatesTaken, t,
                              static_cast<int>(d.Format), e);
                save_panels(L"acc-focus-stage-gate" + std::to_wstring(gatesTaken) + L"-f" +
                                std::to_wstring(static_cast<int>(d.Format)) + L"-" + std::to_wstring(t) + L"-eye" +
                                std::to_wstring(e) + L".png",
                            what, agreeEye[e], [&](int x, int y, uint8_t (&px)[3][3]) {
                                int ex, ey;
                                eye_texel(e, x, y, ex, ey);
                                float cf[4] = {}, ce[4] = {};
                                colour_at(focusR, focus_x0(e) + x, y, cf);
                                colour_at(eyeR, ex, ey, ce);
                                for (int c = 0; c < 3; ++c) {
                                    px[0][c] = tone(cf[c]);
                                    px[1][c] = tone(ce[c]);
                                }
                                if (close(cf, ce)) {
                                    const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                                    px[2][0] = px[2][1] = px[2][2] = g;
                                } else {
                                    px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                                }
                            });
            }
        }
        simqvfr::logf("acc api focus: stage gate %u frame %llu target %zu (format %d, %u per-eye passes drawn again into it, "
                      "the last %s): %.2f%% / %.2f%% of points agree (eye 0 / eye 1, within 0.03 + 5%%); mean focus | eye "
                      "%.4f | %.4f and %.4f | %.4f",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), t, static_cast<int>(d.Format), st.writes, st.last,
                      agreeEye[0] * 100, agreeEye[1] * 100, meanF[0], meanE[0], meanF[1], meanE[1]);
    }
    totals.stageTargets = compared;
    totals.lastStageWorst = worst;
}

int lightImages[2] = {0, 0}, flipImages[2] = {0, 0};
void light_gate() {
    fs.lightDone = true;
    stage_gate();
    if (!eyeTargets[0] || !twinTargets[0])
        return;
    ++totals.lightGates;
    D3D11_TEXTURE2D_DESC d{};
    eyeTargets[0]->GetDesc(&d);
    Readback focusR;
    if (!colour_supported(d.Format) || !read_back(twinTargets[0].Get(), nullptr, focusR))
        return;
    double agreeEye[2] = {0, 0}, ratioEye[2] = {0, 0}, blockEye[2] = {0, 0};
    for (int e = 0; e < 2; ++e) {
        if (!eyes[e].valid)
            continue;
        const D3D11_BOX box = eye_box(e, eyeTargets[0].Get());
        Readback eyeR;
        if (!read_back(eyeTargets[0].Get(), &box, eyeR))
            continue;
        const auto close = [](const float (&a)[4], const float (&b)[4]) {
            for (int c = 0; c < 3; ++c) {
                const float x = a[c], y = b[c];
                if (!(std::fabs(x - y) <= 0.03f + 0.05f * std::max(std::fabs(x), std::fabs(y))))
                    return false;
            }
            return true;
        };
        uint64_t n = 0, agree = 0;
        double sumF = 0, sumE = 0;
        // The same over 32x32-pixel blocks' means: point samples differ by sampling alone (150% density, jitter,
        // fine detail), a lighting difference stays in the means.
        constexpr int kBlock = 32;
        const int bw = (focusW + kBlock - 1) / kBlock, bh = (focusH + kBlock - 1) / kBlock;
        std::vector<float> blockF(static_cast<size_t>(bw) * bh * 3, 0.0f), blockE(blockF.size(), 0.0f);
        std::vector<int> blockN(static_cast<size_t>(bw) * bh, 0);
        // The flip check (contact shadows, 2026-11-16): on the old views4 path the box showed regions lit in one view and
        // shadowed in the other (a sunlit strip on the dash shadowed inside the box, lit just outside) that the 32-pixel
        // means passed. 16-pixel blocks' brightness, a block flipped where one view's is over twice the other's, and the
        // largest connected region of flipped blocks one way: a shadow edge a pixel off makes thin lines, a flip areas.
        constexpr int kFlipBlock = 16;
        const int fbw = (focusW + kFlipBlock - 1) / kFlipBlock, fbh = (focusH + kFlipBlock - 1) / kFlipBlock;
        std::vector<float> flipF(static_cast<size_t>(fbw) * fbh, 0.0f), flipE(flipF.size(), 0.0f);
        std::vector<int> flipN(flipF.size(), 0);
        for (int y = 2; y < focusH - 2; y += 4)
            for (int x = 2; x < focusW - 2; x += 4) {
                int ex, ey;
                eye_texel(e, x, y, ex, ey);
                float cf[4], ce[4];
                if (!colour_at(focusR, focus_x0(e) + x, y, cf) || !colour_at(eyeR, ex, ey, ce))
                    continue;
                ++n;
                agree += close(cf, ce) ? 1 : 0;
                sumF += cf[0] + cf[1] + cf[2];
                sumE += ce[0] + ce[1] + ce[2];
                const size_t fb = static_cast<size_t>(y / kFlipBlock) * fbw + x / kFlipBlock;
                flipF[fb] += cf[0] + cf[1] + cf[2];
                flipE[fb] += ce[0] + ce[1] + ce[2];
                ++flipN[fb];
                const size_t b = static_cast<size_t>(y / kBlock) * bw + x / kBlock;
                ++blockN[b];
                for (int c = 0; c < 3; ++c) {
                    blockF[b * 3 + c] += cf[c];
                    blockE[b * 3 + c] += ce[c];
                }
            }
        uint64_t blocks = 0, blocksAgree = 0;
        size_t worst = 0;
        float worstBy = -1, worstF = 0, worstE = 0;
        double capF = 0, capE = 0;  // the brightness with each block's mean capped at 3 (what tone mapping keeps)
        for (size_t b = 0; b < blockN.size(); ++b)
            if (blockN[b]) {
                float mf[4] = {}, me[4] = {};
                for (int c = 0; c < 3; ++c) {
                    mf[c] = blockF[b * 3 + c] / blockN[b];
                    me[c] = blockE[b * 3 + c] / blockN[b];
                }
                ++blocks;
                blocksAgree += close(mf, me) ? 1 : 0;
                const float sf = mf[0] + mf[1] + mf[2], se = me[0] + me[1] + me[2];
                capF += std::min(sf, 3.0f);
                capE += std::min(se, 3.0f);
                if (std::fabs(sf - se) > worstBy)
                    worstBy = std::fabs(sf - se), worst = b, worstF = sf, worstE = se;
            }
        if (gatesTaken <= 4)
            simqvfr::logf("acc api focus: light gate %u eye %d: the block that differs most at %d,%d (of %dx%d blocks): focus %.3f, "
                          "eye %.3f (r+g+b); the brightness with block means capped at 3: focus/eye %.3f",
                          gatesTaken, e, static_cast<int>(worst % bw), static_cast<int>(worst / bw), bw, bh, worstF, worstE,
                          capE > 0 ? capF / capE : 0);
        {  // the flip check's verdict
            std::vector<int8_t> flip(flipF.size(), 0);  // -1: the focus view darker, 1: brighter
            int lit = 0, darker = 0, brighter = 0;
            for (size_t b = 0; b < flip.size(); ++b) {
                if (flipN[b] < 4)
                    continue;
                const float f = flipF[b] / flipN[b], v = flipE[b] / flipN[b];
                if (std::max(f, v) < 0.06f)  // dark in both: no light to lose
                    continue;
                ++lit;
                if (std::fabs(f - v) > 0.09f && (f > 2 * v || v > 2 * f)) {
                    flip[b] = f > v ? 1 : -1;
                    ++(f > v ? brighter : darker);
                }
            }
            int largest = 0, largestAt = -1, largestSign = 0;
            std::vector<uint8_t> seen(flip.size(), 0);
            std::vector<int> stack;
            for (size_t b0 = 0; b0 < flip.size(); ++b0) {
                if (!flip[b0] || seen[b0])
                    continue;
                int size = 0;
                stack.assign(1, static_cast<int>(b0));
                seen[b0] = 1;
                while (!stack.empty()) {
                    const int b = stack.back();
                    stack.pop_back();
                    ++size;
                    const int bx = b % fbw, by = b / fbw;
                    const int next[4][2] = {{bx - 1, by}, {bx + 1, by}, {bx, by - 1}, {bx, by + 1}};
                    for (const auto& q : next) {
                        if (q[0] < 0 || q[1] < 0 || q[0] >= fbw || q[1] >= fbh)
                            continue;
                        const int nb = q[1] * fbw + q[0];
                        if (!seen[nb] && flip[nb] == flip[b0]) {
                            seen[nb] = 1;
                            stack.push_back(nb);
                        }
                    }
                }
                if (size > largest)
                    largest = size, largestAt = static_cast<int>(b0), largestSign = flip[b0];
            }
            totals.lastFlipLargest[e] = largest;
            totals.lastFlipShare[e] = lit ? static_cast<double>(darker + brighter) / lit : 0;
            simqvfr::logf("acc api focus: flip check %u eye %d: %d of %d lit 16-pixel blocks lit in one view and dark in the "
                          "other (over 2x: the focus view darker in %d, brighter in %d); the largest region %d blocks%s%s",
                          gatesTaken, e, darker + brighter, lit, darker, brighter, largest,
                          largestAt < 0 ? "" : largestSign < 0 ? ", the focus view darker, from block " : ", the focus view brighter, from block ",
                          largestAt < 0 ? "" : (std::to_string(largestAt % fbw) + "," + std::to_string(largestAt / fbw) + " of " +
                                                std::to_string(fbw) + "x" + std::to_string(fbh)).c_str());
            if (largest >= 6 && flipImages[e] < 3) {  // where: the two views and the flipped blocks
                ++flipImages[e];
                char what[80];
                std::snprintf(what, sizeof(what), "flip check %u eye %d", gatesTaken, e);
                save_panels(L"acc-focus-flip-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what,
                            totals.lastFlipShare[e], [&](int x, int y, uint8_t (&px)[3][3]) {
                                int ex, ey;
                                eye_texel(e, x, y, ex, ey);
                                float cf[4] = {}, ce[4] = {};
                                colour_at(focusR, focus_x0(e) + x, y, cf);
                                colour_at(eyeR, ex, ey, ce);
                                for (int c = 0; c < 3; ++c) {
                                    px[0][c] = tone(cf[c]);
                                    px[1][c] = tone(ce[c]);
                                }
                                const int8_t fl = flip[static_cast<size_t>(y / kFlipBlock) * fbw + x / kFlipBlock];
                                const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                                px[2][0] = fl < 0 ? 40 : fl > 0 ? 255 : g;   // the focus view darker: blue, brighter: yellow
                                px[2][1] = fl < 0 ? 90 : fl > 0 ? 220 : g;
                                px[2][2] = fl < 0 ? 255 : fl > 0 ? 0 : g;
                            });
            }
        }
        blockEye[e] = blocks ? static_cast<double>(blocksAgree) / blocks : 0;
        agreeEye[e] = n ? static_cast<double>(agree) / n : 0;
        ratioEye[e] = sumE > 0 ? sumF / sumE : 0;
        totals.lastLightAgree[e] = agreeEye[e];
        totals.lastLightRatio[e] = ratioEye[e];
        if (agreeEye[e] < 0.95 && lightImages[e] < (gatesTaken >= 4 ? 4 : 2)) {
            ++lightImages[e];
            char what[80];
            std::snprintf(what, sizeof(what), "light gate %u eye %d", gatesTaken, e);
            save_panels(L"acc-focus-light-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what,
                        agreeEye[e], [&](int x, int y, uint8_t (&px)[3][3]) {
                            int ex, ey;
                            eye_texel(e, x, y, ex, ey);
                            float cf[4] = {}, ce[4] = {};
                            colour_at(focusR, focus_x0(e) + x, y, cf);
                            colour_at(eyeR, ex, ey, ce);
                            for (int c = 0; c < 3; ++c) {
                                px[0][c] = tone(cf[c]);
                                px[1][c] = tone(ce[c]);
                            }
                            if (close(cf, ce)) {
                                const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                                px[2][0] = px[2][1] = px[2][2] = g;
                            } else {
                                px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                            }
                        });
        }
    }
    simqvfr::logf("acc api focus: light gate %u frame %llu (scene colour, format %d, after %llu per-eye draws and %llu "
                  "dispatches drawn again, %llu of them the HZB's): %.2f%% / %.2f%% of points agree (eye 0 / eye 1, within 0.03 + 5%%); focus/eye "
                  "brightness %.3f / %.3f; 32-pixel block means agree %.2f%% / %.2f%%",
                  gatesTaken, static_cast<unsigned long long>(fs.frame), static_cast<int>(d.Format),
                  static_cast<unsigned long long>(fs.eyeDraws), static_cast<unsigned long long>(fs.eyeDispatches),
                  static_cast<unsigned long long>(fs.hzbDispatches), agreeEye[0] * 100, agreeEye[1] * 100, ratioEye[0], ratioEye[1],
                  blockEye[0] * 100, blockEye[1] * 100);
    for (int e = 0; e < 2; ++e)
        rt_gate_note(3, agreeEye[e], ratioEye[e]);
}

// Output resolution: a target or UAV taller than the eye pair's (DLSS's 5190x4168): the per-eye passes are over.
bool past_scene(ID3D11View* v) { return scene_end_rule(v) != pc::kSceneNotEnded; }
int scene_end_rule(ID3D11View* v) {
    if (acc_dlss_now())  // ACC's DLSS has run this frame (at DLAA its output is no taller than the eyes)
        return pc::scene_end(true, false, 0, eyeBuffer[1]);
    if (!v)
        return pc::kSceneNotEnded;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    ComPtr<ID3D11Texture2D> t;
    if (!r || FAILED(r.As(&t)))
        return pc::kSceneNotEnded;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    return pc::scene_end(false, true, d.Height, eyeBuffer[1]);
}

// R1 step 5: at the scene's end (the first pass at output resolution), each focus view's lit scene colour through
// DLAA with its own history (focus_dlaa.h), from this frame's twins and focus Views. Log only so far: the output
// stays in its own texture.
// A format's typeless family (copies need the same one).
int typeless_family(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
            return 1;
        case DXGI_FORMAT_R11G11B10_FLOAT: return 2;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return 3;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return 4;
        default: return 100 + static_cast<int>(f);
    }
}
unsigned dlssTwinLogged = 0;
// The game's local video memory as the adapter counts it (this process): budget and use, MB.
void log_vram(const char* when) {
    static ComPtr<IDXGIAdapter3> adapter;
    static bool tried = false;
    if (!tried && device) {
        tried = true;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> a;
        if (SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&a)))
            a.As(&adapter);
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO m{};
    if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m)))
        return;
    simqvfr::logf("acc api focus: video memory %s: %llu MB used of a %llu MB budget (twins: %zu textures)", when,
                  static_cast<unsigned long long>(m.CurrentUsage >> 20), static_cast<unsigned long long>(m.Budget >> 20),
                  twinTextures.size());
}
uint64_t dlaaCopiedSeq = 0;  // ACC's last DLSS evaluation whose output twin got its focus view's DLAA image
unsigned toneProbeLogs = 0;
// Periphery DLAA: ACC evaluates DLSS once per eye (its colour subrect at 0 or at the right eye's x), each into a texture
// of its own from a pool (2026-11-24 12:04: the textures change from frame to frame), and its post chain reads that
// texture, drawn again from its twin: each new evaluation's output twin takes its eye's focus DLAA image, once our
// DLAA has run this frame. Called from the observers (the evaluation itself is inside NGX).
void copy_dlaa_into_outputs(ID3D11DeviceContext* context) {
    if (!fs.dlaaDone || !acc_output_eye_size() || outW != focusW || outH != focusH)
        return;
    const uint64_t seq = periphery_dlaa_sequence();
    if (seq == dlaaCopiedSeq)
        return;
    PeripheryDlaaEval two[2];
    periphery_dlaa_last_two(two);
    for (const PeripheryDlaaEval& ev : two) {
        if (!ev.sequence || ev.sequence <= dlaaCopiedSeq || ev.sequence <= accEvalSeen)
            continue;  // copied already, or of an earlier frame
        const int e = ev.colourBase[0] > 0 ? 1 : 0;
        ID3D11Texture2D* out = focus_dlaa_output(e);
        ID3D11Texture2D* twin = twin_texture(static_cast<ID3D11Resource*>(ev.output));
        if (!out || !twin)
            continue;
        D3D11_TEXTURE2D_DESC td{}, od{};
        twin->GetDesc(&td);
        out->GetDesc(&od);
        if (typeless_family(od.Format) != typeless_family(td.Format)) {
            ++totals.dlssTwinRefused;  // (phase 8: per window in the ledger)
            // Always logged once per pair of formats a session (accset4-6: a shared counter capped it and the refusal
            // that blackened the focus views at Effects below Epic went unlogged for two runs)
            static std::set<std::pair<int, int>> refusedPairs;
            if (refusedPairs.insert({static_cast<int>(td.Format), static_cast<int>(od.Format)}).second)
                simqvfr::logf("acc api focus: ACC's DLSS output twin (format %d) can't take the focus DLAA image (format %d): "
                              "the focus views read an image never written (acc_dlaa_output_format=%d)",
                              static_cast<int>(td.Format), static_cast<int>(od.Format),
                              fixDlaaOutFormat.load(std::memory_order_relaxed) ? 1 : 0);
            continue;
        }
        // Where in the twin: each evaluation writes its own texture at its output corner (0,0 for both eyes, 12:04), and
        // the right eye's tone pass reads its texture there, at the left slot (12:13: the right focus view's final image
        // a stale picture while its slot alone was filled). Both slots take it: the pass's own UV decides which it reads.
        const D3D11_BOX box = {0, 0, 0, static_cast<UINT>(focusW), static_cast<UINT>(focusH), 1};
        if (two[0].output == two[1].output)  // one texture for both eyes: each its own slot
            simqvfr::copy_region(context, twin, 0, static_cast<UINT>(focus_x0(e)), 0, 0, out, 0, &box, "api_focus.cpp:6803");
        else
            for (int slot = 0; slot < 2; ++slot)
                simqvfr::copy_region(context, twin, 0, static_cast<UINT>(focus_x0(slot)), 0, 0, out, 0, &box, "api_focus.cpp:6806");
        if (dlssTwinLogged < 4) {
            ++dlssTwinLogged;
            simqvfr::logf("acc api focus: periphery DLAA: eye %d's DLSS evaluation %llu (colour subrect at %u) wrote %p "
                          "%ux%u; its twin %ux%u holds the focus view's DLAA image for the post chain drawn again",
                          e, static_cast<unsigned long long>(ev.sequence), ev.colourBase[0], ev.output, ev.outputSize[0],
                          ev.outputSize[1], td.Width, td.Height);
        }
    }
    dlaaCopiedSeq = seq;
}
void run_focus_dlaa(ID3D11DeviceContext* context) {
    flush_batch(4);
    fs.dlaaDone = true;
    if (!config.dlaa || !frameColourTwin || !twinDepth || !focusW || ab_skips(3))
        return;
    FocusDlaaFrame f;
    f.colour = frameColourTwin.Get();
    f.depth = twinDepth.Get();
    f.velocity = frameVelocityTwin.Get();
    f.width = static_cast<unsigned>(focusW);
    f.height = static_cast<unsigned>(focusH);
    f.outWidth = static_cast<unsigned>(outW);
    f.outHeight = static_cast<unsigned>(outH);
    f.preset = focusPreset;
    f.evaluate = config.dlaaEvaluate;
    if (fixDlaaOutFormat.load(std::memory_order_relaxed)) {  // (acc_dlaa_output_format: ACC's DLSS output twin's format)
        PeripheryDlaaEval two[2];
        periphery_dlaa_last_two(two);
        if (two[0].sequence && two[0].output) {  // (ACC's own output: its twin is made in its format)
            ComPtr<ID3D11Texture2D> t;
            if (SUCCEEDED(static_cast<ID3D11Resource*>(two[0].output)->QueryInterface(IID_PPV_ARGS(&t)))) {
                D3D11_TEXTURE2D_DESC td{};
                t->GetDesc(&td);
                f.outFormat = td.Format;
            }
        }
    }
    f.reset = abResetDlaa;
    abResetDlaa = false;
    for (int e = 0; e < 2; ++e) {
        const EyeFocus& ef = eyes[e];
        if (!ef.valid || ef.focusViewFrame != fs.frame)
            continue;
        f.views[e].valid = true;
        f.views[e].x = static_cast<unsigned>(focus_x0(e));
        std::memcpy(f.views[e].clipToPrevClip, ef.focusClipToPrevClip, sizeof(ef.focusClipToPrevClip));
        std::memcpy(f.views[e].jitter, ef.focusJitter, sizeof(ef.focusJitter));
    }
    const double t0 = qpc_ms();
    simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, kGpuDlaa);
    if (focus_dlaa_run(device.Get(), context, f)) {
        ++totals.dlaaRuns;
        ++windowDlaaRuns;
        enter_post_phase();  // ACC's post chain at the shown size from here (modes below DLAA)
        copy_dlaa_into_outputs(context);
        // Periphery DLAA: ACC's post chain reads its DLSS output at the eyes' size and is drawn again from the twins, so
        // that output's twin takes each focus view's DLAA image (NGX's own writes to it aren't draws we see).
        if (false) {
            // (replaced by copy_dlaa_into_outputs, after each of ACC's evaluations) Each eye's own evaluation's output (the right eye's subrect at x > 0 of the same texture, or a texture of
            // its own; the right focus view showed bloom alone when only the last output's twin was filled, 11:58).
            PeripheryDlaaEval two[2];
            periphery_dlaa_last_two(two);
            for (int k = 0; k < 2; ++k) {
                const PeripheryDlaaEval& ev = two[k];
                if (!ev.sequence)
                    continue;
                const bool shared = two[0].output == two[1].output;
                const int eyeOf = shared ? (ev.outBase[0] > 0 ? 1 : 0) : k;
                ID3D11Texture2D* twin = twin_texture(static_cast<ID3D11Resource*>(ev.output));
                if (!twin)
                    continue;
                D3D11_TEXTURE2D_DESC td{};
                twin->GetDesc(&td);
                for (int e = 0; e < 2; ++e)
                    if (ID3D11Texture2D* out = shared || e == eyeOf ? focus_dlaa_output(e) : nullptr) {
                        D3D11_TEXTURE2D_DESC od{};
                        out->GetDesc(&od);
                        const D3D11_BOX box = {0, 0, 0, static_cast<UINT>(focusW), static_cast<UINT>(focusH), 1};
                        if (od.Format == td.Format || typeless_family(od.Format) == typeless_family(td.Format))
                            simqvfr::copy_region(context, twin, 0, static_cast<UINT>(focus_x0(e)), 0, 0, out, 0, &box, "api_focus.cpp:6874");
                        else if (dlssTwinLogged++ < 2)
                            simqvfr::logf("acc api focus: ACC's DLSS output twin (format %d) can't take the focus DLAA "
                                          "image (format %d)", static_cast<int>(td.Format), static_cast<int>(od.Format));
                    }
                if (dlssTwinLogged < 2) {
                    ++dlssTwinLogged;
                    simqvfr::logf("acc api focus: periphery DLAA: ACC's DLSS output %p %ux%u (at %u,%u; %s) is the eyes' size; "
                                  "its post chain drawn again for the focus views from a twin %ux%u holding %s",
                                  ev.output, ev.outputSize[0], ev.outputSize[1], ev.outBase[0], ev.outBase[1],
                                  shared ? "both eyes in one texture" : "a texture per eye", td.Width, td.Height,
                                  shared ? "both focus views' DLAA images" : (eyeOf ? "the right focus view's DLAA image"
                                                                                     : "the left focus view's DLAA image"));
                }
                if (shared)
                    break;  // both copied into the one twin
            }
        }
    }
    if (dumpNow) {  // what DLAA took and gave (development builds: Ctrl+Alt+D)
        dump_texture(frameColourTwin.Get(), "focus-colour");
        dump_texture(twinDepth.Get(), "focus-depth");
        // Each eye's HZB (mip 0) and its focus twin, with the eye the code took it for (the orange block on first
        // load: both HZBs were taken for the right eye's at a 40% launch until a rebuild, 2026-11-25 analysis).
        int hzbN = 0;
        for (const auto& [res, eyeOf] : mipTwinEye) {
            const std::string tag = "hzb" + std::to_string(hzbN++) + "-eye" + std::to_string(eyeOf);
            dump_texture(static_cast<ID3D11Texture2D*>(res), tag);
            if (const auto tw = twinTextures.find(res); tw != twinTextures.end())
                dump_texture(tw->second.texture.Get(), tag + "-twin");
        }
        dump_texture(frameVelocityTwin.Get(), "focus-velocity");
        for (int e = 0; e < 2; ++e) {
            dump_texture(focus_dlaa_vectors(e), "focus-vectors-" + std::to_string(e));
            dump_texture(focus_dlaa_output(e), "focus-dlaa-" + std::to_string(e));
            const EyeFocus& ef = eyes[e];
            simqvfr::logf("acc api focus: dump: focus view %d at x %d of the pair (%dx%d): jitter %.4f, %.4f (clip units; "
                          "%.3f, %.3f focus px), the remap a %.4f b %.4f c %.4f d %.4f, the box's tangents %.4f..%.4f x "
                          "%.4f..%.4f of the eye's %.4f..%.4f x %.4f..%.4f",
                          e, focus_x0(e), focusW, focusH, ef.focusJitter[0], ef.focusJitter[1], ef.focusJitter[0] * focusW / 2,
                          -ef.focusJitter[1] * focusH / 2, ef.now.a, ef.now.b, ef.now.c, ef.now.d, ef.box.focusTan[0],
                          ef.box.focusTan[1], ef.box.focusTan[2], ef.box.focusTan[3], ef.box.eyeTan[0], ef.box.eyeTan[1],
                          ef.box.eyeTan[2], ef.box.eyeTan[3]);
        }
    }
    windowDlaaMs += qpc_ms() - t0;
}

// The pixel of an eye's image `w` x `h` (its own origin) seen at focus pixel (x, y) of eye `e`.
// `shown`: (x, y) a pixel of the focus view as shown (our DLSS output), else as drawn (the twins).
void output_texel(int e, double x, double y, double w, double h, int& ox, int& oy, bool shown) {
    const EyeFocus& ef = eyes[e];
    const double fw = shown ? outW : focusW, fh = shown ? outH : focusH;
    const double nfx = (x + 0.5) / fw * 2 - 1, nfy = 1 - (y + 0.5) / fh * 2;
    const double nex = (nfx - ef.now.b) / ef.now.a, ney = (nfy - ef.now.d) / ef.now.c;
    ox = static_cast<int>(std::floor((nex + 1) / 2 * w));
    oy = static_cast<int>(std::floor((1 - ney) / 2 * h));
}

// On a gate frame, at an eye's pass over its whole output rectangle (the tone mapper: a viewport half its target's
// width, taller than the eye targets, reading the eye's upscaled colour from its first input): the focus view's DLAA
// output against the eye's DLSS output at the same points (the focus view is drawn at the eye's output density),
// and the focus view's vectors against the game's own (its output-size vectors, as that eye's pass left them).
void dlaa_gate(ID3D11DeviceContext* context, const D3D11_VIEWPORT& vp, ID3D11RenderTargetView* rtv) {
    if (!rtv || !fs.dlaaDone || vp.Height <= eyeBuffer[1] || std::fabs(vp.TopLeftY) > 0.5f)
        return;
    ComPtr<ID3D11Resource> hold;
    ID3D11Texture2D* target = texture_of(rtv, hold);
    D3D11_TEXTURE2D_DESC td{};
    if (!target)
        return;
    target->GetDesc(&td);
    if (std::fabs(2 * vp.Width - td.Width) > 0.5f)
        return;
    const int e = vp.TopLeftX < 0.5f ? 0 : std::fabs(vp.TopLeftX - vp.Width) < 0.5f ? 1 : -1;
    if (e < 0 || fs.dlaaGated[e] || !eyes[e].valid)
        return;
    ID3D11ShaderResourceView* in = nullptr;
    context->PSGetShaderResources(0, 1, &in);
    ComPtr<ID3D11ShaderResourceView> inHold;
    inHold.Attach(in);
    ComPtr<ID3D11Resource> inRes;
    ID3D11Texture2D* eyeOut = texture_of(in, inRes);
    D3D11_TEXTURE2D_DESC od{};
    if (!eyeOut)
        return;
    eyeOut->GetDesc(&od);
    if (std::fabs(od.Height - vp.Height) > 0.5f || od.Width < vp.Width || !colour_supported(od.Format))
        return;
    fs.dlaaGated[e] = true;
    const double w = vp.Width, h = vp.Height;
    int x0, y0, x1, y1;
    output_texel(e, -0.5, -0.5, w, h, x0, y0, true);
    output_texel(e, outW - 0.5, outH - 0.5, w, h, x1, y1, true);
    D3D11_BOX box{};
    box.left = static_cast<UINT>(std::clamp(std::min(x0, x1) - 4, 0, static_cast<int>(od.Width) - 1));
    box.right = static_cast<UINT>(std::clamp(std::max(x0, x1) + 4, static_cast<int>(box.left) + 1, static_cast<int>(od.Width)));
    box.top = static_cast<UINT>(std::clamp(std::min(y0, y1) - 4, 0, static_cast<int>(od.Height) - 1));
    box.bottom = static_cast<UINT>(std::clamp(std::max(y0, y1) + 4, static_cast<int>(box.top) + 1, static_cast<int>(od.Height)));
    box.back = 1;
    ++totals.dlaaGates;
    // The vectors first (they need no DLAA): ours in focus pixels, the game's in whatever it writes.
    if (ID3D11Texture2D* ours = focus_dlaa_vectors(e); ours && gameVectors) {
        D3D11_TEXTURE2D_DESC gd{};
        gameVectors->GetDesc(&gd);
        Readback oursR, gameR;
        if (colour_supported(gd.Format) && gd.Width >= w && gd.Height >= h && read_back(ours, nullptr, oursR) &&
            read_back(gameVectors.Get(), &box, gameR)) {
            std::vector<double> rx, ry;
            uint64_t n = 0, moving = 0, same = 0, negated = 0;
            double sumO[2] = {0, 0}, sumG[2] = {0, 0};
            for (int y = 2; y < focusH - 2; y += 4)
                for (int x = 2; x < focusW - 2; x += 4) {
                    int ox, oy;
                    output_texel(e, x, y, w, h, ox, oy, false);
                    float o[4], g[4];
                    if (!colour_at(oursR, x, y, o) || !colour_at(gameR, ox, oy, g))
                        continue;
                    ++n;
                    sumO[0] += std::fabs(o[0]), sumO[1] += std::fabs(o[1]);
                    sumG[0] += std::fabs(g[0]), sumG[1] += std::fabs(g[1]);
                    if (std::fabs(o[0]) + std::fabs(o[1]) < 0.5f)
                        continue;
                    ++moving;
                    if (std::fabs(g[0]) > 1e-6f && std::fabs(o[0]) > 0.25f)
                        rx.push_back(o[0] / g[0]);
                    if (std::fabs(g[1]) > 1e-6f && std::fabs(o[1]) > 0.25f)
                        ry.push_back(o[1] / g[1]);
                    const auto nearly = [](float a, float b) { return std::fabs(a - b) <= 0.5f + 0.2f * std::fabs(a); };
                    same += nearly(o[0], g[0]) && nearly(o[1], g[1]) ? 1 : 0;
                    negated += nearly(o[0], -g[0]) && nearly(o[1], -g[1]) ? 1 : 0;
                }
            const auto median = [](std::vector<double>& v) {
                if (v.empty())
                    return 0.0;
                std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                return v[v.size() / 2];
            };
            const double mx = median(rx), my = median(ry);
            simqvfr::logf("acc api focus: dlaa gate %u eye %d vectors: ours (focus pixels, to where the point was) against the "
                          "game's %ux%u (format %d) at the same points: %llu of %llu points move by 0.5 px or more in ours; "
                          "of those equal to the game's as they are %.1f%%, to the game's negated %.1f%%; median ours/game x "
                          "%.4g (%zu) y %.4g (%zu); mean size ours %.3f, %.3f px, the game's %.5g, %.5g",
                          gatesTaken, e, gd.Width, gd.Height, static_cast<int>(gd.Format), static_cast<unsigned long long>(moving),
                          static_cast<unsigned long long>(n), moving ? 100.0 * same / moving : 0.0,
                          moving ? 100.0 * negated / moving : 0.0, mx, rx.size(), my, ry.size(), n ? sumO[0] / n : 0.0,
                          n ? sumO[1] / n : 0.0, n ? sumG[0] / n : 0.0, n ? sumG[1] / n : 0.0);
        }
    }
    ID3D11Texture2D* focusOut = focus_dlaa_output(e);
    Readback focusR, eyeR;
    if (!focusOut || !read_back(focusOut, nullptr, focusR) || !read_back(eyeOut, &box, eyeR)) {
        simqvfr::logf("acc api focus: dlaa gate %u eye %d: no DLAA output to compare (the vectors' line above stands)",
                      gatesTaken, e);
        return;
    }
    const auto close = [](const float (&a)[4], const float (&b)[4]) {
        for (int c = 0; c < 3; ++c)
            if (!(std::fabs(a[c] - b[c]) <= 0.03f + 0.05f * std::max(std::fabs(a[c]), std::fabs(b[c]))))
                return false;
        return true;
    };
    constexpr int kBlock = 32;
    const int bw = (outW + kBlock - 1) / kBlock, bh = (outH + kBlock - 1) / kBlock;
    std::vector<float> blockF(static_cast<size_t>(bw) * bh * 3, 0.0f), blockE(blockF.size(), 0.0f);
    std::vector<int> blockN(static_cast<size_t>(bw) * bh, 0);
    uint64_t n = 0, agree = 0;
    double sumF = 0, sumE = 0, edgeF = 0, edgeE = 0;
    const auto luma = [](const float (&c)[4]) { return (c[0] + c[1] + c[2]) / (1 + c[0] + c[1] + c[2]); };
    for (int y = 2; y < outH - 2; y += 4)
        for (int x = 2; x < outW - 3; x += 4) {
            int ox, oy, ox2, oy2;
            output_texel(e, x, y, w, h, ox, oy, true);
            output_texel(e, x + 1, y, w, h, ox2, oy2, true);
            float cf[4], ce[4], cf2[4], ce2[4];
            if (!colour_at(focusR, x, y, cf) || !colour_at(eyeR, ox, oy, ce) || !colour_at(focusR, x + 1, y, cf2) ||
                !colour_at(eyeR, ox2, oy2, ce2))
                continue;
            ++n;
            agree += close(cf, ce) ? 1 : 0;
            sumF += cf[0] + cf[1] + cf[2];
            sumE += ce[0] + ce[1] + ce[2];
            edgeF += std::fabs(luma(cf2) - luma(cf));  // detail one pixel apart: the focus view against the eye
            edgeE += std::fabs(luma(ce2) - luma(ce));
            const size_t b = static_cast<size_t>(y / kBlock) * bw + x / kBlock;
            ++blockN[b];
            for (int c = 0; c < 3; ++c) {
                blockF[b * 3 + c] += cf[c];
                blockE[b * 3 + c] += ce[c];
            }
        }
    uint64_t blocks = 0, blocksAgree = 0;
    for (size_t b = 0; b < blockN.size(); ++b)
        if (blockN[b]) {
            float mf[4] = {}, me[4] = {};
            for (int c = 0; c < 3; ++c) {
                mf[c] = blockF[b * 3 + c] / blockN[b];
                me[c] = blockE[b * 3 + c] / blockN[b];
            }
            ++blocks;
            blocksAgree += close(mf, me) ? 1 : 0;
        }
    const double pointAgree = n ? static_cast<double>(agree) / n : 0, blockAgree = blocks ? static_cast<double>(blocksAgree) / blocks : 0;
    totals.lastDlaaBlockAgree[e] = blockAgree;
    simqvfr::logf("acc api focus: dlaa gate %u frame %llu eye %d: the focus view's DLAA output against the eye's upscaled "
                  "colour (%gx%g of %ux%u, format %d): points agree %.2f%%, 32-pixel block means %.2f%%, focus/eye brightness "
                  "%.3f, detail one pixel apart focus/eye %.3f",
                  gatesTaken, static_cast<unsigned long long>(fs.frame), e, w, h, od.Width, od.Height, static_cast<int>(od.Format),
                  pointAgree * 100, blockAgree * 100, sumE > 0 ? sumF / sumE : 0.0, edgeE > 0 ? edgeF / edgeE : 0.0);
    rt_gate_note(4, pointAgree);
    if (dlaaImages[e] < (gatesTaken >= 4 ? 3 : 1)) {
        ++dlaaImages[e];
        char what[80];
        std::snprintf(what, sizeof(what), "dlaa gate %u eye %d", gatesTaken, e);
        save_panels(L"acc-focus-dlaa-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what, pointAgree,
                    [&](int x, int y, uint8_t (&px)[3][3]) {
                        int ox, oy;
                        output_texel(e, x, y, w, h, ox, oy, true);
                        float cf[4] = {}, ce[4] = {};
                        colour_at(focusR, x, y, cf);
                        colour_at(eyeR, ox, oy, ce);
                        for (int c = 0; c < 3; ++c) {
                            px[0][c] = tone(cf[c]);
                            px[1][c] = tone(ce[c]);
                        }
                        if (close(cf, ce)) {
                            const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                            px[2][0] = px[2][1] = px[2][2] = g;
                        } else {
                            px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                        }
                    });
    }
}

// ---- Diagnostics: a pass's shaders as Direct3D disassembles them ---------------------------------------------------
// (acc_api_focus_shaders, default 1 in this development build's settings; local only: the game's shader code.)
// The game's device on a vtable copy, CreateVertexShader and CreatePixelShader kept by the shader they made, so a
// pass whose parameters can't be read from their values (the tone mapper's vignette) can be read as code. Shaders made
// before the session aren't seen.
using CreateShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, void**);
constexpr int kCreateVertexShaderSlot = 12, kCreatePixelShaderSlot = 15, kCreateInputLayoutSlot = 11,
              kCreateComputeShaderSlot = 18;
CreateShaderFn originalCreateVs = nullptr, originalCreatePs = nullptr, originalCreateCs = nullptr;
// Input layouts with their elements and the signature they were made against: Sim-QVFR's own multi-view (SMVR) draws
// each instance twice, so a layout with per-instance data needs a twin with every per-instance step rate doubled.
using CreateInputLayoutFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*,
                                                        SIZE_T, ID3D11InputLayout**);
CreateInputLayoutFn originalCreateLayout = nullptr;
struct KeptLayout {
    std::vector<D3D11_INPUT_ELEMENT_DESC> elements;
    std::vector<std::string> names;  // the semantic names the elements point at
    std::vector<uint8_t> signature;
    bool perInstance = false;
};
std::unordered_map<void*, KeptLayout> layoutsKept;
std::mutex shaderMutex;
std::unordered_map<void*, std::vector<uint8_t>> shaderCode;
size_t shaderCodeBytes = 0;
simqvfr::ObjectVtable* shaderVtable = nullptr;
ID3D11Device* shaderDevice = nullptr;  // compared only

// [experiment] acc_mvr_late_twins (round 4's test build): D3D11's device creation hooked from xrCreateInstance to the
// game's first frame, so the shaders ACC makes before its session (UE's global shaders: "13 shaders without code",
// accfg10/11) are kept too. Their code is used (twins made) only while round 4 is on (late_twins_gated).
bool lateTwinsOn = false;          // the key, as read at launch
std::atomic<bool> beforeSession{false};  // the device creation hook is on: shaders kept now are "early"
std::unordered_set<void*> earlyShaders;  // (under shaderMutex) kept before the session's own hook
uint64_t earlyKept = 0;                  // how many (the log)
std::atomic<bool> earlyAny{false};       // earlyShaders isn't empty (no lock taken when it is)
// A shader kept before the session whose twins are off now (round 4 off, or acc_mvr_late_twins off): as if no code
bool late_twin_gated(const void* shader) {
    if (!earlyAny.load(std::memory_order_relaxed))
        return false;
    bool early = false;
    {
        std::lock_guard guard(shaderMutex);
        early = earlyShaders.count(const_cast<void*>(shader)) != 0;
    }
    return early && !(lateTwinsOn && rtCutsNow && rt4Now.fixes);
}
bool is_early_shader(const void* shader) {
    if (!earlyAny.load(std::memory_order_relaxed))
        return false;
    std::lock_guard guard(shaderMutex);
    return earlyShaders.count(const_cast<void*>(shader)) != 0;
}
void keep_shader(const void* code, SIZE_T size, void* shader) {
    if (!shader || !code || !size)
        return;
    std::lock_guard guard(shaderMutex);
    if (beforeSession.load(std::memory_order_relaxed)) {
        earlyShaders.insert(shader);
        ++earlyKept;
        earlyAny = true;
    } else if (!earlyShaders.empty()) {
        earlyShaders.erase(shader);  // (an address made again after the session: an ordinary shader now)
    }
    if (shaderCodeBytes + size > (512u << 20))
        return;
    auto& kept = shaderCode[shader];
    shaderCodeBytes += size - kept.size();
    kept.assign(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + size);
}

HRESULT STDMETHODCALLTYPE create_vs(ID3D11Device* dev, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage, void** shader) {
    const HRESULT hr = originalCreateVs(dev, code, size, linkage, shader);
    if (SUCCEEDED(hr) && shader)
        keep_shader(code, size, *shader);
    return hr;
}

HRESULT STDMETHODCALLTYPE create_layout(ID3D11Device* dev, const D3D11_INPUT_ELEMENT_DESC* el, UINT n, const void* sig,
                                        SIZE_T sigSize, ID3D11InputLayout** layout) {
    const HRESULT hr = originalCreateLayout(dev, el, n, sig, sigSize, layout);
    if (SUCCEEDED(hr) && layout && *layout && el && n && sig && sigSize) {
        KeptLayout k;
        k.elements.assign(el, el + n);
        for (UINT i = 0; i < n; ++i) {
            k.names.emplace_back(el[i].SemanticName ? el[i].SemanticName : "");
            k.perInstance = k.perInstance || el[i].InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA;
        }
        k.signature.assign(static_cast<const uint8_t*>(sig), static_cast<const uint8_t*>(sig) + sigSize);
        std::lock_guard guard(shaderMutex);
        if (layoutsKept.size() < 65536)
            layoutsKept[*layout] = std::move(k);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE create_ps(ID3D11Device* dev, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage, void** shader) {
    const HRESULT hr = originalCreatePs(dev, code, size, linkage, shader);
    if (SUCCEEDED(hr) && shader)
        keep_shader(code, size, *shader);
    return hr;
}

// A dump frame's dispatch: logs\acc-dump-<frame>-cs<n>-eye<e>.txt with the compute shader's disassembly, each bound
// parameter buffer's floats as the game wrote them and as the focus view gets them (differences marked), and each
// shader input's size, the game's and the focus view's.
unsigned dumpDispatchN = 0;
uint64_t dumpDispatchFrame = ~0ull;
void dump_dispatch(ID3D11DeviceContext* context, int e, UINT x, UINT y, ID3D11Buffer* const* game, ID3D11Buffer* const* focus,
                   ID3D11ShaderResourceView* const* srvs, ID3D11ShaderResourceView* const* srvTwin, int nSrv, bool pixel) {
    // (pixel: a full-screen draw's pixel shader instead, logs\acc-dump-<frame>-ps<n>-eye<e>.txt, x and y its vertex count
    // and instances; 2026-11-27, the reflection pass's parameters for the focus view and the eye side by side)
    if (dumpDispatchFrame != fs.frame) {
        dumpDispatchFrame = fs.frame;
        dumpDispatchN = 0;
    }
    if (dumpDispatchN >= 120)
        return;
    const unsigned n = dumpDispatchN++;
    const std::wstring path = std::wstring(simqvfr::log_directory()) + L"\\acc-dump-" + std::to_wstring(fs.frame) +
                              (pixel ? L"-ps" : L"-cs") + std::to_wstring(n) + L"-eye" + std::to_wstring(e) + L".txt";
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f)
        return;
    std::fprintf(f, pixel ? "draw %u vertices x %u instances, eye %d, frame %llu\n" : "dispatch %u x %u groups, eye %d, frame %llu\n",
                 x, y, e, static_cast<unsigned long long>(fs.frame));
    for (int i = 0; i < nSrv; ++i) {
        if (!srvs[i])
            continue;
        auto size_of = [](ID3D11ShaderResourceView* v, char* out, size_t cap) {
            ComPtr<ID3D11Resource> r;
            v->GetResource(&r);
            D3D11_RESOURCE_DIMENSION dim{};
            r->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                D3D11_TEXTURE2D_DESC d{};
                static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
                std::snprintf(out, cap, "2d %ux%u f%d", d.Width, d.Height, static_cast<int>(d.Format));
            } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
                D3D11_TEXTURE3D_DESC d{};
                static_cast<ID3D11Texture3D*>(r.Get())->GetDesc(&d);
                std::snprintf(out, cap, "3d %ux%ux%u f%d", d.Width, d.Height, d.Depth, static_cast<int>(d.Format));
            } else {
                std::snprintf(out, cap, "dim %d", static_cast<int>(dim));
            }
        };
        char a[64], b[64];
        size_of(srvs[i], a, sizeof(a));
        size_of(srvTwin[i] ? srvTwin[i] : srvs[i], b, sizeof(b));
        std::fprintf(f, "t%d game %s | focus %s%s\n", i, a, b, srvTwin[i] && srvTwin[i] != srvs[i] ? "" : " (the game's)");
    }
    for (int i = 0; i < kSlots; ++i) {
        if (!game[i])
            continue;
        const auto gs = shadows.find(game[i]);
        const std::vector<float>* fv = nullptr;
        for (const auto& [h, pc] : cbPool)
            if (pc.buffer.Get() == focus[i]) {
                fv = &pc.data;
                break;
            }
        for (const auto& m : pairParams)
            for (const auto& [h, pp] : m)
                if (!fv && pp.buffer.Get() == focus[i] && !pp.data.empty())
                    fv = &pp.data;
        for (const auto& [h, tv] : twinViews)  // a View twin: its synthesized floats (2026-11-27, the ambulance)
            if (!fv && tv.buffer.Get() == focus[i] && !tv.data.empty())
                fv = &tv.data;
        std::fprintf(f, "cb%d: game %s, focus %s\n", i, gs != shadows.end() ? "known" : "NOT known",
                     focus[i] == game[i] ? "the game's" : fv ? "rewritten" : "another buffer");
        if (gs == shadows.end())
            continue;
        const std::vector<float>& g = gs->second.floats;
        for (size_t k = 0; k + 4 <= g.size(); k += 4) {
            const bool differs = fv && fv->size() >= k + 4 && std::memcmp(&g[k], &(*fv)[k], 16) != 0;
            std::fprintf(f, "  [%3zu] %14.7g %14.7g %14.7g %14.7g", k / 4, g[k], g[k + 1], g[k + 2], g[k + 3]);
            if (differs)
                std::fprintf(f, "  ->  %14.7g %14.7g %14.7g %14.7g  *", (*fv)[k], (*fv)[k + 1], (*fv)[k + 2], (*fv)[k + 3]);
            std::fprintf(f, "\n");
        }
    }
    ComPtr<ID3D11ComputeShader> shader;
    ComPtr<ID3D11PixelShader> pshader;
    if (pixel)
        context->PSGetShader(&pshader, nullptr, nullptr);
    else
        context->CSGetShader(&shader, nullptr, nullptr);
    std::vector<uint8_t> code;
    {
        std::lock_guard guard(shaderMutex);
        void* key = pixel ? static_cast<void*>(pshader.Get()) : static_cast<void*>(shader.Get());
        if (const auto it = shaderCode.find(key); it != shaderCode.end())
            code = it->second;
    }
    ComPtr<ID3DBlob> text;
    if (!code.empty() && SUCCEEDED(D3DDisassemble(code.data(), code.size(), 0, nullptr, &text)) && text)
        std::fwrite(text->GetBufferPointer(), 1, text->GetBufferSize() ? text->GetBufferSize() - 1 : 0, f);
    else
        std::fprintf(f, "(no disassembly: %s)\n", code.empty() ? "its code not kept" : "D3DDisassemble failed");
    std::fclose(f);
}

HRESULT STDMETHODCALLTYPE create_cs(ID3D11Device* dev, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage, void** shader) {
    const HRESULT hr = originalCreateCs(dev, code, size, linkage, shader);
    if (SUCCEEDED(hr) && shader)
        keep_shader(code, size, *shader);  // (the dump frame's dispatches: dump_dispatch)
    return hr;
}

std::unordered_set<ID3D11Device*> shaderDevices;  // every device given our creation hooks (never twice: one chain each)
void keep_shaders_of(ID3D11Device* dev) {
    if (!dev || shaderDevice == dev || shaderDevices.count(dev))
        return;
    // (one chain of originals for every device: a device whose shader creation is another function, a debug layer's or
    // a wrapper's, isn't given ours)
    void* const slot = (*reinterpret_cast<void***>(dev))[kCreateVertexShaderSlot];
    if (originalCreateVs && slot != reinterpret_cast<void*>(originalCreateVs)) {
        simqvfr::logf("acc api focus: a device whose shader creation is another function (%p, ours chain %p): not kept",
                      slot, reinterpret_cast<void*>(originalCreateVs));
        return;
    }
    shaderDevices.insert(dev);
    auto* vtable = new simqvfr::ObjectVtable;  // never put back: the device may outlive us (object_vtable.h)
    const bool ok = vtable->install(dev, simqvfr::kD3D11DeviceSlots,
                                    {{kCreateVertexShaderSlot, reinterpret_cast<void*>(&create_vs), reinterpret_cast<void**>(&originalCreateVs)},
                                     {kCreatePixelShaderSlot, reinterpret_cast<void*>(&create_ps), reinterpret_cast<void**>(&originalCreatePs)},
                                     {kCreateComputeShaderSlot, reinterpret_cast<void*>(&create_cs), reinterpret_cast<void**>(&originalCreateCs)},
                                     {kCreateInputLayoutSlot, reinterpret_cast<void*>(&create_layout), reinterpret_cast<void**>(&originalCreateLayout)}});
    shaderVtable = vtable;
    shaderDevice = dev;
    simqvfr::logf("acc api focus: shader creation %s on the game's device (a vtable copy), for the pass disassemblies",
                  ok ? "kept" : "NOT kept");
}


// acc_mvr_late_twins: D3D11CreateDevice / D3D11CreateDeviceAndSwapChain hooked (the process's one MinHook) from the
// adapter's configure (xrCreateInstance) to the game's first frame: each device made meanwhile gets our shader creation
// (keep_shaders_of), as LMU's, rF2's and the SCS games' shader probes do (engine/multi_view_shaders.cpp).
using CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                        ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using CreateDeviceChainFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT,
                                             UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**,
                                             D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
CreateDeviceFn earlyCreateDevice = nullptr;
CreateDeviceChainFn earlyCreateDeviceChain = nullptr;
void* earlyTargets[2] = {};
std::atomic<int> earlyDevices{0};
HRESULT WINAPI early_create_device(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* fl,
                                   UINT n, UINT sdk, ID3D11Device** made, D3D_FEATURE_LEVEL* level,
                                   ID3D11DeviceContext** context) {
    const HRESULT hr = earlyCreateDevice(a, t, sw, flags, fl, n, sdk, made, level, context);
    if (SUCCEEDED(hr) && made && *made && beforeSession.load()) {
        keep_shaders_of(*made);
        ++earlyDevices;
    }
    return hr;
}
HRESULT WINAPI early_create_device_chain(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE sw, UINT flags,
                                         const D3D_FEATURE_LEVEL* fl, UINT n, UINT sdk, const DXGI_SWAP_CHAIN_DESC* desc,
                                         IDXGISwapChain** chain, ID3D11Device** made, D3D_FEATURE_LEVEL* level,
                                         ID3D11DeviceContext** context) {
    const HRESULT hr = earlyCreateDeviceChain(a, t, sw, flags, fl, n, sdk, desc, chain, made, level, context);
    if (SUCCEEDED(hr) && made && *made && beforeSession.load()) {
        keep_shaders_of(*made);
        ++earlyDevices;
    }
    return hr;
}
void early_device_hook() {
    static bool tried = false;  // (once a process: xrCreateInstance may come twice)
    if (tried)
        return;
    tried = true;
    HMODULE d3d = LoadLibraryW(L"d3d11.dll");  // (the game loads it in any case: its renderer)
    void* fns[2] = {d3d ? reinterpret_cast<void*>(GetProcAddress(d3d, "D3D11CreateDevice")) : nullptr,
                    d3d ? reinterpret_cast<void*>(GetProcAddress(d3d, "D3D11CreateDeviceAndSwapChain")) : nullptr};
    int status[2] = {-1, -1};
    if (fns[0]) {
        status[0] = simqvfr::hook_create(fns[0], reinterpret_cast<void*>(&early_create_device),
                                         reinterpret_cast<void**>(&earlyCreateDevice));
        if (status[0] == simqvfr::kHookOk)
            status[0] = simqvfr::hook_enable(fns[0]);
        if (status[0] == simqvfr::kHookOk)
            earlyTargets[0] = fns[0];
    }
    if (fns[1]) {
        status[1] = simqvfr::hook_create(fns[1], reinterpret_cast<void*>(&early_create_device_chain),
                                         reinterpret_cast<void**>(&earlyCreateDeviceChain));
        if (status[1] == simqvfr::kHookOk)
            status[1] = simqvfr::hook_enable(fns[1]);
        if (status[1] == simqvfr::kHookOk)
            earlyTargets[1] = fns[1];
    }
    beforeSession = earlyTargets[0] || earlyTargets[1];
    simqvfr::logf("acc mvr late twins: D3D11's device creation %s (D3D11CreateDevice %s, D3D11CreateDeviceAndSwapChain %s): "
                  "shaders made before the session kept, their twins used while round 4 is on",
                  beforeSession ? "hooked until the first frame" : "NOT hooked (the session's device only, as before)",
                  status[0] == simqvfr::kHookOk ? "hooked" : status[0] < 0 ? "not found" : simqvfr::hook_status_name(status[0]),
                  status[1] == simqvfr::kHookOk ? "hooked" : status[1] < 0 ? "not found" : simqvfr::hook_status_name(status[1]));
}
void early_device_unhook() {
    if (!beforeSession.exchange(false))
        return;
    int removed = 0;
    for (void*& t : earlyTargets)
        if (t) {
            removed += simqvfr::hook_disable(t) == simqvfr::kHookOk ? 1 : 0;  // (the detour stays: a thread may be in it)
            t = nullptr;
        }
    size_t kept = 0;
    {
        std::lock_guard guard(shaderMutex);
        kept = earlyShaders.size();
    }
    simqvfr::logf("acc mvr late twins: device creation unhooked at the first frame (%d hooks off); %d devices seen, %zu "
                  "shaders kept before the session's own hook", removed, earlyDevices.load(), kept);
}

}  // namespace (reopened below)
void api_focus_early_hook() {
    if (lateTwinsOn)
        early_device_hook();
}
namespace {
// ---- The glass's own reflection trace over the eye's image (dxbc::add_eye_trace) ----
// 2026-11-27: inside the focus box the glass's screen-space reflections found nothing to hit (the trees and stands the
// pit building's glass reflects are outside the box) and fell back to the probes: "frosted" glass in the focus views,
// glossy in the periphery. The twin runs the trace block on the EYE's View, translucency parameters, HZB and last
// frame's image (as the eye's own draw had them, the cut's where the cut runs): the periphery's reflection, at the
// focus view's pixels.
struct GlassTwin {
    ComPtr<ID3D11PixelShader> ps;
    std::vector<std::pair<uint32_t, uint32_t>> cbs, resources;
};
std::unordered_map<ID3D11PixelShader*, GlassTwin> glassTwins;  // by the game's shader (an empty twin: refused)
std::map<std::string, unsigned> glassRefusals;
unsigned glassTwinsMade = 0, glassLogged = 0;
unsigned long long glassDraws = 0;
bool glassTraceOn = true;  // Ctrl+Alt+O (development builds): off for the A/B
// A constant buffer's contents read back (a dump frame: the stall is fine), empty when it can't be.
std::vector<float> buffer_floats(ID3D11Buffer* b) {
    std::vector<float> out;
    if (!b)
        return out;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    D3D11_BUFFER_DESC sd = {d.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    ComPtr<ID3D11Buffer> st;
    if (FAILED(device->CreateBuffer(&sd, nullptr, &st)))
        return out;
    context1->CopyResource(st.Get(), b);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return out;
    out.assign(static_cast<const float*>(m.pData), static_cast<const float*>(m.pData) + d.ByteWidth / 4);
    context1->Unmap(st.Get(), 0);
    return out;
}
void write_floats(const std::string& name, const std::vector<float>& v) {
    const std::wstring path = captures_path(L"acc-dump-" + std::to_wstring(dumpFrame) + L"-" + std::wstring(name.begin(), name.end()) + L".bin");
    if (FILE* f = open_write(path.c_str(), L"wb")) {
        std::fwrite(v.data(), 4, v.size(), f);
        std::fclose(f);
    }
}
ID3D11Texture2D* view_texture(ID3D11View* v, ComPtr<ID3D11Resource>& hold) {
    if (!v)
        return nullptr;
    v->GetResource(&hold);
    D3D11_RESOURCE_DIMENSION dim{};
    if (hold)
        hold->GetType(&dim);
    return dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D ? static_cast<ID3D11Texture2D*>(hold.Get()) : nullptr;
}
unsigned glassDumpsThisFrame = 0;
uint64_t glassDumpFrame = ~0ull;

const GlassTwin* glass_twin(ID3D11PixelShader* game, uint32_t paramsSlot) {
    if (!game)
        return nullptr;
    if (const auto it = glassTwins.find(game); it != glassTwins.end())
        return it->second.ps ? &it->second : nullptr;
    GlassTwin& t = glassTwins[game];
    std::vector<uint8_t> code;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(game); k != shaderCode.end())
            code = k->second;
    }
    if (code.empty()) {
        ++glassRefusals["its code not kept"];
        return nullptr;
    }
    simqvfr::dxbc::EyeTraceOptions o;
    o.paramsSlot = paramsSlot;
    const simqvfr::dxbc::EyeTrace r = simqvfr::dxbc::add_eye_trace(code.data(), code.size(), o);
    if (r.bytecode.empty()) {
        ++glassRefusals[r.error];
        return nullptr;
    }
    if (originalCreatePs)
        originalCreatePs(device.Get(), r.bytecode.data(), r.bytecode.size(), nullptr, reinterpret_cast<void**>(t.ps.GetAddressOf()));
    if (!t.ps) {
        ++glassRefusals["not created"];
        return nullptr;
    }
    t.cbs = r.cbs;
    t.resources = r.resources;
    ++glassTwinsMade;
    if (glassLogged++ < 6) {
        std::string m;
        for (const auto& [a, b] : r.cbs)
            m += " b" + std::to_string(a) + "->b" + std::to_string(b);
        for (const auto& [a, b] : r.resources)
            m += " t" + std::to_string(a) + "->t" + std::to_string(b);
        simqvfr::logf("acc api focus: the glass's reflection trace over the eye's image: a twin (%d instructions in its "
                      "block, %d operands moved:%s)", r.blockInstructions, r.operandsMoved, m.c_str());
    }
    return &t;
}

ID3D11PixelShader* eye_march_ps(ID3D11PixelShader* ps) {
    if (!ps)
        return nullptr;
    if (const auto it = eyeMarchPs.find(ps); it != eyeMarchPs.end())
        return it->second.Get();
    ComPtr<ID3D11PixelShader>& slot = eyeMarchPs[ps];
    std::vector<uint8_t> code;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(ps); k != shaderCode.end())
            code = k->second;
    }
    const simqvfr::dxbc::EyeMarch m = code.empty() ? simqvfr::dxbc::EyeMarch{} : simqvfr::dxbc::add_eye_march(code.data(), code.size());
    if (!m.bytecode.empty() && originalCreatePs)
        originalCreatePs(device.Get(), m.bytecode.data(), m.bytecode.size(), nullptr, reinterpret_cast<void**>(slot.GetAddressOf()));
    if (eyeMarchLogged++ < 4)
        simqvfr::logf("acc api focus: the deferred light's eye-march twin %s (%d march reads, %d bias reads%s%s)",
                      slot ? "made" : "NOT made", m.marchReads, m.biasReads, m.error.empty() ? "" : ": ",
                      code.empty() ? "its code not kept (made before the session)" : m.error.c_str());
    return slot.Get();
}

// ---- The focus views' leaf edges at the eye's coarseness (alpha-tested foliage) ----
// 2026-11-26 dumps 5393/5761: the same tree meshes in both views, but the opacity mask's alpha test ran on mips
// log2(density) finer in the focus views (coverage 0.92 vs 0.97: thin, see-through canopies). The pixel shaders that
// discard get a twin whose samples feeding the discard are biased by `leafMipPercent` % of log2(the focus views'
// pixels per eye pixel) (dxbc::add_focus_mip_bias with discardOnly); colour and normals stay sharp. The twin's bias
// applies inside a rectangle (its cb13): the whole target for the redraws, the room for MVR's draws (view 1 there).
struct LeafTwin {
    ComPtr<ID3D11PixelShader> ps;
    std::vector<uint8_t> code;  // its bytecode (the position remap is made from it: pos_twin)
    UINT slot = 13;  // its bias's constant buffer slot: 13, else the highest one the shader leaves free
};
std::unordered_map<ID3D11PixelShader*, LeafTwin> leafTwins;
std::map<std::string, unsigned> leafRefusals;  // by reason
ComPtr<ID3D11Buffer> leafCbAll[2], leafCbRoom[2];  // by kind of draw
uint64_t leafCbFrame = ~0ull;
float leafBias[2] = {};
uint64_t leafBinds[2] = {};
unsigned leafLogged = 0, leafTwinsMade = 0, leafTwinsRefused = 0;
ID3D11PixelShader* leaf_twin(ID3D11PixelShader* ps, UINT* cbSlot = nullptr) {
    if (!ps || (leafMipPercent[0] <= 0 && leafMipPercent[1] <= 0 && !simqvfr::kDevBuild))  // (dev builds make them at 0% too: dumped, not bound)
        return nullptr;
    if (late_twin_gated(ps))
        return nullptr;  // (acc_mvr_late_twins: as mvr_twin)
    if (const auto it = leafTwins.find(ps); it != leafTwins.end()) {
        if (cbSlot)
            *cbSlot = it->second.slot;
        return it->second.ps.Get();
    }
    LeafTwin& made = leafTwins[ps];
    ComPtr<ID3D11PixelShader>& slot = made.ps;
    std::vector<uint8_t> code;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(ps); k != shaderCode.end())
            code = k->second;
    }
    if (code.empty()) {
        ++leafRefusals["its code not kept"];
        ++leafTwinsRefused;
        return nullptr;
    }
    simqvfr::dxbc::FocusMipBiasOptions o;
    o.discardOnly = true;
    simqvfr::dxbc::FocusMipBias b;
    for (UINT cb = 13; cb >= 8; --cb) {  // UE's masked materials can take b13: the highest free slot of the batch's 14
        o.cbSlot = cb;
        b = simqvfr::dxbc::add_focus_mip_bias(code.data(), code.size(), o);
        made.slot = cb;
        if (b.error != "the bias's constant buffer slot is in use")
            break;
    }
    if (b.bytecode.empty()) {
        const unsigned n = ++leafRefusals[b.error];
        // (a refusal other than "nothing to bias": the shader kept for the offline look, a few of each)
        if constexpr (simqvfr::kDevBuild)
            if (n <= 3 && b.error != "no samples feed a discard" && b.error != "no plain samples") {
                const std::wstring dir = std::wstring(simqvfr::log_directory()) + L"\\shaders";
                CreateDirectoryW(dir.c_str(), nullptr);
                wchar_t name[64];
                swprintf(name, 64, L"\\leaf-refused-%u.dxbc", leafTwinsRefused);
                if (FILE* f = open_write((dir + name).c_str(), L"wb")) {
                    fwrite(code.data(), 1, code.size(), f);
                    fclose(f);
                }
                simqvfr::logf("acc api focus: leaf edges: refused %u: %s", leafTwinsRefused, b.error.c_str());
            }
    }
    if (cbSlot)
        *cbSlot = made.slot;
    if constexpr (simqvfr::kDevBuild) {  // each twin's code before it is bound (local only): the offline look after a hang
        if (!b.bytecode.empty() && leafTwinsMade < 64) {
            const std::wstring dir = std::wstring(simqvfr::log_directory()) + L"\\shaders";
            CreateDirectoryW(dir.c_str(), nullptr);
            wchar_t name[64];
            for (int k = 0; k < 2; ++k) {
                swprintf(name, 64, k ? L"\\leaf-%u-twin.dxbc" : L"\\leaf-%u.dxbc", leafTwinsMade);
                const std::vector<uint8_t>& c = k ? b.bytecode : code;
                if (FILE* f = open_write((dir + name).c_str(), L"wb")) {
                    fwrite(c.data(), 1, c.size(), f);
                    fflush(f);
                    fclose(f);
                }
            }
        }
    }
    if (!b.bytecode.empty() && originalCreatePs)
        originalCreatePs(device.Get(), b.bytecode.data(), b.bytecode.size(), nullptr, reinterpret_cast<void**>(slot.GetAddressOf()));
    if (slot)
        made.code = b.bytecode;
    if (slot && leafTwinsMade < 64)
        simqvfr::logf("acc api focus: leaf edges: twin %u made (%d samples feed a discard, its bias in b%u)", leafTwinsMade,
                      b.samples, made.slot);
    ++(slot ? leafTwinsMade : leafTwinsRefused);
    return slot.Get();
}
// The bias for this frame, and the two rectangles' buffers: (x0, y0, x1, y1), (focus bias, eye bias, -, -).
void leaf_update(int roomX, int pairW, int h) {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (leafCbFrame == now)
        return;
    leafCbFrame = now;
    const double a = std::max(1.0, static_cast<double>(eyes[0].now.a));
    const double eyeW = cutW > 16 && (cutScale < 0.999 || roomScale > 1.001) ? cutW : eyes[0].eyeSize[0];
    const double density = eyeW > 0 ? a * focusW / eyeW : 1;  // focus pixels per eye pixel
    for (int k = 0; k < 2; ++k) {
        leafBias[k] = static_cast<float>(leafMipPercent[k] / 100.0 * std::log2(std::max(1.0, density)));
        // 256 bytes: bound by range in the batched redraws (PSSetConstantBuffers1 takes 16-constant multiples only)
        const float all[64] = {-1e9f, -1e9f, 1e9f, 1e9f, leafBias[k], 0, 0, 0};
        const float room[64] = {static_cast<float>(roomX), 0, static_cast<float>(roomX + pairW), static_cast<float>(h),
                                leafBias[k], 0, 0, 0};
        const D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (!leafCbAll[k])
            device->CreateBuffer(&bd, nullptr, &leafCbAll[k]);
        if (!leafCbRoom[k])
            device->CreateBuffer(&bd, nullptr, &leafCbRoom[k]);
        if (leafCbAll[k])
            context1->UpdateSubresource(leafCbAll[k].Get(), 0, nullptr, all, 0, 0);
        if (leafCbRoom[k])
            context1->UpdateSubresource(leafCbRoom[k].Get(), 0, nullptr, room, 0, 0);
    }
    if (leafLogged++ == 0 || (leafLogged % 5400) == 0) {
        std::string why;
        for (const auto& [reason, n] : leafRefusals)
            why += (why.empty() ? "" : ", ") + std::to_string(n) + " " + reason;
        simqvfr::logf("acc api focus: leaf edges: the opacity masks' mip bias, foliage %.2f (%d%%), the rest %.2f (%d%%) of "
                      "log2 %.2f focus pixels per eye pixel; draws so far: foliage %llu, the rest %llu; %u shader twins "
                      "made, %u refused (%s)",
                      leafBias[0], leafMipPercent[0], leafBias[1], leafMipPercent[1], density,
                      static_cast<unsigned long long>(leafBinds[0]), static_cast<unsigned long long>(leafBinds[1]),
                      leafTwinsMade, leafTwinsRefused, why.c_str());
    }
}

bool leaf_bind(ID3D11PixelShader* game, int cls, UINT& slot, ComPtr<ID3D11Buffer>& gameCb) {
    ID3D11PixelShader* lt = leaf_twin(game, &slot);
    if (!lt || leafMipPercent[cls] <= 0)
        return false;
    leaf_update(mvr_room_x(), pair_width(), focusH);
    if (!leafCbAll[cls])
        return false;
    ++leafBinds[cls];
    context1->PSGetConstantBuffers(slot, 1, gameCb.ReleaseAndGetAddressOf());
    context1->PSSetShader(lt, nullptr, 0);
    ID3D11Buffer* cb = leafCbAll[cls].Get();
    context1->PSSetConstantBuffers(slot, 1, &cb);
    return true;
}

// ---- MVR's focus pixels at the eye's screen position (dxbc::add_pixel_position_remap) ----
// 2026-11-26 dumps 4345/5148: ACC's ground (grass, sand, the track) works out its world position from SV_Position with
// the bound View's SvPositionToTranslatedWorld. In MVR's draws that View is the eye's, so the focus views' pixels (in the
// room) landed at the wrong world points: the ground's normals and layers from elsewhere, the light on the sand and the
// grass shifting as the car moved (GBuffer 80-85% agreeing with MVR, 92-94% without). Each such pixel shader gets a
// twin whose SV_Position, inside a focus view's rectangle, is the eye's pixel at the same direction.
struct PosTwin {
    ComPtr<ID3D11PixelShader> ps;
    UINT slot = 12;
};
std::unordered_map<ID3D11PixelShader*, PosTwin> posTwins;  // by the shader it is made from (the game's or a leaf twin)
std::map<std::string, unsigned> posRefusals;
unsigned posTwinsMade = 0, posLogged = 0;
bool posRemapOn = true;  // Ctrl+Alt+P (development builds): off for the A/B
ComPtr<ID3D11Buffer> posCb;
uint64_t posCbFrame = ~0ull;
ID3D11PixelShader* pos_twin(ID3D11PixelShader* base, const std::vector<uint8_t>* baseCode, UINT* cbSlot) {
    if (!base)
        return nullptr;
    if (late_twin_gated(base))
        return nullptr;  // (acc_mvr_late_twins: as mvr_twin)
    if (const auto it = posTwins.find(base); it != posTwins.end()) {
        if (cbSlot)
            *cbSlot = it->second.slot;
        return it->second.ps.Get();
    }
    PosTwin& made = posTwins[base];
    std::vector<uint8_t> code;
    if (baseCode) {
        code = *baseCode;
    } else {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(base); k != shaderCode.end())
            code = k->second;
    }
    if (code.empty()) {
        ++posRefusals["its code not kept"];
        return nullptr;
    }
    simqvfr::dxbc::PixelPositionRemap r;
    for (UINT cb = 12; cb >= 8; --cb) {
        simqvfr::dxbc::PixelPositionRemapOptions o;
        o.cbSlot = cb;
        r = simqvfr::dxbc::add_pixel_position_remap(code.data(), code.size(), o);
        made.slot = cb;
        if (r.error != "the remap's constant buffer slot is in use")
            break;
    }
    if (r.bytecode.empty()) {
        ++posRefusals[r.error];
        return nullptr;
    }
    if (originalCreatePs)
        originalCreatePs(device.Get(), r.bytecode.data(), r.bytecode.size(), nullptr, reinterpret_cast<void**>(made.ps.GetAddressOf()));
    if (made.ps)
        ++posTwinsMade;
    if (cbSlot)
        *cbSlot = made.slot;
    return made.ps.Get();
}
// The two focus views' rectangles in the room and each one's map onto its eye's drawn pixels (drawn_eye: the cut's
// corner), from its clip remap: eye NDC = (focus NDC - b) / a, y likewise with c, d.
bool pos_cb_update() {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (posCbFrame == now && posCb)
        return true;
    if (!eyes[0].valid || !eyes[1].valid || !focusW || !focusH)
        return false;
    float v[16] = {};
    for (int e = 0; e < 2; ++e) {
        const simqvfr::ClipRemap& r = eyes[e].now;
        if (!(r.a > 0) || !(r.c > 0))
            return false;
        float dmin[2], dsize[2];
        drawn_eye(e, dmin, dsize);
        const double x0 = mvr_room_x() + (e == 0 ? 0 : focusW + kGap), fw = focusW, fh = focusH;
        const double sx = dsize[0] / (r.a * fw), sy = dsize[1] / (r.c * fh);
        const double ox = dmin[0] + dsize[0] / 2.0 - dsize[0] / (2.0 * r.a) * (1 + r.b) - sx * x0;
        const double oy = dmin[1] + dsize[1] / 2.0 - dsize[1] / (2.0 * r.c) * (1 - r.d);
        float* q = v + 8 * e;
        q[0] = static_cast<float>(x0);
        q[1] = 0;
        q[2] = static_cast<float>(x0 + fw);
        q[3] = static_cast<float>(fh);
        q[4] = static_cast<float>(sx);
        q[5] = static_cast<float>(sy);
        q[6] = static_cast<float>(ox);
        q[7] = static_cast<float>(oy);
    }
    if (!posCb) {
        const D3D11_BUFFER_DESC d = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&d, nullptr, &posCb)))
            return false;
    }
    context1->UpdateSubresource(posCb.Get(), 0, nullptr, v, 0, 0);
    posCbFrame = now;
    if (posLogged++ == 0 || posLogged % 5400 == 0) {
        std::string why;
        for (const auto& [reason, n] : posRefusals)
            why += (why.empty() ? "" : ", ") + std::to_string(n) + " " + reason;
        simqvfr::logf("acc api focus: MVR's focus pixels at the eye's screen position: left x*%.4f%+.1f y*%.4f%+.1f, right "
                      "x*%.4f%+.1f y*%.4f%+.1f; %u shader twins made (refused: %s)", v[4], v[6], v[5], v[7], v[12], v[14],
                      v[13], v[15], posTwinsMade, why.empty() ? "none" : why.c_str());
    }
    return true;
}

struct MvrCensus {
    std::unordered_map<void*, bool> shaders;  // seen: code kept or not
    uint64_t draws[4] = {}, drawsKnown[4] = {};
    unsigned written = 0;
} mvrCensus;
const char* const kMvrKind[4] = {"prepass", "base pass", "velocity", "translucency"};
void mvr_census_draw(ID3D11DeviceContext* context, int kind) {
    ComPtr<ID3D11VertexShader> vs;
    context->VSGetShader(&vs, nullptr, nullptr);
    if (!vs)
        return;
    auto it = mvrCensus.shaders.find(vs.Get());
    if (it == mvrCensus.shaders.end()) {
        std::vector<uint8_t> code;
        {
            std::lock_guard guard(shaderMutex);
            if (const auto k = shaderCode.find(vs.Get()); k != shaderCode.end())
                code = k->second;
        }
        it = mvrCensus.shaders.emplace(vs.Get(), !code.empty()).first;
        if (!code.empty() && mvrCensus.written < 4000) {
            const uint64_t h = hash_words(code.data(), static_cast<unsigned>(code.size() & ~3u), 0x4d5652ull);
            wchar_t name[64];
            swprintf(name, 64, L"acc-vs-%016llx.dxbc", static_cast<unsigned long long>(h));
            const std::wstring dir = std::wstring(simqvfr::log_directory()) + L"\\shaders";
            CreateDirectoryW(dir.c_str(), nullptr);
            if (FILE* f = open_write((dir + L"\\" + name).c_str(), L"wb")) {
                fwrite(code.data(), 1, code.size(), f);
                fclose(f);
                ++mvrCensus.written;
            }
        }
    }
    ++mvrCensus.draws[kind];
    if (it->second)
        ++mvrCensus.drawsKnown[kind];
}
void mvr_census_log() {
    if (mvrCensus.shaders.empty())
        return;
    size_t known = 0;
    for (const auto& [k, v] : mvrCensus.shaders)
        known += v ? 1 : 0;
    std::string t;
    char one[96];
    for (int k = 0; k < 4; ++k) {
        std::snprintf(one, sizeof(one), "%s%s %llu of %llu", k ? ", " : "", kMvrKind[k],
                      static_cast<unsigned long long>(mvrCensus.drawsKnown[k]), static_cast<unsigned long long>(mvrCensus.draws[k]));
        t += one;
    }
    simqvfr::logf("acc api focus: MVR census: %zu vertex shaders in ACC's two-eye scene draws, %zu with their code kept (made "
                  "after the session; %u written to logs\\shaders); draws with a known shader: %s", mvrCensus.shaders.size(),
                  known, mvrCensus.written, t.c_str());
}

// The bound vertex and pixel shaders' disassembly into logs\<name>-vs.txt and -ps.txt, once per name.
void dump_bound_shaders(ID3D11DeviceContext* context, const wchar_t* name) {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    context->VSGetShader(&vs, nullptr, nullptr);
    context->PSGetShader(&ps, nullptr, nullptr);
    const std::pair<void*, const wchar_t*> stages[2] = {{vs.Get(), L"-vs.txt"}, {ps.Get(), L"-ps.txt"}};
    for (const auto& [shader, suffix] : stages) {
        std::vector<uint8_t> code;
        {
            std::lock_guard guard(shaderMutex);
            if (const auto it = shaderCode.find(shader); it != shaderCode.end())
                code = it->second;
        }
        const std::filesystem::path path = std::filesystem::path(simqvfr::log_directory()) / (std::wstring(name) + suffix);
        ComPtr<ID3DBlob> text;
        if (code.empty() || FAILED(D3DDisassemble(code.data(), code.size(), 0, nullptr, &text)) || !text) {
            simqvfr::logf("acc api focus: %ls%ls: no disassembly (%s)", name, suffix,
                          code.empty() ? "the shader was made before the session, or keeping is off" : "D3DDisassemble failed");
            continue;
        }
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
            std::fwrite(text->GetBufferPointer(), 1, text->GetBufferSize() ? text->GetBufferSize() - 1 : 0, f);
            std::fclose(f);
            simqvfr::logf("acc api focus: %ls (%zu bytes of code)", path.c_str(), code.size());
        }
    }
}
bool toneShadersDumped = false;

// ---- R1 step 5b: the focus views' tone mapping -----------------------------------------------------------------------
// ACC tone-maps each eye in one pass over its whole output rectangle (2026-11-15 12:06 census, entries 138 / 169: a
// viewport 5190x4168 at 0 or 5190 of the 10380x4168 pair; UE's DrawRectangle at VS1 = (5190 4168 0 0) (5190 4168 0 0)
// (1/5190 1/4168 1/6928 1/4168); inputs: t0 the eye's upscaled colour, 5190x4168 of a 6928x4168 texture, t1 the
// bloom, 2595x2084 of a 3464x2084 one, a 1024x1024 mask and a 32^3 colour table; exposure from 1x1 textures). The
// eye fills the same share of the colour and the bloom textures (0.7491339 x 1).
// That pass is drawn again for the eye's focus view into a final image of ours (reissue_tone below).
ComPtr<ID3D11Texture2D> focusFinal;
ComPtr<ID3D11RenderTargetView> focusFinalRtv;
DXGI_FORMAT focusFinalFormat = DXGI_FORMAT_UNKNOWN;
std::unordered_map<ID3D11Buffer*, ComPtr<ID3D11Buffer>> postCbs;  // the pass's DrawRectangle, rewritten
struct ToneGate {
    bool pending = false;
    ComPtr<ID3D11Texture2D> eyeFinal;
    float x = 0, w = 0, h = 0;
} toneGate[2];
int toneImages[2] = {0, 0};
int toneRectangleLogged = -1;  // -1: not yet; else what was last logged
int toneRectangleNow = -1;     // the settings trace: this claim's DrawRectangle (1, 0; -1 reissue_tone stopped before)

// Eye UV (0-1 over the eye's view) = focus UV x scale + bias: the clip remap backwards.
void focus_to_eye_uv(int e, double& sx, double& sy, double& bx, double& by) {
    const EyeFocus& ef = eyes[e];
    sx = 1 / ef.now.a;
    sy = 1 / ef.now.c;
    bx = 0.5 - (1 + ef.now.b) / (2 * ef.now.a);
    by = 0.5 - (1 - ef.now.d) / (2 * ef.now.c);
}

// R1 step 6: the focus view's final image into the eye's own final image, texel for texel (the box is on the output
// grid), right after the eye's tone mapping pass and before anything the game draws over its final image or does
// with it (its mirror, the frame it hands the runtime). A feathered edge blends it into the eye's own pixels.
ComPtr<ID3D11VertexShader> pasteVs;
ComPtr<ID3D11PixelShader> pastePs;
ComPtr<ID3D11Buffer> pasteParams;
ComPtr<ID3D11BlendState> pasteBlend;
ComPtr<ID3D11RasterizerState> pasteRaster;
ComPtr<ID3D11ShaderResourceView> focusFinalSrv;
int composeImages = 0;

bool paste_ready() {
    if (pasteVs)
        return true;
    static const char kCode[] = R"(
Texture2D<float4> Focus : register(t0);
cbuffer Params : register(b0) { float4 SourceAndSize; float4 FeatherOutline; };
struct Out { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
Out vs(uint id : SV_VertexID) {
    Out o;
    o.uv = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0);
    o.pos = float4(o.uv.x * 2 - 1, 1 - o.uv.y * 2, 0, 1);
    return o;
}
float4 ps(Out i) : SV_Target {
    float2 p = i.uv * SourceAndSize.zw;  // the pixel within the focus view (centres at .5)
    float4 c = Focus.Load(int3(SourceAndSize.xy + floor(p), 0));
    float edge = min(min(p.x, SourceAndSize.z - p.x), min(p.y, SourceAndSize.w - p.y));
    if (edge < FeatherOutline.y)
        return float4(1, 0.1, 0.8, 1);  // diagnostics: the box's outline
    return float4(c.rgb, FeatherOutline.x > 0 ? saturate(edge / FeatherOutline.x) : 1);
}
)";
    ComPtr<ID3DBlob> v, f, errors;
    const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
    const D3D11_RASTERIZER_DESC rs = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE};
    if (FAILED(D3DCompile(kCode, sizeof(kCode) - 1, "acc_focus_paste", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &v, &errors)) ||
        FAILED(D3DCompile(kCode, sizeof(kCode) - 1, "acc_focus_paste", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &f, &errors)) ||
        FAILED(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &pasteVs)) ||
        FAILED(device->CreatePixelShader(f->GetBufferPointer(), f->GetBufferSize(), nullptr, &pastePs)) ||
        FAILED(device->CreateBuffer(&bd, nullptr, &pasteParams)) || FAILED(device->CreateBlendState(&bl, &pasteBlend)) ||
        FAILED(device->CreateRasterizerState(&rs, &pasteRaster))) {
        pasteVs.Reset();
        return false;
    }
    return true;
}

// Eye `e`'s focus view (of focusFinal) into the game's final image `gameRtv`, whose viewport for that eye is `gvp`.
// The caller holds a state guard. True: drawn.
bool paste_focus(ID3D11DeviceContext* context, int e, const D3D11_VIEWPORT& gvp, ID3D11RenderTargetView* gameRtv) {
    const EyeFocus& ef = eyes[e];
    if (ef.boxPx[0] < 0 || !focusFinal || !paste_ready())
        return false;
    if (!focusFinalSrv) {
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        focusFinalRtv->GetDesc(&rd);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = rd.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(focusFinal.Get(), &sd, &focusFinalSrv)))
            return false;
    }
    const float params[8] = {static_cast<float>(out_x0(e)), 0, static_cast<float>(outW), static_cast<float>(outH),
                             static_cast<float>(config.feather * std::min(outW, outH)), config.outline ? 3.0f : 0.0f, 0, 0};
    context->UpdateSubresource(pasteParams.Get(), 0, nullptr, params, 0, 0);
    const D3D11_VIEWPORT vp = {gvp.TopLeftX + ef.boxPx[0], gvp.TopLeftY + ef.boxPx[1], static_cast<float>(outW),
                               static_cast<float>(outH), 0, 1};
    const D3D11_RECT sc = {static_cast<LONG>(vp.TopLeftX), static_cast<LONG>(vp.TopLeftY), static_cast<LONG>(vp.TopLeftX + outW),
                           static_cast<LONG>(vp.TopLeftY + outH)};
    ID3D11Buffer* cb = pasteParams.Get();
    ID3D11ShaderResourceView* in = focusFinalSrv.Get();
    ID3D11ShaderResourceView* none = nullptr;
    const float factor[4] = {1, 1, 1, 1};
    context->OMSetRenderTargets(1, &gameRtv, nullptr);
    context->OMSetBlendState(pasteBlend.Get(), factor, 0xffffffff);
    context->OMSetDepthStencilState(nullptr, 0);
    context->RSSetState(pasteRaster.Get());
    context->RSSetViewports(1, &vp);
    context->RSSetScissorRects(1, &sc);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(pasteVs.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->PSSetShader(pastePs.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, &cb);
    context->PSSetShaderResources(0, 1, &in);
    {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, kGpuPaste);
        context->Draw(3, 0);
    }
    context->PSSetShaderResources(0, 1, &none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ++totals.pastes;
    return true;
}

// A gate frame's check of the paste: the eye's final image inside the box (the feathered edge left out) against the
// focus view's final image, texel for texel.
void compose_gate(int e, const D3D11_VIEWPORT& gvp, ID3D11Texture2D* eyeFinal) {
    const EyeFocus& ef = eyes[e];
    D3D11_TEXTURE2D_DESC od{};
    eyeFinal->GetDesc(&od);
    if (ef.boxPx[0] < 0 || !colour_supported(od.Format))
        return;
    const int x0 = static_cast<int>(gvp.TopLeftX) + ef.boxPx[0], y0 = static_cast<int>(gvp.TopLeftY) + ef.boxPx[1];
    const D3D11_BOX box = {static_cast<UINT>(x0), static_cast<UINT>(y0), 0, static_cast<UINT>(x0 + outW), static_cast<UINT>(y0 + outH), 1};
    Readback focusR, eyeR;
    if (box.right > od.Width || box.bottom > od.Height || !read_back(focusFinal.Get(), nullptr, focusR) ||
        !read_back(eyeFinal, &box, eyeR))
        return;
    const int margin = static_cast<int>(config.feather * std::min(outW, outH)) + 4;
    uint64_t n = 0, same = 0;
    for (int y = margin; y < outH - margin; y += 3)
        for (int x = margin; x < outW - margin; x += 3) {
            float cf[4], ce[4];
            if (!colour_at(focusR, out_x0(e) + x, y, cf) || !colour_at(eyeR, x0 + x, y0 + y, ce))
                continue;
            ++n;
            same += std::fabs(cf[0] - ce[0]) <= 0.006f && std::fabs(cf[1] - ce[1]) <= 0.006f && std::fabs(cf[2] - ce[2]) <= 0.006f ? 1 : 0;
        }
    totals.lastComposeSame[e] = n ? static_cast<double>(same) / n : 0;
    if (config.gateImages && composeImages < 4) {  // the eye's final image around the box, as shown: the seam to look at
        ++composeImages;
        const int m = 200;
        D3D11_BOX around = box;
        around.left = static_cast<UINT>(std::max(static_cast<int>(gvp.TopLeftX), x0 - m));
        around.top = static_cast<UINT>(std::max(0, y0 - m));
        around.right = static_cast<UINT>(std::min(static_cast<int>(gvp.TopLeftX + gvp.Width), x0 + outW + m));
        around.bottom = static_cast<UINT>(std::min(static_cast<int>(od.Height), y0 + outH + m));
        Readback shown;
        if (read_back(eyeFinal, &around, shown)) {
            const unsigned w = around.right - around.left, h = around.bottom - around.top;
            std::vector<uint8_t> img(static_cast<size_t>(w) * h * 4, 255);
            for (unsigned y = 0; y < h; ++y)
                for (unsigned x = 0; x < w; ++x) {
                    float c[4] = {};
                    colour_at(shown, static_cast<int>(around.left + x), static_cast<int>(around.top + y), c);
                    uint8_t* o = &img[(static_cast<size_t>(y) * w + x) * 4];
                    o[0] = static_cast<uint8_t>(std::clamp(c[2], 0.0f, 1.0f) * 255);
                    o[1] = static_cast<uint8_t>(std::clamp(c[1], 0.0f, 1.0f) * 255);
                    o[2] = static_cast<uint8_t>(std::clamp(c[0], 0.0f, 1.0f) * 255);
                }
            const std::wstring path = captures_path(L"acc-focus-composed-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png");
            if (simqvfr::write_png_bgra(path, img, w, h))
                simqvfr::logf("acc api focus: compose gate %u eye %d: the eye's final image around the box (%u px beyond it) in %ls",
                              gatesTaken, e, static_cast<unsigned>(m), path.c_str());
        }
    }
    simqvfr::logf("acc api focus: compose gate %u frame %llu eye %d: the focus view %dx%d in the eye's final image at %d,%d "
                  "(of its %gx%g): %.2f%% of %llu texels inside the feathered edge equal the focus view's",
                  gatesTaken, static_cast<unsigned long long>(fs.frame), e, outW, outH, ef.boxPx[0], ef.boxPx[1], gvp.Width,
                  gvp.Height, totals.lastComposeSame[e] * 100, static_cast<unsigned long long>(n));
}

// An eye's whole-output pass (the tone mapper)? Its eye, or -1.
int output_pass_eye(const D3D11_VIEWPORT& vp, ID3D11RenderTargetView* rtv, D3D11_TEXTURE2D_DESC& target) {
    // (Output no taller than the eyes, as at periphery DLAA: the eye-size path, reissue_eye_draw's tone pass.)
    if (!rtv || vp.Height <= eyeBuffer[1] || std::fabs(vp.TopLeftY) > 0.5f)
        return -1;
    ComPtr<ID3D11Resource> hold;
    ID3D11Texture2D* t = texture_of(rtv, hold);
    if (!t)
        return -1;
    t->GetDesc(&target);
    // (a few pixels of slack: ACC's final image for eyes 1453 wide is 2907 wide, the right eye at 1453)
    return pc::output_pass_eye(vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, true, target.Width, target.Height, eyeBuffer[1]);
}

// The tone mapper's draw, again for eye `e`'s focus view. True: drawn.
// (2026-11-15, after three tries at mapping the pass's parameters: 12:20 a vignette lay over the focus view; a virtual
// viewport, a crop of ACC's 1024x1024 mask and a View over the virtual rectangle each left it there, and the pass's
// shaders are made before the session, so their code can't be read at this level.) So nothing of the pass is
// interpreted: it is the EYE's pass, every parameter and every input the eye's own (bloom, mask, exposure, colour
// table), drawn over the whole eye as it would lie around the focus view at the focus view's density (a viewport
// larger than our target, the scissor the focus view), with ONE input changed: the colour, a texture of ours laid out
// like the eye's upscaled colour at that density (the eye over the same share of it) holding the focus view's image
// where the focus view is. Only the pixels inside the scissor are drawn, so only that part of it is ever read. UE's
// DrawRectangle (recognised by the game's own values) gets its UV scale and bias for our texture's whole-texel
// size and placement; every other UV the pass derives is the eye's to within a texel of the bloom.
void tone_gate(int e);
// The frame's record (adapter.h Views4Frame: tangents left, right, up, down; each focus view off-centre in its eye,
// unturned), from the boxes this frame's focus views were drawn with.
void store_record() {
    simqvfr::Views4Frame f{};
    for (int e = 0; e < 2; ++e) {
        const simqvfr::FocusBox& b = eyes[e].box;
        const float outer[4] = {b.eyeTan[0], b.eyeTan[1], b.eyeTan[3], b.eyeTan[2]};
        const float focus[4] = {b.focusTan[0], b.focusTan[1], b.focusTan[3], b.focusTan[2]};
        std::memcpy(f.outerTan[e], outer, sizeof(outer));
        std::memcpy(f.focusTan[e], focus, sizeof(focus));
        f.turn[e] = {0, 0, 0, 1};
    }
    record = f;
    haveRecord = true;
    recordFrame = fs.frame;
}

unsigned eyeSizeToneLogged = 0;
ComPtr<ID3D11Texture2D> eyeSizeFinal;  // both focus views' final images without DLSS, as each was drawn (ours)
// The eye's own tone mapping pass drawn again for eye `e`'s focus view into `twin` (ACC without DLSS): that twin is the
// focus pair's final image; with both eyes', the frame's record.
void eye_size_tone_made(int e, ID3D11RenderTargetView* twin) {
    ComPtr<ID3D11Resource> r;
    twin->GetResource(&r);
    ComPtr<ID3D11Texture2D> t;
    if (!r || FAILED(r.As(&t)))
        return;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    if (d.Width < static_cast<UINT>(pair_width()) || d.Height < static_cast<UINT>(focusH))
        return;
    // Each eye's own: ACC tone-maps the two eyes into two targets (2026-11-23 15:45 run: the left focus view grey, its
    // half of the right eye's twin never written, when one image was taken for both).
    // And kept in a texture of ours from this moment: the game uses that target again later in the frame, and the twin
    // follows (2026-11-23 16:26 dumps: the left focus view right in its twin when drawn, black in the atlas at the
    // frame's end). Several passes match in a frame; the last one's image stays.
    D3D11_TEXTURE2D_DESC od{};
    if (eyeSizeFinal)
        eyeSizeFinal->GetDesc(&od);
    if (!eyeSizeFinal || od.Width != d.Width || od.Height != d.Height || od.Format != d.Format) {
        D3D11_TEXTURE2D_DESC nd = d;
        nd.MipLevels = nd.ArraySize = 1;
        nd.Usage = D3D11_USAGE_DEFAULT;
        nd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        nd.CPUAccessFlags = nd.MiscFlags = 0;
        eyeSizeFinal.Reset();
        if (d.SampleDesc.Count != 1 || FAILED(device->CreateTexture2D(&nd, nullptr, &eyeSizeFinal)))
            return;
        focusSource[0].Reset();
        focusSource[1].Reset();
    }
    const D3D11_BOX region = {static_cast<UINT>(focus_x0(e)), 0, 0, static_cast<UINT>(focus_x0(e) + focusW),
                              static_cast<UINT>(focusH), 1};
    simqvfr::copy_region(context1, eyeSizeFinal.Get(), 0, region.left, 0, 0, t.Get(), 0, &region, "api_focus.cpp:7994");
    if (focusSource[e].Get() != eyeSizeFinal.Get()) {
        focusSource[e] = eyeSizeFinal;
        if (eyeSizeToneLogged++ < 4)
            simqvfr::logf("acc api focus: eye %d's tone mapping drawn at its own size (no DLSS): its focus view's final image "
                          "kept from the twin %ux%u (format %d)", e, d.Width, d.Height, static_cast<int>(d.Format));
    }
    toneMade[e] = fs.frame;
    // Diagnostics (the right focus view black at periphery DLAA, 2026-11-24 11:40): the centre texel of this eye's slot
    // in the final image and in ACC's DLSS output twin (the colour the pass read), a few times a session.
    static unsigned toneChecks[2] = {0, 0};
    if (fs.frame % 600 == 0 || toneChecks[e] < 3) {
        ++toneChecks[e];
        const auto centre = [&](ID3D11Texture2D* tex, float (&c)[4]) {
            if (!tex)
                return false;
            const UINT x = static_cast<UINT>(focus_x0(e) + focusW / 2), y = static_cast<UINT>(focusH / 2);
            const D3D11_BOX b1 = {x, y, 0, x + 1, y + 1, 1};
            Readback r;
            return read_back(tex, &b1, r) && colour_at(r, 0, 0, c);
        };
        float fc[4] = {}, dc[4] = {};
        const bool haveF = centre(t.Get(), fc);
        bool haveD = false;
        if (acc_output_eye_size())
            haveD = centre(twin_texture(static_cast<ID3D11Resource*>(periphery_dlaa_last_eval().output)), dc);
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        twin->GetDesc(&rd);
        simqvfr::logf("acc api focus: tone check frame %llu eye %d: the final image's centre texel %s %.3f %.3f %.3f (target %ux%u, "
                      "format %d); ACC's DLSS output twin there %s %.3f %.3f %.3f",
                      static_cast<unsigned long long>(fs.frame), e, haveF ? "" : "(unread)", fc[0], fc[1], fc[2], d.Width,
                      d.Height, static_cast<int>(rd.Format), haveD ? "" : "(unread)", dc[0], dc[1], dc[2]);
    }
    if (dumpNow)
        dump_texture(t.Get(), "focus-final-" + std::to_string(e));
    if (toneMade[0] == fs.frame && toneMade[1] == fs.frame && warmFrames == 0 && (fs.abSkip == 0 || fs.abSkip == 9))
        store_record();
}
ComPtr<ID3D11Texture2D> virtualColour;
ComPtr<ID3D11ShaderResourceView> virtualColourSrv;

bool reissue_tone(ID3D11DeviceContext* context, const hooks::DrawCall& call, int e, const D3D11_VIEWPORT& gvp,
                  ID3D11RenderTargetView* gameRtv) {
    ObserverClock clock(windowToneCpuMs);  // with the paste (and on gate frames the gates)
    simqvfr::gpu_marks::mark(context, "before our tone pass (eye)", static_cast<uint64_t>(e));
    flush_batch(4);
    if (ab_skips(3))
        return false;  // the A/B: DLAA, tone mapping and paste left out
    constexpr int kPostSrvs = 16;
    ID3D11ShaderResourceView* srvs[kPostSrvs] = {};
    context->PSGetShaderResources(0, kPostSrvs, srvs);
    struct Release {
        ID3D11ShaderResourceView** v;
        ~Release() { release_all(reinterpret_cast<ID3D11View* const*>(v), kPostSrvs); }
    } releaseSrvs{srvs};
    // The eye's upscaled colour: the first input as tall as the viewport and at least as wide.
    ComPtr<ID3D11Resource> hold;
    ID3D11Texture2D* colour = texture_of(srvs[0], hold);
    D3D11_TEXTURE2D_DESC cd{};
    if (!colour)
        return false;
    if (dumpNow)
        dump_texture(colour, "eye-dlss-" + std::to_string(e));  // the game's own upscaled colour (its DLSS output)
    colour->GetDesc(&cd);
    // As tall as the output or a few rows taller (UE rounds its upscaled colour's extent up: 1252 for a 1250 output at
    // 30% of a Pimax eye, 2026-11-23; 4168 for 4168 at native).
    if (cd.Height + 0.5f < gvp.Height || cd.Height - gvp.Height > 16.5f || cd.Width < gvp.Width || cd.SampleDesc.Count != 1)
        return false;
    const double wout = gvp.Width, hout = gvp.Height, cw = cd.Width, ch = cd.Height;
    // acc_tone_no_gap_target: a colour holding both eyes with no gap (FSR's right eye reads its pair-wide upscale,
    // 2026-12-02 accset2 capture 26888 pass 1267): the eye's share of it sizes our texture. Without this the right eye's
    // texture was twice the left's and both were made again every frame, 371 MB and 743 MB (the 8 fps under FSR).
    const bool pairSource = fixToneNoGap.load(std::memory_order_relaxed) && cw >= 2 * wout - 2.5;
    const double cwEye = pairSource ? cw / 2 : cw;
    const double fw = outW, fh = outH;
    if (config.composed && (std::fabs(outputSize[0] - gvp.Width) > 0.5f || std::fabs(outputSize[1] - gvp.Height) > 0.5f)) {
        outputSize[0] = gvp.Width;  // noted only: the focus views keep their own size (the layer composes)
        outputSize[1] = gvp.Height;
        simqvfr::logf("acc api focus: each eye's output is %gx%g (its tone mapping pass)", gvp.Width, gvp.Height);
    }
    if (std::fabs(outputSize[0] - gvp.Width) > 0.5f || std::fabs(outputSize[1] - gvp.Height) > 0.5f) {
        outputSize[0] = gvp.Width;
        outputSize[1] = gvp.Height;
        outputSizeChanged = true;  // the focus views sized and placed on this grid from the next frame on
        simqvfr::logf("acc api focus: each eye's output is %gx%g (its tone mapping pass); the focus views take that grid from the "
                      "next frame", gvp.Width, gvp.Height);
        return false;
    }
    if (config.shaders && !toneShadersDumped) {
        toneShadersDumped = true;
        dump_bound_shaders(context, L"acc-tone");
    }
    // The game's parameter buffers, before any work of ours.
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    UINT vsFirst[kSlots] = {}, vsNum[kSlots] = {}, psFirst[kSlots] = {}, psNum[kSlots] = {};
    context1->VSGetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
    context1->PSGetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
    struct ReleaseCbs {
        ID3D11Buffer** a;
        ID3D11Buffer** b;
        ~ReleaseCbs() {
            release_buffers(a, kSlots);
            release_buffers(b, kSlots);
        }
    } releaseCbs{vs, ps};
    simqvfr::StateGuard guard(context);  // the game's state back when this returns
    // The focus view's colour: its DLAA output, or without one (no RTX, NGX refused) its scene colour as drawn.
    ID3D11Texture2D* focusIn = focus_dlaa_output(e);
    D3D11_BOX from = {0, 0, 0, static_cast<UINT>(outW), static_cast<UINT>(outH), 1};
    if (!focusIn) {
        if (!frameColourTwin)
            return false;
        focusIn = frameColourTwin.Get();
        from.left = static_cast<UINT>(out_x0(e));
        from.right = from.left + static_cast<UINT>(outW);
    }
    D3D11_TEXTURE2D_DESC fd{};
    focusIn->GetDesc(&fd);
    // The whole eye around the focus view, in focus pixels: the viewport, and our colour texture's layout.
    double sx, sy, bx, by;
    focus_to_eye_uv(e, sx, sy, bx, by);
    const double vw = fw / sx, vh = fh / sy;          // the eye's size at the focus view's density
    const double left = bx * vw, top = by * vh;        // the focus view's corner within it
    const UINT tw = static_cast<UINT>(std::lround(vw * cwEye / wout)), th = static_cast<UINT>(std::lround(vh * ch / hout));
    const UINT ox = static_cast<UINT>(std::lround(std::max(0.0, left))), oy = static_cast<UINT>(std::lround(std::max(0.0, top)));
    D3D11_TEXTURE2D_DESC have{};
    if (virtualColour)
        virtualColour->GetDesc(&have);
    if (!virtualColour || have.Width != tw || have.Height != th || have.Format != fd.Format) {
        virtualColour.Reset();
        virtualColourSrv.Reset();
        D3D11_TEXTURE2D_DESC td = fd;
        td.Width = tw;
        td.Height = th;
        td.MipLevels = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = fd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT
                    : fd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS  ? DXGI_FORMAT_R8G8B8A8_UNORM
                    : fd.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS  ? DXGI_FORMAT_B8G8R8A8_UNORM
                    : fd.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS ? DXGI_FORMAT_R10G10B10A2_UNORM
                                                                  : fd.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &virtualColour)) ||
            FAILED(device->CreateShaderResourceView(virtualColour.Get(), &sd, &virtualColourSrv))) {
            virtualColour.Reset();
            simqvfr::logf("acc api focus: the focus views' colour texture %ux%u (format %d) was not made: no tone mapping for them",
                          tw, th, static_cast<int>(fd.Format));
            return false;
        }
        ++totals.virtualColourMade;
        totals.virtualColourMB += tw * static_cast<double>(th) * 8 / (1 << 20);
        static unsigned virtualLogged = 0;  // (made again each frame it thrashes: the count goes to the trace's cost line)
        if (virtualLogged++ < 6)
            simqvfr::logf("acc api focus: the focus views' colour laid out like the eye's: a %ux%u texture (format %d, %.0f MB; "
                          "the eye %.1fx%.1f at the focus views' density over %.4f x %.4f of it), a focus view %dx%d placed at "
                          "%u,%u%s", tw, th, static_cast<int>(fd.Format), tw * static_cast<double>(th) * 8 / (1 << 20), vw, vh,
                          wout / cw, hout / ch, outW, outH, ox, oy, pairSource ? " (its colour holds both eyes)" : "");
    }
    if (ox + static_cast<UINT>(outW) > tw || oy + static_cast<UINT>(outH) > th)
        return false;
    context->OMSetRenderTargets(0, nullptr, nullptr);
    {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, kGpuVirtualCopy);
        simqvfr::copy_region(context, virtualColour.Get(), 0, ox, oy, 0, focusIn, 0, &from, "api_focus.cpp:8152");
    }
    // Our target: the focus pair's final image, in the game's target's format.
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    gameRtv->GetDesc(&rd);
    ComPtr<ID3D11Resource> targetHold;
    D3D11_TEXTURE2D_DESC gd{};
    texture_of(gameRtv, targetHold)->GetDesc(&gd);
    D3D11_TEXTURE2D_DESC finalDesc{};
    if (focusFinal)
        focusFinal->GetDesc(&finalDesc);
    if (!focusFinal || focusFinalFormat != gd.Format || finalDesc.Width != static_cast<UINT>(out_pair_width()) ||
        finalDesc.Height != static_cast<UINT>(outH)) {
        focusFinalSrv.Reset();
        D3D11_TEXTURE2D_DESC td = gd;
        td.Width = static_cast<UINT>(out_pair_width());
        td.Height = static_cast<UINT>(outH);
        td.MipLevels = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = 0;
        focusFinal.Reset();
        focusFinalRtv.Reset();
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        rd.Texture2D.MipSlice = 0;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &focusFinal)) ||
            FAILED(device->CreateRenderTargetView(focusFinal.Get(), &rd, &focusFinalRtv))) {
            focusFinal.Reset();
            return false;
        }
        focusFinalFormat = gd.Format;
        simqvfr::logf("acc api focus: the focus pair's final image %dx%d (format %d, the game's %ux%u pair's): the tone "
                      "mapping pass drawn again for each focus view",
                      out_pair_width(), outH, static_cast<int>(gd.Format), gd.Width, gd.Height);
    }
    // UE's DrawRectangle, by the game's own values: its UV scale and bias for our texture (whole texels: its size and
    // the focus view's place in it are rounded; the rounding goes into the bias so the colour's texels meet the pixels).
    int rewritten = 0;
    bool rectangle = false;
    const auto with_rectangle = [&](ID3D11Buffer* b) -> ID3D11Buffer* {
        if (!b)
            return nullptr;
        const auto sh = shadows.find(b);
        if (sh == shadows.end() || sh->second.floats.size() * 4 != buffer_bytes(b) || sh->second.floats.size() < 12)
            return b;
        const float* r = sh->second.floats.data();
        if (!pc::tone_rect(r, wout, hout, cw, ch, fixToneNoGap.load(std::memory_order_relaxed) ? gvp.TopLeftX : -1.0))
            return b;
        cbScratch.assign(sh->second.floats.begin(), sh->second.floats.end());
        // UV = (corner x scale + bias) / the game's texture size; ours: texel = corner x eye size + (placed - exact).
        cbScratch[4] = static_cast<float>(vw * cw / tw);
        cbScratch[5] = static_cast<float>(vh * ch / th);
        cbScratch[6] = static_cast<float>((ox - left) * cw / tw);
        cbScratch[7] = static_cast<float>((oy - top) * ch / th);
        ComPtr<ID3D11Buffer>& t = postCbs[b];
        const unsigned bytes = static_cast<unsigned>(cbScratch.size() * 4);
        D3D11_BUFFER_DESC haveCb{};
        if (t)
            t->GetDesc(&haveCb);
        if (!t || haveCb.ByteWidth != bytes) {
            t.Reset();
            const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
            if (FAILED(device->CreateBuffer(&d, nullptr, &t)))
                return b;
        }
        context1->UpdateSubresource(t.Get(), 0, nullptr, cbScratch.data(), 0, 0);
        rectangle = true;
        ++rewritten;
        return t.Get();
    };
    ID3D11Buffer* vsF[kSlots];
    ID3D11Buffer* psF[kSlots];
    for (int i = 0; i < kSlots; ++i) {
        vsF[i] = with_rectangle(vs[i]);
        psF[i] = with_rectangle(ps[i]);
    }
    toneRectangleNow = rectangle ? 1 : 0;
    if (static_cast<int>(rectangle) != toneRectangleLogged) {
        toneRectangleLogged = rectangle;
        simqvfr::logf("acc api focus: the tone mapping pass's DrawRectangle %s", rectangle ? "recognised" : "NOT recognised: the "
                      "pass is not drawn for the focus views");
    }
    if (focus_trace::on && !rectangle) {
        pc::Verdict v;
        v.coarse = v.explain = true;
        v.fail("DrawRectangle", [&] {
            // What the bound buffers hold: each 12+ float one's first 12 (2026-12-02: the right eye's rect "no" under FSR,
            // its values never seen)
            std::string got;
            for (int stage = 0; stage < 2; ++stage)
                for (int k = 0; k < kSlots; ++k) {
                    ID3D11Buffer* b = (stage == 0 ? vs : ps)[k];
                    const auto sh = b ? shadows.find(b) : shadows.end();
                    if (sh == shadows.end() || sh->second.floats.size() < 12 || got.size() > 600)
                        continue;
                    const float* r = sh->second.floats.data();
                    char t[220];
                    std::snprintf(t, sizeof(t), "%s%s cb%d %g %g %g %g | %g %g %g %g | %g %g %g %g", got.empty() ? "" : "; ",
                                  stage ? "PS" : "VS", k, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11]);
                    got += t;
                }
            return pc::Why{"W H 0 0 W H 0|X 0 1/W 1/H 1/CW 1/CH of the output " + pc::num(wout) + "x" + pc::num(hout) + " at x " +
                               pc::num(gvp.TopLeftX) + ", colour " + pc::num(cw) + "x" + pc::num(ch),
                           got.empty() ? "none of the bound buffers" : got};
        });
        focus_trace::near_miss("tone", v);
    }
    if (!rectangle)
        return false;
    focus_trace::final_format(static_cast<int>(rd.Format));
    const float fx = static_cast<float>(out_x0(e));
    const D3D11_VIEWPORT vp = {static_cast<float>(fx - left), static_cast<float>(-top), static_cast<float>(vw), static_cast<float>(vh),
                               gvp.MinDepth, gvp.MaxDepth};
    const D3D11_RECT sc = {static_cast<LONG>(fx), 0, static_cast<LONG>(fx + outW), static_cast<LONG>(outH)};
    ID3D11RenderTargetView* target = focusFinalRtv.Get();
    context->OMSetRenderTargets(1, &target, nullptr);
    context->RSSetViewports(1, &vp);
    context->RSSetScissorRects(1, &sc);
    {  // the game's rasterizer state with the scissor test on (the viewport is larger than the view)
        ComPtr<ID3D11RasterizerState> game;
        context->RSGetState(&game);
        D3D11_RASTERIZER_DESC rsd = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, TRUE, FALSE, FALSE};
        if (game)
            game->GetDesc(&rsd);
        rsd.ScissorEnable = TRUE;
        ComPtr<ID3D11RasterizerState> clipped;
        if (SUCCEEDED(device->CreateRasterizerState(&rsd, &clipped)))  // the device hands back the same object for the same state
            context->RSSetState(clipped.Get());
    }
    context1->VSSetConstantBuffers1(0, kSlots, vsF, vsFirst, vsNum);
    context1->PSSetConstantBuffers1(0, kSlots, psF, psFirst, psNum);
    ID3D11ShaderResourceView* in0 = virtualColourSrv.Get();
    context->PSSetShaderResources(0, 1, &in0);
    {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, kGpuTone);
        switch (call.entry) {
            case hooks::kDrawIndexed: context->DrawIndexed(call.count, call.start, call.baseVertex); break;
            case hooks::kDraw: context->Draw(call.count, call.start); break;
            case hooks::kDrawIndexedInstanced:
                context->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
                break;
            default: context->DrawInstanced(call.count, call.instances, call.start, call.startInstance); break;
        }
    }
    ++totals.toneReissued;
    totals.toneCbsRewritten += static_cast<unsigned long long>(rewritten);
    ComPtr<ID3D11Resource> gh;
    ID3D11Texture2D* eyeFinal = texture_of(gameRtv, gh);
    if (fs.gateDue && eyeFinal) {  // the game's own pass has drawn (this observer runs after it): compared before the paste
        context->OMSetRenderTargets(0, nullptr, nullptr);
        toneGate[e].eyeFinal = eyeFinal;
        toneGate[e].x = gvp.TopLeftX;
        toneGate[e].w = gvp.Width;
        toneGate[e].h = gvp.Height;
        tone_gate(e);
    }
    if (config.composed) {  // the layer composes: this eye's focus final made; with both, the frame's record
        focusSource[e] = focusFinal;
        if (dumpNow && e == 1) {
            dump_texture(focusFinal.Get(), "focus-final");
            dump_texture(eyeFinal, "eye-final");
        }
        toneMade[e] = fs.frame;
        if (toneMade[0] == fs.frame && toneMade[1] == fs.frame && warmFrames == 0 && (fs.abSkip == 0 || fs.abSkip == 9))
            store_record();
        return true;
    }
    if (config.compose && (fs.abSkip == 0 || fs.abSkip == 9) && warmFrames == 0 && paste_focus(context, e, gvp, gameRtv) && fs.gateDue && eyeFinal)
        compose_gate(e, gvp, eyeFinal);
    return true;
}

// A gate frame's focus final image against the eye's, at the same points (both after tone mapping).
void tone_gate(int e) {
    ToneGate& g = toneGate[e];
    g.pending = false;
    ComPtr<ID3D11Texture2D> eyeFinal = std::move(g.eyeFinal);
    if (!eyeFinal || !focusFinal || !eyes[e].valid)
        return;
    D3D11_TEXTURE2D_DESC od{};
    eyeFinal->GetDesc(&od);
    if (!colour_supported(od.Format))
        return;
    const double w = g.w, h = g.h;
    int x0, y0, x1, y1;
    output_texel(e, -0.5, -0.5, w, h, x0, y0, true);
    output_texel(e, outW - 0.5, outH - 0.5, w, h, x1, y1, true);
    const int ox0 = static_cast<int>(g.x);
    D3D11_BOX box{};
    box.left = static_cast<UINT>(std::clamp(ox0 + std::min(x0, x1) - 4, 0, static_cast<int>(od.Width) - 1));
    box.right = static_cast<UINT>(std::clamp(ox0 + std::max(x0, x1) + 4, static_cast<int>(box.left) + 1, static_cast<int>(od.Width)));
    box.top = static_cast<UINT>(std::clamp(std::min(y0, y1) - 4, 0, static_cast<int>(od.Height) - 1));
    box.bottom = static_cast<UINT>(std::clamp(std::max(y0, y1) + 4, static_cast<int>(box.top) + 1, static_cast<int>(od.Height)));
    box.back = 1;
    Readback focusR, eyeR;
    if (!read_back(focusFinal.Get(), nullptr, focusR) || !read_back(eyeFinal.Get(), &box, eyeR))
        return;
    ++totals.toneGates;
    const auto close = [](const float (&a)[4], const float (&b)[4]) {
        for (int c = 0; c < 3; ++c)
            if (!(std::fabs(a[c] - b[c]) <= 0.03f + 0.05f * std::max(std::fabs(a[c]), std::fabs(b[c]))))
                return false;
        return true;
    };
    constexpr int kBlock = 32;
    const int bw = (outW + kBlock - 1) / kBlock, bh = (outH + kBlock - 1) / kBlock;
    std::vector<float> blockF(static_cast<size_t>(bw) * bh * 3, 0.0f), blockE(blockF.size(), 0.0f);
    std::vector<int> blockN(static_cast<size_t>(bw) * bh, 0);
    uint64_t n = 0, agree = 0;
    double sumF = 0, sumE = 0;
    for (int y = 2; y < outH - 2; y += 4)
        for (int x = 2; x < outW - 2; x += 4) {
            int ox, oy;
            output_texel(e, x, y, w, h, ox, oy, true);
            float cf[4], ce[4];
            if (!colour_at(focusR, out_x0(e) + x, y, cf) || !colour_at(eyeR, ox0 + ox, oy, ce))
                continue;
            ++n;
            agree += close(cf, ce) ? 1 : 0;
            sumF += cf[0] + cf[1] + cf[2];
            sumE += ce[0] + ce[1] + ce[2];
            const size_t b = static_cast<size_t>(y / kBlock) * bw + x / kBlock;
            ++blockN[b];
            for (int c = 0; c < 3; ++c) {
                blockF[b * 3 + c] += cf[c];
                blockE[b * 3 + c] += ce[c];
            }
        }
    uint64_t blocks = 0, blocksAgree = 0;
    for (size_t b = 0; b < blockN.size(); ++b)
        if (blockN[b]) {
            float mf[4] = {}, me[4] = {};
            for (int c = 0; c < 3; ++c) {
                mf[c] = blockF[b * 3 + c] / blockN[b];
                me[c] = blockE[b * 3 + c] / blockN[b];
            }
            ++blocks;
            blocksAgree += close(mf, me) ? 1 : 0;
        }
    const double pointAgree = n ? static_cast<double>(agree) / n : 0, blockAgree = blocks ? static_cast<double>(blocksAgree) / blocks : 0;
    totals.lastToneBlockAgree[e] = blockAgree;
    totals.lastTonePointAgree[e] = pointAgree;
    totals.lastToneRatio[e] = sumE > 0 ? sumF / sumE : 0;
    simqvfr::logf("acc api focus: tone gate %u frame %llu eye %d: the focus view's final image against the eye's (%gx%g at "
                  "%g of %ux%u, format %d): points agree %.2f%%, 32-pixel block means %.2f%%, focus/eye brightness %.3f",
                  gatesTaken, static_cast<unsigned long long>(fs.frame), e, w, h, g.x, od.Width, od.Height,
                  static_cast<int>(od.Format), pointAgree * 100, blockAgree * 100, totals.lastToneRatio[e]);
    if (toneImages[e] < (gatesTaken >= 4 ? 3 : 1)) {
        ++toneImages[e];
        char what[80];
        std::snprintf(what, sizeof(what), "tone gate %u eye %d", gatesTaken, e);
        save_panels(L"acc-focus-tone-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what, pointAgree,
                    [&](int x, int y, uint8_t (&px)[3][3]) {
                        int ox, oy;
                        output_texel(e, x, y, w, h, ox, oy, true);
                        float cf[4] = {}, ce[4] = {};
                        colour_at(focusR, out_x0(e) + x, y, cf);
                        colour_at(eyeR, ox0 + ox, oy, ce);
                        for (int c = 0; c < 3; ++c) {
                            px[0][c] = static_cast<uint8_t>(std::clamp(cf[c], 0.0f, 1.0f) * 255);
                            px[1][c] = static_cast<uint8_t>(std::clamp(ce[c], 0.0f, 1.0f) * 255);
                        }
                        if (close(cf, ce)) {
                            const uint8_t gr = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                            px[2][0] = px[2][1] = px[2][2] = gr;
                        } else {
                            px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                        }
                    });
    }
}

void light_gate_if_due(ID3D11View* output) {
    if (fs.gateDue && fs.depthCounted && !fs.lightDone && fs.eyeDraws + fs.eyeDispatches >= 2 && past_scene(output))
        light_gate();
}


void new_frame_if_needed() {
    end_game_piece(context1.Get());
    const uint64_t f = frame.load(std::memory_order_relaxed);
    if (fs.frame == f)
        return;
    flush_batch(5);
    leave_post_phase();  // the scene's twins again
    room_pre_geometry();
    if (mvrActive)
        room_to_twins();  // (a frame that ended inside MVR's passes)
    if (!dumpNow)
        mvr_pixel_verdicts();
    mvrActive = mvrOn;
    mvrIsolate = 0;
    for (int k = 0; k < 3; ++k)
        if (mvrIsolateAt[k] != ~0ull && fs.frame == mvrIsolateAt[k]) {
            mvrIsolate = k + 1;
            mvrActive = k < 2;
            simqvfr::logf("acc api focus: MVR isolate frame %llu: %s", static_cast<unsigned long long>(fs.frame),
                          k == 0 ? "MVR's draws alone" : k == 1 ? "the redraws into the room alone" : "MVR off");
        }
    roomCleared.clear();
    roomTargets.clear();
    roomTargetsSerial = roomInputsSerial = 0;
    roomInputs.clear();
    roomDepth.Reset();
    mvrRoomDirty = false;
    drawWasMvr = false;
    if (!dumpNow) {
        mvrDumped = false;
        mvrBaseTarget.Reset();
        mvrDepthTarget.Reset();
    }
    previousPrepass = fs.prepass;
    previousBase = fs.base;
    previousVelocity = fs.velocity;
    fs = FrameState{};
    frameGaze = latestGaze;
    if (config.gazeSweep) {  // diagnostics: a slow circle, the two eyes alike
        const double t = static_cast<double>(f) * 0.035;
        for (int e = 0; e < 2; ++e) {
            frameGaze.tan[e][0] = static_cast<float>(0.22 * std::cos(t));
            frameGaze.tan[e][1] = static_cast<float>(0.16 * std::sin(t * 1.3));
            frameGaze.valid[e] = true;
        }
        frameGaze.tracked = true;
    }
    if (config.composed && layoutWanted) {  // the adapter's sizes (launch, then live): every twin made again for them
        layoutWanted = false;
        // Compared as focus_for rounds them (the width 2 more than a multiple of 4): a request for 1557 is the 1558 in use
        // (2026-11-23: every live read made the twins again, every ~12 s).
        const int rw = std::max(16, 4 * static_cast<int>(std::lround((wantFocus[0] - 2) / 4.0)) + 2);
        const int rh = std::max(16, wantFocus[1]);
        if (rw != chosenOut[0] || rh != chosenOut[1] || wantBox[0] != config.box || wantBox[1] != config.boxY) {
            config.box = wantBox[0];
            config.boxY = wantBox[1];
            if (focusW) {
                outputSizeChanged = true;
                softRemake = true;  // within the twins' capacity when it fits (capW)
            }
            simqvfr::logf("acc api focus: the focus views asked at %dx%d, box %.0f%% x %.0f%% (from the next frames)",
                          wantFocus[0], wantFocus[1], wantBox[0] * 100, wantBox[1] * 100);
        }
    }
    {
        const uint64_t seq = periphery_dlaa_sequence();
        accDlssRunning = seq != accEvalSeen;
        // A session launched without ACC's DLSS (the room offered by the layer) in which the player turned it on: its
        // targets follow DLSS's render size now, not the room the layer offered (2026-11-26: the cut went to 0x0 and the
        // focus views vanished). The room and the cut off for the rest of the session: the focus views drawn again as
        // without a room; MVR back when ACC is launched with the setting it runs.
        if (roomNoDlss && accDlssRunning) {
            roomNoDlss = false;
            roomScale = 1;
            simqvfr::log_line("acc api focus: ACC's DLSS turned on in a session launched without it: the room and the cut "
                              "off until ACC is restarted (MVR needs the room)");
            simqvfr::games::game_notice("MVR off until ACC restarts", "ACC's DLSS changed while it ran", 8000);
            roomOffNotified = true;
        }
        if (roomLostMs > 0 && !roomOffNotified && qpc_ms() - roomLostMs > 5000) {
            roomOffNotified = true;
            simqvfr::logf("acc api focus: the room off for 5 s since it fitted (ACC's targets now %gx%g): MVR off until ACC "
                          "restarts (its render size is asked once, at its start); the headset told", eyeBuffer[0], eyeBuffer[1]);
            simqvfr::games::game_notice("MVR off until ACC restarts", "ACC's render size changed (DLSS or its mode)", 8000);
        }
        accEvalSeen = seq;
        accEyeSeen[0] = periphery_dlaa_eye_sequence(0);
        accEyeSeen[1] = periphery_dlaa_eye_sequence(1);
        focusPreset = wantPreset;  // (the observers hold `mutex`)
        if (wantScale != lastAskedScale) {
            lastAskedScale = wantScale;
            askedScaleFrames = 0;
        } else if (++askedScaleFrames == kScaleSettleFrames || !focusW) {
            settledScale = wantScale;
        }
    }
    {  // R2's cut: the live periphery's share of the eyes, from the next frame
        // At least half the eyes' size: ACC's DLSS feature (made in Quality mode, periphery_dlaa.cpp) takes render
        // sizes from 50% to 100% of its output (NGX refused 778x625 of a DLAA feature's 1028-1038, 2026-11-24 16:27).
        const double s = std::clamp(wantCut, kMinCut, 1.0);
        int w = 0, h = 0;
        // (with the room: the base is the eye's output, its View's size / the room; the cut always runs)
        if ((s < 0.999 || roomScale > 1.001) && eyes[0].eyeSize[0] > 16) {
            const int ew = static_cast<int>(eyes[0].eyeSize[0] / roomScale + 0.5),
                      eh = static_cast<int>(eyes[0].eyeSize[1] / roomScale + 0.5);
            const PeripheryDlaaEval ev = periphery_dlaa_last_eval();
            const int bw = roomScale > 1.001 && ev.eyeOutput[0] ? static_cast<int>(ev.eyeOutput[0]) : ew,
                      bh = roomScale > 1.001 && ev.eyeOutput[1] ? static_cast<int>(ev.eyeOutput[1]) : eh;
            w = s < 0.999 ? 4 * static_cast<int>(std::lround((bw * s - 2) / 4.0)) + 2 : bw;
            while (2 * w < bw)
                w += 4;
            h = s < 0.999 ? std::max(static_cast<int>(std::lround(bh * s)), (bh + 1) / 2) : bh;
        }
        const int gap = eyes[1].valid ? std::max(0, static_cast<int>(std::lround(eyes[1].eyeRectMin[0] - eyes[0].eyeSize[0]))) : 2;
        if (s != cutScale || w != cutW || h != cutH || gap != cutGap) {
            cutGap = gap;
            cutScale = s;
            cutW = w;
            cutH = h;
            leave_cut();
            cutSet = PhaseSet{};
            simqvfr::logf("acc api focus: the cut: the eyes drawn at %.0f%% of their size (%dx%d in their targets' corner) "
                          "up to ACC's DLSS", s * 100, w, h);
        }
        // ACC's DLSS told where the eyes are (this frame's evaluations): only while it runs and the cut applies
        const bool on = config.composed && cutW > 16 && accDlssRunning && !cutHeldOff;
        periphery_dlaa_set_cut(on ? static_cast<unsigned>(cutW) : 0, on ? static_cast<unsigned>(cutH) : 0,
                               static_cast<unsigned>(cutW + cutGap));
    }
    if (focusW && config.composed && effective_focus_scale() != focusScale) {
        simqvfr::logf("acc api focus: the focus views' DLSS mode %d%% -> %d%% (from the next frames)", focusScale,
                      effective_focus_scale());
        outputSizeChanged = true;  // every twin made again at the new render size
    }
    if (outputSizeChanged) {
        outputSizeChanged = false;
        const bool soft = softRemake && capW > 0;
        softRemake = false;
        // Development builds: two gates a second after every new size (the log's gate lines say whether the focus views
        // still agree with the eyes there, without anyone looking for artefacts)
        if constexpr (simqvfr::kDevBuild) {
            extraGates[0] = f + 90;
            extraGates[1] = f + 180;
        }
        simqvfr::gpu_marks::arm(300);  // the frames after a new size: where the GPU stops is logged
        leave_post_phase();
        outW = outH = 0;
        clear_resample_views();  // they hold views of the old twins (up to 48)
        for (EyeFocus& ef : eyes)
            ef = EyeFocus{};
        focusW = focusH = 0;
        clear_twin_views();
        eyeLayoutViews.clear();
        if (soft) {
            ++totals.focusResizes;
            // The twins stay (focus_for's sizing keeps them when the new sizes fit their capacity, else makes them again);
            // what was worked out for the old sizes goes, the post set's too (it is swapped out here)
            otherPhase.twinViews.clear();
            otherPhase.twinViewOf.clear();
            otherPhase.eyeLayoutViews.clear();
            otherPhase.twinCbs.clear();
            otherPhase.valueMap = ValueMap{};
            valueMap = ValueMap{};
        } else {
            ++totals.focusRemakes;  // (the tests: a settled session remakes nothing)
            log_vram("before the focus views are made again");
            drop_twins();
        }
    }
    stageTargets.clear();
    tracedTextures.clear();
    frameColourTwin.Reset();
    frameVelocityTwin.Reset();
    frameScene.Reset();
    gameVectors.Reset();
    fs.frame = f;
    dumpNow = dumpArmed;
    dumpArmed = false;
    if (dumpNow)
        dumpFrame = f;
    if (dumpNow && mvrOn)
        for (int k = 0; k < 3; ++k)
            mvrIsolateAt[k] = f + 6 + 4 * static_cast<uint64_t>(k);
    if (dumpNow)
        simqvfr::logf("acc api focus: dump: frame %llu (Ctrl+Alt+D)", static_cast<unsigned long long>(f));
    if (config.abFrames && f < 1200)
        fs.abGroup = -1;  // the menus and the garage before it: in no group
    if (config.abFrames && f >= 1200) {
        const uint64_t w = (f - 1200) / config.abFrames;
        fs.abWindow = static_cast<int64_t>(w);
        static const int kParts2[3] = {5, 6, 4}, kParts3[4] = {6, 7, 8, 4}, kParts4[2] = {9, 4};
        fs.abSkip = w % 2 == 0          ? 0
                    : config.abParts == 1 ? static_cast<int>((w / 2) % 4) + 1
                    : config.abParts == 2 ? kParts2[(w / 2) % 3]
                    : config.abParts == 3 ? kParts3[(w / 2) % 4]
                    : config.abParts == 4 ? kParts4[(w / 2) % 2]
                                          : 4;
        fs.abGroup = (f - 1200) % config.abFrames < 30 ? -1 : fs.abSkip;  // settling after a switch
    }
    if (focusAllOff)
        fs.abSkip = 4;  // (development)
    else if (abForce)
        fs.abSkip = abForce;  // Ctrl+Alt+8 / 9 / 0 (development)
    fs.abOff = fs.abSkip == 4;
    const bool shown = fs.abSkip == 0 || fs.abSkip == 9;  // the focus views drawn and pasted
    if (warmFrames > 0)
        --warmFrames;
    if (abWasOff && shown) {
        abResetDlaa = true;  // back on: the focus views' DLAA history is frames old (or made from parts left out)
        warmFrames = kWarmFrames;
    }
    abWasOff = !shown;
    fs.gateDue = fs.abSkip == 0 && is_gate_frame(f);
    censusNow = fs.abSkip == 0 && census_frame(f);
    cutSuppressed = f == cutCensusAt[0];
    if (cutSuppressed) {
        periphery_dlaa_set_cut(0, 0, 0);  // ACC's DLSS reads the full eyes this frame
        simqvfr::logf("acc api focus: the cut's census: frame %llu at the eyes' full size, frame %llu cut (%dx%d)",
                      static_cast<unsigned long long>(f), static_cast<unsigned long long>(cutCensusAt[1]), cutW, cutH);
    }
    if (fs.gateDue || censusNow)
        fs.abGroup = -1;
    gpuTimer.frame(context1.Get(), fs.abGroup == 0, fs.abGroup);
}

std::string gpu_label(const char* fmt, ...) {
    char text[160];
    va_list a;
    va_start(a, fmt);
    std::vsnprintf(text, sizeof(text), fmt, a);
    va_end(a);
    return text;
}

ID3D11Texture2D* texture_of(ID3D11View* v, ComPtr<ID3D11Resource>& hold) {
    hold.Reset();
    if (!v)
        return nullptr;
    v->GetResource(&hold);
    ComPtr<ID3D11Texture2D> t;
    return hold && SUCCEEDED(hold.As(&t)) ? t.Get() : nullptr;
}

void release_all(ID3D11View* const* v, int n) {
    for (int i = 0; i < n; ++i)
        if (v[i])
            v[i]->Release();
}

// ---- R1 step 8: the two-eye re-issues batched per pass (acc_api_focus_batch, default 1) -----------------------------
// Runs 4-6 (2026-11-16, recon "Step 8 run 6"): switching the game's targets to the twins and back around each re-issued
// draw cost ~2.8 ms a frame by itself. So the two-eye draws (prepass, base pass, velocity, translucency) are recorded on
// a deferred context of ours, each with its whole pipeline state as the game left it (our twins in place of its eye-size
// targets, Views and screen inputs), and executed once: when the game changes its targets (the pass ends), and before
// anything that could change what a recorded draw reads or writes: a Map or UpdateSubresource of a resource one binds
// (vertex, index, shader-resource buffers, a parameter buffer we hold no copy of), a clear, a dispatch, any work of
// ours on the immediate context, the frame's end. Parameter buffers are not bound as the game's: their contents of the
// moment (the CPU copies, the View twins' synthesis) go into dynamic copies of ours mapped on the deferred context, so
// the game rewriting its pooled buffers for the next draw, or us a View twin, doesn't reach a recorded draw.
constexpr int kBatchCbs = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;  // 14
constexpr int kBatchSrvs = 32, kBatchSamplers = 16, kBatchVbs = 16;
bool highSrvTwins = true;  // two-eye draws' inputs at t24-31 from their twins too (Ctrl+Alt+B with the parameters)
unsigned long long highSrvSwaps = 0;
struct CbMirror {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t version = ~0ull, batch = ~0ull;  // the contents mapped, in which list
};
// What the list being recorded has set (raw pointers: the deferred context holds them while the list lives).
struct BatchState {
    bool valid = false;
    ID3D11InputLayout* layout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibFormat{};
    UINT ibOffset = 0;
    ID3D11Buffer* vbs[kBatchVbs] = {};
    UINT strides[kBatchVbs] = {}, offsets[kBatchVbs] = {};
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* vsCbs[kBatchCbs] = {};
    ID3D11Buffer* psCbs[kBatchCbs] = {};
    UINT vsFirst[kBatchCbs] = {}, vsNum[kBatchCbs] = {}, psFirst[kBatchCbs] = {}, psNum[kBatchCbs] = {};
    ID3D11ShaderResourceView* vsSrvs[kBatchSrvs] = {};
    ID3D11ShaderResourceView* psSrvs[kBatchSrvs] = {};
    ID3D11SamplerState* vsSamplers[kBatchSamplers] = {};
    ID3D11SamplerState* psSamplers[kBatchSamplers] = {};
    ID3D11RasterizerState* rs = nullptr;
    ID3D11BlendState* blend = nullptr;
    FLOAT factor[4] = {};
    UINT mask = 0;
    ID3D11DepthStencilState* dss = nullptr;
    UINT ref = 0;
    D3D11_VIEWPORT vp{};
    D3D11_RECT sc{};
};
struct Batch {
    ComPtr<ID3D11DeviceContext1> dc;
    BatchState last;
    bool failed = false;
    unsigned draws = 0;
    uint64_t id = 0;
    UINT rtCount = 0;
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};  // the game's, compared only
    ID3D11DepthStencilView* dsv = nullptr;
    std::unordered_set<ID3D11Resource*> refs;  // what recorded draws read as the game's own (a write: execute first)
    rt::FlatPtrSet refsFlat;  // acc_rt_record_lean: the same, flat (refs then only for acc_rt_check's comparison)
    bool lean = false;        // this list recorded lean (latched at its first draw)
    std::unordered_map<ID3D11Buffer*, CbMirror> mirrors;
} batch;
uint64_t windowBatches = 0, windowBatched = 0, windowBatchFallback = 0;
uint64_t windowFlushWhy[8] = {};
const char* const kFlushWhy[8] = {"targets", "a write", "a clear", "a dispatch", "our work", "the frame's end",
                                  "the twins made again", "the A/B"};

void flush_batch(int why) {
    sticky_flush(kStickyOurWork);  // (our work on the context, and the lists' draws, never under the MVR state)
    if (!batch.draws)
        return;
    const double executeT0 = qpc_ms();
    ComPtr<ID3D11CommandList> list;
    if (SUCCEEDED(batch.dc->FinishCommandList(FALSE, &list))) {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context1.Get(), kGpuBatch);
        simqvfr::gpu_marks::mark(context1.Get(), "before our batch", ++marksBatches);
        context1->ExecuteCommandList(list.Get(), TRUE);  // the immediate context's state as it was
        simqvfr::gpu_marks::mark(context1.Get(), "after our batch", marksBatches);
    }
    ++windowBatches;
    ++totals.batches;
    ++windowFlushWhy[why];
    batch.draws = 0;
    if (batch.lean && rtCheck && rt_check_now(4)) {  // the flat set holds what the old one does
        bool same = batch.refs.size() == batch.refsFlat.size();
        for (ID3D11Resource* r : batch.refs)
            same = same && batch.refsFlat.contains(r);
        char what[120];
        std::snprintf(what, sizeof(what), "a list's resources read: %zu in the flat set, %zu the old way", batch.refsFlat.size(),
                      batch.refs.size());
        rtCheckRecord.note(same, what);
    }
    batch.refs.clear();
    batch.refsFlat.clear();
    batch.last = BatchState{};  // the next list starts from the deferred context's defaults
    ++batch.id;
    windowExecuteMs += qpc_ms() - executeT0;
    if (batch.mirrors.size() > 8192)
        batch.mirrors.clear();
}

bool batch_reads(ID3D11Resource* r) {
    return batch.draws && r && (batch.lean ? batch.refsFlat.contains(r) : batch.refs.count(r) != 0);
}
// A resource a recorded draw reads as the game's own (acc_rt_record_lean: the flat set; acc_rt_check: the old one too)
void batch_ref(ID3D11Resource* r) {
    if (batch.lean) {
        batch.refsFlat.insert(r);
        if (rtCheck)
            batch.refs.insert(r);
    } else {
        batch.refs.insert(r);
    }
}
ID3D11Resource* srv_resource_cached(ID3D11ShaderResourceView* v);

// Our dynamic copy of `source` (the game's buffer or a View twin) holding `data` (version `version`), mapped on the
// deferred context if this list doesn't hold that version yet. Null: no copy made.
ID3D11Buffer* mirror_of(ID3D11Buffer* source, const std::vector<float>& data, uint64_t version) {
    CbMirror& m = batch.mirrors[source];
    const UINT bytes = static_cast<UINT>(data.size() * 4);
    if (m.buffer) {
        D3D11_BUFFER_DESC have{};
        m.buffer->GetDesc(&have);
        if (have.ByteWidth != bytes)
            m.buffer.Reset();
    }
    if (!m.buffer) {
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        if (!bytes || bytes % 16 || FAILED(device->CreateBuffer(&d, nullptr, &m.buffer)))
            return nullptr;
        m.batch = ~0ull;
    }
    if (m.batch != batch.id || m.version != version) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(batch.dc->Map(m.buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return nullptr;
        std::memcpy(mapped.pData, data.data(), bytes);
        batch.dc->Unmap(m.buffer.Get(), 0);
        m.batch = batch.id;
        m.version = version;
    }
    return m.buffer.Get();
}

// A parameter buffer slot for the deferred context: our copy of its contents, or the game's own buffer when we hold no
// copy (never written since we watch: contents fixed; a write to it executes the list first).
ID3D11Buffer* batch_cb(ID3D11Buffer* b) {
    if (!b)
        return nullptr;
    if (const auto t = twinViewOf.find(b); t != twinViewOf.end())
        return mirror_of(b, t->second->data, t->second->version);
    const auto s = shadows.find(b);
    if (s != shadows.end() && s->second.floats.size() * 4 == buffer_bytes(b))
        return mirror_of(b, s->second.floats, s->second.generation);
    batch_ref(b);
    return b;
}

// Eye `call` (a two-eye draw the game just made) recorded for the focus pair: `cbVs`/`cbPs` the first kSlots slots as
// the interleaved path would bind them (View twins), `psSrvs` its pixel shader inputs (twins in place), null to take
// the game's. False: not recordable (left to the interleaved path).
// MVR on: the focus views' depth comes from MVR's draws (the eye's maths remapped), while their velocity and
// translucency and the draws without a twin are redrawn with the focus Views' own: the same surface lands a few ULP apart,
// so an EQUAL depth test (the base pass after the prepass) or GREATER_EQUAL (reversed Z) fails at random. Those redraws
// take GREATER_EQUAL with a small depth bias toward the viewer (reversed Z: positive) instead.
std::unordered_map<ID3D11DepthStencilState*, ComPtr<ID3D11DepthStencilState>> tolerantDss;
std::unordered_map<ID3D11RasterizerState*, ComPtr<ID3D11RasterizerState>> tolerantRs;
// A draw that only tests depth (the base pass after the prepass, velocity): the one the bias is for. 2026-11-26 (runs
// 22:13 / 22:23): 45% of the prepass draws have no twin (13 shaders made before the session) and were redrawn into the
// room with the bias toward the viewer, while 95% of the base pass is MVR's, unbiased: the base pass's GREATER_EQUAL
// test then failed for 100% of MVR's pixels (the dark focus box: no GBuffer). So the bias goes to the testing draws only,
// MVR's and the redraws alike, and the prepass writes its depth as is.
bool depth_writes(ID3D11DepthStencilState* d) {
    if (!d)
        return true;  // (the default state writes)
    D3D11_DEPTH_STENCIL_DESC dd{};
    d->GetDesc(&dd);
    return dd.DepthEnable && dd.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO;
}
ComPtr<ID3D11DepthStencilState> tolerant_depth(ID3D11DepthStencilState* d) {
    if (!d)
        return d;
    if (const auto it = tolerantDss.find(d); it != tolerantDss.end())
        return it->second;
    D3D11_DEPTH_STENCIL_DESC dd{};
    d->GetDesc(&dd);
    ComPtr<ID3D11DepthStencilState> out = d;
    if (dd.DepthEnable && (dd.DepthFunc == D3D11_COMPARISON_EQUAL || dd.DepthFunc == D3D11_COMPARISON_GREATER_EQUAL ||
                           dd.DepthFunc == D3D11_COMPARISON_GREATER)) {
        dd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
        ComPtr<ID3D11DepthStencilState> made;
        if (SUCCEEDED(device->CreateDepthStencilState(&dd, &made)))
            out = made;
    }
    tolerantDss[d] = out;
    return out;
}
ComPtr<ID3D11RasterizerState> tolerant_raster(ID3D11RasterizerState* r) {
    if (const auto it = tolerantRs.find(r); it != tolerantRs.end())
        return it->second;
    D3D11_RASTERIZER_DESC rd{};
    if (r) {
        r->GetDesc(&rd);
    } else {
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_BACK;
        rd.DepthClipEnable = TRUE;
    }
    ComPtr<ID3D11RasterizerState> out = r;
    if (rd.DepthBias == 0 && rd.SlopeScaledDepthBias == 0) {
        rd.DepthBias = 64;               // a few ULP of a 32-bit float depth, toward the viewer (reversed Z)
        rd.SlopeScaledDepthBias = 0.5f;  // and more on surfaces at grazing angles (the road)
        rd.DepthBiasClamp = 0.0005f;
        ComPtr<ID3D11RasterizerState> made;
        if (SUCCEEDED(device->CreateRasterizerState(&rd, &made)))
            out = made;
    }
    tolerantRs[r] = out;
    return out;
}
// The other way: a prepass draw drawn again for the focus views alone (no twin: MVR can't draw it) pushed back a little,
// so MVR's base pass draw of the same mesh (its twin's position, a hair apart) still passes its depth test in the focus
// views. The eyes' own depth is never biased (2026-11-26: MVR's base pass drawn biased toward the viewer in both views
// hid the road's white lines in the distance and swapped the sand's and the grass's layers, in the periphery too).
std::unordered_map<ID3D11RasterizerState*, ComPtr<ID3D11RasterizerState>> recedingRs;
ComPtr<ID3D11RasterizerState> receding_raster(ID3D11RasterizerState* r) {
    if (const auto it = recedingRs.find(r); it != recedingRs.end())
        return it->second;
    D3D11_RASTERIZER_DESC rd{};
    if (r) {
        r->GetDesc(&rd);
    } else {
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_BACK;
        rd.DepthClipEnable = TRUE;
    }
    ComPtr<ID3D11RasterizerState> out = r;
    if (rd.DepthBias == 0 && rd.SlopeScaledDepthBias == 0) {
        rd.DepthBias = -64;  // away from the viewer (reversed Z)
        rd.SlopeScaledDepthBias = -0.5f;
        rd.DepthBiasClamp = -0.0005f;
        ComPtr<ID3D11RasterizerState> made;
        if (SUCCEEDED(device->CreateRasterizerState(&rd, &made)))
            out = made;
    }
    recedingRs[r] = out;
    return out;
}

bool record_two_eye(ID3D11DeviceContext* c, const hooks::DrawCall& call, int rtTop, ID3D11RenderTargetView* const* gameRtvs,
                    ID3D11DepthStencilView* gameDsv, ID3D11RenderTargetView* const* rtvTwin, ID3D11DepthStencilView* dsvTwin,
                    ID3D11Buffer* const* cbVs, const UINT* vsFirst, const UINT* vsNum, ID3D11Buffer* const* cbPs,
                    const UINT* psFirst, const UINT* psNum, ID3D11ShaderResourceView* const* psSrvs,
                    const D3D11_VIEWPORT& vp, const D3D11_RECT& sc) {
    if (batch.failed)
        return false;
    if (!batch.dc) {
        ComPtr<ID3D11Device1> d1;
        if (FAILED(device.As(&d1)) || FAILED(d1->CreateDeferredContext1(0, &batch.dc))) {
            batch.failed = true;
            simqvfr::log_line("acc api focus: no deferred context: the two-eye draws stay interleaved");
            return false;
        }
        simqvfr::log_line("acc api focus: the two-eye draws batched per pass (a deferred context of ours)");
    }
    const double recordT0 = qpc_ms();
    struct Clock {
        double t0;
        ~Clock() { windowRecordMs += qpc_ms() - t0; }
    } clock{recordT0};
    // "acc rt two-eye recording:": the draw's time by piece (state reads, constant buffers, inputs, samplers, the rest)
    struct RecLaps {
        rt::Laps laps;
        bool done = false;
        ~RecLaps() {
            if (!done)
                laps.lap(rtw.recRest);
        }
    } rec;
    // Shaders: tessellation, geometry and class instances stay interleaved (none seen in ACC).
    ComPtr<ID3D11HullShader> hs;
    ComPtr<ID3D11DomainShader> ds;
    ComPtr<ID3D11GeometryShader> gs;
    c->HSGetShader(&hs, nullptr, nullptr);
    c->DSGetShader(&ds, nullptr, nullptr);
    c->GSGetShader(&gs, nullptr, nullptr);
    ID3D11ClassInstance* inst[8] = {};
    UINT nVs = 8, nPs = 8;
    ComPtr<ID3D11VertexShader> vsh;
    ComPtr<ID3D11PixelShader> psh;
    c->VSGetShader(&vsh, inst, &nVs);
    for (UINT i = 0; i < nVs; ++i)
        if (inst[i])
            inst[i]->Release();
    c->PSGetShader(&psh, inst, &nPs);
    for (UINT i = 0; i < nPs; ++i)
        if (inst[i])
            inst[i]->Release();
    ID3D11UnorderedAccessView* omUavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, omUavs);
    bool uav = false;
    for (ID3D11UnorderedAccessView*& u : omUavs)
        if (u) {
            uav = true;
            u->Release();
        }
    if (hs || ds || gs || nVs || nPs || uav || !vsh) {
        ++windowBatchFallback;
        ++noteFallback;
        return false;
    }
    // The game's targets: the list holds draws for one set (executed when they change).
    bool same = batch.draws && batch.rtCount == static_cast<UINT>(rtTop) && batch.dsv == gameDsv;
    for (int i = 0; same && i < rtTop; ++i)
        same = batch.rtvs[i] == gameRtvs[i];
    if (batch.draws && !same)
        flush_batch(0);
    if (!batch.draws) {
        batch.lean = rt_record_lean();
        batch.rtCount = static_cast<UINT>(rtTop);
        batch.dsv = gameDsv;
        for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            batch.rtvs[i] = i < rtTop ? gameRtvs[i] : nullptr;
    }
    ID3D11DeviceContext1* dc = batch.dc.Get();
    BatchState& L = batch.last;  // what the list has set so far: only changes are recorded (state is mostly shared)
    const bool first = !L.valid;
    L.valid = true;
    rec.laps.lap(rtw.recState);
    // Input assembly.
    {
        ComPtr<ID3D11InputLayout> layout;
        c->IAGetInputLayout(&layout);
        if (first || layout.Get() != L.layout) {
            dc->IASetInputLayout(layout.Get());
            L.layout = layout.Get();
        }
        D3D11_PRIMITIVE_TOPOLOGY topology{};
        c->IAGetPrimitiveTopology(&topology);
        if (first || topology != L.topology) {
            dc->IASetPrimitiveTopology(topology);
            L.topology = topology;
        }
        ComPtr<ID3D11Buffer> ib;
        DXGI_FORMAT ibFormat{};
        UINT ibOffset = 0;
        c->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
        if (first || ib.Get() != L.ib || ibFormat != L.ibFormat || ibOffset != L.ibOffset) {
            dc->IASetIndexBuffer(ib.Get(), ibFormat, ibOffset);
            L.ib = ib.Get();
            L.ibFormat = ibFormat;
            L.ibOffset = ibOffset;
            if (ib)
                batch_ref(ib.Get());
        }
        ID3D11Buffer* vbs[kBatchVbs] = {};
        UINT strides[kBatchVbs] = {}, offsets[kBatchVbs] = {};
        c->IAGetVertexBuffers(0, kBatchVbs, vbs, strides, offsets);
        if (first || std::memcmp(vbs, L.vbs, sizeof(vbs)) || std::memcmp(strides, L.strides, sizeof(strides)) ||
            std::memcmp(offsets, L.offsets, sizeof(offsets))) {
            dc->IASetVertexBuffers(0, kBatchVbs, vbs, strides, offsets);
            std::memcpy(L.vbs, vbs, sizeof(vbs));
            std::memcpy(L.strides, strides, sizeof(strides));
            std::memcpy(L.offsets, offsets, sizeof(offsets));
            for (ID3D11Buffer* b : vbs)
                if (b)
                    batch_ref(b);
        }
        release_buffers(vbs, kBatchVbs);  // the list holds its own references
    }
    // Shaders, parameter buffers (copies), inputs, samplers.
    if (first || vsh.Get() != L.vs) {
        dc->VSSetShader(vsh.Get(), nullptr, 0);
        L.vs = vsh.Get();
    }
    // (the focus views' leaf edges: the pixel shader's discard twin, its bias over the whole target)
    bool leafNow = false;
    UINT leafSlot = 13;
    const int leafCls = leaf_class(call.instances, call.count, true);
    if (ID3D11PixelShader* lt = leaf_twin(psh.Get(), &leafSlot); lt && leafMipPercent[leafCls] > 0) {
            leaf_update(mvr_room_x(), pair_width(), focusH);
            psh = lt;
        leafNow = leafCbAll[leafCls] != nullptr;
        if (leafNow)
            ++leafBinds[leafCls];
    }
    if (first || psh.Get() != L.ps) {
        dc->PSSetShader(psh.Get(), nullptr, 0);
        L.ps = psh.Get();
    }
    const auto stage_cbs = [&](bool pixel, ID3D11Buffer* const* first8, const UINT* f8, const UINT* n8) {
        ID3D11Buffer* rest[kBatchCbs] = {};
        UINT restFirst[kBatchCbs] = {}, restNum[kBatchCbs] = {};
        if (pixel)
            context1->PSGetConstantBuffers1(kSlots, kBatchCbs - kSlots, rest + kSlots, restFirst + kSlots, restNum + kSlots);
        else
            context1->VSGetConstantBuffers1(kSlots, kBatchCbs - kSlots, rest + kSlots, restFirst + kSlots, restNum + kSlots);
        ID3D11Buffer* out[kBatchCbs] = {};
        UINT firsts[kBatchCbs] = {}, nums[kBatchCbs] = {};
        for (int i = 0; i < kBatchCbs; ++i) {
            ID3D11Buffer* b = i < kSlots ? first8[i] : pixel ? pair_grid_cb(rest[i], nullptr) : rest[i];
            firsts[i] = i < kSlots ? f8[i] : restFirst[i];
            nums[i] = i < kSlots ? n8[i] : restNum[i];
            if (!nums[i] && b)
                nums[i] = buffer_bytes(b) / 16;  // the whole buffer (the plain form)
            out[i] = batch_cb(b);  // our copy, mapped again only when its contents changed
        }
        if (pixel && leafNow) {
            out[leafSlot] = leafCbAll[leafCls].Get();
            firsts[leafSlot] = 0;
            nums[leafSlot] = 16;
        }
        release_buffers(rest, kBatchCbs);
        ID3D11Buffer** lastOut = pixel ? L.psCbs : L.vsCbs;
        UINT* lastFirst = pixel ? L.psFirst : L.vsFirst;
        UINT* lastNum = pixel ? L.psNum : L.vsNum;
        if (first || std::memcmp(out, lastOut, sizeof(out)) || std::memcmp(firsts, lastFirst, sizeof(firsts)) ||
            std::memcmp(nums, lastNum, sizeof(nums))) {
            if (pixel)
                dc->PSSetConstantBuffers1(0, kBatchCbs, out, firsts, nums);
            else
                dc->VSSetConstantBuffers1(0, kBatchCbs, out, firsts, nums);
            std::memcpy(lastOut, out, sizeof(out));
            std::memcpy(lastFirst, firsts, sizeof(firsts));
            std::memcpy(lastNum, nums, sizeof(nums));
        }
    };
    rec.laps.lap(rtw.recState);  // (the input assembly's and the shaders' reads with it)
    stage_cbs(false, cbVs, vsFirst, vsNum);
    stage_cbs(true, cbPs, psFirst, psNum);
    rec.laps.lap(rtw.recCbs);
    // Inputs: the game's resources noted (a write to one executes the list first) only where a slot changed.
    const auto stage_srvs = [&](bool pixel) {
        ID3D11ShaderResourceView* srvs[kBatchSrvs] = {};
        if (pixel)
            c->PSGetShaderResources(0, kBatchSrvs, srvs);
        else
            c->VSGetShaderResources(0, kBatchSrvs, srvs);
        if (pixel && psSrvs) {
            for (int i = 0; i < kSrvSlots; ++i) {  // twins in place of the game's
                if (srvs[i])
                    srvs[i]->Release();
                srvs[i] = psSrvs[i];
                if (srvs[i])
                    srvs[i]->AddRef();
            }
            // and past them (2026-11-27: the glass's HZB and last frame's colour sit at t24+ in its larger shaders: the
            // focus views read the EYE's through their own scale, the band flickering in the focus box)
            if (!roomPhase && highSrvTwins)
                for (int i = kSrvSlots; i < kBatchSrvs; ++i)
                    if (srvs[i])
                        if (ID3D11ShaderResourceView* t = twin_srv(srvs[i])) {
                            srvs[i]->Release();
                            srvs[i] = t;
                            t->AddRef();
                            ++highSrvSwaps;
                        }
        }
        ID3D11ShaderResourceView** last = pixel ? L.psSrvs : L.vsSrvs;
        if (first || std::memcmp(srvs, last, sizeof(srvs))) {
            if (pixel)
                dc->PSSetShaderResources(0, kBatchSrvs, srvs);
            else
                dc->VSSetShaderResources(0, kBatchSrvs, srvs);
            for (int i = 0; i < kBatchSrvs; ++i)
                if (srvs[i] && (first || srvs[i] != last[i])) {
                    if (batch.lean) {  // acc_rt_record_lean: the view's resource from the cache
                        ++rtw.recCached;
                        batch_ref(srv_resource_cached(srvs[i]));
                        continue;
                    }
                    ComPtr<ID3D11Resource> r;
                    srvs[i]->GetResource(&r);
                    batch_ref(r.Get());
                }
            std::memcpy(last, srvs, sizeof(srvs));
        }
        for (ID3D11ShaderResourceView* v : srvs)
            if (v)
                v->Release();
    };
    stage_srvs(false);
    stage_srvs(true);
    rec.laps.lap(rtw.recSrvs);
    const auto stage_samplers = [&](bool pixel) {
        ID3D11SamplerState* samplers[kBatchSamplers] = {};
        if (pixel)
            c->PSGetSamplers(0, kBatchSamplers, samplers);
        else
            c->VSGetSamplers(0, kBatchSamplers, samplers);
        ID3D11SamplerState** last = pixel ? L.psSamplers : L.vsSamplers;
        if (first || std::memcmp(samplers, last, sizeof(samplers))) {
            if (pixel)
                dc->PSSetSamplers(0, kBatchSamplers, samplers);
            else
                dc->VSSetSamplers(0, kBatchSamplers, samplers);
            std::memcpy(last, samplers, sizeof(samplers));
        }
        for (ID3D11SamplerState* s : samplers)
            if (s)
                s->Release();
    };
    stage_samplers(false);
    stage_samplers(true);
    rec.laps.lap(rtw.recSamplers);
    // Rasterizer, output merger: the game's states, our targets and rectangle (the last two once per list).
    {
        ComPtr<ID3D11RasterizerState> rs;
        c->RSGetState(&rs);
        ComPtr<ID3D11DepthStencilState> gameDss;
        UINT gameRef = 0;
        c->OMGetDepthStencilState(&gameDss, &gameRef);
        if (mvrActive)
            rs = depth_writes(gameDss.Get()) ? receding_raster(rs.Get()) : tolerant_raster(rs.Get());
        if (first || rs.Get() != L.rs) {
            dc->RSSetState(rs.Get());
            L.rs = rs.Get();
        }
        ComPtr<ID3D11BlendState> blend;
        FLOAT factor[4] = {};
        UINT mask = 0;
        c->OMGetBlendState(&blend, factor, &mask);
        if (first || blend.Get() != L.blend || std::memcmp(factor, L.factor, sizeof(factor)) || mask != L.mask) {
            dc->OMSetBlendState(blend.Get(), factor, mask);
            L.blend = blend.Get();
            std::memcpy(L.factor, factor, sizeof(factor));
            L.mask = mask;
        }
        ComPtr<ID3D11DepthStencilState> dss;
        UINT ref = 0;
        if (batch.lean) {  // acc_rt_record_lean: the state read above (one read)
            dss = gameDss;
            ref = gameRef;
        } else {
            c->OMGetDepthStencilState(&dss, &ref);
        }
        if (mvrActive)
            dss = tolerant_depth(dss.Get());
        if (first || dss.Get() != L.dss || ref != L.ref) {
            dc->OMSetDepthStencilState(dss.Get(), ref);
            L.dss = dss.Get();
            L.ref = ref;
        }
    }
    if (first || std::memcmp(&vp, &L.vp, sizeof(vp)) || std::memcmp(&sc, &L.sc, sizeof(sc))) {
        dc->RSSetViewports(1, &vp);
        dc->RSSetScissorRects(1, &sc);
        L.vp = vp;
        L.sc = sc;
    }
    if (first)  // the twins of the list's one set of game targets
        dc->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvTwin, dsvTwin);
    if (call.entry == hooks::kDrawIndexedInstanced)
        dc->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
    else
        dc->DrawInstanced(call.count, call.instances, call.start, call.startInstance);
    ++batch.draws;
    ++rtw.recDraws;
    if (batch.lean)
        phase_use(4);
    ++windowBatched;
    ++noteBatched;
    ++totals.batchedDraws;
    return true;
}

// The game sets its targets: a pass ends when they differ from the batched draws'.
void on_targets(ID3D11DeviceContext*, UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (periphery_dlaa_in_eval())
        return;  // NGX's own calls inside ACC's DLSS
    std::lock_guard guard(mutex);
    sticky_flush(kStickyTargets);
    end_game_piece(context1.Get());
    gbRtCount = 0;
    for (UINT i = 0; rtvs && i < count; ++i)
        gbRtCount += rtvs[i] ? 1 : 0;
    gbDsv = dsv != nullptr;
    ++gbTargetsSerial;
    if (fixationOn && dsv && gbRtCount >= 3) {  // the base pass: the scene depth
        ComPtr<ID3D11Resource> r;
        dsv->GetResource(&r);
        ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)) && t.Get() != fixationDepth.Get())
            fixationDepth = t;
    }
    if (!batch.draws)
        return;
    bool same = dsv == batch.dsv;
    for (UINT i = 0; same && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        same = (rtvs && i < count ? rtvs[i] : nullptr) == batch.rtvs[i];
    if (!same)
        flush_batch(0);
}

void on_map_before(ID3D11DeviceContext*, ID3D11Resource* r, UINT, D3D11_MAP) {
    std::lock_guard guard(mutex);
    if (batch_reads(r))
        flush_batch(1);
}

// R2's cut on ACC's own draws and dispatches: before the call its constant buffers (the eye Views, parameter buffers
// through the cut's value map), viewports and scissors (or compute groups) are the cut's; after it, the game's again.
struct CutSaved {
    bool active = false, compute = false;
    // the fog views swapped for the cut's volumes (compute: UAV and SRV slots; draws: none here)
    ID3D11UnorderedAccessView* uav[8] = {};
    ID3D11ShaderResourceView* srv[32] = {};
    bool uavSwapped = false, srvSwapped = false;
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    ID3D11Buffer* cs[kSlots] = {};
    UINT vsFirst[kSlots] = {}, vsNum[kSlots] = {}, psFirst[kSlots] = {}, psNum[kSlots] = {}, csFirst[kSlots] = {},
         csNum[kSlots] = {};
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nVp = 0, nSc = 0;
} cutSaved;
unsigned cutLogged = 0;

// The cut's viewport for a game viewport of eye `e` at `level` (or the two-eye pair's when e < 0).
// Whether the call about to be cut binds last frame's DLSS output (the two latest evaluations' outputs: before this
// frame's DLSS, the last frame's), and in which slots.
void note_last_output(ID3D11DeviceContext* context, bool compute) {
    PeripheryDlaaEval two[2];
    periphery_dlaa_last_two(two);
    ID3D11ShaderResourceView* srvs[32] = {};
    if (compute)
        context->CSGetShaderResources(0, 32, srvs);
    else
        context->PSGetShaderResources(0, 32, srvs);
    cutReadsLastOutput = false;
    cutOutputSlots.clear();
    for (int i = 0; i < 32; ++i)
        if (srvs[i]) {
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            if (r.Get() && (r.Get() == two[0].output || r.Get() == two[1].output)) {
                cutReadsLastOutput = true;
                cutOutputSlots += " t" + std::to_string(i);
            }
            srvs[i]->Release();
        }
}

D3D11_VIEWPORT cut_viewport(const D3D11_VIEWPORT& game, int e, int level) {
    D3D11_VIEWPORT v = game;
    if (e < 0) {
        v.TopLeftX = 0;
        v.TopLeftY = 0;
        v.Width = static_cast<float>(halved(2 * cutW + cutGap, level));
        v.Height = static_cast<float>(halved(cutH, level));
        return v;
    }
    v.TopLeftX = static_cast<float>(halved(e == 0 ? 0 : cutW + cutGap, level));
    v.TopLeftY = 0;
    v.Width = static_cast<float>(halved(cutW, level));
    v.Height = static_cast<float>(halved(cutH, level));
    return v;
}

// ---- The cut from the bindings the game made (2026-11-26) -----------------------------------------------------------
// The per-draw cut read the game's state back (constant buffers, viewports, scissors, every pixel shader resource and
// its texture) and worked out each buffer's cut copy again at every one of ~900 draws a frame: ~3.5 ms of ACC's render
// thread (2026-11-25 11:03 run, 3.7 us a draw). Here the game's bindings are kept as it makes them (context hooks on
// the setters), each slot's cut copy is kept until the game binds or writes another, and only the slots whose copy
// differs are set (and put back after the draw, for the focus views' redraw that reads the game's state).
struct GameBindings {
    ID3D11Buffer* cb[3][kSlots] = {};  // VS, PS, CS: as the game bound them (not held: bound, d3d11 holds them)
    UINT first[3][kSlots] = {}, num[3][kSlots] = {};
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nVp = 0, nSc = 0;
    static constexpr int kSrvs = 32;
    ID3D11ShaderResourceView* psSrv[kSrvs] = {};
    uint64_t psSrvSerial = 1;
    uint64_t frame = ~0ull;  // read back from the context once a frame (anything we didn't see set is caught there)
} gb;
struct SlotCut {
    ID3D11Buffer* game = nullptr;
    ComPtr<ID3D11Buffer> out;  // held: a pooled copy may leave its pool
    int key = -1;
    uint64_t frame = ~0ull;
    uint64_t soft = 0;  // slotSoftSerial when made (acc_rt_slot_keep: kept past later view binds)
    bool stale = true;
};
SlotCut slotCut[2][kSlots];
// [experiment] acc_rt_slot_keep: the times the game's pixel shader views changed without changing whether the draw reads
// last frame's DLSS output (note_last_output_bound), each of which made every slot's copy again before. A slot made
// before the latest is one the old way would have made again.
uint64_t slotSoftSerial = 0;
unsigned slotDifferLogged = 0;
std::unordered_map<ID3D11ShaderResourceView*, ID3D11Resource*> srvResource;  // a view's texture (not held)
// [experiment] acc_rt_srv_exact (round 5, A.1; =0: round 4's srvResource above): the same answers from views HELD while
// cached (rt::HeldCache), so a view's address can't be freed and given to another view while its entry answers: the
// "a view's resource: the cache's X, the view's own Y" of acccpu1 (3.0% of record_lean's checks) can't happen. The
// resource needs no hold of its own (the view holds it). Entries not used for 90 frames let go (srv_exact_trim).
rt::HeldCache<ID3D11ShaderResourceView, ID3D11Resource*> srvResourceHeld;
rt::HeldCache<ID3D11ShaderResourceView, bool> srvIsFogHeld;
uint64_t srvIsFogSerial = 0;  // fogVolumesSerial when srvIsFogHeld's answers were made
uint64_t srvExactEvicted = 0, srvExactCleared = 0;
void srv_exact_trim(uint64_t now) {
    if (now % 30 != 0)
        return;
    srvExactEvicted += srvResourceHeld.evict_older(now, 90);
    const size_t gone = srvIsFogHeld.evict_older(now, 90);
    if (gone) {
        srvExactEvicted += gone;
        ++srvIsFogEpoch;  // (the fog fast path's mask tested again)
    }
}
void srv_exact_clear() {
    srvResourceHeld.clear();
    srvIsFogHeld.clear();
    ++srvIsFogEpoch;
}
ID3D11Resource* srv_resource_lookup(ID3D11ShaderResourceView* v) {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (ID3D11Resource** r = srvResourceHeld.find(v, now))
        return *r;
    if (srvResourceHeld.size() > 65536) {
        srvResourceHeld.clear();
        ++srvExactCleared;
    }
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    return srvResourceHeld.insert(v, r.Get(), now);
}
// The resource of a view through srvResource (acc_rt_record_lean); acc_rt_check: every 16th against GetResource
ID3D11Resource* srv_resource_cached(ID3D11ShaderResourceView* v) {
    if (!v)
        return nullptr;
    if (rtSrvExactOn) {
        ID3D11Resource* got = srv_resource_lookup(v);
        if (rt_check_now(4)) {
            ComPtr<ID3D11Resource> r;
            v->GetResource(&r);
            char what[120];
            std::snprintf(what, sizeof(what), "a view's resource (held): the cache's %p, the view's own %p",
                          static_cast<void*>(got), static_cast<void*>(r.Get()));
            rtCheckRecord.note(r.Get() == got, what);
        }
        return got;
    }
    auto it = srvResource.find(v);
    if (it == srvResource.end()) {
        if (srvResource.size() > 65536)
            srvResource.clear();
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        it = srvResource.emplace(v, r.Get()).first;
    } else if (rt_check_now(4)) {
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        char what[120];
        std::snprintf(what, sizeof(what), "a view's resource: the cache's %p, the view's own %p", static_cast<void*>(it->second),
                      static_cast<void*>(r.Get()));
        rtCheckRecord.note(r.Get() == it->second, what);
        if (r.Get() != it->second)
            it->second = r.Get();  // (a view freed and made again at its address: the cache follows)
    }
    return it->second;
}
uint64_t lastOutputSerial = 0;
void* lastOutputs[2] = {};
bool lastOutputReads = false;
struct FastCut {
    bool active = false;
    UINT lo[2] = {}, hi[2] = {};  // the slots set per stage: [lo, hi)
    uint32_t fogSrvSlots = 0;     // pixel shader slots given the cut's fog volume
    bool mvr = false;             // drawn with its focus views (NVIDIA's two views): put back after
    bool mvrSticky = false;       // acc_rt_mvr_sticky: the two views, viewports, scissors, VS and b13 left (MvrSticky)
    ComPtr<ID3D11VertexShader> mvrVs;
    bool mvrRsSet = false;        // its rasterizer state biased (a depth-testing draw): the game's put back after
    ComPtr<ID3D11RasterizerState> mvrRs;
    bool smvr = false;            // SMVR: the draw doubled in the game's place (draw_replace)
    bool smvrLayoutSet = false;   // the layout twin bound: the game's put back after
    ComPtr<ID3D11InputLayout> smvrLayout;
    bool leaf = false;            // the leaf-edge twin bound (its bias in the room): the game's shader and cb13 put back
    ComPtr<ID3D11PixelShader> leafPs;
    ComPtr<ID3D11Buffer> leafCb13;  // (the game's buffer in the twin's bias slot)
    UINT leafSlot = 13;
    bool pos = false;             // the position remap twin bound: the game's shader and the slot's buffer put back
    ComPtr<ID3D11PixelShader> posGamePs;
    ComPtr<ID3D11Buffer> posGameCb;
    UINT posSlot = 12;
} fastCut;

// [experiment] acc_rt_mvr_sticky: what the last MVR draw left set for the next one (restore_cut_bound skips putting
// these back; sticky_flush does, once, before anything that isn't the next MVR draw). The vertex shader left bound is
// our twin: a draw that reads it back takes `gameVs` for the game's (the game's own bind replaces it, seen as the twin
// no longer bound).
struct MvrSticky {
    bool active = false;
    bool twoViews = false;  // NVIDIA's two views left on (NVIDIA's MVR; SMVR: none)
    bool vpLive = false, scLive = false;  // our three viewports / scissors still in the context (the game set none since)
    ID3D11VertexShader* twin = nullptr;   // our twin left bound (held by mvrTwins)
    ComPtr<ID3D11VertexShader> gameVs;    // the game's, put back while the twin is still bound
    ID3D11Buffer* cb13 = nullptr;         // our VS b13 left set (mvrRemapCb or a variant: held by us)
    D3D11_VIEWPORT vp[3] = {};
    D3D11_RECT sc[3] = {};
} mvrSticky;
const char* const kStickyWhy[kStickyWhyCount] = {"a draw that isn't MVR", "a draw outside the cut", "the legacy path",
                                                 "targets", "a clear", "a dispatch", "a write", "a bind (VS b13, ClearState)",
                                                 "our work", "the frame's end", "an indirect draw or command list"};
void sticky_flush(int why) {
    MvrSticky& s = mvrSticky;
    if (!s.active)
        return;
    const uint64_t t0 = rt::ticks();
    s.active = false;
    hooks::Bypass through;  // (outside an observer too: the frame's end)
    ID3D11DeviceContext1* c = context1.Get();
    if (s.twoViews)
        simqvfr::nvapi::set_two_views(c, false);
    ComPtr<ID3D11VertexShader> cur;
    c->VSGetShader(&cur, nullptr, nullptr);
    if (cur.Get() == s.twin)
        c->VSSetShader(s.gameVs.Get(), nullptr, 0);
    ID3D11Buffer* none = nullptr;
    c->VSSetConstantBuffers(13, 1, &none);
    if (s.vpLive)
        c->RSSetViewports(gb.nVp, gb.vp);
    if (s.scLive && gb.nSc)
        c->RSSetScissorRects(gb.nSc, gb.sc);
    s.twoViews = s.vpLive = s.scLive = false;
    s.twin = nullptr;
    s.cb13 = nullptr;
    s.gameVs.Reset();
    ++rtw.stickyFlushes;
    if (why >= 0 && why < kStickyWhyCount)
        ++rtw.flushWhy[why];
    rtw.stickyFlushTicks += rt::ticks() - t0;
}
std::unordered_map<ID3D11ShaderResourceView*, bool> srvIsFog;  // ACC's views: on a fog volume (cut twins swapped in)
// Whether view v is on a fog volume: through srvIsFogHeld (acc_rt_srv_exact: held, and made again whenever a fog volume
// is found or the volumes cleared) or round 4's srvIsFog (kept until cleared whole)
bool srv_is_fog(ID3D11ShaderResourceView* v) {
    if (rtSrvExactOn) {
        const uint64_t now = frame.load(std::memory_order_relaxed);
        if (srvIsFogSerial != fogVolumesSerial) {
            srvIsFogHeld.clear();
            srvIsFogSerial = fogVolumesSerial;
            ++srvIsFogEpoch;
        }
        if (bool* known = srvIsFogHeld.find(v, now)) {
            if (rt_check_now(4)) {
                const bool fresh = fogVolumes.count(view_resource(v)) != 0;
                char what[120];
                std::snprintf(what, sizeof(what), "a view on a fog volume (held): the cache's %d, the view's own %d",
                              *known ? 1 : 0, fresh ? 1 : 0);
                rtCheckRecord.note(fresh == *known, what);
            }
            return *known;
        }
        if (srvIsFogHeld.size() > 65536) {
            srvIsFogHeld.clear();
            ++srvIsFogEpoch;
            ++srvExactCleared;
        }
        return srvIsFogHeld.insert(v, fogVolumes.count(view_resource(v)) != 0, now);
    }
    auto it = srvIsFog.find(v);
    if (it == srvIsFog.end()) {
        if (srvIsFog.size() > 65536) {
            srvIsFog.clear();
            ++srvIsFogEpoch;
        }
        it = srvIsFog.emplace(v, fogVolumes.count(view_resource(v)) != 0).first;
    }
    return it->second;
}
double cutFastMs = 0, cutLegacyMs = 0;  // this window, per path (the A/B)
uint64_t cutFastDraws = 0, cutLegacyDraws = 0, cutSlotsWorked = 0, cutSlotsSet = 0;
uint64_t cutChecks = 0, cutChecked = 0, cutCheckMismatches = 0;

void cut_buffer_written(ID3D11Buffer* b) {
    for (auto& stage : slotCut)
        for (SlotCut& c : stage)
            if (c.game == b)
                c.stale = true;
}

void read_bindings_back(ID3D11DeviceContext* context) {
    for (int st = 0; st < 3; ++st) {
        ID3D11Buffer* b[kSlots] = {};
        if (st == 0)
            context1->VSGetConstantBuffers1(0, kSlots, b, gb.first[st], gb.num[st]);
        else if (st == 1)
            context1->PSGetConstantBuffers1(0, kSlots, b, gb.first[st], gb.num[st]);
        else
            context1->CSGetConstantBuffers1(0, kSlots, b, gb.first[st], gb.num[st]);
        for (int i = 0; i < kSlots; ++i) {
            gb.cb[st][i] = b[i];
            if (b[i])
                b[i]->Release();
        }
    }
    gb.nVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&gb.nVp, gb.vp);
    gb.nSc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&gb.nSc, gb.sc);
    context->PSGetShaderResources(0, GameBindings::kSrvs, gb.psSrv);
    for (ID3D11ShaderResourceView* v : gb.psSrv)
        if (v)
            v->Release();
    ++gb.psSrvSerial;
    ++rtSrvChanges;
    for (auto& stage : slotCut)
        for (SlotCut& c : stage)
            c.stale = true;
}

void on_bind(ID3D11DeviceContext*, hooks::Entry entry, UINT start, UINT count, void* const* items, const UINT* first,
             const UINT* num) {
    const uint64_t b0 = rt::ticks();
    std::lock_guard guard(mutex);
    struct BindLap {  // "acc rt cut hooks besides:" (the bindings' bookkeeping)
        uint64_t t0;
        ~BindLap() {
            rtw.hookBind += rt::ticks() - t0;
            ++rtw.hookBinds;
        }
    } bindLap{b0};
    using E = hooks::Entry;
    // acc_rt_mvr_sticky: the game's own VS b13 (ours there now) or ClearState: our MVR state put back first
    if (mvrSticky.active && (entry == E::kClearState ||
                             ((entry == E::kVSSetConstantBuffers || entry == E::kVSSetConstantBuffers1) && start <= 13 &&
                              start + count > 13)))
        sticky_flush(kStickyBind);
    if (entry == E::kClearState) {
        gb = GameBindings{};
        gb.frame = fs.frame;  // all unbound: nothing to read back
        gb.psSrvSerial = lastOutputSerial + 1;
        ++rtSrvChanges;
        for (auto& stage : slotCut)
            for (SlotCut& c : stage)
                c.stale = true;
        return;
    }
    if (entry == E::kPSSetShaderResources) {
        for (UINT k = 0; k < count && start + k < GameBindings::kSrvs; ++k)
            gb.psSrv[start + k] = items ? static_cast<ID3D11ShaderResourceView*>(items[k]) : nullptr;
        ++gb.psSrvSerial;
        ++rtSrvChanges;
        return;
    }
    if (entry == E::kCSSetShaderResources)
        return;
    const int st = entry == E::kVSSetConstantBuffers || entry == E::kVSSetConstantBuffers1   ? 0
                   : entry == E::kPSSetConstantBuffers || entry == E::kPSSetConstantBuffers1 ? 1
                                                                                             : 2;
    for (UINT k = 0; k < count && start + k < kSlots; ++k) {
        const UINT i = start + k;
        gb.cb[st][i] = items ? static_cast<ID3D11Buffer*>(items[k]) : nullptr;
        gb.first[st][i] = first ? first[k] : 0;
        gb.num[st][i] = num ? num[k] : 4096;
        if (st < 2)
            slotCut[st][i].stale = true;
    }
}

bool on_viewports_seen(ID3D11DeviceContext*, UINT count, const D3D11_VIEWPORT* in, D3D11_VIEWPORT*) {
    const uint64_t v0 = rt::ticks();
    std::lock_guard guard(mutex);
    mvrSticky.vpLive = false;  // (acc_rt_mvr_sticky: the game's own replace ours: nothing of ours to put back there)
    ++rtw.hookVps;
    struct VpLap {
        uint64_t t0;
        ~VpLap() { rtw.hookVp += rt::ticks() - t0; }
    } vpLap{v0};
    gb.nVp = std::min<UINT>(count, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
    if (in)
        std::memcpy(gb.vp, in, sizeof(D3D11_VIEWPORT) * gb.nVp);
    else
        gb.nVp = 0;
    return false;
}
bool on_scissors_seen(ID3D11DeviceContext*, UINT count, const D3D11_RECT* in, D3D11_RECT*) {
    const uint64_t v0 = rt::ticks();
    std::lock_guard guard(mutex);
    mvrSticky.scLive = false;  // (acc_rt_mvr_sticky: as the viewports)
    ++rtw.hookVps;
    struct VpLap {
        uint64_t t0;
        ~VpLap() { rtw.hookVp += rt::ticks() - t0; }
    } vpLap{v0};
    gb.nSc = std::min<UINT>(count, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
    if (in)
        std::memcpy(gb.sc, in, sizeof(D3D11_RECT) * gb.nSc);
    else
        gb.nSc = 0;
    return false;
}

// Whether the draw's pixel shader resources hold last frame's DLSS output (the bound-state twin of note_last_output):
// worked out again only when the game bound other views or ACC's DLSS evaluated.
void note_last_output_bound() {
    PeripheryDlaaEval two[2];
    periphery_dlaa_last_two(two);
    if (gb.psSrvSerial == lastOutputSerial && two[0].output == lastOutputs[0] && two[1].output == lastOutputs[1]) {
        cutReadsLastOutput = lastOutputReads;
        return;
    }
    lastOutputSerial = gb.psSrvSerial;
    lastOutputs[0] = two[0].output;
    lastOutputs[1] = two[1].output;
    bool reads = false;
    for (ID3D11ShaderResourceView* v : gb.psSrv) {
        if (!v)
            continue;
        ID3D11Resource* res = nullptr;
        if (rtSrvExactOn) {
            res = srv_resource_lookup(v);
        } else {
            auto it = srvResource.find(v);
            if (it == srvResource.end()) {
                if (srvResource.size() > 65536)
                    srvResource.clear();
                ComPtr<ID3D11Resource> r;
                v->GetResource(&r);
                it = srvResource.emplace(v, r.Get()).first;
            }
            res = it->second;
        }
        if (res && (res == two[0].output || res == two[1].output))
            reads = true;
    }
    const bool readsChanged = reads != lastOutputReads;
    lastOutputReads = reads;
    cutReadsLastOutput = reads;
    // The rules a copy keeps follow it. It is in every slot's key (cut_draw_bound), so a change makes each slot's copy
    // again by the key alone; the other views bound are no input of any copy. [experiment] acc_rt_slot_keep: the slots
    // kept when it didn't change (before: made again at every change of the views, most of the cut's per-eye draws).
    if (!rt_slot_keep() || readsChanged) {
        for (auto& stage : slotCut)
            for (SlotCut& c : stage)
                c.stale = true;
    } else {
        ++slotSoftSerial;
    }
}

// ---- NVIDIA's multi-view rendering (R2 step 3; stage 1, 2026-11-26) -------------------------------------------------
// ACC's two-eye prepass and base pass draws drawn with their focus views in the same draw: each vertex shader's twin
// (dxbc::add_second_view, the remap by instance: each eye's focus projection) writes a second position that NVAPI's
// two views route to viewport 1, the focus pair laid out in the room beside the cut eyes (the room: option B).
// Stage 1 draws it beside the focus views' redraws (which still feed the focus views), so one run compares the two
// (Ctrl+Alt+D dumps both); [experiment] acc_mvr=1, development switch Ctrl+Alt+M.
bool mvrTried = false, mvrReady = false;
// The way the focus views are drawn in the eyes' passes: NVIDIA's multi-view rendering (NVAPI's two views, RTX 20 and
// newer) or Sim-QVFR's own (SMVR: each instance drawn twice, the vertex shader's twin picking the viewport; any D3D11.3
// GPU with D3D11_OPTIONS3 VPAndRTArrayIndexFromAnyShaderFeedingRasterizer). NVIDIA's first; [experiment]
// acc_mvr_software=1 forces SMVR (its test on NVIDIA).
bool mvrInstancing = false, mvrForceSoftware = false;
unsigned long long smvrDraws = 0, smvrNoLayout = 0, smvrLayoutTwins = 0;
struct SmvrLayout {
    bool ok = false;                   // the draw can be doubled with it
    ComPtr<ID3D11InputLayout> twin;    // null: the game's serves as is
};
std::unordered_map<ID3D11InputLayout*, SmvrLayout> smvrLayoutTwin;
ComPtr<ID3D11Buffer> mvrRemapCb;
ComPtr<ID3D11Buffer> mvrVariantCb[4];  // the remap variants the pixel probe tries (0: mvrRemapCb's own)
std::unordered_map<ID3D11VertexShader*, int> mvrVariant;  // a shader's variant the pixel probe chose (1-3), or -1: off
std::unordered_map<ID3D11VertexShader*, ComPtr<ID3D11VertexShader>> mvrTwins;  // null: none can be made
std::unordered_map<uint64_t, ComPtr<ID3D11VertexShader>> mvrTwinByCode;
std::unordered_map<ID3D11VertexShader*, std::vector<uint8_t>> mvrTwinCode;  // the game shader's converted code
struct TwinInfo {
    uint32_t position = 0, right = 0, mask = 0, instance = 0, version = 0, outputs = 0;
    int writes = 0;
    bool clipDistance = false;
    int nvStatus = 0;
};
std::unordered_map<ID3D11VertexShader*, TwinInfo> mvrTwinInfo;
std::unordered_set<ID3D11VertexShader*> mvrShunned;  // shaders whose view 1 the raster probe found unzoomed
TwinInfo twin_info(const simqvfr::dxbc::SecondView& sv, int nvStatus) {
    TwinInfo t;
    t.position = sv.positionRegister;
    t.right = sv.rightRegister;
    t.mask = sv.maskRegister;
    t.instance = sv.instanceRegister;
    t.writes = sv.positionWrites;
    t.nvStatus = nvStatus;
    if (sv.bytecode.size() > 64) {  // the program's version token and the output signature's element count
        const uint8_t* d = sv.bytecode.data();
        const uint32_t chunks = *reinterpret_cast<const uint32_t*>(d + 28);
        for (uint32_t c = 0; c < chunks; ++c) {
            const uint32_t off = *reinterpret_cast<const uint32_t*>(d + 32 + 4 * c);
            if (off + 16 > sv.bytecode.size())
                break;
            const uint32_t cc = *reinterpret_cast<const uint32_t*>(d + off);
            if (cc == 0x52444853u || cc == 0x58454853u)  // SHDR / SHEX
                t.version = *reinterpret_cast<const uint32_t*>(d + off + 8);
            if (cc == 0x4e47534fu) {  // OSGN
                t.outputs = *reinterpret_cast<const uint32_t*>(d + off + 8);
                const uint32_t n = t.outputs;
                for (uint32_t k = 0; k < n && off + 8 + 8 + 24 * (k + 1) <= sv.bytecode.size(); ++k) {
                    const uint8_t* e = d + off + 8 + 8 + 24 * k;
                    const uint32_t sysValue = *reinterpret_cast<const uint32_t*>(e + 8);
                    t.clipDistance = t.clipDistance || sysValue == 2;  // D3D_NAME_CLIP_DISTANCE
                }
            }
        }
    }
    return t;
}
uint64_t mvrRemapFrame = ~0ull;
unsigned long long mvrDraws = 0, mvrNoTwin = 0, mvrNoCode = 0, mvrRefused = 0, mvrTessellated = 0, mvrGeometry = 0;
// "acc mvr no twin:" (once a window): each vertex shader whose two-eye prepass/base draws had no twin, with its draws
UINT drawCountNow = 0;  // the draw being cut: its index or vertex count (on_draw_before)
struct NoTwinStat {
    uint64_t draws = 0, prepass = 0, base = 0;
    UINT minCount = ~0u, maxCount = 0;
    int layoutElems = -2;  // -2 not read yet, -1 a layout made before our hook (elements unknown), 0 none bound
};
std::unordered_map<void*, NoTwinStat> noTwinStats;
void note_no_twin(ID3D11DeviceContext* context, ID3D11VertexShader* vs) {
    if (!vs)
        return;
    NoTwinStat& st = noTwinStats[vs];
    if (st.layoutElems == -2) {  // (once a shader a window: the layout read back)
        ComPtr<ID3D11InputLayout> layout;
        context->IAGetInputLayout(&layout);
        st.layoutElems = 0;
        if (layout) {
            std::lock_guard guard(shaderMutex);
            const auto it = layoutsKept.find(layout.Get());
            st.layoutElems = it != layoutsKept.end() ? static_cast<int>(it->second.elements.size()) : -1;
        }
    }
    ++st.draws;
    ++(gbRtCount >= 3 ? st.base : st.prepass);
    st.minCount = std::min(st.minCount, drawCountNow);
    st.maxCount = std::max(st.maxCount, drawCountNow);
}

// View 1's viewport by eye (the twin's NV_VIEWPORT_MASK): left focus view viewport 1, right viewport 2. Both carry the
// pair's transform; the scissors keep each eye's geometry inside its own focus view (one viewport and one scissor over
// the pair let big cockpit meshes past an eye's box spill into the other eye's focus view: the double images, proven
// 2026-11-26 from the vertex dumps).
constexpr uint32_t kMvrMaskRight = 0x00040001;
void mvr_focus_scissors(int x0, D3D11_RECT* out) {
    for (int e = 0; e < 2; ++e)
        out[e] = {static_cast<LONG>(x0 + focus_x0(e)), 0, static_cast<LONG>(x0 + focus_x0(e) + focusW), static_cast<LONG>(focusH)};
}

bool mvr_ready() {
    if (mvrTried)
        return mvrReady;
    mvrTried = true;
    const simqvfr::nvapi::Support sup = simqvfr::nvapi::query(device.Get());
    D3D11_FEATURE_DATA_D3D11_OPTIONS3 o3{};
    const bool options3 = SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS3, &o3, sizeof(o3))) &&
                          o3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer;
    const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const bool nvidia = sup.xyzw && !mvrForceSoftware;
    mvrInstancing = !nvidia && options3;
    mvr_plan_stale();
    mvrReady = (nvidia || mvrInstancing) && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &mvrRemapCb));
    simqvfr::logf("acc api focus: MVR: NVAPI loaded %d, two views with an own position (XYZW) %d (status %d %s); the "
                  "viewport from any shader (D3D11_OPTIONS3) %d%s: %s",
                  sup.loaded, sup.xyzw, sup.status, simqvfr::nvapi::status_name(sup.status), options3 ? 1 : 0,
                  mvrForceSoftware ? ", Sim-QVFR's own forced (acc_mvr_software=1)" : "",
                  !mvrReady ? "NOT available (the focus views' redraws stay)"
                  : mvrInstancing ? "on: multi-view rendering by instancing (SMVR, Sim-QVFR's own)"
                                  : "on: NVIDIA's multi-view rendering (MVR)");
    return mvrReady;
}

// The twin of vertex shader `vs`, made at its first use from the code kept at its creation. Null: none.
ID3D11VertexShader* mvr_twin(ID3D11VertexShader* vs) {
    if (mvrShunned.count(vs))
        return nullptr;
    if (late_twin_gated(vs))
        return nullptr;  // (acc_mvr_late_twins: made before the session, its twin only while round 4 is on)
    if (const auto it = mvrTwins.find(vs); it != mvrTwins.end())
        return it->second.Get();
    ComPtr<ID3D11VertexShader>& slot = mvrTwins[vs];
    std::vector<uint8_t> code;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(vs); k != shaderCode.end())
            code = k->second;
    }
    if (code.empty()) {
        ++mvrNoCode;
        return nullptr;
    }
    const uint64_t h = hash_words(code.data(), static_cast<unsigned>(code.size() & ~size_t{3}),
                                  mvrInstancing ? 0x534d5652ull : 0x4d56523ull);
    if (const auto c = mvrTwinByCode.find(h); c != mvrTwinByCode.end()) {
        slot = c->second;
        if (slot) {  // the converted code too (the probe)
            simqvfr::dxbc::SecondViewOptions o2;
            o2.remapByInstance = true;
            o2.maskOdd = kMvrMaskRight;
            const simqvfr::dxbc::SecondView sv2 = simqvfr::dxbc::add_second_view(code.data(), code.size(), o2);
            mvrTwinCode[vs] = sv2.bytecode;
            mvrTwinInfo[vs] = twin_info(sv2, 0);
        }
        return slot.Get();
    }
    if (mvrInstancing) {  // Sim-QVFR's own: the instanced twin, made by D3D11
        simqvfr::dxbc::InstancedViewOptions io;
        io.remapByInstance = true;
        const simqvfr::dxbc::InstancedView iv = simqvfr::dxbc::add_instanced_view(code.data(), code.size(), io);
        ComPtr<ID3D11VertexShader> twin;
        if (iv.bytecode.empty() || !originalCreateVs ||
            FAILED(originalCreateVs(device.Get(), iv.bytecode.data(), iv.bytecode.size(), nullptr,
                                    reinterpret_cast<void**>(twin.GetAddressOf())))) {
            ++mvrRefused;
            static unsigned loggedI = 0;
            if (loggedI++ < 6)
                simqvfr::logf("acc api focus: SMVR: a vertex shader's instanced twin not made: %s",
                              iv.error.empty() ? "D3D11 refused it" : iv.error.c_str());
            twin.Reset();
        }
        mvrTwinByCode[h] = twin;
        slot = twin;
        return slot.Get();
    }
    simqvfr::dxbc::SecondViewOptions o;
    o.remapByInstance = true;
    o.maskOdd = kMvrMaskRight;
    const simqvfr::dxbc::SecondView sv = simqvfr::dxbc::add_second_view(code.data(), code.size(), o);
    ComPtr<ID3D11VertexShader> twin;
    const int status = sv.bytecode.empty() ? -1 : simqvfr::nvapi::create_second_view_shader(device.Get(), sv, &twin);
    if (status != 0 || !twin) {
        ++mvrRefused;
        static unsigned logged = 0;
        if (logged++ < 6)
            simqvfr::logf("acc api focus: MVR: a vertex shader's twin not made: %s (NVAPI %d)",
                          sv.error.empty() ? "created" : sv.error.c_str(), status);
        twin.Reset();
    }
    mvrTwinByCode[h] = twin;
    if (twin)
        mvrTwinCode[vs] = sv.bytecode;
    mvrTwinInfo[vs] = twin_info(sv, status);
    slot = twin;
    return slot.Get();
}

// SMVR: the bound input layout's twin with every per-instance step rate doubled (each pair of instances the game's
// one). Returns false when the layout has per-instance data and no twin can be made (made before the session: its
// elements unknown): that draw stays the redraws'. `twin` null: the game's layout serves as is.
bool smvr_layout(ID3D11InputLayout* layout, ID3D11InputLayout** twin) {
    *twin = nullptr;
    if (!layout)
        return true;
    if (const auto it = smvrLayoutTwin.find(layout); it != smvrLayoutTwin.end()) {
        *twin = it->second.twin.Get();
        return it->second.ok;
    }
    KeptLayout k;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto it = layoutsKept.find(layout); it != layoutsKept.end())
            k = it->second;
    }
    SmvrLayout& slot = smvrLayoutTwin[layout];
    if (k.elements.empty())
        return slot.ok = false;  // unknown (made before the session): a per-instance stream may be in it
    if (!k.perInstance)
        return slot.ok = true;
    std::vector<D3D11_INPUT_ELEMENT_DESC> el = k.elements;
    for (size_t i = 0; i < el.size(); ++i) {
        el[i].SemanticName = k.names[i].c_str();
        if (el[i].InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA)
            el[i].InstanceDataStepRate *= 2;
    }
    if (originalCreateLayout && SUCCEEDED(originalCreateLayout(device.Get(), el.data(), static_cast<UINT>(el.size()),
                                                               k.signature.data(), k.signature.size(), &slot.twin)))
        ++smvrLayoutTwins;
    slot.ok = slot.twin != nullptr;
    *twin = slot.twin.Get();
    return slot.ok;
}

// The room: the focus pair beside the cut eye pair (aligned to 16 pixels).
int mvr_room_x() { return room_x(cutW, cutGap); }  // (room_plan.h)

// Each eye's remap for its instances, once a frame: UE's instanced stereo squeezes each eye into its share of the pair
// viewport (x_sq = p/2 x + s (1 - p/2) w, s = -1 left, +1 right, p = 2 W / (2 W + gap): the View's width share), and
// so does view 1 into the focus pair's (pf); with the focus remap x_f = a x + b w of the unsqueezed eye clip:
// x_f_sq = (pf/p) a x_sq + (0.5 pf b + s (1 - pf/2) - (pf/p) a s (1 - p/2)) w; y as the focus remap (c, d).
// This frame's focus boxes decided from a two-eye draw's own Views before MVR draws with them (2026-11-27, gaze on:
// MVR's remap was locked at the frame's first MVR draw, before any redraw had called focus_for, so every MVR draw used
// the PREVIOUS frame's box while the redraws, the per-eye passes, our DLSS and the layer used this frame's: the base
// pass failed its depth test against prepass redraws a box-move apart, surfaces vanished while the box slid). True when
// both eyes' boxes are this frame's.
bool decide_boxes(ID3D11Buffer* const* cbs, int n) {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i) {
        const auto s = cbs[i] ? shadows.find(cbs[i]) : shadows.end();
        if (s == shadows.end() || !shadow_view(s->second))
            continue;
        const float* bufferSize = vec(s->second.floats, fv::kBufferSizeAndInvSize);
        const float* viewSize = vec(s->second.floats, fv::kViewSizeAndInvSize);
        // the eye pair's own Views (as the redraws' swap takes them): the eye targets' size, two views across
        if (std::fabs(bufferSize[0] - eyeBuffer[0]) > 0.5f || std::fabs(bufferSize[1] - eyeBuffer[1]) > 0.5f ||
            2 * viewSize[0] + kGap > bufferSize[0] + 4.5f || viewSize[1] > bufferSize[1] + 0.5f)
            continue;
        focus_for(s->second.floats);
    }
    return eyes[0].valid && eyes[1].valid && eyes[0].frame == now && eyes[1].frame == now;
}
unsigned long long mvrBoxesNotReady = 0;

void mvr_remap_update() {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (mvrRemapFrame == now)
        return;
    mvrRemapFrame = now;
    const double p = 2.0 * cutW / (2.0 * cutW + kGap), pf = 2.0 * focusW / (2.0 * focusW + kGap);
    float r[8];
    for (int e = 0; e < 2; ++e) {
        const simqvfr::ClipRemap& m = eyes[e].now;
        const double sgn = e == 0 ? -1.0 : 1.0;
        r[4 * e + 0] = static_cast<float>(pf / p * m.a);
        r[4 * e + 1] = static_cast<float>(0.5 * pf * m.b + sgn * (1 - pf / 2) - pf / p * m.a * sgn * (1 - p / 2));
        r[4 * e + 2] = static_cast<float>(m.c);
        r[4 * e + 3] = static_cast<float>(m.d);
        // The jitter (2026-11-26, run 21:19: the double images stayed with the differing shaders off, and the road went
        // black where its prepass came from MVR and its base pass from a redraw): the eye's sub-pixel offset jp pixels
        // is jp x 2 / cutW in the cut eye's clip, so MVR's view 1 carried a x that (1.5 focus pixels for 1 eye pixel),
        // while the focus Views (the redraws, the velocity pass, our DLSS's jitter input) carry jp x 2 / focusW: the
        // two never met, depth tests between them failed (EQUAL on the base pass) and DLSS ghosted the near cockpit.
        // So view 1 gets the focus Views' own: B += pf/2 (jf - a jp 2/cutW), D += jf_y - c jp_y 2/cutH.
        // (this frame's: from the eye's own View bound for this draw, as the focus View will be synthesized from it)
        double jfx = eyes[e].focusJitter[0], jfy = eyes[e].focusJitter[1];
        for (int i = 0; i < kSlots; ++i) {
            ID3D11Buffer* b = gb.cb[0][i];
            const auto sh = b ? shadows.find(b) : shadows.end();
            if (sh == shadows.end() || !shadow_view(sh->second) || eye_of(sh->second.floats) != e)
                continue;
            const float* jit = vec(sh->second.floats, fv::kTemporalAAJitter);
            const float* size = vec(sh->second.floats, fv::kViewSizeAndInvSize);
            if (focusW > 0 && focusH > 0) {
                jfx = jit[0] * size[0] / focusW;
                jfy = jit[1] * size[1] / focusH;
            }
            break;
        }
        if (cutW > 0 && cutH > 0 && focusW > 0 && focusH > 0) {
            const double jex = jfx * focusW / cutW, jey = jfy * focusH / cutH;  // the eye's, in the cut eye's clip
            r[4 * e + 1] += static_cast<float>(0.5 * pf * (jfx - m.a * jex));
            r[4 * e + 3] += static_cast<float>(jfy - m.c * jey);
        }
    }
    context1->UpdateSubresource(mvrRemapCb.Get(), 0, nullptr, r, 0, 0);
    {  // the variants: 1 eyes swapped, 2 the position taken as unsqueezed (A = pf/2 a, B = pf/2 b + s (1 - pf/2)), 3 both
        float v[4][8];
        std::memcpy(v[0], r, sizeof(r));
        for (int e = 0; e < 2; ++e) {
            const simqvfr::ClipRemap& m = eyes[e].now;
            const double sgn = e == 0 ? -1.0 : 1.0;
            v[2][4 * e + 0] = static_cast<float>(pf / 2 * m.a);
            v[2][4 * e + 1] = static_cast<float>(pf / 2 * m.b + sgn * (1 - pf / 2));
            v[2][4 * e + 2] = static_cast<float>(m.c);
            v[2][4 * e + 3] = static_cast<float>(m.d);
        }
        for (int k = 0; k < 4; ++k) {
            v[1][k] = r[4 + k];
            v[1][4 + k] = r[k];
            v[3][k] = v[2][4 + k];
            v[3][4 + k] = v[2][k];
        }
        for (int k = 1; k < 4; ++k) {
            if (!mvrVariantCb[k]) {
                mvr_plan_stale();
                const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
                device->CreateBuffer(&bd, nullptr, &mvrVariantCb[k]);
            }
            if (mvrVariantCb[k])
                context1->UpdateSubresource(mvrVariantCb[k].Get(), 0, nullptr, v[k], 0, 0);
        }
        mvrVariantCb[0] = mvrRemapCb;
    }
    static unsigned logged = 0;
    if (logged++ < 2)
        simqvfr::logf("acc api focus: MVR: remaps (p %.5f, pf %.5f): left %g %g %g %g, right %g %g %g %g; room at x %d, "
                      "focus pair %dx%d", p, pf, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], mvr_room_x(), pair_width(),
                      focusH);
}

// ---- MVR probe (Ctrl+Alt+D with MVR on): each shader's second position read back ----
// An MVR draw drawn once more through its twin's plain code with stream output (no rasterizing): per vertex its
// SV_Position and NV_XYZW_RIGHT, against the remap the twin should apply ((A x + B w, C y + D w) of the instance's eye).
// The double image of run 20:33 (the whole eye's view in the focus views for some draws) is in one set of shaders.
std::unordered_map<ID3D11VertexShader*, bool> mvrProbed;
unsigned mvrProbeCount = 0;
void mvr_probe(ID3D11DeviceContext* context, const hooks::DrawCall& call) {
    if (mvrProbeCount >= 48 || !(call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced))
        return;
    ComPtr<ID3D11VertexShader> vs;
    context->VSGetShader(&vs, nullptr, nullptr);
    if (!vs || mvrProbed.count(vs.Get()))
        return;
    mvrProbed[vs.Get()] = true;
    const auto code = mvrTwinCode.find(vs.Get());
    if (code == mvrTwinCode.end() || code->second.empty())
        return;
    ++mvrProbeCount;
    const std::vector<uint8_t>& bc = code->second;
    const D3D11_SO_DECLARATION_ENTRY decl[] = {{0, "SV_POSITION", 0, 0, 4, 0}, {0, simqvfr::dxbc::kRightSemantic, 0, 0, 4, 0}};
    UINT stride = 32;
    ComPtr<ID3D11VertexShader> plain;
    ComPtr<ID3D11GeometryShader> so;
    if (FAILED(device->CreateVertexShader(bc.data(), bc.size(), nullptr, &plain)) ||
        FAILED(device->CreateGeometryShaderWithStreamOutput(bc.data(), bc.size(), decl, 2, &stride, 1,
                                                           D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so))) {
        simqvfr::logf("acc api focus: MVR probe: shader %p: the stream output not made", static_cast<void*>(vs.Get()));
        return;
    }
    const UINT per = std::min<UINT>(call.count, 24) / 3 * 3;
    if (!per)
        return;
    const UINT instances = std::min<UINT>(call.instances, 4);
    const UINT bytes = stride * per * instances;
    ComPtr<ID3D11Buffer> out, staging;
    const D3D11_BUFFER_DESC od = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
    const D3D11_BUFFER_DESC sd = {bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    if (FAILED(device->CreateBuffer(&od, nullptr, &out)) || FAILED(device->CreateBuffer(&sd, nullptr, &staging)))
        return;
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    ID3D11Buffer* rcb = mvrRemapCb.Get();
    context->VSSetShader(plain.Get(), nullptr, 0);
    context->VSSetConstantBuffers(13, 1, &rcb);
    context->GSSetShader(so.Get(), nullptr, 0);
    const UINT offset = 0;
    context->SOSetTargets(1, out.GetAddressOf(), &offset);
    if (call.entry == hooks::kDrawIndexedInstanced)
        context->DrawIndexedInstanced(per, instances, call.start, call.baseVertex, call.startInstance);
    else
        context->DrawInstanced(per, instances, call.start, call.startInstance);
    ID3D11Buffer* none = nullptr;
    context->SOSetTargets(1, &none, &offset);
    context->GSSetShader(nullptr, nullptr, 0);
    ID3D11Buffer* noCb = nullptr;
    context->VSSetConstantBuffers(13, 1, &noCb);
    context->CopyResource(staging.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    // the remap in the buffer (what the twins read)
    float r[8] = {};
    {
        const double p = 2.0 * cutW / (2.0 * cutW + kGap), pf = 2.0 * focusW / (2.0 * focusW + kGap);
        for (int e = 0; e < 2; ++e) {
            const simqvfr::ClipRemap& mm = eyes[e].now;
            const double sgn = e == 0 ? -1.0 : 1.0;
            r[4 * e + 0] = static_cast<float>(pf / p * mm.a);
            r[4 * e + 1] = static_cast<float>(0.5 * pf * mm.b + sgn * (1 - pf / 2) - pf / p * mm.a * sgn * (1 - p / 2));
            r[4 * e + 2] = static_cast<float>(mm.c);
            r[4 * e + 3] = static_cast<float>(mm.d);
        }
    }
    double worst = 0, worstOther = 0;
    std::string sample;
    const float* f = static_cast<const float*>(m.pData);
    for (UINT i = 0; i < instances; ++i)
        for (UINT v = 0; v < per; ++v) {
            const float* row = f + (i * per + v) * 8;
            const float* pos = row;
            const float* right = row + 4;
            const int e = static_cast<int>(i & 1);
            const float* k = r + 4 * e;
            const float* ko = r + 4 * (1 - e);
            const double ex = k[0] * pos[0] + k[1] * pos[3], ey = k[2] * pos[1] + k[3] * pos[3];
            const double ox = ko[0] * pos[0] + ko[1] * pos[3], oy = ko[2] * pos[1] + ko[3] * pos[3];
            const double scale = std::fabs(pos[3]) + 1e-6;
            worst = std::max({worst, std::fabs(right[0] - ex) / scale, std::fabs(right[1] - ey) / scale});
            worstOther = std::max({worstOther, std::fabs(right[0] - ox) / scale, std::fabs(right[1] - oy) / scale});
            if (v == 0 && i < 2) {
                char t[200];
                std::snprintf(t, sizeof(t), " [inst %u pos %.3f %.3f %.3f %.3f right %.3f %.3f %.3f %.3f]", i, pos[0], pos[1],
                              pos[2], pos[3], right[0], right[1], right[2], right[3]);
                sample += t;
            }
        }
    context->Unmap(staging.Get(), 0);
    simqvfr::logf("acc api focus: MVR probe %u: shader %p (%zu B twin), draw %u x %u: worst error against its eye's remap %.4f "
                  "(the other eye's %.4f)%s", mvrProbeCount, static_cast<void*>(vs.Get()), bc.size(), call.count,
                  call.instances, worst, worstOther, sample.c_str());
}

// ---- MVR raster probe (Ctrl+Alt+D with MVR on) ----
// Each MVR draw of the dump frame drawn once more through its NVAPI twin in two-view mode, with a pixel shader that
// only records the bounds of its pixels in viewport 0 (the cut eyes) and viewport 1 (the room): where NVAPI actually
// put view 1. A draw whose view 1 isn't zoomed (its room bounds as wide as its eye bounds squeezed, not ~5x) is named
// with its shader (run 20:53: the roll cage and the RaceLogic timer appeared in the focus views unzoomed while every
// twin's second position read back exact).
ComPtr<ID3D11PixelShader> bboxPs;
ComPtr<ID3D11Buffer> bboxBuf, bboxStaging;
ComPtr<ID3D11UnorderedAccessView> bboxUav;
ComPtr<ID3D11Buffer> bboxCb;
unsigned bboxDraws = 0, bboxUnzoomed = 0;
void mvr_raster_probe(ID3D11DeviceContext* context, const hooks::DrawCall& call, ID3D11VertexShader* gameVs) {
    if (bboxDraws >= 600 || !(call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced))
        return;
    ID3D11VertexShader* twin = mvr_twin(gameVs);
    if (!twin)
        return;
    if (!bboxPs) {
        static const char kPs[] = R"(
RWBuffer<uint> Bounds : register(u1);
cbuffer P : register(b0) { uint4 Split; };
void main(float4 pos : SV_Position) {
    uint x = (uint)pos.x, y = (uint)pos.y, o = x >= Split.x ? 4 : 0;
    InterlockedMin(Bounds[o + 0], x);
    InterlockedMin(Bounds[o + 1], y);
    InterlockedMin(Bounds[o + 2], 0xffffffffu - x);
    InterlockedMin(Bounds[o + 3], 0xffffffffu - y);
}
)";
        ComPtr<ID3DBlob> code, err;
        const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
        const D3D11_BUFFER_DESC sd = {32, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        const D3D11_BUFFER_DESC cd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_UINT;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = 8;
        if (FAILED(D3DCompile(kPs, sizeof(kPs) - 1, "mvr_bbox", nullptr, nullptr, "main", "ps_5_0", 0, 0, &code, &err)) ||
            FAILED(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &bboxPs)) ||
            FAILED(device->CreateBuffer(&bd, nullptr, &bboxBuf)) || FAILED(device->CreateBuffer(&sd, nullptr, &bboxStaging)) ||
            FAILED(device->CreateBuffer(&cd, nullptr, &bboxCb)) ||
            FAILED(device->CreateUnorderedAccessView(bboxBuf.Get(), &ud, &bboxUav))) {
            bboxPs.Reset();
            return;
        }
    }
    ++bboxDraws;
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    const UINT clear[4] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
    context1->ClearUnorderedAccessViewUint(bboxUav.Get(), clear);
    const UINT split[4] = {static_cast<UINT>(mvr_room_x()), 0, 0, 0};
    context1->UpdateSubresource(bboxCb.Get(), 0, nullptr, split, 0, 0);
    // the draw's own state, as MVR drew it: twin, remap, two views, viewports; our pixel shader, no targets
    mvr_remap_update();
    context->VSSetShader(twin, nullptr, 0);
    ID3D11Buffer* rcb = mvrRemapCb.Get();
    context->VSSetConstantBuffers(13, 1, &rcb);
    D3D11_VIEWPORT two[3] = {};
    two[0].Width = static_cast<float>(2 * cutW + cutGap);
    two[0].Height = static_cast<float>(cutH);
    two[0].MaxDepth = 1;
    two[1].TopLeftX = static_cast<float>(mvr_room_x());
    two[1].Width = static_cast<float>(pair_width());
    two[1].Height = static_cast<float>(focusH);
    two[1].MaxDepth = 1;
    two[2] = two[1];
    context->RSSetViewports(3, two);
    D3D11_RECT sc[3] = {{0, 0, static_cast<LONG>(two[0].Width), static_cast<LONG>(two[0].Height)}};
    mvr_focus_scissors(mvr_room_x(), sc + 1);
    context->RSSetScissorRects(3, sc);
    context->PSSetShader(bboxPs.Get(), nullptr, 0);
    ID3D11Buffer* pcb = bboxCb.Get();
    context->PSSetConstantBuffers(0, 1, &pcb);
    ID3D11UnorderedAccessView* uav = bboxUav.Get();
    context1->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 1, 1, &uav, nullptr);
    context->OMSetDepthStencilState(nullptr, 0);
    const UINT instN = std::min<UINT>(call.instances, 4);
    const int nvOn = simqvfr::nvapi::set_two_views(context, true);
    if (call.entry == hooks::kDrawIndexedInstanced)
        context->DrawIndexedInstanced(call.count, instN, call.start, call.baseVertex, call.startInstance);
    else
        context->DrawInstanced(call.count, instN, call.start, call.startInstance);
    simqvfr::nvapi::set_two_views(context, false);
    ID3D11Buffer* noCb = nullptr;
    context->VSSetConstantBuffers(13, 1, &noCb);
    context1->CopyResource(bboxStaging.Get(), bboxBuf.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(bboxStaging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    UINT b[8];
    std::memcpy(b, m.pData, sizeof(b));
    context1->Unmap(bboxStaging.Get(), 0);
    const bool has0 = b[0] != 0xffffffffu, has1 = b[4] != 0xffffffffu;
    const double w0 = has0 ? (0xffffffffu - b[2]) - b[0] + 1.0 : 0, h0 = has0 ? (0xffffffffu - b[3]) - b[1] + 1.0 : 0;
    const double w1 = has1 ? (0xffffffffu - b[6]) - b[4] + 1.0 : 0, h1 = has1 ? (0xffffffffu - b[7]) - b[5] + 1.0 : 0;
    (void)w0; (void)h0; (void)w1; (void)h1;
    // Where the twin's own outputs say the pixels should be (its plain code streamed out over the same draw): view 0's
    // in viewport 0, view 1's (NV_XYZW_RIGHT) in viewport 1, from the vertices inside the clip volume.
    double e0[4] = {1e9, 1e9, -1e9, -1e9}, e1[4] = {1e9, 1e9, -1e9, -1e9};
    bool soOk = false;
    const UINT verts = call.count * instN;
    if (verts && verts <= 400000) {
        const auto code = mvrTwinCode.find(gameVs);
        const D3D11_SO_DECLARATION_ENTRY decl[] = {{0, "SV_POSITION", 0, 0, 4, 0}, {0, simqvfr::dxbc::kRightSemantic, 0, 0, 4, 0}};
        UINT stride = 32;
        ComPtr<ID3D11VertexShader> plain;
        ComPtr<ID3D11GeometryShader> so;
        ComPtr<ID3D11Buffer> out, stg;
        const D3D11_BUFFER_DESC od = {stride * verts, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
        const D3D11_BUFFER_DESC sd = {stride * verts, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (code != mvrTwinCode.end() && !code->second.empty() &&
            SUCCEEDED(device->CreateVertexShader(code->second.data(), code->second.size(), nullptr, &plain)) &&
            SUCCEEDED(device->CreateGeometryShaderWithStreamOutput(code->second.data(), code->second.size(), decl, 2, &stride, 1,
                                                                   D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so)) &&
            SUCCEEDED(device->CreateBuffer(&od, nullptr, &out)) && SUCCEEDED(device->CreateBuffer(&sd, nullptr, &stg))) {
            context->VSSetShader(plain.Get(), nullptr, 0);
            context->VSSetConstantBuffers(13, 1, &rcb);
            context->GSSetShader(so.Get(), nullptr, 0);
            const UINT zero = 0;
            context->SOSetTargets(1, out.GetAddressOf(), &zero);
            if (call.entry == hooks::kDrawIndexedInstanced)
                context->DrawIndexedInstanced(call.count, instN, call.start, call.baseVertex, call.startInstance);
            else
                context->DrawInstanced(call.count, instN, call.start, call.startInstance);
            ID3D11Buffer* noSo = nullptr;
            context->SOSetTargets(1, &noSo, &zero);
            context->GSSetShader(nullptr, nullptr, 0);
            context->VSSetConstantBuffers(13, 1, &noCb);
            context1->CopyResource(stg.Get(), out.Get());
            D3D11_MAPPED_SUBRESOURCE sm{};
            if (SUCCEEDED(context1->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &sm))) {
                const float* fv = static_cast<const float*>(sm.pData);
                const double W0 = two[0].Width, H0 = two[0].Height, W1 = two[1].Width, H1 = two[1].Height, X1 = two[1].TopLeftX;
                for (UINT v = 0; v < verts; ++v) {
                    const float* pp = fv + v * 8;
                    const float* rr = pp + 4;
                    if (pp[3] > 1e-6f && std::fabs(pp[0]) <= pp[3] && std::fabs(pp[1]) <= pp[3]) {
                        const double x = (pp[0] / pp[3] + 1) / 2 * W0, y = (1 - pp[1] / pp[3]) / 2 * H0;
                        e0[0] = std::min(e0[0], x), e0[1] = std::min(e0[1], y), e0[2] = std::max(e0[2], x), e0[3] = std::max(e0[3], y);
                    }
                    if (rr[3] > 1e-6f && std::fabs(rr[0]) <= rr[3] && std::fabs(rr[1]) <= rr[3]) {
                        const double x = X1 + (rr[0] / rr[3] + 1) / 2 * W1, y = (1 - rr[1] / rr[3]) / 2 * H1;
                        e1[0] = std::min(e1[0], x), e1[1] = std::min(e1[1], y), e1[2] = std::max(e1[2], x), e1[3] = std::max(e1[3], y);
                    }
                }
                context1->Unmap(stg.Get(), 0);
                soOk = true;
            }
        }
    }
    // misplaced: view 0 lands where expected (the method holds) and view 1 doesn't (40 px or more off at some edge),
    // judged only where both have vertices inside (a triangle's clipped part can't be judged from its vertices)
    const auto off = [](const double (&e)[4], UINT minx, UINT miny, UINT maxx, UINT maxy) {
        return std::max({std::fabs(e[0] - minx), std::fabs(e[1] - miny), std::fabs(e[2] - maxx), std::fabs(e[3] - maxy)});
    };
    const bool judged0 = soOk && has0 && e0[2] >= e0[0], judged1 = soOk && has1 && e1[2] >= e1[0];
    const double off0 = judged0 ? off(e0, b[0], b[1], 0xffffffffu - b[2], 0xffffffffu - b[3]) : -1;
    const double off1 = judged1 ? off(e1, b[4], b[5], 0xffffffffu - b[6], 0xffffffffu - b[7]) : -1;
    const bool unzoomed = judged0 && judged1 && off0 < 40 && off1 >= 40;
    bboxUnzoomed += unzoomed ? 1 : 0;
    if (unzoomed) {  // that shader's draws go to the room's redraws from now on (the capture's fix, checked in the same run)
        mvrTwins[gameVs].Reset();
        mvrShunned.insert(gameVs);
        mvr_plan_stale();
    }
    {
        static std::unordered_map<ID3D11VertexShader*, std::pair<unsigned, unsigned>> tally;  // zoomed, unzoomed
        auto& t = tally[gameVs];
        ++(unzoomed ? t.second : t.first);
    }
    {
        D3D11_PRIMITIVE_TOPOLOGY topo{};
        context->IAGetPrimitiveTopology(&topo);
        const TwinInfo ti = mvrTwinInfo.count(gameVs) ? mvrTwinInfo[gameVs] : TwinInfo{};
        ComPtr<ID3D11InputLayout> il;
        context->IAGetInputLayout(&il);
        simqvfr::logf("acc api focus: MVR raster probe %u%s: vs %p (twin: model %u.%u, %u outputs%s, position o%u in %d writes, "
                      "right o%u, mask o%u, instance v%u, NVAPI create %d, two views %d), draw %u x %u from %u (instance %u), "
                      "layout %p: eye pixels x %u..%u y %u..%u, room pixels %s%u..%u y %u..%u (topology %d); expected from "
                      "its outputs: eye x %.0f..%.0f y %.0f..%.0f (%.0f off), room x %.0f..%.0f y %.0f..%.0f (%.0f off)",
                      bboxDraws, unzoomed ? " MISPLACED" : "", static_cast<void*>(gameVs), (ti.version >> 4) & 0xf,
                      ti.version & 0xf, ti.outputs, ti.clipDistance ? " with clip distances" : "", ti.position, ti.writes,
                      ti.right, ti.mask, ti.instance, ti.nvStatus, nvOn, call.count, call.instances, call.start,
                      call.startInstance, static_cast<void*>(il.Get()), has0 ? b[0] : 0, has0 ? 0xffffffffu - b[2] : 0,
                      has0 ? b[1] : 0, has0 ? 0xffffffffu - b[3] : 0, has1 ? "x " : "none ", has1 ? b[4] : 0,
                      has1 ? 0xffffffffu - b[6] : 0, has1 ? b[5] : 0, has1 ? 0xffffffffu - b[7] : 0, static_cast<int>(topo),
                      e0[0], e0[2], e0[1], e0[3], off0, e1[0], e1[2], e1[1], e1[3], off1);
        static unsigned dumped = 0;
        if (unzoomed && dumped < 12) {  // the shader's code (local only), for the offline look
            ++dumped;
            std::vector<uint8_t> code;
            {
                std::lock_guard g2(shaderMutex);
                if (const auto k = shaderCode.find(gameVs); k != shaderCode.end())
                    code = k->second;
            }
            const std::wstring dir = std::wstring(simqvfr::log_directory()) + L"\\shaders";
            CreateDirectoryW(dir.c_str(), nullptr);
            wchar_t name[64];
            swprintf(name, 64, L"\\unzoomed-%u.dxbc", bboxDraws);
            if (FILE* f = open_write((dir + name).c_str(), L"wb")) {
                fwrite(code.data(), 1, code.size(), f);
                fclose(f);
            }
            if (const auto tc = mvrTwinCode.find(gameVs); tc != mvrTwinCode.end()) {
                swprintf(name, 64, L"\\unzoomed-%u-twin.dxbc", bboxDraws);
                if (FILE* f = open_write((dir + name).c_str(), L"wb")) {
                    fwrite(tc->second.data(), 1, tc->second.size(), f);
                    fclose(f);
                }
            }
        }
    }
}

// ---- MVR pixel probe (Ctrl+Alt+D with MVR on) ----
// Each MVR draw of the dump frame drawn into scratch images: its focus view through MVR (four remap variants) and through
// the focus Views' redraw (the room's redraw, known right): coverage compared per pixel on the GPU. A draw whose MVR
// focus view doesn't cover what the redraw does (run 21:10: near cockpit objects copied, shifted by about the eyes'
// parallax) gets its shader the variant that matches best, or MVR off if none does, from then on (checked in the run).
ComPtr<ID3D11Texture2D> pixTex[5];
ComPtr<ID3D11RenderTargetView> pixRtv[5];
ComPtr<ID3D11ShaderResourceView> pixSrv[5];
ComPtr<ID3D11PixelShader> pixOnePs;
ComPtr<ID3D11ComputeShader> pixCountCs;
ComPtr<ID3D11Buffer> pixCounts, pixCountsStg;
ComPtr<ID3D11UnorderedAccessView> pixCountsUav;
unsigned pixDraws = 0, pixBad = 0, pixFixed[4] = {};
std::unordered_map<ID3D11VertexShader*, std::array<double, 4>> pixBest;  // per shader: summed IoU per variant
std::unordered_map<ID3D11VertexShader*, unsigned> pixCount;               // and its draws judged (the redraw covering 50+ px)
bool pix_setup(UINT w, UINT h) {
    if (pixOnePs)
        return true;
    for (int k = 0; k < 5; ++k) {
        const D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (FAILED(device->CreateTexture2D(&td, nullptr, &pixTex[k])) ||
            FAILED(device->CreateRenderTargetView(pixTex[k].Get(), nullptr, &pixRtv[k])) ||
            FAILED(device->CreateShaderResourceView(pixTex[k].Get(), nullptr, &pixSrv[k])))
            return false;
    }
    static const char kPs[] = "float4 main(float4 p : SV_Position) : SV_Target { return 1; }";
    static const char kCs[] = R"(
Texture2D<float> R : register(t0);
Texture2D<float> V0 : register(t1);
Texture2D<float> V1 : register(t2);
Texture2D<float> V2 : register(t3);
Texture2D<float> V3 : register(t4);
RWBuffer<uint> Counts : register(u0);
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    R.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    bool r = R[id.xy] > 0.5;
    bool v[4] = {V0[id.xy] > 0.5, V1[id.xy] > 0.5, V2[id.xy] > 0.5, V3[id.xy] > 0.5};
    if (r) InterlockedAdd(Counts[0], 1);
    [unroll] for (int k = 0; k < 4; ++k) {
        if (v[k]) InterlockedAdd(Counts[1 + 2 * k], 1);
        if (v[k] && r) InterlockedAdd(Counts[2 + 2 * k], 1);
    }
}
)";
    ComPtr<ID3DBlob> a, b, err;
    const D3D11_BUFFER_DESC bd = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
    const D3D11_BUFFER_DESC sd = {64, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 16;
    if (FAILED(D3DCompile(kPs, sizeof(kPs) - 1, "pix_one", nullptr, nullptr, "main", "ps_5_0", 0, 0, &a, &err)) ||
        FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "pix_count", nullptr, nullptr, "main", "cs_5_0", 0, 0, &b, &err)) ||
        FAILED(device->CreatePixelShader(a->GetBufferPointer(), a->GetBufferSize(), nullptr, &pixOnePs)) ||
        FAILED(device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &pixCountCs)) ||
        FAILED(device->CreateBuffer(&bd, nullptr, &pixCounts)) || FAILED(device->CreateBuffer(&sd, nullptr, &pixCountsStg)) ||
        FAILED(device->CreateUnorderedAccessView(pixCounts.Get(), &ud, &pixCountsUav))) {
        pixOnePs.Reset();
        return false;
    }
    return true;
}
// A differing draw's vertices for the offline analysis (2026-11-26: the base pass's focus colour held misplaced
// geometry while the prepass depth matched the eye): its own shader's SV_Position streamed out with the cut's bindings
// (what MVR remaps), with the focus Views (the redraw, known right), and the twin's view 1, plus every bound vertex
// constant buffer both ways and the shader's code, in captures\mvrso-<frame>-<n>.bin. Read by the analysis script.
// ---- MVR pass probe (Ctrl+Alt+D with MVR on; capture only) ----
// 2026-11-26: with each focus view clipped to its own rectangle, MVR's base-pass draws left nothing in the focus views'
// colour and surface targets while their depth (the prepass, positions bit-identical to the base pass's) was complete;
// run 22:23 measured 0% of their view-1 samples passing the base pass's GREATER_EQUAL test (stencil ALWAYS). Per MVR
// draw of the dump frame (12 prepass, 12 base pass), after the draw: view 1 alone drawn again with our pixel shader
// writing its depth (SV_Position.z, what the test compares) into a scratch target, depth test off, and compared pixel by
// pixel with the room's depth in the game's depth target: equal, the room nearer (reversed Z: greater) or farther, by
// how much; the depth target, the remap, the states logged. Read back with blocking maps (no query loops: run 22:23's
// occlusion-query wait hung the game).
D3D11_RECT room_rect();
struct MvrPassKept {
    bool valid = false;
    bool base = false;
    ComPtr<ID3D11VertexShader> twin;
    ComPtr<ID3D11Buffer> rcb;
    D3D11_VIEWPORT vp[3] = {};
    D3D11_RECT sc[3] = {};
    ID3D11Buffer* cb[kSlots] = {};
    UINT first[kSlots] = {}, num[kSlots] = {};
} mvrPassKept;
unsigned mvrPassProbes[2] = {};
ComPtr<ID3D11Texture2D> passZ, passZStg, passDStg;
ComPtr<ID3D11RenderTargetView> passZRtv;
ComPtr<ID3D11PixelShader> passZPs;
ComPtr<ID3D11DepthStencilState> passNoDepth;
void mvr_pass_keep(ID3D11VertexShader* twin, ID3D11Buffer* rcb, const D3D11_VIEWPORT* vp, const D3D11_RECT* sc, bool base) {
    MvrPassKept& k = mvrPassKept;
    release_buffers(k.cb, kSlots);
    k.twin = twin;
    k.rcb = rcb;
    k.base = base;
    std::copy(vp, vp + 3, k.vp);
    std::copy(sc, sc + 3, k.sc);
    context1->VSGetConstantBuffers1(0, kSlots, k.cb, k.first, k.num);
    k.valid = true;
}
void mvr_pass_probe(ID3D11DeviceContext* context, const hooks::DrawCall& call) {
    MvrPassKept& k = mvrPassKept;
    if (!k.valid)
        return;
    k.valid = false;
    unsigned& count = mvrPassProbes[k.base ? 1 : 0];
    if (count >= 12 || !(call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced)) {
        release_buffers(k.cb, kSlots);
        return;
    }
    const unsigned n = count++;
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    ComPtr<ID3D11DepthStencilView> dsv;
    ID3D11RenderTargetView* rtNow[8] = {};
    context->OMGetRenderTargets(8, rtNow, &dsv);
    release_all(reinterpret_cast<ID3D11View* const*>(rtNow), 8);
    ComPtr<ID3D11Resource> dres;
    if (dsv)
        dsv->GetResource(&dres);
    ComPtr<ID3D11Texture2D> dtex;
    D3D11_TEXTURE2D_DESC dd{};
    if (!dres || FAILED(dres.As(&dtex))) {
        release_buffers(k.cb, kSlots);
        return;
    }
    dtex->GetDesc(&dd);
    ComPtr<ID3D11DepthStencilState> dss;
    UINT ref = 0;
    context->OMGetDepthStencilState(&dss, &ref);
    D3D11_DEPTH_STENCIL_DESC sd{};
    if (dss)
        dss->GetDesc(&sd);
    ComPtr<ID3D11RasterizerState> rs;
    context->RSGetState(&rs);
    D3D11_RASTERIZER_DESC rd{};
    if (rs)
        rs->GetDesc(&rd);
    const UINT W = dd.Width, H = dd.Height;
    if (!passZPs) {
        static const char kPs[] = "float main(float4 p : SV_Position) : SV_Target { return p.z; }";
        ComPtr<ID3DBlob> b, err;
        D3D11_DEPTH_STENCIL_DESC off{};
        off.DepthEnable = FALSE;
        off.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        off.DepthFunc = D3D11_COMPARISON_ALWAYS;
        if (FAILED(D3DCompile(kPs, sizeof(kPs) - 1, "pass_z", nullptr, nullptr, "main", "ps_5_0", 0, 0, &b, &err)) ||
            FAILED(device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &passZPs)) ||
            FAILED(device->CreateDepthStencilState(&off, &passNoDepth))) {
            passZPs.Reset();
            release_buffers(k.cb, kSlots);
            return;
        }
    }
    D3D11_TEXTURE2D_DESC zd{};
    if (passZ)
        passZ->GetDesc(&zd);
    if (!passZ || zd.Width != W || zd.Height != H) {
        passZ.Reset();
        passZRtv.Reset();
        passZStg.Reset();
        passDStg.Reset();
        const UINT rw = static_cast<UINT>(pair_width()), rh = static_cast<UINT>(focusH);
        const D3D11_TEXTURE2D_DESC td = {W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
        const D3D11_TEXTURE2D_DESC ts = {rw, rh, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        D3D11_TEXTURE2D_DESC tds = dd;  // (whole: D3D11 copies a depth-stencil resource only whole)
        tds.MipLevels = 1;
        tds.ArraySize = 1;
        tds.Usage = D3D11_USAGE_STAGING;
        tds.BindFlags = 0;
        tds.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        tds.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &passZ)) || FAILED(device->CreateRenderTargetView(passZ.Get(), nullptr, &passZRtv)) ||
            FAILED(device->CreateTexture2D(&ts, nullptr, &passZStg)) || FAILED(device->CreateTexture2D(&tds, nullptr, &passDStg))) {
            passZ.Reset();
            release_buffers(k.cb, kSlots);
            return;
        }
    }
    const D3D11_RECT room = room_rect();
    const FLOAT minus[4] = {-1, -1, -1, -1};
    context1->ClearView(passZRtv.Get(), minus, &room, 1);
    context->VSSetShader(k.twin.Get(), nullptr, 0);
    context1->VSSetConstantBuffers1(0, kSlots, k.cb, k.first, k.num);
    ID3D11Buffer* rcb = k.rcb.Get();
    context->VSSetConstantBuffers(13, 1, &rcb);
    context->RSSetViewports(3, k.vp);
    const D3D11_RECT sc[3] = {{0, 0, 0, 0}, k.sc[1], k.sc[2]};  // view 0 scissored away: view 1 alone
    context->RSSetScissorRects(3, sc);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetDepthStencilState(passNoDepth.Get(), 0);
    context->PSSetShader(passZPs.Get(), nullptr, 0);
    ID3D11RenderTargetView* zr = passZRtv.Get();
    context->OMSetRenderTargets(1, &zr, nullptr);
    simqvfr::nvapi::set_two_views(context, true);
    if (call.entry == hooks::kDrawIndexedInstanced)
        context->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
    else
        context->DrawInstanced(call.count, call.instances, call.start, call.startInstance);
    simqvfr::nvapi::set_two_views(context, false);
    ID3D11RenderTargetView* noRt = nullptr;
    context->OMSetRenderTargets(1, &noRt, nullptr);
    release_buffers(k.cb, kSlots);
    float remap[8] = {};
    {
        const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        ComPtr<ID3D11Buffer> s;
        D3D11_BUFFER_DESC rdsc{};
        if (rcb)
            rcb->GetDesc(&rdsc);
        if (rcb && rdsc.ByteWidth >= 32 && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &s))) {
            const D3D11_BOX b1 = {0, 0, 0, 32, 1, 1};
            simqvfr::copy_region(context1, s.Get(), 0, 0, 0, 0, rcb, 0, &b1, "api_focus.cpp:10250");
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(context1->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                std::memcpy(remap, m.pData, 32);
                context1->Unmap(s.Get(), 0);
            }
        }
    }
    const D3D11_BOX box = {static_cast<UINT>(room.left), 0, 0, static_cast<UINT>(room.right), static_cast<UINT>(room.bottom), 1};
    simqvfr::copy_region(context1, passZStg.Get(), 0, 0, 0, 0, passZ.Get(), 0, &box, "api_focus.cpp:10259");
    const UINT bpp = format_bytes(dd.Format);
    const bool d32 = dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS || dd.Format == DXGI_FORMAT_R32_TYPELESS ||
                     dd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || dd.Format == DXGI_FORMAT_D32_FLOAT;
    simqvfr::copy_region(context1, passDStg.Get(), 0, 0, 0, 0, dtex.Get(), 0, nullptr, "api_focus.cpp:10263");
    D3D11_MAPPED_SUBRESOURCE mz{}, md{};
    unsigned covered = 0, equal = 0, nearer = 0, farther = 0, inSky = 0;
    std::vector<double> nearBy, farBy;
    if (d32 && bpp && SUCCEEDED(context1->Map(passZStg.Get(), 0, D3D11_MAP_READ, 0, &mz))) {
        if (SUCCEEDED(context1->Map(passDStg.Get(), 0, D3D11_MAP_READ, 0, &md))) {
            const UINT rw = static_cast<UINT>(room.right - room.left), rh = static_cast<UINT>(room.bottom);
            for (UINT y = 0; y < rh; ++y) {
                const float* zr2 = reinterpret_cast<const float*>(static_cast<const uint8_t*>(mz.pData) + y * mz.RowPitch);
                const uint8_t* dr = static_cast<const uint8_t*>(md.pData) + y * md.RowPitch + static_cast<size_t>(room.left) * bpp;
                for (UINT x = 0; x < rw; ++x) {
                    const float z = zr2[x];
                    if (z < 0)
                        continue;
                    ++covered;
                    float r = 0;
                    std::memcpy(&r, dr + x * bpp, 4);
                    if (r == 0)
                        ++inSky;
                    if (r == z) {
                        ++equal;
                    } else if (r > z) {
                        ++nearer;
                        if (nearBy.size() < 200000)
                            nearBy.push_back(static_cast<double>(r) - z);
                    } else {
                        ++farther;
                        if (farBy.size() < 200000)
                            farBy.push_back(static_cast<double>(z) - r);
                    }
                }
            }
            context1->Unmap(passDStg.Get(), 0);
        }
        context1->Unmap(passZStg.Get(), 0);
    }
    const auto med = [](std::vector<double>& v) {
        if (v.empty())
            return 0.0;
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return v[v.size() / 2];
    };
    const double nearMed = med(nearBy), farMed = med(farBy);
    simqvfr::logf("acc api focus: MVR pass probe %s %u: draw %u x %u, depth target %p %ux%u (format %d): view 1 covers %u px "
                  "of the room; the room's depth there equal %u, nearer %u (median by %.3g), farther %u (median by %.3g), "
                  "0 (cleared) %u; the draw's test: depth %d func %d write %d, stencil %d func %d ref %u; raster bias %d "
                  "slope %.3g clip %d; remap %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f",
                  k.base ? "base" : "prepass", n, call.count, call.instances, static_cast<void*>(dtex.Get()), W, H,
                  static_cast<int>(dd.Format), covered, equal, nearer, nearMed, farther, farMed, inSky, sd.DepthEnable,
                  static_cast<int>(sd.DepthFunc), static_cast<int>(sd.DepthWriteMask), sd.StencilEnable,
                  static_cast<int>(sd.FrontFace.StencilFunc), ref, rd.DepthBias, rd.SlopeScaledDepthBias, rd.DepthClipEnable,
                  remap[0], remap[1], remap[2], remap[3], remap[4], remap[5], remap[6], remap[7]);
}

unsigned mvrSoDumps = 0;
void mvr_so_dump(ID3D11DeviceContext* context, const hooks::DrawCall& call, ID3D11VertexShader* gameVs, UINT instN,
                 const double* iou) {
    if (mvrSoDumps >= 48)
        return;
    std::vector<uint8_t> code, twinCode;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(gameVs); k != shaderCode.end())
            code = k->second;
    }
    if (const auto k = mvrTwinCode.find(gameVs); k != mvrTwinCode.end())
        twinCode = k->second;
    const UINT verts = call.count * instN;
    if (code.empty() || twinCode.empty() || !verts || verts > 300000)
        return;
    const UINT n = mvrSoDumps++;
    ID3D11Buffer* cut[kSlots] = {};
    UINT f[kSlots] = {}, num[kSlots] = {};
    context1->VSGetConstantBuffers1(0, kSlots, cut, f, num);
    ID3D11Buffer* tw[kSlots];
    enter_room();
    for (int i = 0; i < kSlots; ++i) {
        tw[i] = cut[i];
        if (cut[i])
            if (ID3D11Buffer* t = twin_view(cut[i]))
                tw[i] = t;
    }
    leave_room();
    // positions: 0 the game's with the cut's buffers, 1 the game's with the focus Views', 2 the twin's view 1 (remap)
    std::vector<float> pos[3];
    const auto stream = [&](const std::vector<uint8_t>& bytes, const char* semantic, ID3D11Buffer* const* cbs, std::vector<float>& out) {
        const D3D11_SO_DECLARATION_ENTRY decl[] = {{0, semantic, 0, 0, 4, 0}};
        UINT stride = 16;
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11GeometryShader> so;
        ComPtr<ID3D11Buffer> ob, stg;
        const D3D11_BUFFER_DESC od = {stride * verts, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
        const D3D11_BUFFER_DESC sd = {stride * verts, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (FAILED(device->CreateVertexShader(bytes.data(), bytes.size(), nullptr, &vs)) ||
            FAILED(device->CreateGeometryShaderWithStreamOutput(bytes.data(), bytes.size(), decl, 1, &stride, 1,
                                                                D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so)) ||
            FAILED(device->CreateBuffer(&od, nullptr, &ob)) || FAILED(device->CreateBuffer(&sd, nullptr, &stg)))
            return;
        context->VSSetShader(vs.Get(), nullptr, 0);
        context1->VSSetConstantBuffers1(0, kSlots, cbs, f, num);
        ID3D11Buffer* rcb = mvrRemapCb.Get();
        context->VSSetConstantBuffers(13, 1, &rcb);
        context->GSSetShader(so.Get(), nullptr, 0);
        const UINT zero = 0;
        context->SOSetTargets(1, ob.GetAddressOf(), &zero);
        if (call.entry == hooks::kDrawIndexedInstanced)
            context->DrawIndexedInstanced(call.count, instN, call.start, call.baseVertex, call.startInstance);
        else
            context->DrawInstanced(call.count, instN, call.start, call.startInstance);
        ID3D11Buffer* none = nullptr;
        context->SOSetTargets(1, &none, &zero);
        context->GSSetShader(nullptr, nullptr, 0);
        context1->CopyResource(stg.Get(), ob.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context1->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            out.assign(static_cast<const float*>(m.pData), static_cast<const float*>(m.pData) + 4 * verts);
            context1->Unmap(stg.Get(), 0);
        }
    };
    stream(code, "SV_POSITION", cut, pos[0]);
    stream(code, "SV_POSITION", tw, pos[1]);
    stream(twinCode, simqvfr::dxbc::kRightSemantic, cut, pos[2]);
    context1->VSSetConstantBuffers1(0, kSlots, cut, f, num);
    // the buffers' contents (cut, then the focus Views'), each as slot, first, count, bytes, data
    const auto read_cb = [&](ID3D11Buffer* b, std::vector<uint8_t>& out) {
        out.clear();
        if (!b)
            return;
        D3D11_BUFFER_DESC d{};
        b->GetDesc(&d);
        const D3D11_BUFFER_DESC sd = {d.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        ComPtr<ID3D11Buffer> s;
        if (FAILED(device->CreateBuffer(&sd, nullptr, &s)))
            return;
        context1->CopyResource(s.Get(), b);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context1->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            out.assign(static_cast<const uint8_t*>(m.pData), static_cast<const uint8_t*>(m.pData) + d.ByteWidth);
            context1->Unmap(s.Get(), 0);
        }
    };
    const std::wstring path = captures_path(L"mvrso-" + std::to_wstring(dumpFrame) + L"-" + std::to_wstring(n) + L".bin");
    FILE* file = nullptr;
    if (!_wfopen_s(&file, path.c_str(), L"wb") && file) {

        const uint32_t head[12] = {0x4f53564du, 1u, verts, call.count, instN, call.instances, static_cast<uint32_t>(call.entry),
                                   static_cast<uint32_t>(code.size()), static_cast<uint32_t>(twinCode.size()),
                                   static_cast<uint32_t>(kSlots), gbRtCount >= 3 ? 1u : 0u, 0u};
        std::fwrite(head, sizeof(head), 1, file);
        float iouf[4];
        for (int k = 0; k < 4; ++k)
            iouf[k] = static_cast<float>(iou[k]);
        std::fwrite(iouf, sizeof(iouf), 1, file);
        // the layout the remap was made for: cut eye, focus, room, the remaps (left, right)
        const float layout[8] = {static_cast<float>(cutW), static_cast<float>(cutH), static_cast<float>(cutGap),
                                 static_cast<float>(focusW), static_cast<float>(focusH), static_cast<float>(mvr_room_x()),
                                 static_cast<float>(pair_width()), 0.0f};
        std::fwrite(layout, sizeof(layout), 1, file);

        std::vector<uint8_t> remap;
        read_cb(mvrRemapCb.Get(), remap);
        remap.resize(32);
        std::fwrite(remap.data(), 1, 32, file);
        std::fwrite(code.data(), 1, code.size(), file);
        std::fwrite(twinCode.data(), 1, twinCode.size(), file);
        for (int k = 0; k < 3; ++k) {
            const uint32_t c = static_cast<uint32_t>(pos[k].size());
            std::fwrite(&c, 4, 1, file);
            std::fwrite(pos[k].data(), 4, pos[k].size(), file);
        }
        std::vector<uint8_t> data;
        for (int set = 0; set < 2; ++set)
            for (int i = 0; i < kSlots; ++i) {
                ID3D11Buffer* b = set ? tw[i] : cut[i];
                read_cb(b, data);
                const uint32_t rec[5] = {static_cast<uint32_t>(set), static_cast<uint32_t>(i), f[i], num[i],
                                         static_cast<uint32_t>(data.size())};
                std::fwrite(rec, sizeof(rec), 1, file);
                std::fwrite(data.data(), 1, data.size(), file);
            }
        std::fclose(file);
        simqvfr::logf("acc api focus: MVR vertex dump %u: %u vertices, positions %zu/%zu/%zu, in %ls", n, verts,
                      pos[0].size() / 4, pos[1].size() / 4, pos[2].size() / 4, path.c_str());
    }
    release_buffers(cut, kSlots);
}

void mvr_pixel_probe(ID3D11DeviceContext* context, const hooks::DrawCall& call, ID3D11VertexShader* gameVs) {
    if (pixDraws >= 400 || !(call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced))
        return;
    ID3D11VertexShader* twin = mvr_twin(gameVs);
    const UINT pw = static_cast<UINT>(pair_width()), ph = static_cast<UINT>(focusH);
    if (!twin || !pw || !ph || !pix_setup(pw, ph + 8))
        return;
    ++pixDraws;
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    mvr_remap_update();
    const UINT instN = std::min<UINT>(call.instances, 4);
    const auto draw = [&] {
        if (call.entry == hooks::kDrawIndexedInstanced)
            context->DrawIndexedInstanced(call.count, instN, call.start, call.baseVertex, call.startInstance);
        else
            context->DrawInstanced(call.count, instN, call.start, call.startInstance);
    };
    const FLOAT zero[4] = {};
    for (int k = 0; k < 5; ++k)
        context1->ClearRenderTargetView(pixRtv[k].Get(), zero);
    context->OMSetDepthStencilState(nullptr, 0);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->PSSetShader(pixOnePs.Get(), nullptr, 0);
    // the reference: the focus Views' redraw (the game's shader, its View buffers the focus views' in the room's phase)
    {
        ID3D11Buffer* vs[kSlots] = {};
        UINT f[kSlots] = {}, n[kSlots] = {};
        context1->VSGetConstantBuffers1(0, kSlots, vs, f, n);
        ID3D11Buffer* tw[kSlots];
        enter_room();
        for (int i = 0; i < kSlots; ++i) {
            tw[i] = vs[i];
            if (vs[i])
                if (ID3D11Buffer* t = twin_view(vs[i]))
                    tw[i] = t;
        }
        leave_room();
        context1->VSSetConstantBuffers1(0, kSlots, tw, f, n);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(pw), static_cast<float>(ph), 0, 1};
        const D3D11_RECT sc = {0, 0, static_cast<LONG>(pw), static_cast<LONG>(ph)};
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        ID3D11RenderTargetView* rt = pixRtv[0].Get();
        context->OMSetRenderTargets(1, &rt, nullptr);
        draw();
        context1->VSSetConstantBuffers1(0, kSlots, vs, f, n);
        release_buffers(vs, kSlots);
    }
    // MVR's, each variant: view 0 scissored away, view 1 into the scratch image
    context->VSSetShader(twin, nullptr, 0);
    for (int k = 0; k < 4; ++k) {
        ID3D11Buffer* rcb = mvrVariantCb[k] ? mvrVariantCb[k].Get() : mvrRemapCb.Get();
        context->VSSetConstantBuffers(13, 1, &rcb);
        const D3D11_VIEWPORT two[3] = {{0, 0, static_cast<float>(2 * cutW + cutGap), static_cast<float>(cutH), 0, 1},
                                       {0, 0, static_cast<float>(pw), static_cast<float>(ph), 0, 1},
                                       {0, 0, static_cast<float>(pw), static_cast<float>(ph), 0, 1}};
        D3D11_RECT sc[3] = {{0, 0, 0, 0}};
        mvr_focus_scissors(0, sc + 1);
        context->RSSetViewports(3, two);
        context->RSSetScissorRects(3, sc);
        ID3D11RenderTargetView* rt = pixRtv[1 + k].Get();
        context->OMSetRenderTargets(1, &rt, nullptr);
        simqvfr::nvapi::set_two_views(context, true);
        draw();
        simqvfr::nvapi::set_two_views(context, false);
    }
    ID3D11Buffer* noCb = nullptr;
    context->VSSetConstantBuffers(13, 1, &noCb);
    ID3D11RenderTargetView* noRt = nullptr;
    context->OMSetRenderTargets(1, &noRt, nullptr);
    // the coverage counted
    const UINT clear[4] = {};
    context1->ClearUnorderedAccessViewUint(pixCountsUav.Get(), clear);
    ID3D11ShaderResourceView* in[5] = {pixSrv[0].Get(), pixSrv[1].Get(), pixSrv[2].Get(), pixSrv[3].Get(), pixSrv[4].Get()};
    context1->CSSetShader(pixCountCs.Get(), nullptr, 0);
    context1->CSSetShaderResources(0, 5, in);
    ID3D11UnorderedAccessView* u = pixCountsUav.Get();
    context1->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
    context1->Dispatch((pw + 15) / 16, (ph + 8 + 15) / 16, 1);
    ID3D11ShaderResourceView* noSrv[5] = {};
    context1->CSSetShaderResources(0, 5, noSrv);
    ID3D11UnorderedAccessView* noU = nullptr;
    context1->CSSetUnorderedAccessViews(0, 1, &noU, nullptr);
    context1->CopyResource(pixCountsStg.Get(), pixCounts.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(pixCountsStg.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    UINT c[16];
    std::memcpy(c, m.pData, sizeof(c));
    context1->Unmap(pixCountsStg.Get(), 0);
    const double R = c[0];
    double iou[4];
    for (int k = 0; k < 4; ++k) {
        const double V = c[1 + 2 * k], I = c[2 + 2 * k];
        iou[k] = (R + V - I) > 0 ? I / (R + V - I) : 1.0;
    }
    if (R >= 50) {
        auto& best = pixBest[gameVs];
        for (int k = 0; k < 4; ++k)
            best[k] += iou[k];
        ++pixCount[gameVs];
    }
    const bool bad = R >= 50 && iou[0] < 0.85;
    if (bad || (R >= 50 && pixDraws % 16 == 0))  // the differing draws, and a few matching ones as the control
        mvr_so_dump(context, call, gameVs, instN, iou);
    if (bad) {
        ++pixBad;
        int k = 0;
        for (int j = 1; j < 4; ++j)
            if (iou[j] > iou[k])
                k = j;
        if (iou[k] >= 0.85)
            ++pixFixed[k];
    }
    if (bad || pixDraws <= 30) {
        simqvfr::logf("acc api focus: MVR pixel probe %u%s: vs %p, draw %u x %u: the redraw covers %u px; MVR as designed IoU "
                      "%.3f, eyes swapped %.3f, unsqueezed %.3f, both %.3f", pixDraws, bad ? " DIFFERS" : "",
                      static_cast<void*>(gameVs), call.count, call.instances, c[0], iou[0], iou[1], iou[2], iou[3]);
    }
}
// At the dump frame's end: each probed shader its best variant (or MVR off when none covers the redraw)
void mvr_pixel_verdicts() {
    if (pixBest.empty())
        return;
    unsigned changed[5] = {};
    for (const auto& [vs, sum] : pixBest) {
        int k = 0;
        for (int j = 1; j < 4; ++j)
            if (sum[j] > sum[k] + 1e-9)
                k = j;
        const double mean = sum[k] / std::max(1u, pixCount[vs]);
        if (mean < 0.85)  // (logged only: taking a shader off MVR mixes its passes' paths, 2026-11-26 run 21:19)
            ++changed[4];
        else if (k > 0)
            ++changed[k];
    }
    simqvfr::logf("acc api focus: MVR pixel probe: %u draws, %u differing from the redraw (%u fixed by eyes swapped, %u by "
                  "unsqueezed, %u by both); shaders given a variant: swapped %u, unsqueezed %u, both %u, MVR off %u (of %zu)",
                  pixDraws, pixBad, pixFixed[1], pixFixed[2], pixFixed[3], changed[1], changed[2], changed[3], changed[4],
                  pixBest.size());
    pixBest.clear();
    pixCount.clear();
}

// ---- MVR stage 2: the room feeds the focus views ----
PhaseSet roomSet;
unsigned long long roomRedraws = 0, roomCopies = 0, roomInputCopies = 0, roomDepthCopies = 0;
ComPtr<ID3D11VertexShader> roomCopyVs;
ComPtr<ID3D11PixelShader> roomDepthPs, roomStencilPs;
ComPtr<ID3D11Buffer> roomCopyCb;
ComPtr<ID3D11DepthStencilState> roomDepthState, roomStencilState[8];
ComPtr<ID3D11RasterizerState> roomRaster;
ComPtr<ID3D11BlendState> roomNoColour;

void enter_room() {
    roomSet.w = focusW;
    roomSet.h = focusH;
    swap_set(roomSet, false);
    focusW = roomSet.w;  // (the same sizes: the room's own caches only)
    focusH = roomSet.h;
    roomPhase = true;
}
void leave_room() {
    if (!roomPhase)
        return;
    const int w = focusW, h = focusH;
    swap_set(roomSet, false);
    focusW = w;
    focusH = h;
    roomPhase = false;
}
D3D11_RECT room_rect() {
    return {mvr_room_x(), 0, mvr_room_x() + pair_width(), focusH};
}
// The room of a target cleared once a frame (what MVR draws there is all it holds).
// The room exists only while ACC's targets are enlarged for it (ACC's DLSS asked for the larger render size). DLSS
// turned off in the game (2026-11-26) reallocated them at the eyes' size, 4152x1668, and the room's work went on at
// x 4176..6416: copies and clears outside the textures, then the device removed. Every piece of the room's work checks.
bool room_fits_in(ID3D11Resource* r) {
    ComPtr<ID3D11Texture2D> t;
    if (!r || FAILED(r->QueryInterface(IID_PPV_ARGS(&t))))
        return false;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    return cut_runs() && mvr_room_x() + pair_width() <= static_cast<int>(d.Width) && focusH <= static_cast<int>(d.Height);
}
bool room_fits() {
    // ... and only while the cut draws the eyes in their corner, which it does only while ACC's DLSS runs (cut_now). ACC
    // without DLSS at Resolution scale 175% (2026-11-26 capture 2355): targets big enough, but the eyes drawn whole
    // (3633 wide), so the room at x 4176 lay inside the right eye: its periphery showed the focus views, and the focus
    // views took the eye's pixels.
    const bool fits = cut_runs() && mvr_room_x() + pair_width() <= static_cast<int>(eyeBuffer[0]) &&
                      focusH <= static_cast<int>(eyeBuffer[1]);
    // The room there but the pair too big for it (the estimate before the cut's sizes were known was off): the largest
    // focus view it holds noted, the focus views made again within it (2026-11-28 run: 2046 wide drawn into room for
    // 1538, the room refused and the views drawn without multi-view rendering).
    if (!fits && cut_runs() && cutW > 16 && focusW && eyeBuffer[0] > 0 && roomScale > 1.001) {
        const int maxW = 4 * ((static_cast<int>(eyeBuffer[0]) - mvr_room_x() - kGap) / 2 / 4) - 2;
        const int maxH = static_cast<int>(eyeBuffer[1]);
        if (maxW >= 16 && (maxW != roomMaxFocus[0] || maxH != roomMaxFocus[1]) && (focusW > maxW || focusH > maxH)) {
            roomMaxFocus[0] = maxW;
            roomMaxFocus[1] = maxH;
            simqvfr::logf("acc api focus: the room holds focus views up to %dx%d (the pair %dx%d at x %d in %gx%g): made again "
                          "within it", maxW, maxH, 2 * focusW + kGap, focusH, mvr_room_x(), eyeBuffer[0], eyeBuffer[1]);
            outputSizeChanged = true;
        }
    }
    static int logged = -1;
    // (round 5, A.3: not while the focus views are being made again, focusW 0: acccpu1's "fits ... 2x0" right after the
    // room refused the full-size pair was that remake's empty pair, not a room that fitted)
    if (logged != static_cast<int>(fits) && (focusW > 0 || !fits)) {
        logged = static_cast<int>(fits);
        simqvfr::gpu_marks::arm(600);  // MVR and the room on or off: the frames after are watched
        simqvfr::logf("acc api focus: the room %s (ACC's targets %gx%g, the room at x %d, %dx%d)",
                      fits ? "fits: MVR and the room's work on"
                           : "doesn't fit or the eyes aren't cut (ACC's DLSS off?): MVR and the room's work off",
                      eyeBuffer[0], eyeBuffer[1], mvr_room_x(), pair_width(), focusH);
        // Why (2026-12-02: with DLSS changed live the room stayed off; what ACC asked for and what it was offered):
        if (!fits)
            simqvfr::logf("acc api focus: the room refused: %s; ACC's targets %gx%g (each eye %gx%g, the cut %dx%d), the room "
                          "asked at %.0f%% of the output (%s), the focus pair %dx%d needs x %d..%d of %g",
                          !cut_runs() ? "the cut isn't running (ACC's DLSS not evaluated, no room offered by the layer)"
                                      : "the focus pair doesn't fit beside the eyes",
                          eyeBuffer[0], eyeBuffer[1], eyes[0].eyeSize[0], eyes[0].eyeSize[1], cutW, cutH, roomScale * 100,
                          roomNoDlss ? "offered by the layer without ACC's DLSS" : "through ACC's DLSS render size",
                          pair_width(), focusH, mvr_room_x(), mvr_room_x() + pair_width(), eyeBuffer[0]);
        roomLostMs = fits ? -1 : roomEverFit ? qpc_ms() : -1;
        roomEverFit = roomEverFit || fits;
    }
    return fits;
}
void room_clear(ID3D11RenderTargetView* rtv) {
    if (!rtv)
        return;
    {
        ComPtr<ID3D11Resource> res;
        rtv->GetResource(&res);
        if (!room_fits_in(res.Get()))
            return;
    }
    for (const auto& c : roomCleared)
        if (c.Get() == rtv)
            return;
    roomCleared.emplace_back(rtv);
    if (dumpNow) {
        ComPtr<ID3D11Resource> res;
        rtv->GetResource(&res);
        simqvfr::logf("acc api focus: MVR pass probe: room cleared: rtv %p of %p at game draw %llu (MVR draws so far %llu)",
                      static_cast<void*>(rtv), static_cast<void*>(res.Get()), static_cast<unsigned long long>(gameDrawsNow),
                      mvrDraws);
    }
    const FLOAT zero[4] = {};
    const D3D11_RECT r = room_rect();
    context1->ClearView(rtv, zero, &r, 1);
}
void room_note_target(ID3D11View* v) {
    if (!v)
        return;
    for (const auto& t : roomTargets)
        if (t.Get() == v)
            return;
    roomTargets.emplace_back(v);
}
bool depth_format(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R32G8X24_TYPELESS || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || f == DXGI_FORMAT_R24G8_TYPELESS ||
           f == DXGI_FORMAT_D24_UNORM_S8_UINT || f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_D32_FLOAT ||
           f == DXGI_FORMAT_R16_TYPELESS || f == DXGI_FORMAT_D16_UNORM;
}
// The pass's inputs that have twins (screen-space, the per-eye passes' products: UE's DBuffer) copied into the room,
// once a frame: the base pass reads them at its pixel, which for view 1 lies in the room.
void room_inputs(ID3D11ShaderResourceView* const* srvs, int n) {
    for (int i = 0; i < n; ++i) {
        if (!srvs[i])
            continue;
        ComPtr<ID3D11Resource> r;
        srvs[i]->GetResource(&r);
        bool done = false;
        for (const auto& c : roomInputs)
            done = done || c.Get() == r.Get();
        if (done)
            continue;
        roomInputs.push_back(r);
        const auto it = twinTextures.find(r.Get());
        if (it == twinTextures.end() || !it->second.texture || mipTwinEye.count(r.Get()))
            continue;
        D3D11_TEXTURE2D_DESC gd{};
        static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&gd);
        if (depth_format(gd.Format) || gd.SampleDesc.Count > 1 || std::fabs(gd.Width - eyeBuffer[0]) > 0.5f ||
            !room_fits_in(r.Get()))
            continue;
        const D3D11_BOX box = {0, 0, 0, static_cast<UINT>(pair_width()), static_cast<UINT>(focusH), 1};
        hooks::Bypass through;
        simqvfr::copy_region(context1, r.Get(), 0, static_cast<UINT>(mvr_room_x()), 0, 0, it->second.texture.Get(), 0, &box, "api_focus.cpp:10730");
        ++roomInputCopies;
    }
}

bool room_copy_shaders() {
    if (roomCopyVs)
        return true;
    static const char kVs[] = "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); "
                              "return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }";
    static const char kDepth[] = R"(
Texture2D<float> Depth : register(t0);
cbuffer P : register(b0) { int4 Offset; };
float main(float4 pos : SV_Position) : SV_Depth { return Depth.Load(int3((int2)pos.xy + Offset.xy, 0)); }
)";
    static const char kStencil[] = R"(
Texture2D<uint2> Stencil : register(t0);
cbuffer P : register(b0) { int4 Offset; };
void main(float4 pos : SV_Position) { if ((Stencil.Load(int3((int2)pos.xy + Offset.xy, 0)).y & (uint)Offset.z) == 0) discard; }
)";
    ComPtr<ID3DBlob> v, d, st, err;
    if (FAILED(D3DCompile(kVs, sizeof(kVs) - 1, "room_vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &v, &err)) ||
        FAILED(D3DCompile(kDepth, sizeof(kDepth) - 1, "room_depth", nullptr, nullptr, "main", "ps_5_0", 0, 0, &d, &err)) ||
        FAILED(D3DCompile(kStencil, sizeof(kStencil) - 1, "room_stencil", nullptr, nullptr, "main", "ps_5_0", 0, 0, &st, &err)) ||
        FAILED(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &roomCopyVs)) ||
        FAILED(device->CreatePixelShader(d->GetBufferPointer(), d->GetBufferSize(), nullptr, &roomDepthPs)) ||
        FAILED(device->CreatePixelShader(st->GetBufferPointer(), st->GetBufferSize(), nullptr, &roomStencilPs))) {
        roomCopyVs.Reset();
        return false;
    }
    const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    device->CreateBuffer(&bd, nullptr, &roomCopyCb);
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    device->CreateDepthStencilState(&dd, &roomDepthState);
    for (int b = 0; b < 8; ++b) {
        D3D11_DEPTH_STENCIL_DESC sd{};
        sd.DepthEnable = FALSE;
        sd.StencilEnable = TRUE;
        sd.StencilReadMask = 0xff;
        sd.StencilWriteMask = static_cast<UINT8>(1u << b);
        sd.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS};
        sd.BackFace = sd.FrontFace;
        device->CreateDepthStencilState(&sd, &roomStencilState[b]);
    }
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    device->CreateRasterizerState(&rd, &roomRaster);
    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].RenderTargetWriteMask = 0;
    device->CreateBlendState(&bl, &roomNoColour);
    return true;
}

// The room's depth and stencil into the depth twin (CopySubresourceRegion can't take a region of a depth texture).
void room_copy_depth(ID3D11Resource* game, ID3D11DepthStencilView* twinDsv) {
    if (!twinDsv || !room_fits_in(game) || !room_copy_shaders())
        return;
    D3D11_TEXTURE2D_DESC gd{};
    static_cast<ID3D11Texture2D*>(game)->GetDesc(&gd);
    DXGI_FORMAT depthView = DXGI_FORMAT_UNKNOWN, stencilView = DXGI_FORMAT_UNKNOWN;
    if (gd.Format == DXGI_FORMAT_R32G8X24_TYPELESS) {
        depthView = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        stencilView = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    } else if (gd.Format == DXGI_FORMAT_R24G8_TYPELESS) {
        depthView = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        stencilView = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    } else if (gd.Format == DXGI_FORMAT_R32_TYPELESS) {
        depthView = DXGI_FORMAT_R32_FLOAT;
    }
    if (depthView == DXGI_FORMAT_UNKNOWN || !(gd.BindFlags & D3D11_BIND_SHADER_RESOURCE))
        return;
    static std::unordered_map<ID3D11Resource*, std::pair<ComPtr<ID3D11ShaderResourceView>, ComPtr<ID3D11ShaderResourceView>>> views;
    auto& vv = views[game];
    if (!vv.first) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = depthView;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(game, &sd, &vv.first);
        if (stencilView != DXGI_FORMAT_UNKNOWN) {
            sd.Format = stencilView;
            device->CreateShaderResourceView(game, &sd, &vv.second);
        }
    }
    if (!vv.first)
        return;
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    ID3D11RenderTargetView* noRt[1] = {};
    ID3D11ShaderResourceView* none[1] = {};
    context1->PSSetShaderResources(0, 1, none);  // (the game's depth may be bound as an input: not as both)
    context1->OMSetRenderTargets(0, noRt, twinDsv);
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(pair_width()), static_cast<float>(focusH), 0, 1};
    context1->RSSetViewports(1, &vp);
    const D3D11_RECT sc = {0, 0, pair_width(), focusH};
    context1->RSSetScissorRects(1, &sc);
    context1->RSSetState(roomRaster.Get());
    context1->OMSetBlendState(roomNoColour.Get(), nullptr, 0xffffffff);
    context1->IASetInputLayout(nullptr);
    context1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context1->VSSetShader(roomCopyVs.Get(), nullptr, 0);
    context1->GSSetShader(nullptr, nullptr, 0);
    context1->HSSetShader(nullptr, nullptr, 0);
    context1->DSSetShader(nullptr, nullptr, 0);
    ID3D11Buffer* cb = roomCopyCb.Get();
    context1->PSSetConstantBuffers(0, 1, &cb);
    int prm[4] = {mvr_room_x(), 0, 0, 0};
    context1->UpdateSubresource(roomCopyCb.Get(), 0, nullptr, prm, 0, 0);
    ID3D11ShaderResourceView* dsrv = vv.first.Get();
    context1->PSSetShaderResources(0, 1, &dsrv);
    context1->PSSetShader(roomDepthPs.Get(), nullptr, 0);
    context1->OMSetDepthStencilState(roomDepthState.Get(), 0);
    context1->Draw(3, 0);
    if (vv.second) {
        context1->ClearDepthStencilView(twinDsv, D3D11_CLEAR_STENCIL, 0, 0);
        ID3D11ShaderResourceView* ssrv = vv.second.Get();
        context1->PSSetShaderResources(0, 1, &ssrv);
        context1->PSSetShader(roomStencilPs.Get(), nullptr, 0);
        for (int b = 0; b < 8; ++b) {
            prm[2] = 1 << b;
            context1->UpdateSubresource(roomCopyCb.Get(), 0, nullptr, prm, 0, 0);
            context1->OMSetDepthStencilState(roomStencilState[b].Get(), 0xff);
            context1->Draw(3, 0);
        }
    }
    context1->PSSetShaderResources(0, 1, none);
    ++roomDepthCopies;
}

// The isolate frame's room (or twins) dumped: the base pass's first target and the depth, game and twin.
void mvr_isolate_dump() {
        mvrDumped = true;
        const bool was = dumpNow;
        dumpNow = true;
        const std::string tag = "mvr-isolate" + std::to_string(mvrIsolate) + "-";
        for (int k = 0; k < 2; ++k) {
            ComPtr<ID3D11Resource> r;
            if (k == 0 && mvrBaseTarget) {
                r = mvrBaseTarget;
            } else if (k == 0 && frameColourTwin) {
                // the base pass's first target: scene colour (its twin is frameColourTwin)
                for (const auto& [game, tw] : twinTextures)
                    if (tw.texture.Get() == frameColourTwin.Get())
                        r = game;
            } else if (k == 1) {
                r = eyeDepth;
            }
            ComPtr<ID3D11Texture2D> t;
            if (r && SUCCEEDED(r.As(&t))) {
                dump_texture(t.Get(), tag + (k ? "depth-game" : "colour-game"));
                if (ID3D11Texture2D* tw = twin_texture(r.Get()))
                    dump_texture(tw, tag + (k ? "depth-twin" : "colour-twin"));
            }
        }
        dumpNow = was;
    }

// After MVR's passes, before anything of the focus views reads them: the room into the twins.
void room_to_twins() {
    if (!mvrRoomDirty)
        return;
    if (mvrIsolate && !mvrDumped && eyeDepth) {  // the room as the isolate frame drew it, before it goes into the twins
        flush_batch(4);
        mvr_isolate_dump();
    }
    mvrRoomDirty = false;
    flush_batch(4);  // the room's own redraws first
    const D3D11_BOX box = {static_cast<UINT>(mvr_room_x()), 0, 0, static_cast<UINT>(mvr_room_x() + pair_width()),
                           static_cast<UINT>(focusH), 1};
    for (const auto& v : roomTargets) {
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        if (!room_fits_in(r.Get()))
            continue;
        ComPtr<ID3D11DepthStencilView> dsv;
        if (SUCCEEDED(v.As(&dsv))) {  // its twin (made now if the focus views' redraws never needed it)
            room_copy_depth(r.Get(), twin_dsv(dsv.Get()));
            continue;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(v.As(&rtv)) || !twin_rtv(rtv.Get()))
            continue;
        const auto it = twinTextures.find(r.Get());
        if (it == twinTextures.end() || !it->second.texture)
            continue;
        hooks::Bypass through;
        simqvfr::copy_region(context1, it->second.texture.Get(), 0, 0, 0, 0, r.Get(), 0, &box, "api_focus.cpp:10921");
        ++roomCopies;
    }
}

// The cut from the bindings the game made: true when this draw was cut (fastCut holds what to put back).
// [experiment] acc_rt_mvr_plan: an MVR draw's resolved twins by (vertex shader, pixel shader, input layout); all stale
// when mvrPlanSerial moves (a shader shunned, the variants' buffers made, the leaf-edge or position settings, a session)
struct MvrPlan {
    ID3D11VertexShader* twin = nullptr;  // mvr_twin(vs)
    bool layoutOk = true;                // SMVR: smvr_layout's answer, and its twin
    ID3D11InputLayout* layoutTwin = nullptr;
    ID3D11Buffer* variantCb = nullptr;   // mvrVariant's buffer, or null (mvrRemapCb)
    ID3D11PixelShader* leaf = nullptr;   // leaf_twin(ps), its bias slot and code
    UINT leafSlot = 13;
    const std::vector<uint8_t>* leafCode = nullptr;
    bool posDone[2] = {false, false};    // the position twin made from [0] the game's shader, [1] the leaf twin
    ID3D11PixelShader* pos[2] = {nullptr, nullptr};
    UINT posSlot[2] = {12, 12};
    bool late = false;                   // acc_mvr_late_twins: the vertex shader was made before the session
};
std::unordered_map<rt::PlanKey, rt::Serialed<MvrPlan>, rt::PlanKeyHash> mvrPlans;
uint64_t boxesDecidedFrame = ~0ull;  // this frame's boxes decided (acc_rt_mvr_plan: decide_boxes once a frame)
// The old way's answers for the check (acc_rt_check), as the plan holds them
MvrPlan mvr_plan_old(ID3D11VertexShader* vs, ID3D11PixelShader* ps, ID3D11InputLayout* layout) {
    MvrPlan p;
    p.twin = vs ? mvr_twin(vs) : nullptr;
    if (p.twin && mvrInstancing)
        p.layoutOk = smvr_layout(layout, &p.layoutTwin);
    if (const auto v = mvrVariant.find(vs); v != mvrVariant.end() && v->second > 0 && mvrVariantCb[v->second])
        p.variantCb = mvrVariantCb[v->second].Get();
    if (!p.twin)
        return p;  // (no MVR draw: its pixel shader's twins are never asked for, as before)
    p.late = is_early_shader(vs);
    p.leaf = leaf_twin(ps, &p.leafSlot);
    if (p.leaf)
        if (const auto lt = leafTwins.find(ps); lt != leafTwins.end() && !lt->second.code.empty())
            p.leafCode = &lt->second.code;
    return p;
}
ID3D11PixelShader* mvr_plan_pos(MvrPlan& p, ID3D11PixelShader* gamePs, bool onLeaf, UINT& slot) {
    const int k = onLeaf ? 1 : 0;
    if (!p.posDone[k]) {
        p.posDone[k] = true;
        p.pos[k] = pos_twin(onLeaf ? p.leaf : gamePs, onLeaf ? p.leafCode : nullptr, &p.posSlot[k]);
    }
    slot = p.posSlot[k];
    return p.pos[k];
}
MvrPlan* mvr_plan(ID3D11VertexShader* vs, ID3D11PixelShader* ps, ID3D11InputLayout* layout) {
    const uint64_t t0 = rt::ticks();
    rt::Serialed<MvrPlan>& e = mvrPlans[rt::PlanKey{vs, ps, layout}];
    const bool hit = e.fresh(mvrPlanSerial);
    phase_use(1);
    if (!hit) {
        e.value = mvr_plan_old(vs, ps, layout);
        e.serial = mvrPlanSerial;
        ++rtw.planMisses;
    } else {
        ++rtw.planHits;
    }
    rtw.planTicks += rt::ticks() - t0;
    if (hit && rt_check_now(1)) {
        MvrPlan o = mvr_plan_old(vs, ps, layout);
        UINT s0 = 0, s1 = 0;
        ID3D11PixelShader* posOld = pos_twin(ps, nullptr, &s0);
        ID3D11PixelShader* posNew = mvr_plan_pos(e.value, ps, false, s1);
        // Round 5 (A.2): the position twin's slot compared only where there is a twin. Without one pos_twin leaves the
        // slot as given (0 here) while the plan keeps its default (12): acccpu1's "differs" were all that (the detail
        // line, cut at 200 characters, didn't show it). Every field compared is printed, each as plan/old.
        const bool slotSame = !posOld || s0 == s1;
        const bool same = o.twin == e.value.twin && o.layoutOk == e.value.layoutOk && o.layoutTwin == e.value.layoutTwin &&
                          o.variantCb == e.value.variantCb && o.leaf == e.value.leaf && o.leafSlot == e.value.leafSlot &&
                          o.leafCode == e.value.leafCode && o.late == e.value.late && posOld == posNew && slotSame;
        char what[480];
        std::snprintf(what, sizeof(what),
                      "MVR plan (vs %p ps %p layout %p), plan/old: twin %p/%p, layout ok %d/%d, layout twin %p/%p, "
                      "variant cb %p/%p, leaf %p/%p, leaf slot %u/%u, leaf code %p/%p, late %d/%d, position %p/%p, "
                      "position slot %u/%u%s",
                      static_cast<void*>(vs), static_cast<void*>(ps), static_cast<void*>(layout),
                      static_cast<void*>(e.value.twin), static_cast<void*>(o.twin), e.value.layoutOk ? 1 : 0,
                      o.layoutOk ? 1 : 0, static_cast<void*>(e.value.layoutTwin), static_cast<void*>(o.layoutTwin),
                      static_cast<void*>(e.value.variantCb), static_cast<void*>(o.variantCb),
                      static_cast<void*>(e.value.leaf), static_cast<void*>(o.leaf), e.value.leafSlot, o.leafSlot,
                      static_cast<const void*>(e.value.leafCode), static_cast<const void*>(o.leafCode),
                      e.value.late ? 1 : 0, o.late ? 1 : 0, static_cast<void*>(posNew), static_cast<void*>(posOld), s1,
                      s0, posOld ? "" : " (no position twin: its slot not compared)");
        rtCheckPlan.note(same, what);
    }
    return &e.value;
}
bool decide_boxes_r4(ID3D11Buffer* const* cbs, int n) {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (rt_mvr_plan() && boxesDecidedFrame == now && eyes[0].valid && eyes[1].valid && eyes[0].frame == now &&
        eyes[1].frame == now) {
        ++rtw.boxesSkipped;  // (decided: a later View of this frame only counts as another's, focus_for)
        return true;
    }
    const bool ok = decide_boxes(cbs, n);
    if (ok)
        boxesDecidedFrame = now;
    return ok;
}

// Round 4's MVR draw (acc_rt_mvr_plan and/or acc_rt_mvr_sticky on): the round 3 branch's work with the twins from the
// plan and the state the last MVR draw left (sticky) set only where it differs. False: not drawn with its focus views
// (the plain cut follows, the sticky state put back before it).
bool mvr_draw_r4(ID3D11DeviceContext* context, UINT instances, const D3D11_VIEWPORT* cv, rt::Laps& laps) {
    FastCut& f = fastCut;
    MvrSticky& s = mvrSticky;
    const bool planOn = rt_mvr_plan();
    const bool stickyOn = rt_mvr_sticky() && !dumpNow && !mvrIsolate;
    if (!stickyOn)
        sticky_flush(kStickyNotMvr);
    ComPtr<ID3D11VertexShader> vs;
    context->VSGetShader(&vs, nullptr, nullptr);
    const bool twinStillBound = s.active && vs.Get() == s.twin;
    if (twinStillBound)
        vs = s.gameVs;  // (the game bound no other since: its own is the one we put aside)
    ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11HullShader> hs;
    ComPtr<ID3D11DomainShader> ds;
    context->GSGetShader(&gs, nullptr, nullptr);
    context->HSGetShader(&hs, nullptr, nullptr);
    context->DSGetShader(&ds, nullptr, nullptr);
    laps.lap(rtw.cutMvrGets);
    const bool stages = gs || hs || ds;
    if (stages) {
        ++(ds || hs ? mvrTessellated : mvrGeometry);
        vs.Reset();
    }
    ComPtr<ID3D11InputLayout> gameLayout;
    ComPtr<ID3D11PixelShader> gamePs;
    MvrPlan* plan = nullptr;
    ID3D11VertexShader* twin = nullptr;
    ID3D11InputLayout* layoutTwin = nullptr;
    if (planOn) {
        if (vs) {
            if (mvrInstancing) {
                laps.lap(rtw.cutMvrLookups);
                context->IAGetInputLayout(&gameLayout);
            }
            context->PSGetShader(&gamePs, nullptr, nullptr);
            laps.lap(rtw.cutMvrGets);
            plan = mvr_plan(vs.Get(), gamePs.Get(), gameLayout.Get());
            twin = plan->twin;
            if (twin && mvrInstancing) {
                layoutTwin = plan->layoutTwin;
                if (!plan->layoutOk) {
                    ++smvrNoLayout;
                    twin = nullptr;
                }
            }
        }
    } else {  // (the plan off: round 3's lookups)
        twin = vs ? mvr_twin(vs.Get()) : nullptr;
        if (twin && mvrInstancing) {
            laps.lap(rtw.cutMvrLookups);
            context->IAGetInputLayout(&gameLayout);
            laps.lap(rtw.cutMvrGets);
            if (!smvr_layout(gameLayout.Get(), &layoutTwin)) {
                ++smvrNoLayout;
                twin = nullptr;
            }
        }
    }
    if (twin && !decide_boxes_r4(gb.cb[0], kSlots)) {
        ++mvrBoxesNotReady;
        twin = nullptr;
    }
    laps.lap(rtw.cutMvrLookups);
    if (!twin || !room_fits()) {
        if (!twin && !stages) {
            ++mvrNoTwin;
            note_no_twin(context, vs.Get());
        }
        laps.lap(rtw.cutMvrLookups);
        return false;
    }
    mvr_remap_update();
    ID3D11Buffer* variantCb = nullptr;
    if (plan) {
        variantCb = plan->variantCb;
    } else if (const auto v = mvrVariant.find(vs.Get()); v != mvrVariant.end() && v->second > 0 && mvrVariantCb[v->second]) {
        variantCb = mvrVariantCb[v->second].Get();
    }
    if (roomTargetsSerial != gbTargetsSerial) {  // the room: cleared once a frame per target, targets noted
        sticky_flush(kStickyTargets);  // (room_clear: our own work)
        roomTargetsSerial = gbTargetsSerial;
        ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* roomDs = nullptr;
        context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &roomDs);
        for (ID3D11RenderTargetView* v : rt)
            if (v) {
                room_clear(v);
                room_note_target(v);
            }
        room_note_target(roomDs);
        release_all(reinterpret_cast<ID3D11View* const*>(rt), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
        if (roomDs)
            roomDs->Release();
    }
    if (gbRtCount >= 3 && roomInputsSerial != gb.psSrvSerial) {  // the pass's twinned inputs in the room
        sticky_flush(kStickyOurWork);  // (room_inputs: our own copies)
        roomInputsSerial = gb.psSrvSerial;
        room_inputs(gb.psSrv, GameBindings::kSrvs);
    }
    mvrRoomDirty = true;
    drawWasMvr = true;
    laps.lap(rtw.cutMvrLookups);
    ID3D11Buffer* rcb = variantCb ? variantCb : mvrRemapCb.Get();
    const bool keepVs = stickyOn && s.active && twinStillBound && s.twin == twin;
    if (!keepVs)
        context->VSSetShader(twin, nullptr, 0);
    if (!(stickyOn && s.active && s.cb13 == rcb))
        context->VSSetConstantBuffers(13, 1, &rcb);
    else
        ++rtw.stickySetsSkipped;
    laps.lap(rtw.cutMvrSets);
    {  // the focus views' leaf edges: the discard twin, biased inside the room only (per draw: put back after it)
        if (!gamePs)
            context->PSGetShader(&gamePs, nullptr, nullptr);
        laps.lap(rtw.cutMvrGets);
        UINT leafSlot = 13;
        const int leafCls = leaf_class(instances, 1, true);
        ID3D11PixelShader* lt = plan ? plan->leaf : leaf_twin(gamePs.Get(), &leafSlot);
        if (plan)
            leafSlot = plan->leafSlot;
        if (lt && leafMipPercent[leafCls] > 0) {
            leaf_update(mvr_room_x(), pair_width(), focusH);
            if (leafCbRoom[leafCls]) {
                ++leafBinds[leafCls];
                f.leafPs = gamePs;
                f.leafSlot = leafSlot;
                context->PSGetConstantBuffers(leafSlot, 1, f.leafCb13.ReleaseAndGetAddressOf());
                context->PSSetShader(lt, nullptr, 0);
                ID3D11Buffer* cb = leafCbRoom[leafCls].Get();
                context->PSSetConstantBuffers(leafSlot, 1, &cb);
                f.leaf = true;
            }
        }
        if (posRemapOn && pos_cb_update()) {
            laps.lap(rtw.cutMvrLookups);
            UINT posSlot = 12;
            ID3D11PixelShader* pt = nullptr;
            if (plan) {
                pt = mvr_plan_pos(*plan, gamePs.Get(), f.leaf, posSlot);
            } else {
                ComPtr<ID3D11PixelShader> bound;
                context->PSGetShader(&bound, nullptr, nullptr);
                laps.lap(rtw.cutMvrGets);
                const std::vector<uint8_t>* code = nullptr;
                if (f.leaf)
                    if (const auto l = leafTwins.find(gamePs.Get()); l != leafTwins.end() && !l->second.code.empty())
                        code = &l->second.code;
                pt = pos_twin(bound.Get(), code, &posSlot);
            }
            if (pt) {
                f.pos = true;
                f.posGamePs = gamePs;
                f.posSlot = posSlot;
                context->PSGetConstantBuffers(posSlot, 1, f.posGameCb.ReleaseAndGetAddressOf());
                context->PSSetShader(pt, nullptr, 0);
                ID3D11Buffer* cb = posCb.Get();
                context->PSSetConstantBuffers(posSlot, 1, &cb);
            }
        }
    }
    laps.lap(rtw.cutMvrLookups);
    if (mvrInstancing) {
        f.smvr = true;
        if (layoutTwin) {
            f.smvrLayout = gameLayout;
            f.smvrLayoutSet = true;
            context->IASetInputLayout(layoutTwin);
        }
    } else if (!(stickyOn && s.active && s.twoViews)) {
        laps.lap(rtw.cutMvrSets);
        simqvfr::nvapi::set_two_views(context, true);
        laps.lap(rtw.cutNvOn);
    }
    D3D11_VIEWPORT two[3] = {cv[0], cv[0], cv[0]};
    two[1].TopLeftX = static_cast<float>(mvr_room_x());
    two[1].TopLeftY = 0;
    two[1].Width = static_cast<float>(pair_width());
    two[1].Height = static_cast<float>(focusH);
    two[2] = two[1];  // the same pair transform; each focus view clipped to its own rectangle by its scissor
    D3D11_RECT sc[3] = {
        {static_cast<LONG>(two[0].TopLeftX), static_cast<LONG>(two[0].TopLeftY),
         static_cast<LONG>(two[0].TopLeftX + two[0].Width), static_cast<LONG>(two[0].TopLeftY + two[0].Height)}};
    mvr_focus_scissors(mvr_room_x(), sc + 1);
    if (!(stickyOn && s.active && s.vpLive && std::memcmp(two, s.vp, sizeof(two)) == 0))
        context->RSSetViewports(3, two);
    else
        ++rtw.stickySetsSkipped;
    if (!(stickyOn && s.active && s.scLive && std::memcmp(sc, s.sc, sizeof(sc)) == 0))
        context->RSSetScissorRects(3, sc);
    else
        ++rtw.stickySetsSkipped;
    laps.lap(rtw.cutMvrSets);
    if (stickyOn) {
        phase_use(2);
        if (s.active)
            ++rtw.stickyKept;
        // (kept across draws from here: restore_cut_bound leaves these for the next MVR draw)
        s.active = true;
        s.twoViews = !mvrInstancing;
        s.vpLive = s.scLive = true;
        s.twin = twin;
        s.gameVs = vs;
        s.cb13 = rcb;
        std::memcpy(s.vp, two, sizeof(two));
        std::memcpy(s.sc, sc, sizeof(sc));
        if (rt_check_now(2)) {  // the context holds what the old way would have set for this draw
            ComPtr<ID3D11VertexShader> nowVs;
            context->VSGetShader(&nowVs, nullptr, nullptr);
            ID3D11Buffer* nowCb = nullptr;
            context->VSGetConstantBuffers(13, 1, &nowCb);
            D3D11_VIEWPORT nowVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
            UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            context->RSGetViewports(&nv, nowVp);
            D3D11_RECT nowSc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
            UINT ns = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            context->RSGetScissorRects(&ns, nowSc);
            const bool same = nowVs.Get() == twin && nowCb == rcb && nv == 3 && ns == 3 &&
                              std::memcmp(nowVp, two, sizeof(two)) == 0 && std::memcmp(nowSc, sc, sizeof(sc)) == 0;
            char what[200];
            std::snprintf(what, sizeof(what), "sticky MVR draw: vs %p (want %p), b13 %p (want %p), %u viewports, %u scissors%s",
                          static_cast<void*>(nowVs.Get()), static_cast<void*>(twin), static_cast<void*>(nowCb),
                          static_cast<void*>(rcb), nv, ns, std::memcmp(nowVp, two, sizeof(two)) ? ", viewports differ" : "");
            if (nowCb)
                nowCb->Release();
            rtCheckSticky.note(same, what);
        }
    }
    if (plan && plan->late) {  // acc_mvr_late_twins: a shader made before the session drawn with its focus views
        ++rtw.lateTwinDraws;
        phase_use(5);
    }
    f.mvr = true;
    f.mvrSticky = stickyOn;
    f.mvrVs = vs;
    f.active = true;
    ++mvrDraws;
    ++rtMvrDrawsFrame;
    ++cutDraws;
    ++cutFastDraws;
    return true;
}

// [experiment] acc_rt_buffer_info: a two-eye draw's slot in the cut (twin_view, then the translucency parameters in the
// pixel stage) with its shadow looked up once, and a slot with nothing to do bound as the game's while its answer's
// inputs hold (rt::NoneVerdict). acc_rt_check: every 64th answer also made the old way.
ID3D11Buffer* pair_slot_old(ID3D11Buffer* b, int st) {
    ID3D11Buffer* o = twin_view(b);
    if (!o || o == b)
        o = st == 1 ? pair_params_cb(b) : b;
    return o;
}
ID3D11Buffer* pair_slot_info(ID3D11Buffer* b, int st) {
    const uint64_t t0 = rt::ticks();
    ++rtw.infoSlotLooks;
    phase_use(0);
    const auto it = shadows.find(b);
    Shadow* sh = it == shadows.end() ? nullptr : &it->second;
    ID3D11Buffer* o = nullptr;
    bool fromVerdict = false;
    const int phase = cutPhase ? 1 : 0;
    if (sh && st == 1 && sh->none.holds(sh->generation, valueMap.stamp, pair_prev_key(), phase, pair_params_inputs())) {
        o = b;
        fromVerdict = true;
        ++rtw.infoNoneHits;
    } else {
        o = twin_view_of_shadow(b, sh);
        if (!o || o == b) {
            bool computed = false;
            o = st == 1 ? pair_params_cb_of_shadow(b, sh, true, &computed) : b;
            if (st == 1 && computed && o == b && sh && !shadow_view(*sh)) {
                sh->none.set(sh->generation, valueMap.stamp, pair_prev_key(), phase, pair_params_inputs());
                ++rtw.infoNoneSet;
            }
        }
    }
    rtw.infoTicks += rt::ticks() - t0;
    if (fromVerdict && rt_check_now(0)) {
        ID3D11Buffer* old = pair_slot_old(b, st);
        if (exactFrameNow) {  // ("acc rt exact:" the none-verdicts of an exact frame)
            ++rtExact[rt5_slot()].noneChecked;
            rtExact[rt5_slot()].noneDiffer += old != o ? 1 : 0;
        }
        char what[160];
        std::snprintf(what, sizeof(what), "two-eye slot (stage %d): kept %p, the old way %p", st, static_cast<void*>(o),
                      static_cast<void*>(old));
        rtCheckInfo.note(old == o, what);
    }
    return o;
}

bool cut_draw_bound(ID3D11DeviceContext* context, UINT instances) {
    if (gb.frame != fs.frame) {
        sticky_flush(kStickyFrameEnd);  // (the context read back as the game left it)
        read_bindings_back(context);
        gb.frame = fs.frame;
    }
    // Every 64th draw checked against the context's own state: a binding we didn't see (a setter d3d11 routes past our
    // hooks) would cut with the wrong buffers; then the per-draw path for the rest of the session, logged.
    if ((++cutChecks & 63) == 0) {
        ID3D11Buffer* b[2][kSlots] = {};
        UINT f[2][kSlots] = {}, n[2][kSlots] = {};
        context1->VSGetConstantBuffers1(0, kSlots, b[0], f[0], n[0]);
        context1->PSGetConstantBuffers1(0, kSlots, b[1], f[1], n[1]);
        D3D11_VIEWPORT v[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetViewports(&nv, v);
        int bad = -1;
        for (int st = 0; st < 2; ++st)
            for (int i = 0; i < kSlots; ++i) {
                if (b[st][i] != gb.cb[st][i] && bad < 0)
                    bad = st * kSlots + i;
                if (b[st][i])
                    b[st][i]->Release();
            }
        // (acc_rt_mvr_sticky: our three viewports may still be set for the next MVR draw: those aren't the game's)
        const bool vpBad = !(mvrSticky.active && mvrSticky.vpLive) &&
                           (nv != gb.nVp || (nv && std::memcmp(v, gb.vp, sizeof(D3D11_VIEWPORT) * nv) != 0));
        ++cutChecked;
        if (bad >= 0 || vpBad) {
            ++cutCheckMismatches;
            simqvfr::logf("acc api focus: the cut's copy of the game's bindings differs from the context's (%s%s, check %llu): "
                          "the per-draw path from now on", bad >= 0 ? (bad < kSlots ? "a VS constant buffer" : "a PS constant buffer") : "",
                          vpBad ? " the viewports" : "", static_cast<unsigned long long>(cutChecked));
            cutLegacy = true;
            read_bindings_back(context);
            return false;
        }
    }
    if (!gb.nVp)
        return false;
    const D3D11_VIEWPORT* vps = gb.vp;
    int level = 0;
    const int e = eye_of_viewport_level(vps[0], level);
    const bool pair = e < 0 && instances >= 2 && instances % 2 == 0 && std::fabs(vps[0].TopLeftX) < 0.5f &&
                      std::fabs(vps[0].TopLeftY) < 0.5f && eyes[1].valid &&
                      std::fabs(vps[0].Width - (eyes[1].eyeRectMin[0] + eyes[1].eyeSize[0])) < 0.5f &&
                      std::fabs(vps[0].Height - eyes[0].eyeSize[1]) < 0.5f;
    if (e < 0 && !pair)
        return false;
    if (!cut_for(pair ? -1 : e))
        return false;
    if (!pair)
        note_last_output_bound();
    else
        cutReadsLastOutput = false;
    // (the cut's size in it: the slider moves it between frames, and a copy follows it)
    const int key = ((cutW * 4096 + cutH) * 4 + (pair ? 2 : e)) * 16 + level * 2 + (cutReadsLastOutput ? 1 : 0);
    ID3D11Buffer* out[2][kSlots];
    bool entered = false;
    rt::Laps laps;  // the draw's pieces (rtw.cut*: the 900-frame line "the cut's per-draw pieces")
    ++rtw.cutBoundDraws;
    for (int st = 0; st < 2; ++st)
        for (int i = 0; i < kSlots; ++i) {
            ID3D11Buffer* b = gb.cb[st][i];
            SlotCut& c = slotCut[st][i];
            out[st][i] = b;
            if (!b)
                continue;
            const bool miss = c.game != b || c.stale || c.key != key || c.frame != fs.frame;
            const bool kept = !miss && c.soft != slotSoftSerial;  // acc_rt_slot_keep: the old way makes it again
            if (kept) {
                ++rtw.slotKept;
                if (!(rtSlotCheck || exactFrameNow))
                    c.soft = slotSoftSerial;  // (the old way would make it once, then keep it)
            }
            if (miss || (kept && (rtSlotCheck || exactFrameNow))) {  // (an exact frame checks every slot kept)
                if (!entered) {
                    enter_cut();
                    mapEye = -1;
                    build_value_map();
                    entered = true;
                }
                const uint64_t c0 = rt::ticks();
                const uint64_t writes = twinViewWrites + pairParamsWrites;
                ID3D11Buffer* o = nullptr;
                if (pair && rt_bufinfo()) {
                    o = pair_slot_info(b, st);
                } else if (pair) {
                    o = twin_view(b);
                    if (!o || o == b)
                        o = st == 1 ? pair_params_cb(b) : b;  // (the glass's reflection march: the cut's scale)
                } else {
                    bool r = false;
                    o = focus_cb(b, r, e);
                }
                if (!o)
                    o = b;
                ++rtw.slotCalls;
                rtw.slotCallTicks += rt::ticks() - c0;
                // acc_rt_slot_check: the slot kept would have bound the very buffer the old way gives, with no copy
                // rewritten in place (a twin View or a translucency copy: the same buffer, new contents). Pool and memo
                // copies are never rewritten: the same buffer is the same contents.
                if (!miss) {
                    ++rtw.slotChecked;
                    const bool same = o == c.out.Get() && twinViewWrites + pairParamsWrites == writes;
                    if (exactFrameNow) {
                        ++rtExact[rt5_slot()].keepChecked;
                        rtExact[rt5_slot()].keepDiffer += same ? 0 : 1;
                    }
                    if (!same) {
                        ++rtw.slotDiffer;
                        if (slotDifferLogged++ < 8)
                            simqvfr::logf("acc rt: slot check: %s slot %d (%s, eye %d): the old way gives %p%s, the slot kept %p",
                                          st == 0 ? "VS" : "PS", i, pair ? "two-eye" : "one eye", e, static_cast<void*>(o),
                                          twinViewWrites + pairParamsWrites != writes ? " rewritten in place" : "",
                                          static_cast<void*>(c.out.Get()));
                    }
                }
                c.game = b;
                c.out = o;
                c.key = key;
                c.frame = fs.frame;
                c.soft = slotSoftSerial;
                c.stale = false;
                ++cutSlotsWorked;
            }
            out[st][i] = c.out.Get();
        }
    if (entered)
        leave_cut();
    laps.lap(rtw.cutSlots);
    FastCut& f = fastCut;
    f = FastCut{};
    for (int st = 0; st < 2; ++st) {
        UINT lo = kSlots, hi = 0;
        for (int i = 0; i < kSlots; ++i)
            if (out[st][i] != gb.cb[st][i]) {
                lo = std::min<UINT>(lo, static_cast<UINT>(i));
                hi = static_cast<UINT>(i) + 1;
            }
        if (lo >= hi)
            continue;
        f.lo[st] = lo;
        f.hi[st] = hi;
        cutSlotsSet += hi - lo;
        if (st == 0)
            context1->VSSetConstantBuffers1(lo, hi - lo, &out[st][lo], &gb.first[st][lo], &gb.num[st][lo]);
        else
            context1->PSSetConstantBuffers1(lo, hi - lo, &out[st][lo], &gb.first[st][lo], &gb.num[st][lo]);
    }
    laps.lap(rtw.cutCbSet);
    // The fog's volumes the pixel shaders read: the cut's own (the fog follows the cut)
    if (cutFogOn && !fogVolumes.empty()) {
        // Which of the bound views are on a fog volume: srvIsFog's answer for each, a map lookup a view. Those answers
        // never change while srvIsFog holds them (made once a view, kept until it is cleared whole), so with the same
        // views bound (our count of the binds we see: rtSrvChanges) and srvIsFog not cleared, the slots are the last
        // draw's ([experiment] acc_rt_cached_state).
        static uint32_t fogMask = 0;
        static uint64_t fogMaskChanges = ~0ull, fogMaskEpoch = ~0ull;
        if (rt_state() && fogMaskChanges == rtSrvChanges && fogMaskEpoch == srvIsFogEpoch) {
            ++rtw.cutFogCached;
        } else {
            fogMask = 0;
            const uint64_t epochBefore = srvIsFogEpoch;
            for (int i = 0; i < GameBindings::kSrvs; ++i) {
                ID3D11ShaderResourceView* v = gb.psSrv[i];
                if (!v)
                    continue;
                if (srv_is_fog(v))
                    fogMask |= 1u << i;
            }
            fogMaskChanges = rtSrvChanges;
            // (cleared during this test: its earlier answers are gone from srvIsFog, so the next draw tests again)
            fogMaskEpoch = srvIsFogEpoch == epochBefore ? srvIsFogEpoch : ~0ull;
        }
        for (int i = 0; fogMask && i < GameBindings::kSrvs; ++i) {
            if (!(fogMask & (1u << i)))
                continue;
            if (ID3D11ShaderResourceView* t = cut_fog_srv(gb.psSrv[i])) {
                context1->PSSetShaderResources(static_cast<UINT>(i), 1, &t);
                f.fogSrvSlots |= 1u << i;
            }
        }
    }
    laps.lap(rtw.cutFog);
    D3D11_VIEWPORT cv[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    for (UINT i = 0; i < gb.nVp; ++i)
        cv[i] = cut_viewport(vps[i], pair ? -1 : e, level);
    // MVR: a two-eye prepass or base pass draw with its focus views, into the room (viewport 1)
    const bool mvrKind = pair && level == 0 && gbDsv && (gbRtCount == 0 || gbRtCount >= 3);
    const bool mvrHere =
        mvrActive && mvrIsolate != 2 && mvrKind && roomScale > 1.001 && focusW > 16 && gb.nVp == 1 && mvr_ready();
    // round 4 (acc_rt_mvr_plan, acc_rt_mvr_sticky); dump and isolate frames keep round 3's branch (its dumps)
    if (mvrHere && (rt_mvr_plan() || rt_mvr_sticky()) && !dumpNow && !mvrIsolate) {
        if (mvr_draw_r4(context, instances, cv, laps))
            return true;
    } else if (mvrHere) {
        sticky_flush(kStickyNotMvr);  // (round 3's branch reads the game's state back: ours put back first)
        ComPtr<ID3D11VertexShader> vs;
        context->VSGetShader(&vs, nullptr, nullptr);
        // A draw with a geometry or tessellation stage: its position comes from there, not from the vertex shader's
        // twin, and NVAPI's view 1 then repeats view 0 (the whole eye in the focus views: the double image of run
        // 20:33; the probe of run 20:44 found every twin's second position exact): redrawn into the room instead.
        ComPtr<ID3D11GeometryShader> gs;
        ComPtr<ID3D11HullShader> hs;
        ComPtr<ID3D11DomainShader> ds;
        context->GSGetShader(&gs, nullptr, nullptr);
        context->HSGetShader(&hs, nullptr, nullptr);
        context->DSGetShader(&ds, nullptr, nullptr);
        laps.lap(rtw.cutMvrGets);
        const bool stages = gs || hs || ds;
        if (stages) {
            ++(ds || hs ? mvrTessellated : mvrGeometry);
            vs.Reset();
        }
        ID3D11VertexShader* twin = vs ? mvr_twin(vs.Get()) : nullptr;
        ComPtr<ID3D11InputLayout> gameLayout;
        ID3D11InputLayout* layoutTwin = nullptr;
        if (twin && mvrInstancing) {
            laps.lap(rtw.cutMvrLookups);
            context->IAGetInputLayout(&gameLayout);
            laps.lap(rtw.cutMvrGets);
            if (!smvr_layout(gameLayout.Get(), &layoutTwin)) {  // per-instance data we can't double: the redraws'
                ++smvrNoLayout;
                twin = nullptr;
            }
        }
        ID3D11Buffer* variantCb = nullptr;
        if (twin && !decide_boxes(gb.cb[0], kSlots)) {  // this frame's boxes first (else: the room's redraw sets them)
            ++mvrBoxesNotReady;
            twin = nullptr;
        }
        laps.lap(rtw.cutMvrLookups);
        if (twin && room_fits()) {
            mvr_remap_update();
            if (const auto v = mvrVariant.find(vs.Get()); v != mvrVariant.end() && v->second > 0 && mvrVariantCb[v->second])
                variantCb = mvrVariantCb[v->second].Get();
            if (roomTargetsSerial != gbTargetsSerial) {  // the room: cleared once a frame per target, targets noted
                roomTargetsSerial = gbTargetsSerial;
                ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
                ID3D11DepthStencilView* roomDs = nullptr;
                context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &roomDs);
                for (ID3D11RenderTargetView* v : rt)
                    if (v) {
                        room_clear(v);
                        room_note_target(v);
                    }
                room_note_target(roomDs);
                release_all(reinterpret_cast<ID3D11View* const*>(rt), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
                if (roomDs)
                    roomDs->Release();
            }
            if (gbRtCount >= 3 && roomInputsSerial != gb.psSrvSerial) {  // the pass's twinned inputs in the room
                roomInputsSerial = gb.psSrvSerial;
                room_inputs(gb.psSrv, GameBindings::kSrvs);
            }
            mvrRoomDirty = true;
            drawWasMvr = true;
            laps.lap(rtw.cutMvrLookups);
            context->VSSetShader(twin, nullptr, 0);
            ID3D11Buffer* rcb = variantCb ? variantCb : mvrRemapCb.Get();
            context->VSSetConstantBuffers(13, 1, &rcb);
            laps.lap(rtw.cutMvrSets);
            {  // the focus views' leaf edges: the discard twin, biased inside the room only
                ComPtr<ID3D11PixelShader> gamePs;
                context->PSGetShader(&gamePs, nullptr, nullptr);
                laps.lap(rtw.cutMvrGets);
                UINT leafSlot = 13;
                const int leafCls = leaf_class(instances, 1, true);
                if (ID3D11PixelShader* lt = leaf_twin(gamePs.Get(), &leafSlot); lt && leafMipPercent[leafCls] > 0) {
                    leaf_update(mvr_room_x(), pair_width(), focusH);
                    if (leafCbRoom[leafCls]) {
                        ++leafBinds[leafCls];
                        f.leafPs = gamePs;
                        f.leafSlot = leafSlot;
                        context->PSGetConstantBuffers(leafSlot, 1, f.leafCb13.ReleaseAndGetAddressOf());
                        context->PSSetShader(lt, nullptr, 0);
                        ID3D11Buffer* cb = leafCbRoom[leafCls].Get();
                        context->PSSetConstantBuffers(leafSlot, 1, &cb);
                        f.leaf = true;
                    }
                }
                // the focus pixels at the eye's screen position (on top of the leaf twin when that is bound)
                if (posRemapOn && pos_cb_update()) {
                    laps.lap(rtw.cutMvrLookups);
                    ComPtr<ID3D11PixelShader> bound;
                    context->PSGetShader(&bound, nullptr, nullptr);
                    laps.lap(rtw.cutMvrGets);
                    const std::vector<uint8_t>* code = nullptr;
                    if (f.leaf)
                        if (const auto lt = leafTwins.find(gamePs.Get()); lt != leafTwins.end() && !lt->second.code.empty())
                            code = &lt->second.code;
                    UINT posSlot = 12;
                    if (ID3D11PixelShader* pt = pos_twin(bound.Get(), code, &posSlot)) {
                        f.pos = true;
                        f.posGamePs = gamePs;
                        f.posSlot = posSlot;
                        context->PSGetConstantBuffers(posSlot, 1, f.posGameCb.ReleaseAndGetAddressOf());
                        context->PSSetShader(pt, nullptr, 0);
                        ID3D11Buffer* cb = posCb.Get();
                        context->PSSetConstantBuffers(posSlot, 1, &cb);
                    }
                }
            }
            laps.lap(rtw.cutMvrLookups);  // (the leaf and position twins: their lookups, binds and buffer)
            if (mvrInstancing) {
                f.smvr = true;
                if (layoutTwin) {
                    f.smvrLayout = gameLayout;
                    f.smvrLayoutSet = true;
                    context->IASetInputLayout(layoutTwin);
                }
            } else {
                laps.lap(rtw.cutMvrSets);
                simqvfr::nvapi::set_two_views(context, true);
                laps.lap(rtw.cutNvOn);
            }
            D3D11_VIEWPORT two[3] = {cv[0], cv[0], cv[0]};
            two[1].TopLeftX = static_cast<float>(mvr_room_x());
            two[1].TopLeftY = 0;
            two[1].Width = static_cast<float>(pair_width());
            two[1].Height = static_cast<float>(focusH);
            two[2] = two[1];  // the same pair transform; each focus view clipped to its own rectangle by its scissor
            context->RSSetViewports(3, two);
            D3D11_RECT sc[3] = {
                {static_cast<LONG>(two[0].TopLeftX), static_cast<LONG>(two[0].TopLeftY),
                 static_cast<LONG>(two[0].TopLeftX + two[0].Width), static_cast<LONG>(two[0].TopLeftY + two[0].Height)}};
            mvr_focus_scissors(mvr_room_x(), sc + 1);
            context->RSSetScissorRects(3, sc);
            laps.lap(rtw.cutMvrSets);
            if (dumpNow) {
                static unsigned listed = 0;
                if (listed++ < 400) {
                    D3D11_PRIMITIVE_TOPOLOGY topo{};
                    context->IAGetPrimitiveTopology(&topo);
                    ComPtr<ID3D11RasterizerState> rs;
                    context->RSGetState(&rs);
                    D3D11_RASTERIZER_DESC rd{};
                    if (rs)
                        rs->GetDesc(&rd);
                    simqvfr::logf("acc api focus: MVR draw (dump frame): vs %p twin %p, %s, topology %d, instances %u, "
                                  "scissor %d, depth clip %d", static_cast<void*>(vs.Get()), static_cast<void*>(twin),
                                  gbRtCount >= 3 ? "base pass" : "prepass", static_cast<int>(topo), instances,
                                  rs ? rd.ScissorEnable : -1, rs ? rd.DepthClipEnable : -1);
                }
            }
            // (no depth bias here: this draw is the eye's too. The prepass draws drawn again for the focus views alone
            // are pushed back instead: receding_raster.)
            f.mvr = true;
            f.mvrVs = vs;
            f.active = true;
            ++mvrDraws;
            ++rtMvrDrawsFrame;
            ++cutDraws;
            ++cutFastDraws;
            if ((dumpNow || mvrIsolate) && gbRtCount >= 3) {  // the base pass's first target and depth: dumped after it
                ComPtr<ID3D11RenderTargetView> rt;
                ComPtr<ID3D11DepthStencilView> baseDs;
                context->OMGetRenderTargets(1, &rt, &baseDs);
                mvrBaseTarget.Reset();
                mvrDepthTarget.Reset();
                if (rt)
                    rt->GetResource(&mvrBaseTarget);
                if (baseDs)
                    baseDs->GetResource(&mvrDepthTarget);
            }
            return true;
        }
        if (!twin && !stages) {
            ++mvrNoTwin;
            note_no_twin(context, vs.Get());
        }
        laps.lap(rtw.cutMvrLookups);
    }
    sticky_flush(kStickyNotMvr);  // (acc_rt_mvr_sticky: the last MVR draw's state put back before this one's)
    context->RSSetViewports(gb.nVp, cv);
    if (gb.nSc) {
        const D3D11_RECT r = {static_cast<LONG>(cv[0].TopLeftX), static_cast<LONG>(cv[0].TopLeftY),
                              static_cast<LONG>(cv[0].TopLeftX + cv[0].Width), static_cast<LONG>(cv[0].TopLeftY + cv[0].Height)};
        context->RSSetScissorRects(1, &r);
    }
    laps.lap(rtw.cutRs);
    f.active = true;
    ++cutDraws;
    ++cutFastDraws;
    if (cutLogged < 3) {
        ++cutLogged;
        simqvfr::logf("acc api focus: the cut (bound state): %s drawn at %gx%g at %g,%g (the game's %gx%g at %g,%g)",
                      pair ? "a two-eye draw" : e == 0 ? "a left-eye draw" : "a right-eye draw", cv[0].Width, cv[0].Height,
                      cv[0].TopLeftX, cv[0].TopLeftY, vps[0].Width, vps[0].Height, vps[0].TopLeftX, vps[0].TopLeftY);
    }
    return true;
}

void restore_cut_bound(ID3D11DeviceContext* context) {
    FastCut& f = fastCut;
    if (!f.active)
        return;
    f.active = false;
    rt::Laps laps;
    for (int st = 0; st < 2; ++st) {
        const UINT lo = f.lo[st], hi = f.hi[st];
        if (lo >= hi)
            continue;
        if (st == 0)
            context1->VSSetConstantBuffers1(lo, hi - lo, &gb.cb[st][lo], &gb.first[st][lo], &gb.num[st][lo]);
        else
            context1->PSSetConstantBuffers1(lo, hi - lo, &gb.cb[st][lo], &gb.first[st][lo], &gb.num[st][lo]);
    }
    const bool sticky = f.mvr && f.mvrSticky;  // acc_rt_mvr_sticky: these left for the next MVR draw (MvrSticky)
    if (!sticky) {
        context->RSSetViewports(gb.nVp, gb.vp);
        if (gb.nSc)
            context->RSSetScissorRects(gb.nSc, gb.sc);
    }
    for (int i = 0; f.fogSrvSlots && i < GameBindings::kSrvs; ++i)
        if (f.fogSrvSlots & (1u << i))
            context1->PSSetShaderResources(static_cast<UINT>(i), 1, &gb.psSrv[i]);
    f.fogSrvSlots = 0;
    if (f.mvr) {
        if (f.smvr) {
            if (f.smvrLayoutSet)
                context->IASetInputLayout(f.smvrLayout.Get());
            f.smvr = false;
            f.smvrLayoutSet = false;
            f.smvrLayout.Reset();
        } else if (!sticky) {
            laps.lap(rtw.cutRestore);
            simqvfr::nvapi::set_two_views(context, false);
            laps.lap(rtw.cutNvOff);
        }
        if (!sticky) {
            context->VSSetShader(f.mvrVs.Get(), nullptr, 0);
            ID3D11Buffer* none = nullptr;
            context->VSSetConstantBuffers(13, 1, &none);
        }
        if (f.pos) {
            context->PSSetShader(f.posGamePs.Get(), nullptr, 0);
            ID3D11Buffer* old = f.posGameCb.Get();
            context->PSSetConstantBuffers(f.posSlot, 1, &old);
            f.pos = false;
            f.posGamePs.Reset();
            f.posGameCb.Reset();
        }
        if (f.leaf) {
            context->PSSetShader(f.leafPs.Get(), nullptr, 0);
            ID3D11Buffer* old = f.leafCb13.Get();
            context->PSSetConstantBuffers(f.leafSlot, 1, &old);
            f.leaf = false;
            f.leafPs.Reset();
            f.leafCb13.Reset();
        }
        if (f.mvrRsSet)
            context->RSSetState(f.mvrRs.Get());
        f.mvr = false;
        f.mvrSticky = false;
        f.mvrVs.Reset();
        f.mvrRsSet = false;
        f.mvrRs.Reset();
    }
    laps.lap(rtw.cutRestore);
}

// SMVR: a two-eye draw cut for its focus views is drawn with twice its instances (each the game's own, its view the
// instance's lowest bit); the game's call isn't passed on.
bool on_draw_replace(ID3D11DeviceContext* context, hooks::Entry entry, const hooks::DrawCall& call) {
    if (!fastCut.active || !fastCut.smvr)
        return false;
    if (entry == hooks::kDrawIndexedInstanced)
        context->DrawIndexedInstanced(call.count, call.instances * 2, call.start, call.baseVertex, call.startInstance);
    else if (entry == hooks::kDrawInstanced)
        context->DrawInstanced(call.count, call.instances * 2, call.start, call.startInstance);
    else
        return false;  // (not reached: two-eye draws are instanced)
    ++smvrDraws;
    ++rtMvrDrawsFrame;
    return true;
}

// The draws round 3 never observed (indirect, DrawAuto; acc_rt_mvr_sticky hooks them, its state put back before them)
void on_execute(ID3D11DeviceContext*, ID3D11CommandList*) {
    if (mvrSticky.active) {
        std::lock_guard guard(mutex);
        sticky_flush(kStickyOtherDraw);
    }
}
bool unobserved_draw(hooks::Entry e) {
    return e == hooks::kDrawIndexedInstancedIndirect || e == hooks::kDrawInstancedIndirect || e == hooks::kDrawAuto;
}
void on_draw_before(ID3D11DeviceContext* context, hooks::Entry entry, UINT count, UINT instances) {
    if (unobserved_draw(entry)) {
        if (mvrSticky.active) {
            std::lock_guard guard(mutex);
            sticky_flush(kStickyOtherDraw);
        }
        return;
    }
    if (periphery_dlaa_in_eval()) {
        if (mvrSticky.active) {
            std::lock_guard guard(mutex);
            sticky_flush(kStickyOtherDraw);
        }
        return;
    }
    const uint64_t h0 = rt::ticks();
    std::lock_guard guard(mutex);
    const uint64_t h1 = rt::ticks();
    rtw.hookLock += h1 - h0;
    ++rtw.hookDraws;
    drawCountNow = count;
    ++gameDrawsNow;
    ++rtDrawsFrame;
    if (instances >= 2)
        ++gamePairDrawsNow;
    ObserverClock cutClock(cutHookMs, h1);
    struct HookLap {  // "acc rt cut hooks besides:": this hook's time outside its pieces timed apart
        uint64_t t0;
        ~HookLap() { rtw.hookBefore += rt::ticks() - t0; }
    } hookLap{h1};
    const uint64_t n0 = rt::ticks();
    new_frame_if_needed();
    const uint64_t n1 = rt::ticks();
    rtw.hookNewFrame += n1 - n0;
    struct GpuLap {
        uint64_t t0;
        ~GpuLap() { rtw.hookGpu += rt::ticks() - t0; }
    };
    if (config.gpuGame && gpuTimer.sampling()) {
        GpuLap gpuLap{rt::ticks()};
        ID3D11RenderTargetView* rt = nullptr;
        ID3D11DepthStencilView* ds = nullptr;
        context->OMGetRenderTargets(1, &rt, &ds);
        D3D11_VIEWPORT v{};
        UINT one = 1;
        context->RSGetViewports(&one, &v);
        char t[96];
        std::snprintf(t, sizeof(t), "vp %gx%g at %g, %s", v.Width, v.Height, v.TopLeftX, cut_now() ? "cut on" : "no cut");
        begin_game_piece(context, kGpuGameDraw, std::string(t) + ", " + (rt ? target_label(rt) : "depth " + target_label(ds)));
        if (rt)
            rt->Release();
        if (ds)
            ds->Release();
    }
    if (trace_frame())
        cutNote = "cut no (off now)";
    if (!cut_now()) {
        sticky_flush(kStickyNotCut);
        return;
    }
    if (!cutLegacy && !trace_frame()) {  // (trace frames keep the per-draw path: its census notes)
        ObserverClock fastClock(cutFastMs);
        const uint64_t c0 = rt::ticks();
        if (!cut_draw_bound(context, instances))
            sticky_flush(kStickyNotCut);
        rtw.hookBefore -= rt::ticks() - c0;  // (the bound-state path: timed apart, rtw.cut*)
        return;
    }
    sticky_flush(kStickyLegacy);
    ObserverClock legacyClock(cutLegacyMs);
    ++cutLegacyDraws;
    UINT nVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    context->RSGetViewports(&nVp, vps);
    if (!nVp)
        return;
    int level = 0;
    int e = eye_of_viewport_level(vps[0], level);
    // A two-eye draw: instanced stereo over the pair's viewport (both eyes and UE's gap).
    const bool pair = e < 0 && instances >= 2 && instances % 2 == 0 && std::fabs(vps[0].TopLeftX) < 0.5f &&
                      std::fabs(vps[0].TopLeftY) < 0.5f && eyes[1].valid &&
                      std::fabs(vps[0].Width - (eyes[1].eyeRectMin[0] + eyes[1].eyeSize[0])) < 0.5f &&
                      std::fabs(vps[0].Height - eyes[0].eyeSize[1]) < 0.5f;
    if ((e >= 0 || pair) && !cut_for(pair ? -1 : e)) {
        if (trace_frame())
            cutNote = "cut no (that eye's DLSS ran)";
        return;
    }
    if (e < 0 && !pair) {
        if (trace_frame()) {
            char t[120];
            std::snprintf(t, sizeof(t), "cut no (viewport %g,%g %gx%g, %u of them, not an eye's)", vps[0].TopLeftX,
                          vps[0].TopLeftY, vps[0].Width, vps[0].Height, nVp);
            cutNote = t;
        }
        return;
    }
    CutSaved& c = cutSaved;
    c = CutSaved{};
    context1->VSGetConstantBuffers1(0, kSlots, c.vs, c.vsFirst, c.vsNum);
    context1->PSGetConstantBuffers1(0, kSlots, c.ps, c.psFirst, c.psNum);
    c.nVp = nVp;
    std::memcpy(c.vp, vps, sizeof(D3D11_VIEWPORT) * nVp);
    c.nSc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&c.nSc, c.sc);
    if (!pair)
        note_last_output(context, false);
    else
        cutReadsLastOutput = false;
    enter_cut();
    mapEye = -1;
    build_value_map();
    ID3D11Buffer* vsC[kSlots];
    ID3D11Buffer* psC[kSlots];
    if (pair) {  // the eye Views alone (the two-eye draws read nothing else of the eyes')
        for (int i = 0; i < kSlots; ++i) {
            ID3D11Buffer* tv = c.vs[i] ? twin_view(c.vs[i]) : nullptr;
            vsC[i] = tv ? tv : c.vs[i];
            ID3D11Buffer* tp = c.ps[i] ? twin_view(c.ps[i]) : nullptr;
            psC[i] = tp ? tp : c.ps[i];
        }
    } else {
        focus_cbs(c.vs, vsC, e);
        focus_cbs(c.ps, psC, e);
    }
    D3D11_VIEWPORT cv[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    for (UINT i = 0; i < nVp; ++i)
        cv[i] = cut_viewport(vps[i], pair ? -1 : e, level);
    leave_cut();
    context1->VSSetConstantBuffers1(0, kSlots, vsC, c.vsFirst, c.vsNum);
    context1->PSSetConstantBuffers1(0, kSlots, psC, c.psFirst, c.psNum);
    context->RSSetViewports(nVp, cv);
    if (cutFogOn && !fogVolumes.empty()) {  // the fog's volumes the pixel shaders read: the cut's own
        context->PSGetShaderResources(0, 32, c.srv);
        ID3D11ShaderResourceView* sw[32];
        bool any = false;
        for (int i = 0; i < 32; ++i) {
            sw[i] = c.srv[i];
            if (ID3D11ShaderResourceView* t = cut_fog_srv(c.srv[i])) {
                sw[i] = t;
                any = true;
            }
        }
        if (any) {
            context->PSSetShaderResources(0, 32, sw);
            c.srvSwapped = true;
        } else {
            release_all(reinterpret_cast<ID3D11View* const*>(c.srv), 32);
            std::fill(std::begin(c.srv), std::end(c.srv), nullptr);
        }
    }
    if (c.nSc) {  // the scissor: the cut viewport's rectangle (UE's scissors follow its viewports)
        D3D11_RECT r = {static_cast<LONG>(cv[0].TopLeftX), static_cast<LONG>(cv[0].TopLeftY),
                        static_cast<LONG>(cv[0].TopLeftX + cv[0].Width), static_cast<LONG>(cv[0].TopLeftY + cv[0].Height)};
        context->RSSetScissorRects(1, &r);
    }
    c.active = true;
    ++cutDraws;
    if (trace_frame()) {
        char t[160];
        std::snprintf(t, sizeof(t), "cut %s level %d -> %g,%g %gx%g (%u viewports)", pair ? "pair" : e == 0 ? "eye 0" : "eye 1",
                      level, cv[0].TopLeftX, cv[0].TopLeftY, cv[0].Width, cv[0].Height, nVp);
        cutNote = t;
        if (cutReadsLastOutput)
            cutNote += "; reads last frame's DLSS output at" + cutOutputSlots;
    }
    if (cutLogged < 3) {
        ++cutLogged;
        simqvfr::logf("acc api focus: the cut: %s drawn at %gx%g at %g,%g (the game's %gx%g at %g,%g)",
                      pair ? "a two-eye draw" : e == 0 ? "a left-eye draw" : "a right-eye draw", cv[0].Width, cv[0].Height,
                      cv[0].TopLeftX, cv[0].TopLeftY, vps[0].Width, vps[0].Height, vps[0].TopLeftX, vps[0].TopLeftY);
    }
}

void restore_cut(ID3D11DeviceContext* context) {
    CutSaved& c = cutSaved;
    if (!c.active)
        return;
    c.active = false;
    if (c.compute) {
        context1->CSSetConstantBuffers1(0, kSlots, c.cs, c.csFirst, c.csNum);
        release_buffers(c.cs, kSlots);
        if (c.uavSwapped) {
            const UINT keep[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
            context1->CSSetUnorderedAccessViews(0, 8, c.uav, keep);
            release_all(reinterpret_cast<ID3D11View* const*>(c.uav), 8);
        }
        if (c.srvSwapped) {
            context1->CSSetShaderResources(0, 32, c.srv);
            release_all(reinterpret_cast<ID3D11View* const*>(c.srv), 32);
        }
        c.uavSwapped = c.srvSwapped = false;
        return;
    }
    context1->VSSetConstantBuffers1(0, kSlots, c.vs, c.vsFirst, c.vsNum);
    context1->PSSetConstantBuffers1(0, kSlots, c.ps, c.psFirst, c.psNum);
    context->RSSetViewports(c.nVp, c.vp);
    if (c.nSc)
        context->RSSetScissorRects(c.nSc, c.sc);
    if (c.srvSwapped) {
        context->PSSetShaderResources(0, 32, c.srv);
        release_all(reinterpret_cast<ID3D11View* const*>(c.srv), 32);
        c.srvSwapped = false;
    }
    release_buffers(c.vs, kSlots);
    release_buffers(c.ps, kSlots);
}

void on_draw_after_cut(ID3D11DeviceContext* context, hooks::Entry entry, UINT, UINT, UINT) {
    if (unobserved_draw(entry))
        return;  // (round 3 never saw these: acc_rt_mvr_sticky's hook only)
    if (gamePieceOpen) {
        std::lock_guard guard(mutex);
        end_game_piece(context);
    }
    if (!cutSaved.active && !fastCut.active)
        return;
    const uint64_t h0 = rt::ticks();
    std::lock_guard guard(mutex);
    const uint64_t h1 = rt::ticks();
    rtw.hookAfterLock += h1 - h0;
    ++rtw.hookAfters;
    ObserverClock cutClock(cutHookMs);
    if (fastCut.active) {
        ObserverClock fastClock(cutFastMs);
        restore_cut_bound(context);
        rtw.hookAfter += rt::ticks() - h1;
        return;
    }
    ObserverClock legacyClock(cutLegacyMs);
    restore_cut(context);
}

// A compute pass of an eye (it binds that eye's View): its parameters the cut's, and its groups (when they cover the
// eye's pixels in groups of 4 to 32) cut to the cut's share, one more each way.
bool cutVolume = false;  // the dispatch being cut writes a 3D volume (the fog)
unsigned long long cutFogDispatches = 0;
unsigned cutFogLogged = 0;
bool on_dispatch_cut(ID3D11DeviceContext* context, UINT x, UINT y, UINT z) {
    if (periphery_dlaa_in_eval())
        return false;
    const uint64_t d0 = rt::ticks();
    std::lock_guard guard(mutex);
    struct DispatchLap {  // "acc rt cut hooks besides:" (the dispatches' cut hooks)
        uint64_t t0;
        ~DispatchLap() { rtw.hookDispatch += rt::ticks() - t0; }
    } dispatchLap{d0};
    ObserverClock cutClock(cutHookMs, rt::ticks());
    if (config.gpuGame && gpuTimer.sampling()) {
        char t[64];
        std::snprintf(t, sizeof(t), "%ux%ux%u groups, %s", x, y, z, cut_now() ? "cut on" : "no cut");
        begin_game_piece(context, kGpuGameDispatch, t);
    }
    if (!cut_now())
        return false;
    rt::Laps dl;  // "acc rt dispatch cut:" the hook's pieces
    ++rtw.dspCount;
    // [experiment] acc_rt_dispatch_cut: the compute stage's views read once (held here), handed on to the HZB's eye and
    // the fog's swap (round 4 read the UAVs up to three times and the views twice a dispatch)
    const bool lean = rt_dispatch_cut();
    if (lean)
        phase5_use(1);
    struct CsViews {
        ID3D11UnorderedAccessView* uav[8] = {};
        ID3D11ShaderResourceView* srv[32] = {};
        bool uavHeld = false, srvHeld = false;
        ~CsViews() {
            if (uavHeld)
                release_all(reinterpret_cast<ID3D11View* const*>(uav), 8);
            if (srvHeld)
                release_all(reinterpret_cast<ID3D11View* const*>(srv), 32);
        }
    } cv;
    cutVolume = false;
    {
        // UE's volumetric fog (froxel volumes, 3D UAVs) is left as ACC issued it: its grid covers the eye's frustum,
        // which the cut keeps, and the cut eye reads that whole grid. Cut, the grid was rewritten to the cut's share
        // and only part of it computed, while the read still spanned all of it: the cells never computed read as zero,
        // an exactly black band at the predicted place in two runs (2026-11-25 root-cause analysis of the cut traces).
        ID3D11UnorderedAccessView* own[8] = {};
        ID3D11UnorderedAccessView** uavs = lean ? cv.uav : own;
        context->CSGetUnorderedAccessViews(0, 8, uavs);
        cv.uavHeld = lean;
        bool volume = false;
        for (int i = 0; i < 8; ++i)
            if (ID3D11UnorderedAccessView* u = uavs[i]) {
                D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
                u->GetDesc(&d);
                volume = volume || d.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE3D;
            }
        if (!lean)
            release_all(reinterpret_cast<ID3D11View* const*>(own), 8);
        if (volume && !cutFogOn) {
            if (trace_frame())
                census.text += "    > cut no (a 3D volume: the fog, left whole)\n";
            return false;
        }
        cutVolume = volume;
    }
    CutSaved& c = cutSaved;
    c = CutSaved{};
    context1->CSGetConstantBuffers1(0, kSlots, c.cs, c.csFirst, c.csNum);
    int e = -1;
    for (ID3D11Buffer* b : c.cs) {
        const auto sh = b ? shadows.find(b) : shadows.end();
        if (sh != shadows.end() && shadow_view(sh->second)) {
            const float* size = vec(sh->second.floats, fv::kViewSizeAndInvSize);
            const int ve = eye_of(sh->second.floats);
            if (std::fabs(size[0] - eyes[ve].eyeSize[0]) < 0.5f && std::fabs(size[1] - eyes[ve].eyeSize[1]) < 0.5f) {
                e = ve;
                break;
            }
        }
    }
    if (e < 0 && lean) {  // (acc_rt_dispatch_cut: the views read above, and the shader views once)
        if (!cv.srvHeld) {
            context->CSGetShaderResources(0, 32, cv.srv);
            cv.srvHeld = true;
        }
        e = hzb_eye(c.cs, cv.srv, 32, cv.uav, 8);
        if (e >= 0 && trace_frame())
            census.text += "    > an HZB build of eye " + std::to_string(e) + "\n";
    } else if (e < 0) {  // UE's HZB builds bind no View: the eye from what they read and their parameters (hzb_eye)
        ID3D11ShaderResourceView* srvs[32] = {};
        ID3D11UnorderedAccessView* uavs[8] = {};
        context->CSGetShaderResources(0, 32, srvs);
        context->CSGetUnorderedAccessViews(0, 8, uavs);
        e = hzb_eye(c.cs, srvs, 32, uavs, 8);
        release_all(reinterpret_cast<ID3D11View* const*>(srvs), 32);
        release_all(reinterpret_cast<ID3D11View* const*>(uavs), 8);
        if (e >= 0 && trace_frame())
            census.text += "    > an HZB build of eye " + std::to_string(e) + "\n";
    }
    if (e < 0 && static_cast<uint64_t>(x) * y >= 100000) {  // a large dispatch the cut can't place (which pass is it?)
        static std::vector<uint64_t> seen;
        const uint64_t key = (static_cast<uint64_t>(x) << 32) | (static_cast<uint64_t>(y) << 12) | z;
        if (seen.size() < 8 && std::find(seen.begin(), seen.end(), key) == seen.end()) {
            seen.push_back(key);
            std::string what;
            ID3D11UnorderedAccessView* uavs[8] = {};
            ID3D11ShaderResourceView* srvs[16] = {};
            context->CSGetUnorderedAccessViews(0, 8, uavs);
            context->CSGetShaderResources(0, 16, srvs);
            for (int i = 0; i < 8; ++i)
                if (uavs[i])
                    what += " u" + std::to_string(i) + ":" + target_label(uavs[i]);
            for (int i = 0; i < 16; ++i)
                if (srvs[i])
                    what += " t" + std::to_string(i) + ":" + target_label(srvs[i]);
            for (int i = 0; i < kSlots; ++i)
                if (c.cs[i])
                    what += " cb" + std::to_string(i) + ":" + std::to_string(buffer_bytes(c.cs[i])) + "B";
            release_all(reinterpret_cast<ID3D11View* const*>(uavs), 8);
            release_all(reinterpret_cast<ID3D11View* const*>(srvs), 16);
            simqvfr::logf("acc api focus: the cut: a dispatch %ux%ux%u with no eye's View (not cut):%s", x, y, z, what.c_str());
        }
    }
    if (e < 0 || !cut_for(e)) {
        release_buffers(c.cs, kSlots);
        if (trace_frame())
            census.text += e < 0 ? "    > cut no (no eye-size View bound)\n" : "    > cut no (that eye's DLSS ran)\n";
        return false;
    }
    dl.lap(rtw.dspRead);
    note_last_output(context, true);
    dl.lap(rtw.dspLastOut);
    // The fog's volumes (written or read): the cut's own, before the value map (its grid pairs come from them)
    ID3D11UnorderedAccessView* fogUav[8] = {};
    ID3D11ShaderResourceView* fogSrv[32] = {};
    bool anyUav = false, anySrv = false;
    if (cutFogOn && !fogVolumes.empty()) {
        if (lean) {  // (acc_rt_dispatch_cut: the views read above handed over, c holds them from here)
            std::copy(std::begin(cv.uav), std::end(cv.uav), c.uav);
            cv.uavHeld = false;
            if (cv.srvHeld)
                std::copy(std::begin(cv.srv), std::end(cv.srv), c.srv);
            else
                context->CSGetShaderResources(0, 32, c.srv);
            cv.srvHeld = false;
        } else {
            context->CSGetUnorderedAccessViews(0, 8, c.uav);
            context->CSGetShaderResources(0, 32, c.srv);
        }
        for (int i = 0; i < 8; ++i) {
            fogUav[i] = c.uav[i];
            if (ID3D11UnorderedAccessView* t = cut_fog_uav(c.uav[i])) {
                fogUav[i] = t;
                anyUav = true;
            }
        }
        // (acc_rt_dispatch_cut with acc_rt_srv_exact: only a view on a fog volume asked for its twin: srv_is_fog's held
        // answer, the very test cut_fog_srv makes through view_resource)
        const bool known = lean && rtSrvExactOn;
        for (int i = 0; i < 32; ++i) {
            fogSrv[i] = c.srv[i];
            if (known && (!c.srv[i] || !srv_is_fog(c.srv[i])))
                continue;
            if (ID3D11ShaderResourceView* t = cut_fog_srv(c.srv[i])) {
                fogSrv[i] = t;
                anySrv = true;
            }
        }
        if (known && rt_check_now(6)) {  // acc_rt_check: the swap the old way (every view asked)
            int differ = -1;
            for (int i = 0; i < 32 && differ < 0; ++i) {
                ID3D11ShaderResourceView* t = cut_fog_srv(c.srv[i]);
                if ((t ? t : c.srv[i]) != fogSrv[i])
                    differ = i;
            }
            char what[120];
            std::snprintf(what, sizeof(what), "dispatch_cut: the fog's view swap, slot %d differs from the old way's", differ);
            rtCheckRound5.note(differ < 0, what);
        }
    }
    dl.lap(rtw.dspFog);
    if (cutVolume && !anyUav) {  // a 3D volume that isn't one of the fog's known ones: left whole as before
        release_all(reinterpret_cast<ID3D11View* const*>(c.uav), 8);
        release_all(reinterpret_cast<ID3D11View* const*>(c.srv), 32);
        release_buffers(c.cs, kSlots);
        c = CutSaved{};
        if (trace_frame())
            census.text += "    > cut no (a 3D volume not among the fog's: left whole)\n";
        return false;
    }
    enter_cut();
    mapEye = -1;
    build_value_map();
    dl.lap(rtw.dspMap);
    ID3D11Buffer* csC[kSlots];
    {
        const uint64_t calls = rtw.cbCalls, scans = rtw.cbByPath[kCbPathLayout] + rtw.cbByPath[kCbPathFull],
                       ups = rtw.uploads + rtw.reuses, bytes = rtw.hashBytes;
        focus_cbs(c.cs, csC, e);
        rtw.dspCbCalls += rtw.cbCalls - calls;
        rtw.dspCbScans += rtw.cbByPath[kCbPathLayout] + rtw.cbByPath[kCbPathFull] - scans;
        rtw.dspCbUploads += rtw.uploads + rtw.reuses - ups;
        rtw.dspCbBytes += rtw.hashBytes - bytes;
    }
    dl.lap(rtw.dspCbs);
    leave_cut();
    context1->CSSetConstantBuffers1(0, kSlots, csC, c.csFirst, c.csNum);
    if (anyUav) {
        const UINT keep[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
        context1->CSSetUnorderedAccessViews(0, 8, fogUav, keep);
        c.uavSwapped = true;
    }
    if (anySrv) {
        context1->CSSetShaderResources(0, 32, fogSrv);
        c.srvSwapped = true;
    }
    rtw.dspFogSwaps += (anyUav ? 1 : 0) + (anySrv ? 1 : 0);
    if (!c.uavSwapped)
        release_all(reinterpret_cast<ID3D11View* const*>(c.uav), 8), std::fill(std::begin(c.uav), std::end(c.uav), nullptr);
    if (!c.srvSwapped)
        release_all(reinterpret_cast<ID3D11View* const*>(c.srv), 32), std::fill(std::begin(c.srv), std::end(c.srv), nullptr);
    c.compute = true;
    c.active = true;
    if (cutVolume) {  // the fog's own dispatch: its groups over the cut's grid (each its tile of froxels)
        UINT gx = x, gy = y;
        if (fogGrid[0] && cutFogGrid[0] && x && y) {
            const UINT tx = std::max<UINT>(1, static_cast<UINT>(std::lround(static_cast<double>(fogGrid[0]) / x)));
            const UINT ty = std::max<UINT>(1, static_cast<UINT>(std::lround(static_cast<double>(fogGrid[1]) / y)));
            gx = std::min(x, (cutFogGrid[0] + tx - 1) / tx);
            gy = std::min(y, (cutFogGrid[1] + ty - 1) / ty);
        }
        ++cutDispatches;
        ++cutFogDispatches;
        if (trace_frame()) {
            char t[120];
            std::snprintf(t, sizeof(t), "    > cut eye %d (fog): groups %ux%ux%u -> %ux%ux%u\n", e, x, y, z, gx, gy, z);
            census.text += t;
        }
        if (cutFogLogged < 4) {
            ++cutFogLogged;
            simqvfr::logf("acc api focus: the cut: eye %d's fog dispatch %ux%ux%u drawn at %ux%ux%u over the cut's %ux%u grid "
                          "(ACC's %ux%u)", e, x, y, z, gx, gy, z, cutFogGrid[0], cutFogGrid[1], fogGrid[0], fogGrid[1]);
        }
        dl.lap(rtw.dspSets);
        context->Dispatch(gx, gy, z);
        dl.lap(rtw.dspDispatch);
        ++rtw.dspCut;
        return true;
    }
    // Groups over the eye's pixels (or its half, quarter: UE's lower levels) in tiles of 4 to 64 a side, each axis its
    // own (the exposure histogram: 13x20 groups of 64x32 over the half-size eye, 2026-11-24 17:08 census): cut to the
    // cut's share, one more each way.
    UINT gx = x, gy = y;
    const bool tiles64 = z == 1;  // (UE's fog volumes, 3D dispatches over 64-pixel tiles, keep their own rule)
    for (const UINT g : {4u, 8u, 16u, 32u}) {  // the rule before 2026-11-24 17:08, every dispatch
        const double ew = eyes[e].eyeSize[0], eh = eyes[e].eyeSize[1];
        if (x == static_cast<UINT>(std::ceil(ew / g)) && y == static_cast<UINT>(std::ceil(eh / g))) {
            gx = std::min(x, static_cast<UINT>(std::ceil(cutW / static_cast<double>(g))) + 1);
            gy = std::min(y, static_cast<UINT>(std::ceil(cutH / static_cast<double>(g))) + 1);
            break;
        }
    }
    for (int level = 0; level <= 2 && tiles64 && gx == x && gy == y; ++level) {
        const double ew = halved(eyes[e].eyeSize[0], level), eh = halved(eyes[e].eyeSize[1], level);
        const double cw = halved(cutW, level), ch = halved(cutH, level);
        UINT tx = 0, ty = 0;
        for (const UINT g : {4u, 8u, 16u, 32u, 64u}) {
            if (!tx && x == static_cast<UINT>(std::ceil(ew / g)))
                tx = g;
            if (!ty && y == static_cast<UINT>(std::ceil(eh / g)))
                ty = g;
        }
        if (tx && ty && x > 1 && y > 1) {
            gx = std::min(x, static_cast<UINT>(std::ceil(cw / tx)) + 1);
            gy = std::min(y, static_cast<UINT>(std::ceil(ch / ty)) + 1);
        }
    }
    ++cutDispatches;
    if (trace_frame()) {
        char t[120];
        std::snprintf(t, sizeof(t), "    > cut eye %d: groups %ux%ux%u -> %ux%ux%u%s%s\n", e, x, y, z, gx, gy, z,
                      cutReadsLastOutput ? "; reads last frame's DLSS output at" : "",
                      cutReadsLastOutput ? cutOutputSlots.c_str() : "");
        census.text += t;
    }
    dl.lap(rtw.dspSets);
    context->Dispatch(gx, gy, z);
    dl.lap(rtw.dspDispatch);
    ++rtw.dspCut;
    return true;
}

void on_dispatch_after_cut(ID3D11DeviceContext* context) {
    if (gamePieceOpen) {
        std::lock_guard guard(mutex);
        end_game_piece(context);
    }
    if (cutSaved.active) {
        std::lock_guard guard(mutex);
        const uint64_t r0 = rt::ticks();
        const bool compute = cutSaved.compute;
        restore_cut(context);
        if (compute) {
            rtw.dspRestore += rt::ticks() - r0;
            ++rtw.dspRestores;
        }
    }
    if (pendingFilter.active) {  // ACC's filter has written its output: the focus views' from it now
        std::lock_guard guard(mutex);
        PendingFilter pf = std::move(pendingFilter);
        pendingFilter = PendingFilter{};
        ID3D11UnorderedAccessView* g[8] = {}, * t[8] = {};
        for (int i = 0; i < 8; ++i) {
            g[i] = pf.game[i].Get();
            t[i] = pf.twin[i].Get();
        }
        if (resample_traced_compute(pf.e, g, t, 8, pf.unfiltered.Get())) {
            for (int i = 0; i < 8; ++i) {
                note_stage_target(g[i], t[i], "compute", pf.x, pf.y);
                dump_pass(pf.e, g[i], t[i], "resample", pf.x, pf.y);
            }
        } else if (pendingFilterFailed++ < 4) {
            simqvfr::logf("acc api focus: eye %d: the reflections' filter output not resampled after ACC's dispatch (the "
                          "focus view keeps its last)", pf.e);
        }
    }
}

bool unobserved_draw(hooks::Entry e);
void on_draw_call(ID3D11DeviceContext* context, const hooks::DrawCall& call) {
    if (unobserved_draw(call.entry))
        return;  // (round 3 never saw these: acc_rt_mvr_sticky's hook only)
    if (periphery_dlaa_in_eval())
        return;  // NGX's own calls inside ACC's DLSS
    std::lock_guard guard(mutex);
    ObserverClock clock(windowObserverMs);
    renderThread = GetCurrentThreadId();
    new_frame_if_needed();
    if (focus_trace::on)
        focus_trace::pass_begin(context, false, call.count, call.instances, 0, static_cast<int>(call.entry));
    simqvfr::gpu_marks::mark(context, "before game draw", ++marksDraws);
    room_post_geometry();
    const bool thisMvr = drawWasMvr;
    drawWasMvr = false;
    const bool pairPassDraw = call.instances >= 2 && gbDsv && (gbRtCount == 0 || gbRtCount >= 3);
    if (mvrActive && !pairPassDraw)
        room_to_twins();  // MVR's passes are over (for now): the focus views' work reads the twins from here
    if (thisMvr && dumpNow && !mvrInstancing) {  // (the probes are NVAPI's)
        mvr_probe(context, call);
        ComPtr<ID3D11VertexShader> gvs;
        context->VSGetShader(&gvs, nullptr, nullptr);
        if (gvs)
            mvr_pixel_probe(context, call, gvs.Get());
    }
    if (thisMvr) {  // drawn with its focus views: no redraw; the frame's bookkeeping as a redraw would have kept it
        const bool base = gbRtCount >= 3;
        ++(base ? fs.base : fs.prepass);
        ++(base ? totals.baseReissued : totals.reissued);
        if (focus_trace::on) {
            focus_trace::role(base ? "base(mvr)" : "prepass(mvr)");
            if (base) {
                ID3D11RenderTargetView* all[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
                context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, all, nullptr);
                focus_trace::base_targets(all, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
                release_all(reinterpret_cast<ID3D11View* const*>(all), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
            }
        }
        static uint64_t booked[2] = {~0ull, ~0ull};
        if (booked[base ? 1 : 0] != fs.frame) {
            booked[base ? 1 : 0] = fs.frame;
            ID3D11RenderTargetView* rt[1] = {};
            ID3D11DepthStencilView* ds = nullptr;
            context->OMGetRenderTargets(1, rt, &ds);
            if (ds) {
                ComPtr<ID3D11Resource> hold;
                if (ID3D11Texture2D* d = texture_of(ds, hold)) {
                    twin_dsv(ds);  // its twin made (the room is copied into it)
                    eyeDepth = d;
                    twinDepth = twinTextures[d].texture;
                }
                ds->Release();
            }
            if (rt[0]) {
                if (base && !frameScene)
                    rt[0]->GetResource(&frameScene);
                if (base && config.dlaa && !frameColourTwin && twin_rtv(rt[0])) {
                    ComPtr<ID3D11Resource> hold;
                    if (ID3D11Texture2D* t = texture_of(rt[0], hold))
                        if (const auto it = twinTextures.find(t); it != twinTextures.end())
                            frameColourTwin = it->second.texture;
                }
                rt[0]->Release();
            }
        }
        return;
    }
    if (mvrIsolate && !mvrDumped && call.instances < 2 && fs.base > 0 && eyeDepth)
        mvr_isolate_dump();
    if (dumpNow && mvrBaseTarget && !mvrDumped && call.instances < 2 && fs.base > 0) {
        mvrDumped = true;
        flush_batch(4);
        ComPtr<ID3D11Texture2D> t;
        if (SUCCEEDED(mvrBaseTarget.As(&t))) {
            dump_texture(t.Get(), "mvr-base0-game");
            if (ID3D11Texture2D* tw = twin_texture(mvrBaseTarget.Get()))
                dump_texture(tw, "mvr-base0-twin");
        }
        simqvfr::logf("acc api focus: MVR dump: the base pass's first target with the room (x %d, focus pair %dx%d) and its "
                      "twin", mvr_room_x(), pair_width(), focusH);
    }
    if (fs.abOff)
        return;
    copy_dlaa_into_outputs(context);  // after ACC's DLSS for the right eye
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
    int rtCount = 0, rtTop = 0;
    for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (rtvs[i]) {
            ++rtCount;
            rtTop = i + 1;
        }
    const auto done = [&] {
        release_all(reinterpret_cast<ID3D11View* const*>(rtvs), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
        if (dsv)
            dsv->Release();
    };
    const bool pair = pc::is_pair(call.instances, call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced);
    if (!pair || trace_frame()) {  // the census: the per-eye work (the two-eye draws are understood; all in the cut's trace)
        static const char* kinds[] = {"DI", "D", "DII", "DI_"};
        const int k = call.entry == hooks::kDrawIndexed ? 0 : call.entry == hooks::kDraw ? 1
                      : call.entry == hooks::kDrawIndexedInstanced ? 2 : 3;
        census_record(context, kinds[k], call.count, call.instances, call.start, false);
    }
    ComPtr<ID3D11Resource> dsvRes;
    ID3D11Texture2D* depthTex = texture_of(dsv, dsvRes);
    const bool onEyeDepth = depthTex && eyeDepth && depthTex == eyeDepth.Get();
    // Gates. The depth gate at the base pass's first draw (3+ targets on the eye depth) once a real share of the frame's
    // prepass was drawn again (a stray two-eye depth draw before UE's clear made the first build gate too early,
    // 2026-11-15 08:30); the GBuffer gate at the first other draw once the base pass was.
    if (dumpNow && poseCheckFrame != fs.frame && rtCount >= 3 && onEyeDepth &&
        fs.prepass >= std::max<uint64_t>(4, previousPrepass / 2)) {
        poseCheckFrame = fs.frame;
        dump_pose_check();
    }
    if (fs.gateDue && !fs.depthDone && rtCount >= 3 && onEyeDepth &&
        fs.prepass >= std::max<uint64_t>(4, previousPrepass / 2)) {  // 4: ACC's garage has 7-9 prepass draws (13:18)
        fs.depthDone = true;
        fs.depthCounted = depth_gate();
    }
    if (fs.gateDue && fs.depthCounted && !fs.gbufferDone && config.base &&
        fs.base >= std::max<uint64_t>(4, previousBase / 2) && !(pair && rtCount >= 3 && onEyeDepth)) {
        fs.gbufferDone = true;
        gbuffer_gate();
    }
    // After the base pass (acc_api_focus_after): the velocity pass (one R16G16 target) and translucency (one or two
    // targets: scene colour, ACC's separate translucency). Translucency blends over lit scene colour, which the focus
    // twins hold only once the per-eye lighting passes are drawn again: drawn now, not gated yet.
    DXGI_FORMAT rt0Format = DXGI_FORMAT_UNKNOWN;
    if (rtvs[0]) {
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rtvs[0]->GetDesc(&rd);
        rt0Format = rd.Format;
    }
    pc::PairFacts pairFacts;
    pairFacts.instances = call.instances;
    pairFacts.instancedEntry = call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced;
    pairFacts.rtCount = rtCount;
    pairFacts.dsv = dsv != nullptr;
    pairFacts.rt0 = rtvs[0] != nullptr;
    pairFacts.rt0Format = static_cast<int>(rt0Format);
    pairFacts.base = config.base;
    pairFacts.after = config.after;
    const pc::PairRoles pairRoles = pc::pair_roles(pairFacts, focus_trace::on);
    const bool velocityDraw = pairRoles.velocity;
    const bool translucentDraw = pairRoles.translucent;
    if (fs.gateDue && fs.depthCounted && !fs.velocityDone && !velocityDraw &&
        fs.velocity >= std::max<uint64_t>(4, previousVelocity / 2)) {
        fs.velocityDone = true;
        velocity_gate();
    }
    const bool prepassDraw = pairRoles.prepass;
    const bool baseDraw = pairRoles.base;
    if (focus_trace::on) {
        focus_trace::near_miss("velocity", pairRoles.velocityVerdict);
        focus_trace::role(prepassDraw ? "prepass" : baseDraw ? "base" : velocityDraw ? "velocity" : translucentDraw ? "translucent" : "");
    }
    if (config.shaders && (prepassDraw || baseDraw || velocityDraw || translucentDraw))
        mvr_census_draw(context, prepassDraw ? 0 : baseDraw ? 1 : velocityDraw ? 2 : 3);
    if (fs.gateDue && !fs.lightDone)
        light_gate_if_due(rtvs[0]);
    if (config.dlaa && !pair && fs.base > 0 && fs.eyeDraws + fs.eyeDispatches >= 2) {
        if (focus_trace::on && !fs.dlaaDone) {
            focus_trace::tallest(rtvs[0]);
            if (past_scene(rtvs[0]))
                focus_trace::scene_end(scene_end_rule(rtvs[0]));
        }
        if (!fs.dlaaDone && past_scene(rtvs[0]))
            run_focus_dlaa(context);
        if (fs.gateDue && fs.dlaaDone && rtCount == 1 && !dsv && !(fs.dlaaGated[0] && fs.dlaaGated[1])) {
            D3D11_VIEWPORT gvp{};
            UINT one = 1;
            context->RSGetViewports(&one, &gvp);
            if (one)
                dlaa_gate(context, gvp, rtvs[0]);
        }
        if (config.tone && fs.dlaaDone && rtCount == 1 && !dsv && rtvs[0] && !(fs.toneDone[0] && fs.toneDone[1])) {
            D3D11_VIEWPORT gvp{};
            UINT one = 1;
            context->RSGetViewports(&one, &gvp);
            D3D11_TEXTURE2D_DESC target{};
            const int e = one ? output_pass_eye(gvp, rtvs[0], target) : -1;
            // acc_tone_single_claim: the eye's focus final image already made this frame by its eye-size tone pass (FSR:
            // tone-mapped at the render size, then upscaled and sharpened; this output-size pass is the sharpen, drawn
            // again it laid FSR's sharpen over the focus view's untone-mapped colour)
            const bool madeAlready = e >= 0 && fixToneSingle.load(std::memory_order_relaxed) && toneMade[e] == fs.frame;
            if (madeAlready && !fs.toneDone[e]) {
                fs.toneDone[e] = true;
                static unsigned afterLogged = 0;
                if (afterLogged++ < 2)
                    simqvfr::logf("acc api focus: eye %d: an output-size pass after the eye's own tone pass (FSR's sharpen) "
                                  "left as the game draws it: the focus view's final image is the tone pass's", e);
            } else if (e >= 0 && !fs.toneDone[e] && eyes[e].valid) {
                fs.toneDone[e] = true;
                focus_trace::role("tone");
                toneRectangleNow = -1;
                reissue_tone(context, call, e, gvp, rtvs[0]);
                if (focus_trace::on)  // (its DrawRectangle: matched, not, or not reached)
                    focus_trace::tone_claim("output", e, &gvp, rtvs[0], toneRectangleNow);
            }
        }
    }
    if (!pair && acc_dlss_now() && rtTop == 1 && !dsv && rtvs[0] && (fs.frame % 300 == 7 || toneProbeLogs < 6)) {
        // Diagnostics (the right focus view not updated on track, 2026-11-24 12:09): every one-target pass after ACC's
        // DLSS with a 3D texture bound (tone mapping candidates), and what the redraw makes of it.
        ID3D11ShaderResourceView* probeSrvs[kSrvSlots] = {};
        context->PSGetShaderResources(0, kSrvSlots, probeSrvs);
        bool volume = false;
        for (ID3D11ShaderResourceView* v : probeSrvs)
            if (v) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                v->GetDesc(&sd);
                volume = volume || sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE3D;
                v->Release();
            }
        if (volume) {
            ++toneProbeLogs;
            D3D11_VIEWPORT pvp{};
            UINT one = 1;
            context->RSGetViewports(&one, &pvp);
            int lvl = 0;
            const int pe = one ? eye_of_viewport_level(pvp, lvl) : -1;
            ComPtr<ID3D11Resource> hold;
            D3D11_TEXTURE2D_DESC td{};
            if (ID3D11Texture2D* t = texture_of(rtvs[0], hold))
                t->GetDesc(&td);
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rtvs[0]->GetDesc(&rd);
            simqvfr::logf("acc api focus: tone probe frame %llu: a pass after ACC's DLSS at %.0f,%.0f %.0fx%.0f into %ux%u "
                          "(format %d, view %d): eye %d level %d, target twin %s, eyes valid %d %d, eye sizes %.0fx%.0f at %.0f",
                          static_cast<unsigned long long>(fs.frame), pvp.TopLeftX, pvp.TopLeftY, pvp.Width, pvp.Height,
                          td.Width, td.Height, static_cast<int>(td.Format), static_cast<int>(rd.Format), pe, lvl,
                          twin_rtv(rtvs[0]) ? "yes" : "NO", eyes[0].valid, eyes[1].valid, eyes[1].eyeSize[0],
                          eyes[1].eyeSize[1], eyes[1].eyeRectMin[0]);
        }
    }
    if (!pair && reissue_eye_draw(context, call, rtvs, rtTop, dsv)) {
        done();
        return;
    }
    if (!prepassDraw && !baseDraw && !velocityDraw && !translucentDraw) {
        done();
        return;
    }
    const double t0 = qpc_ms();
    // The View buffers bound: their twins (any slot: UE's slots move per shader).
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    UINT vsFirst[kSlots] = {}, vsNum[kSlots] = {}, psFirst[kSlots] = {}, psNum[kSlots] = {};
    context1->VSGetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
    context1->PSGetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
    ID3D11Buffer* vsTwin[kSlots], * psTwin[kSlots];
    int views = 0, otherViews = 0;
    // An eye View is a View whose BufferSize is the depth target this draw draws into: UE's other perspective Views
    // (ACC's planar reflection at 0,0, 2048x512; the shadow passes binding the main View over a shadow map) aren't, and
    // one taken for the left eye made its focus box and the gate's mapping wrong in most frames (2026-11-15 08:49).
    D3D11_TEXTURE2D_DESC depthDesc{};
    if (depthTex)
        depthTex->GetDesc(&depthDesc);
    bool psBound = false;  // (phase 7: a View left in the pixel stage of a draw without a pixel shader)
    {
        ID3D11PixelShader* p = nullptr;
        context->PSGetShader(&p, nullptr, nullptr);
        psBound = p != nullptr;
        if (p)
            p->Release();
    }
    int staleIgnored = 0;
    const auto swap = [&](ID3D11Buffer* const (&in)[kSlots], ID3D11Buffer* (&out)[kSlots], bool pixel) {
        for (int i = 0; i < kSlots; ++i) {
            out[i] = in[i];
            if (!shadowed_size(buffer_bytes(in[i])))
                continue;
            const auto s = shadows.find(in[i]);
            if (s == shadows.end() || !shadow_view(s->second))
                continue;
            const float* bufferSize = vec(s->second.floats, fv::kBufferSizeAndInvSize);
            const float viewWidth = vec(s->second.floats, fv::kViewSizeAndInvSize)[0];
            const float viewHeight = vec(s->second.floats, fv::kViewSizeAndInvSize)[1];
            // And one of a side-by-side pair filling the target: two views and UE's gap across it (3462 + 2 + 3462 of
            // 6928), its height (2781 of 2784). ACC's planar reflection draws into the eye targets' corner with
            // BufferSize the eye pair's (rect 0,0, 2048x512, its own projection): taken as the left eye's when it came
            // first in a frame, it made eye 0's focus box and gate wrong in most gates (2026-11-15 09:32).
            // (UE's targets can be wider than the pair: at a low periphery, eyes 778 wide, they were 2048 on track,
            // the planar reflection's width, and no focus views were drawn: 2026-11-24 17:14)
            const pc::ViewVerdict viewVerdict =
                pc::eye_view({bufferSize[0], bufferSize[1], viewWidth, viewHeight, static_cast<float>(depthDesc.Width),
                              static_cast<float>(depthDesc.Height), eyeBuffer[0], eyeBuffer[1], baseDraw},
                             focus_trace::on);
            if (focus_trace::on)
                focus_trace::near_miss("eye View", viewVerdict.v);
            // C4 (phase 6): a View that is no eye's into the eye pair's depth (ACC's planar mirror, 1024x256 at 0,0 of
            // the scene targets in accset4), per window: its View, target, the recognisers' claim, MVR's ask, the test
            if (focus_trace::on && viewVerdict.kind == pc::ViewKind::kOtherShape && depthDesc.Width &&
                std::fabs(depthDesc.Width - eyeBuffer[0]) < 0.5f && std::fabs(depthDesc.Height - eyeBuffer[1]) < 0.5f) {
                settings_trace::MirrorDraw md;
                md.viewW = static_cast<int>(viewWidth);
                md.viewH = static_cast<int>(viewHeight);
                md.rectX = static_cast<int>(vec(s->second.floats, fv::kViewRectMin)[0]);
                md.rectY = static_cast<int>(vec(s->second.floats, fv::kViewRectMin)[1]);
                md.bufferW = static_cast<int>(bufferSize[0]);
                md.bufferH = static_cast<int>(bufferSize[1]);
                if (rtvs[0]) {
                    ComPtr<ID3D11Resource> hold;
                    D3D11_TEXTURE2D_DESC td{};
                    if (ID3D11Texture2D* t = texture_of(rtvs[0], hold))
                        t->GetDesc(&td);
                    md.target = std::to_string(td.Width) + "x" + std::to_string(td.Height) + " " +
                                pc::format_name(static_cast<int>(td.Format));
                } else {
                    md.target = "none (depth only)";
                }
                md.role = prepassDraw ? "prepass" : baseDraw ? "base" : velocityDraw ? "velocity" : translucentDraw ? "translucent" : "";
                md.intoRoom = mvrActive && roomScale > 1.001 && (prepassDraw || baseDraw);
                md.twinned = rtvs[0] && rtvTwins.count(rtvs[0]) != 0;  // (its target has a focus twin)
                md.viewTest = viewVerdict.v.yes ? std::string("claimed")
                              : viewVerdict.v.refusal.test ? std::string(viewVerdict.v.refusal.test) : std::string("refused");
                focus_trace::mirror_draw(md);
            }
            if (viewVerdict.kind == pc::ViewKind::kOtherShape) {
                // (phase 8: only for draws into the eye pair's depth; the shadow passes' Views stay as they were)
                const bool intoEyeDepth = depthDesc.Width && std::fabs(depthDesc.Width - eyeBuffer[0]) < 0.5f &&
                                          std::fabs(depthDesc.Height - eyeBuffer[1]) < 0.5f;
                const bool unusedStage = pixel && !psBound && intoEyeDepth;
                const bool ignored = unusedStage && fixMirrorStale.load(std::memory_order_relaxed);
                if (focus_trace::on && (prepassDraw || baseDraw)) {
                    settings_trace::OtherView ov;
                    ov.draw = prepassDraw ? "prepass" : "base";
                    ov.stage = pixel ? "ps" : "vs";
                    ov.slot = i;
                    ov.viewW = static_cast<int>(viewWidth);
                    ov.viewH = static_cast<int>(viewHeight);
                    ov.what = std::fabs(depthDesc.Width - eyeBuffer[0]) < 0.5f ? "into the eye depth (the mirror's kind)"
                                                                              : "over another depth target";
                    ov.unusedStage = unusedStage;
                    ov.ignored = ignored;
                    focus_trace::other_view(ov);
                }
                if (ignored) {
                    ++staleIgnored;
                    continue;
                }
                ++otherViews;
                continue;
            }
            // A larger pair, or a smaller one met in a base pass draw (3+ targets on its depth: no half-size pass is one),
            // as when ACC's DLSS goes back on: the eye pair's targets again.
            if (viewVerdict.kind == pc::ViewKind::kAdopt) {
                std::memcpy(eyeBuffer, bufferSize, sizeof(eyeBuffer));
                for (EyeFocus& ef : eyes)
                    ef = EyeFocus{};  // this frame's boxes again, from the eye pair's own Views
                focusW = focusH = outW = outH = 0;  // and the focus size from them; twins made for a smaller pair go
                roomMaxFocus[0] = roomMaxFocus[1] = 0;  // (the room measured again in these targets)
                clear_post_set();
                clear_twin_views();
                rtvTwins.clear();
                dsvTwins.clear();
                srvTwins.clear();
                uavTwins.clear();
                twinTextures.clear();
                mipTwinEye.clear();
                fog_volumes_clear();
                eyeDepth.Reset();
                twinDepth.Reset();
                simqvfr::logf("acc api focus: the eye pair's targets are %gx%g (each eye %gx%g)", eyeBuffer[0], eyeBuffer[1],
                              viewWidth, vec(s->second.floats, fv::kViewSizeAndInvSize)[1]);
            } else if (viewVerdict.kind == pc::ViewKind::kOtherPairSize) {
                ++otherViews;  // a pair of another size (the half-size targets)
                continue;
            }
            if (ID3D11Buffer* t = twin_view(in[i])) {
                out[i] = t;
                ++views;
            }
        }
    };
    // MVR on: a prepass or base pass draw whose shader has no twin goes into the room with the rest
    const bool intoRoom = mvrActive && roomScale > 1.001 && (prepassDraw || baseDraw) && room_fits();
    if (intoRoom && mvrIsolate == 1) {  // isolate: MVR's draws alone
        for (ID3D11Buffer* b : vs)
            if (b)
                b->Release();
        for (ID3D11Buffer* b : ps)
            if (b)
                b->Release();
        done();
        return;
    }
    if (intoRoom)
        enter_room();
    swap(vs, vsTwin, false);
    swap(ps, psTwin, true);
    struct LeaveRoom {
        bool on;
        ~LeaveRoom() {
            if (on)
                leave_room();
        }
    } leaveRoom{intoRoom};
    const auto finish = [&] {
        for (ID3D11Buffer* b : vs)
            if (b)
                b->Release();
        for (ID3D11Buffer* b : ps)
            if (b)
                b->Release();
        done();
        fs.ms += qpc_ms() - t0;
    };
    // Any other perspective View bound (a reflection's in one stage while an earlier draw's eye Views are still bound
    // in another): not an eye pair draw.
    if (!views || otherViews) {
        if (otherViews) {
            ++windowOtherDepth;  // the shadow passes: Views of the eyes over another depth target
            ++noteOtherDepth;
            focus_trace::skip(focus_trace::kSkipOtherDepth);
        } else {
            ++windowNoView;
            ++noteNoView;
            ++totals.skippedNoView;
        }
        finish();
        return;
    }
    bool pairParamsNow = false;
    int pairParamsSlot = -1;
    if (pairParamsOn) {  // the glass's reflection march: the focus pair's scale (pair_params_cb)
        mapEye = -1;
        build_value_map();
        // Last frame's colour as the focus views read it. ACC's history is its previous DLSS output; the focus views'
        // own is that texture's twin in the post set (our DLSS output at the shown size, outW x outH from 0): stable
        // and anti-aliased as the eye's (2026-11-27 16:10 run: this frame's scene colour instead took the band away
        // but flickered between frosted and glossy). Without it: this frame's scene colour (pair_history_srv).
        pairPostHistory = nullptr;
        if (!intoRoom && !postPhase && outW && outH) {
            ID3D11ShaderResourceView* in[kSrvSlots] = {};
            context->PSGetShaderResources(0, kSrvSlots, in);
            for (ID3D11ShaderResourceView* v : in)
                if (v) {
                    if (!pairPostHistory) {
                        ComPtr<ID3D11Resource> r;
                        v->GetResource(&r);
                        if (periphery_dlaa_is_output(r.Get()))
                            if (const auto it = otherPhase.twinTextures.find(r.Get());
                                it != otherPhase.twinTextures.end() && it->second.texture)
                                pairPostHistory = it->second.texture.Get();
                    }
                    v->Release();
                }
        }
        double fbw = intoRoom ? eyeBuffer[0] : pair_buffer_width(), fbh = intoRoom ? eyeBuffer[1] : pair_buffer_height();
        double fw = focusW, fh = focusH;
        const double x0 = intoRoom ? mvr_room_x() : 0;
        if (pairPostHistory) {
            D3D11_TEXTURE2D_DESC hd{};
            pairPostHistory->GetDesc(&hd);
            fbw = hd.Width;
            fbh = hd.Height;
            fw = outW;
            fh = outH;
        }
        if (fbw > 0 && fbh > 0 && fw > 0 && fh > 0) {
            pairPrev[0] = static_cast<float>(fw / (2 * fbw));
            pairPrev[1] = static_cast<float>(fh / (2 * fbh));
            pairPrev[2] = static_cast<float>((x0 + fw / 2.0) / fbw);
            pairPrev[3] = static_cast<float>(fh / (2 * fbh));
            pairPrevSet = true;
        }
        for (int i = 0; i < kSlots; ++i)
            if (ps[i] && psTwin[i] == ps[i]) {
                psTwin[i] = pair_params_cb(ps[i]);
                if (psTwin[i] != ps[i]) {
                    pairParamsNow = true;
                    pairParamsSlot = i;
                }
            }
        pairPrevSet = false;
    }
    // Only into the eye pair's depth target (the Views' BufferSize): UE's shadow depth passes draw two-eye too.
    ID3D11DepthStencilView* dsvTwin = intoRoom ? dsv : twin_dsv(dsv);
    if (intoRoom) {
        for (int i = 0; i < rtTop; ++i)
            if (rtvs[i]) {
                room_clear(rtvs[i]);
                room_note_target(rtvs[i]);
            }
        room_note_target(dsv);
        mvrRoomDirty = true;
        ++roomRedraws;
        if ((dumpNow || mvrIsolate) && baseDraw && !mvrBaseTarget && rtvs[0])  // the isolate dumps' colour target
            rtvs[0]->GetResource(&mvrBaseTarget);
    }
    if (!dsvTwin) {
        D3D11_TEXTURE2D_DESC d{};
        if (depthTex)
            depthTex->GetDesc(&d);
        const bool eyeSize = std::fabs(static_cast<float>(d.Width) - eyeBuffer[0]) < 0.5f &&
                             std::fabs(static_cast<float>(d.Height) - eyeBuffer[1]) < 0.5f;
        ++(eyeSize ? windowNoTwin : windowOtherDepth);
        ++(eyeSize ? noteNoTwin : noteOtherDepth);
        totals.skippedNoTwin += eyeSize ? 1 : 0;
        if (!eyeSize)
            focus_trace::skip(focus_trace::kSkipOtherDepth);
        finish();
        return;
    }
    ID3D11RenderTargetView* rtvTwin[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    for (int i = 0; i < rtTop; ++i)
        if (rtvs[i] && !(rtvTwin[i] = intoRoom ? rtvs[i] : twin_rtv(rtvs[i]))) {
            ++windowNoTwin;
            ++totals.skippedNoTwin;
            if (focus_trace::on)
                focus_trace::no_twin("two-eye draw", rtvs[i]);
            finish();
            return;
        }
    // Screen-space inputs of the eye pair's size read from their twins.
    ID3D11ShaderResourceView* srvs[kSrvSlots] = {};
    ID3D11ShaderResourceView* srvTwin[kSrvSlots] = {};
    int srvSwapped = 0;
    if (!prepassDraw) {
        context->PSGetShaderResources(0, kSrvSlots, srvs);
        if (intoRoom)
            room_inputs(srvs, kSrvSlots);
        for (int i = 0; i < kSrvSlots; ++i) {
            srvTwin[i] = srvs[i];
            if (srvs[i] && !intoRoom) {
                // The glass's history (ACC's previous DLSS output): its twin in the scene's set holds nothing (the
                // focus views' post set has the real one), so every reflection hit fetched black: the focus glass's
                // band (2026-11-27 analysis). The focus views' own scene colour of this frame instead, copied once.
                if (pairParamsOn && (frameColourTwin || pairPostHistory)) {
                    ComPtr<ID3D11Resource> r;
                    srvs[i]->GetResource(&r);
                    if (periphery_dlaa_is_output(r.Get()))
                        if (ID3D11ShaderResourceView* h = pairPostHistory ? post_history_srv(pairPostHistory) : pair_history_srv()) {
                            srvTwin[i] = h;
                            ++srvSwapped;
                            continue;
                        }
                }
                if (ID3D11ShaderResourceView* t = twin_srv(srvs[i])) {
                    srvTwin[i] = t;
                    ++srvSwapped;
                }
            }
        }
        if (!intoRoom)  // the forward-lit draws' light grids (the translucency)
            pair_light_grid(ps, psTwin, kSlots, srvs, srvTwin, kSrvSlots);
        static uint64_t pairGlassDumped = ~0ull;
        static int pairGlassDumps = 0;
        if (pairParamsNow && dumpNow && (pairGlassDumped != fs.frame || pairGlassDumps < 16)) {
            if (pairGlassDumped != fs.frame)
                pairGlassDumps = 0;
            pairGlassDumped = fs.frame;
            ++pairGlassDumps;
            ID3D11ShaderResourceView* all[32] = {};
            ID3D11ShaderResourceView* allTwin[32] = {};
            context->PSGetShaderResources(0, 32, all);
            for (int i = 0; i < 32; ++i)
                allTwin[i] = i < kSrvSlots ? srvTwin[i] : (all[i] && !intoRoom && highSrvTwins ? twin_srv(all[i]) : nullptr);
            dump_dispatch(context, -1, call.count, call.instances, ps, psTwin, all, allTwin, 32, true);
            for (ID3D11ShaderResourceView* v : all)
                if (v)
                    v->Release();
        }
        static unsigned pairInputsLogged = 0;
        if (pairParamsNow && pairInputsLogged < 2) {  // the glass's inputs: which the focus views read as twins
            ++pairInputsLogged;
            std::string list;
            for (int i = 0; i < kSrvSlots; ++i)
                if (srvs[i]) {
                    std::string one;
                    describe_resource(srvTwin[i] ? srvTwin[i] : srvs[i], one);
                    list += " t" + std::to_string(i) + " " + one + (srvTwin[i] != srvs[i] ? " (twin)" : intoRoom ? " (room)" : "") + ";";
                }
            simqvfr::logf("acc api focus: the focus pair's glass draw (%u vertices, room %s): previous screen %.6f %.6f %.6f %.6f; "
                          "inputs:%s", call.count, intoRoom ? "yes" : "no", pairPrev[0], pairPrev[1], pairPrev[2], pairPrev[3],
                          list.c_str());
        }
    }
    D3D11_VIEWPORT oldVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&nVp, oldVp);
    D3D11_RECT oldSc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nSc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&nSc, oldSc);
    D3D11_VIEWPORT vp = {0, 0, static_cast<float>(pair_width()), static_cast<float>(focusH),
                         nVp ? oldVp[0].MinDepth : 0.0f, nVp ? oldVp[0].MaxDepth : 1.0f};
    D3D11_RECT sc = {0, 0, pair_width(), focusH};
    if (roomPhase) {  // into the room
        vp.TopLeftX = static_cast<float>(mvr_room_x());
        sc = room_rect();
    }
    // The glass's trace over the eye's image: drawn now (the batch executed first, the translucency's order kept).
    const GlassTwin* glass = nullptr;
    ComPtr<ID3D11Buffer> glassEyeCb[14];
    ComPtr<ID3D11ShaderResourceView> glassEyeSrv[8];
    if (glassTraceOn && pairParamsNow && pairParamsSlot >= 0 && !intoRoom && !prepassDraw) {
        ComPtr<ID3D11PixelShader> gamePs;
        context->PSGetShader(&gamePs, nullptr, nullptr);
        glass = glass_twin(gamePs.Get(), static_cast<uint32_t>(pairParamsSlot));
        if (glass && glass->resources.size() > 8)
            glass = nullptr;
        if (glass) {
            // the eye's own: its draw's buffers as the cut gives them (its View and parameters at the cut's size)
            const bool cut = cut_now() && cut_for(-1);
            if (cut) {
                enter_cut();
                mapEye = -1;
                build_value_map();
            }
            for (const auto& [from, to] : glass->cbs) {
                ComPtr<ID3D11Buffer> g;
                if (from < static_cast<uint32_t>(kSlots))
                    g = ps[from];
                else
                    context->PSGetConstantBuffers(from, 1, &g);
                ID3D11Buffer* e = g.Get();
                if (cut && e) {
                    ID3D11Buffer* v = twin_view(e);
                    e = v && v != e ? v : pair_params_cb(e);
                }
                glassEyeCb[to] = e;
            }
            if (cut) {
                leave_cut();
                mapEye = -1;
                build_value_map();
            }
            int k = 0;
            for (const auto& [from, to] : glass->resources) {
                if (from < static_cast<uint32_t>(kSrvSlots))
                    glassEyeSrv[k] = srvs[from];
                else
                    context->PSGetShaderResources(from, 1, glassEyeSrv[k].ReleaseAndGetAddressOf());
                ++k;
            }
            flush_batch(4);
            ++glassDraws;
        }
    }
    // A dump frame (Ctrl+Alt+D): the glass draws' inputs saved for an offline replay of the trace (2026-11-28: the focus
    // glass frosted below the launch periphery): the game's pixel shader, every constant buffer as the game bound it,
    // as the focus pair gets it and as the trace gets the eye's, the textures (the game's, the focus pair's twins, the
    // eye's for the trace), the sizes in play, and the target before and after.
    int glassDump = -1;
    if (glass && dumpNow) {
        if (glassDumpFrame != fs.frame) {
            glassDumpFrame = fs.frame;
            glassDumpsThisFrame = 0;
        }
        if (glassDumpsThisFrame < 4) {
            glassDump = static_cast<int>(glassDumpsThisFrame++);
            const std::string tag = "glass" + std::to_string(glassDump);
            ComPtr<ID3D11PixelShader> gps;
            context->PSGetShader(&gps, nullptr, nullptr);
            {
                std::vector<uint8_t> code;
                {
                    std::lock_guard sguard(shaderMutex);
                    if (const auto k = shaderCode.find(gps.Get()); k != shaderCode.end())
                        code = k->second;
                }
                const std::wstring path = captures_path(L"acc-dump-" + std::to_wstring(dumpFrame) + L"-" +
                                                        std::wstring(tag.begin(), tag.end()) + L"-ps.dxbc");
                if (FILE* f = open_write(path.c_str(), L"wb")) {
                    std::fwrite(code.data(), 1, code.size(), f);
                    std::fclose(f);
                }
            }
            std::string meta = "draw count " + std::to_string(call.count) + " instances " + std::to_string(call.instances) +
                               "\ncut " + std::to_string(cutW) + "x" + std::to_string(cutH) + " scale " + std::to_string(cutScale) +
                               " gap " + std::to_string(cutGap) + "\nfocus " + std::to_string(focusW) + "x" + std::to_string(focusH) +
                               " out " + std::to_string(outW) + "x" + std::to_string(outH) + " pairbuffer " +
                               std::to_string(pair_buffer_width()) + "x" + std::to_string(pair_buffer_height()) +
                               "\neyebuffer " + std::to_string(eyeBuffer[0]) + "x" + std::to_string(eyeBuffer[1]) + " output " +
                               std::to_string(outputSize[0]) + "x" + std::to_string(outputSize[1]) + " roomscale " +
                               std::to_string(roomScale) + " hzb " + std::to_string(hzbSize[0]) + "x" + std::to_string(hzbSize[1]) +
                               "\nvp " + std::to_string(vp.TopLeftX) + "," + std::to_string(vp.TopLeftY) + " " +
                               std::to_string(vp.Width) + "x" + std::to_string(vp.Height);
            for (int e = 0; e < 2; ++e)
                meta += "\neye" + std::to_string(e) + " rect " + std::to_string(eyes[e].eyeRectMin[0]) + "," +
                        std::to_string(eyes[e].eyeRectMin[1]) + " size " + std::to_string(eyes[e].eyeSize[0]) + "x" +
                        std::to_string(eyes[e].eyeSize[1]);
            for (const auto& [from, to] : glass->cbs)
                meta += "\ncb " + std::to_string(from) + " -> " + std::to_string(to);
            for (const auto& [from, to] : glass->resources)
                meta += "\nt " + std::to_string(from) + " -> " + std::to_string(to);
            for (int i = 0; i < kSlots; ++i) {
                if (ps[i])
                    write_floats(tag + "-cb" + std::to_string(i) + "-game", buffer_floats(ps[i]));
                if (psTwin[i] && psTwin[i] != ps[i])
                    write_floats(tag + "-cb" + std::to_string(i) + "-focus", buffer_floats(psTwin[i]));
            }
            for (const auto& [from, to] : glass->cbs)
                if (glassEyeCb[to])
                    write_floats(tag + "-cb" + std::to_string(from) + "-eye", buffer_floats(glassEyeCb[to].Get()));
            {
                int k = 0;
                for (const auto& [from, to] : glass->resources) {
                    ComPtr<ID3D11Resource> h1, h2;
                    if (ID3D11Texture2D* t = view_texture(glassEyeSrv[k].Get(), h1))
                        dump_texture(t, tag + "-t" + std::to_string(from) + "-eye");
                    if (from < static_cast<uint32_t>(kSrvSlots))
                        if (ID3D11Texture2D* t = view_texture(srvTwin[from], h2))
                            dump_texture(t, tag + "-t" + std::to_string(from) + "-focus");
                    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
                    if (glassEyeSrv[k])
                        glassEyeSrv[k]->GetDesc(&vd);
                    meta += "\nt" + std::to_string(from) + " eye view dim " + std::to_string(vd.ViewDimension) + " mips " +
                            std::to_string(vd.Texture2D.MostDetailedMip) + "+" + std::to_string(vd.Texture2D.MipLevels);
                    ++k;
                }
            }
            {
                ComPtr<ID3D11Resource> h;
                if (ID3D11Texture2D* t = view_texture(rtvTwin[0], h))
                    dump_texture(t, tag + "-target-before");
            }
            const std::wstring path = captures_path(L"acc-dump-" + std::to_wstring(dumpFrame) + L"-" +
                                                    std::wstring(tag.begin(), tag.end()) + L".txt");
            if (FILE* f = open_write(path.c_str(), L"wb")) {
                std::fwrite(meta.data(), 1, meta.size(), f);
                std::fclose(f);
            }
            simqvfr::logf("acc api focus: dump: %s saved (the glass draw's inputs for an offline replay)", tag.c_str());
        }
    }
    // Batched (the A/B's interleaved window and its draw-less levels aside): recorded, executed at the pass's end.
    const bool recorded = !glass && config.batch && fs.abSkip == 0 &&  // 9: interleaved
                          record_two_eye(context, call, rtTop, rtvs, dsv, rtvTwin, dsvTwin, vsTwin, vsFirst, vsNum, psTwin,
                                         psFirst, psNum, prepassDraw ? nullptr : srvTwin, vp, sc);
    const bool bindTargets = !recorded && !ab_no_targets(), bindRest = !recorded && !ab_no_binds();  // the A/B's levels
    ComPtr<ID3D11DepthStencilState> keptDss;
    ComPtr<ID3D11RasterizerState> keptRs;
    UINT keptRef = 0;
    if (!recorded && mvrActive) {  // (as the batched ones: tolerant depth tests while MVR runs)
        context->OMGetDepthStencilState(&keptDss, &keptRef);
        context->RSGetState(&keptRs);
        context->OMSetDepthStencilState(tolerant_depth(keptDss.Get()).Get(), keptRef);
        context->RSSetState((depth_writes(keptDss.Get()) ? receding_raster(keptRs.Get()) : tolerant_raster(keptRs.Get())).Get());
    }
    ID3D11ShaderResourceView* highGame[8] = {};
    ID3D11ShaderResourceView* highTwin[8] = {};
    bool highAny = false;
    if (bindTargets)
        context->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvTwin, dsvTwin);
    if (bindRest) {
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        context1->VSSetConstantBuffers1(0, kSlots, vsTwin, vsFirst, vsNum);
        context1->PSSetConstantBuffers1(0, kSlots, psTwin, psFirst, psNum);
        if (srvSwapped)
            context->PSSetShaderResources(0, kSrvSlots, srvTwin);
        if (!intoRoom && !prepassDraw && highSrvTwins) {  // t24-31 as well (the glass's HZB and last frame's colour)
            context->PSGetShaderResources(kSrvSlots, 8, highGame);
            for (int i = 0; i < 8; ++i) {
                highTwin[i] = highGame[i] ? twin_srv(highGame[i]) : nullptr;
                highAny = highAny || highTwin[i];
                if (!highTwin[i])
                    highTwin[i] = highGame[i];
            }
            if (highAny) {
                context->PSSetShaderResources(kSrvSlots, 8, highTwin);
                highSrvSwaps += 1;
            }
        }
    }
    ComPtr<ID3D11PixelShader> glassGamePs;
    ComPtr<ID3D11Buffer> glassGameCb[14];
    ComPtr<ID3D11ShaderResourceView> glassGameSrv[8];
    if (glass && bindRest) {
        context->PSGetShader(&glassGamePs, nullptr, nullptr);
        context->PSSetShader(glass->ps.Get(), nullptr, 0);
        for (const auto& [from, to] : glass->cbs) {
            context->PSGetConstantBuffers(to, 1, glassGameCb[to].ReleaseAndGetAddressOf());
            ID3D11Buffer* b = glassEyeCb[to].Get();
            context->PSSetConstantBuffers(to, 1, &b);
        }
        int k = 0;
        for (const auto& [from, to] : glass->resources) {
            context->PSGetShaderResources(to, 1, glassGameSrv[k].ReleaseAndGetAddressOf());
            ID3D11ShaderResourceView* v = glassEyeSrv[k].Get();
            context->PSSetShaderResources(to, 1, &v);
            ++k;
        }
    }
    {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, baseDraw          ? kGpuBase
                                                                   : velocityDraw    ? kGpuVelocity
                                                                   : translucentDraw ? kGpuTranslucent
                                                                                     : kGpuPrepass);
        if (ab_skips(1) || recorded) {
        } else if (call.entry == hooks::kDrawIndexedInstanced)
            context->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
        else
            context->DrawInstanced(call.count, call.instances, call.start, call.startInstance);
    }
    if (!recorded && mvrActive) {
        context->OMSetDepthStencilState(keptDss.Get(), keptRef);
        context->RSSetState(keptRs.Get());
    }
    if (glassDump >= 0) {
        ComPtr<ID3D11Resource> h;
        if (ID3D11Texture2D* t = view_texture(rtvTwin[0], h))
            dump_texture(t, "glass" + std::to_string(glassDump) + "-target-after");
    }
    if (glass && bindRest) {
        context->PSSetShader(glassGamePs.Get(), nullptr, 0);
        for (const auto& [from, to] : glass->cbs) {
            ID3D11Buffer* b = glassGameCb[to].Get();
            context->PSSetConstantBuffers(to, 1, &b);
        }
        int k = 0;
        for (const auto& [from, to] : glass->resources) {
            ID3D11ShaderResourceView* v = glassGameSrv[k].Get();
            context->PSSetShaderResources(to, 1, &v);
            ++k;
        }
    }
    if (highAny)
        context->PSSetShaderResources(kSrvSlots, 8, highGame);
    for (ID3D11ShaderResourceView*& v : highGame)
        if (v) {
            v->Release();
            v = nullptr;
        }
    if (bindRest) {
        if (srvSwapped)
            context->PSSetShaderResources(0, kSrvSlots, srvs);
        context1->VSSetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
        context1->PSSetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
        context->RSSetViewports(nVp, oldVp);
        context->RSSetScissorRects(nSc, oldSc);
    }
    if (bindTargets)
        context->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvs, dsv);
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), kSrvSlots);
    windowSrvs += static_cast<uint64_t>(srvSwapped);
    totals.srvsSwapped += static_cast<uint64_t>(srvSwapped);
    ++totals.reissued;
    if (baseDraw) {
        ++fs.base;
        ++totals.baseReissued;
        if (focus_trace::on)
            focus_trace::base_targets(rtvs, rtTop);
        if (!frameScene && rtvs[0])
            rtvs[0]->GetResource(&frameScene);
        if (config.dlaa && !frameColourTwin) {  // target 0: scene colour, lit by the per-eye passes after this
            ComPtr<ID3D11Resource> hold;
            if (ID3D11Texture2D* t = texture_of(rtvs[0], hold))
                if (const auto it = twinTextures.find(t); it != twinTextures.end())
                    frameColourTwin = it->second.texture;
        }
    } else if (velocityDraw) {
        ++fs.velocity;
        ++totals.velocityReissued;
        if (focus_trace::on)
            focus_trace::velocity_target(rtvs[0]);
        if (fs.gateDue) {
            ComPtr<ID3D11Resource> hold;
            eyeVelocity = texture_of(rtvs[0], hold);
            twinVelocity = eyeVelocity ? twinTextures[eyeVelocity.Get()].texture : nullptr;
        }
        if (config.dlaa && !frameVelocityTwin) {
            ComPtr<ID3D11Resource> hold;
            if (ID3D11Texture2D* t = texture_of(rtvs[0], hold))
                if (const auto it = twinTextures.find(t); it != twinTextures.end())
                    frameVelocityTwin = it->second.texture;
        }
    } else if (translucentDraw) {
        ++fs.translucent;
        ++totals.translucentReissued;
    } else {
        ++fs.prepass;
        if constexpr (simqvfr::kDevBuild) {
            PrepassSig g{};
            ID3D11VertexShader* vsh = nullptr;
            ID3D11PixelShader* psh = nullptr;
            context->VSGetShader(&vsh, nullptr, nullptr);
            context->PSGetShader(&psh, nullptr, nullptr);
            g.vs = vsh;
            g.ps = psh;
            if (vsh) vsh->Release();
            if (psh) psh->Release();
            g.count = call.count;
            g.instances = call.instances;
            ID3D11DepthStencilState* dss = nullptr;
            UINT ref = 0;
            context->OMGetDepthStencilState(&dss, &ref);
            if (dss) {
                D3D11_DEPTH_STENCIL_DESC dd{};
                dss->GetDesc(&dd);
                g.depthWrite = dd.DepthEnable ? static_cast<UINT>(dd.DepthWriteMask) : 9;
                g.depthFunc = static_cast<UINT>(dd.DepthFunc);
                g.stencil = dd.StencilEnable ? 1 : 0;
                dss->Release();
            }
            g.stencilRef = ref;
            ID3D11BlendState* bs = nullptr;
            FLOAT bf[4];
            UINT sm = 0;
            context->OMGetBlendState(&bs, bf, &sm);
            g.writeMask = 15;
            if (bs) {
                D3D11_BLEND_DESC bd{};
                bs->GetDesc(&bd);
                g.writeMask = bd.RenderTarget[0].RenderTargetWriteMask;
                bs->Release();
            }
            g.targets = static_cast<UINT>(rtTop);
            prepassNow.push_back(g);
        }
    }
    // What the gates compare: this frame's eye depth and GBuffer and their twins.
    if (prepassDraw || !eyeDepth) {
        eyeDepth = depthTex;
        twinDepth = twinTextures[depthTex].texture;
    }
    if (fs.gateDue && baseDraw)
        for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            ComPtr<ID3D11Resource> hold;
            eyeTargets[i] = i < rtTop ? texture_of(rtvs[i], hold) : nullptr;
            twinTargets[i] = eyeTargets[i] ? twinTextures[eyeTargets[i].Get()].texture : nullptr;
        }
    finish();
}

}  // namespace

namespace {
// ACC's DLSS evaluations (development builds): the cut's trace copies its targets at the first one of its frame.
void trace_watch(bool after, bool, void*, void*, void*, void*, void*, float, float, unsigned) {
    if (after)
        return;
    std::lock_guard guard(mutex);
    if (context1)
        trace_copy(context1.Get());
}
}  // namespace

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

void api_focus_set_leaf_edges(int trees, int fences) {
    std::lock_guard guard(mutex);
    trees = std::clamp(trees, 0, 200);
    fences = std::clamp(fences, 0, 200);
    if (trees == leafMipPercent[0] && fences == leafMipPercent[1])
        return;
    simqvfr::logf("acc api focus: leaf edges: trees %d%%, fences %d%% of the way to the eyes' cut", trees, fences);
    leafMipPercent[0] = trees;
    leafMipPercent[1] = fences;
    leafCbFrame = ~0ull;
    mvr_plan_stale();
}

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

ApiFocusTestMap lastTestMap;
const ApiFocusTestMap& api_focus_test_last_map() { return lastTestMap; }
bool api_focus_test_map_float2(const ApiFocusTestGeometry& g, float x, float y, float& ox, float& oy) {
    std::lock_guard guard(mutex);
    // The geometry set for one build of the map outside the cut (as a per-eye redraw after the eye's DLSS sees it),
    // the run's own restored after.
    const ValueMap savedMap = valueMap;
    const EyeGeometry savedGeom[2] = {preGeometry[0], preGeometry[1]};
    const float savedBuffer[2] = {eyeBuffer[0], eyeBuffer[1]};
    const int savedW = focusW, savedH = focusH, savedMapEye = mapEye;
    const bool savedCut = cutPhase, savedRoom = roomPhase;
    const double savedScale = roomScale;
    const UINT savedHzb[2] = {hzbSize[0], hzbSize[1]}, savedFog[2] = {fogGrid[0], fogGrid[1]};
    preGeometry[0].post = preGeometry[1].post = !g.cut;
    const EyeFocus savedEyes[2] = {eyes[0], eyes[1]};
    eyes[0].eyeSize[0] = eyes[1].eyeSize[0] = static_cast<float>(g.eyeW);
    eyes[0].eyeSize[1] = eyes[1].eyeSize[1] = static_cast<float>(g.eyeH);
    eyes[1].eyeRectMin[0] = static_cast<float>(g.eyeX1);
    eyes[0].now.a = 1;
    preGeometry[0].size[0] = preGeometry[1].size[0] = static_cast<float>(g.eyeW);
    preGeometry[0].size[1] = preGeometry[1].size[1] = static_cast<float>(g.eyeH);
    preGeometry[1].rectMin[0] = static_cast<float>(g.eyeX1);
    eyeBuffer[0] = static_cast<float>(g.bufferW);
    eyeBuffer[1] = static_cast<float>(g.bufferH);
    focusW = g.focusW;
    focusH = g.focusH;
    mapEye = -1;
    cutPhase = g.cut;
    roomPhase = false;
    roomScale = 1;
    hzbSize[0] = hzbSize[1] = 0;
    fogGrid[0] = fogGrid[1] = 0;
    valueMap = ValueMap{};
    build_value_map();
    bool mapped = false;
    if (g.cut) {  // as focus_cb's cut branches: the targets' own pair kept, the eye's mapped as a pair
        const int cls = pair_class(x, y);
        double mx, my;
        if (cls == 1) {
            ox = x;
            oy = y;
            mapped = true;
        } else if (cls == 2 && eye_pair_map(x, y, mx, my)) {
            set_like(x, mx, ox);
            set_like(y, my, oy);
            mapped = true;
        }
    } else {
        mapped = map_round_pair(x, y, ox, oy);
    }
    if (!mapped) {
        double mx, my;
        const bool hx = map_value(valueMap.entries, x, mx, 2e-6), hy = map_value(valueMap.entries, y, my, 2e-6);
        ox = hx ? static_cast<float>(mx) : x;
        oy = hy ? static_cast<float>(my) : y;
        mapped = hx && hy;
    }
    lastTestMap.entries = valueMap.entries;
    lastTestMap.pixels = valueMap.pixels;
    lastTestMap.ambiguous = valueMap.ambiguous;
    valueMap = savedMap;
    eyes[0] = savedEyes[0];
    eyes[1] = savedEyes[1];
    preGeometry[0] = savedGeom[0];
    preGeometry[1] = savedGeom[1];
    eyeBuffer[0] = savedBuffer[0];
    eyeBuffer[1] = savedBuffer[1];
    focusW = savedW;
    focusH = savedH;
    mapEye = savedMapEye;
    cutPhase = savedCut;
    roomPhase = savedRoom;
    roomScale = savedScale;
    hzbSize[0] = savedHzb[0];
    hzbSize[1] = savedHzb[1];
    fogGrid[0] = savedFog[0];
    fogGrid[1] = savedFog[1];
    return mapped;
}

// The scan with and without the prefilter on random buffers made from this geometry's value map
// (api_focus_test_scan_check; [experiment] acc_rt_scan_prefilter)
bool api_focus_test_scan_check(const ApiFocusTestGeometry& g, unsigned seed, int buffers, ApiFocusScanCheck& out,
                               int layouts) {
    std::lock_guard guard(mutex);
    const ValueMap savedMap = valueMap;
    const EyeGeometry savedGeom[2] = {preGeometry[0], preGeometry[1]};
    const float savedBuffer[2] = {eyeBuffer[0], eyeBuffer[1]};
    const int savedW = focusW, savedH = focusH, savedMapEye = mapEye;
    const bool savedCut = cutPhase, savedRoom = roomPhase, savedReads = cutReadsLastOutput;
    const double savedScale = roomScale;
    const UINT savedHzb[2] = {hzbSize[0], hzbSize[1]}, savedFog[2] = {fogGrid[0], fogGrid[1]};
    const EyeFocus savedEyes[2] = {eyes[0], eyes[1]};
    const bool savedUv = fixCutUv.load();
    // The geometry as api_focus_test_map_float2 sets it, with an HZB, a fog grid, the projection's x scale and each
    // eye's gaze remap (more of the map's values, and the screen rules' remap), so every set of the map is filled
    preGeometry[0].post = preGeometry[1].post = !g.cut;
    for (int e = 0; e < 2; ++e) {
        eyes[e].eyeSize[0] = static_cast<float>(g.eyeW);
        eyes[e].eyeSize[1] = static_cast<float>(g.eyeH);
        eyes[e].proj[0] = 0.8371f;
        eyes[e].now.a = e == 0 ? 2.37 : 2.41;
        eyes[e].now.b = e == 0 ? 0.113 : -0.087;
        eyes[e].now.c = e == 0 ? 2.02 : 1.98;
        eyes[e].now.d = e == 0 ? -0.051 : 0.044;
    }
    eyes[1].eyeRectMin[0] = static_cast<float>(g.eyeX1);
    // acc_cut_uv_rewrite on (its default), the eyes valid at their places: the cut's eye rectangles (cut_edge_rect) are
    // found in the scan, which tests them outside the prefilter
    fixCutUv = true;
    for (int e = 0; e < 2; ++e) {
        eyes[e].valid = true;
        eyes[e].eyeRectMin[1] = 0;
    }
    eyes[0].eyeRectMin[0] = 0;
    preGeometry[0].size[0] = preGeometry[1].size[0] = static_cast<float>(g.eyeW);
    preGeometry[0].size[1] = preGeometry[1].size[1] = static_cast<float>(g.eyeH);
    preGeometry[1].rectMin[0] = static_cast<float>(g.eyeX1);
    eyeBuffer[0] = static_cast<float>(g.bufferW);
    eyeBuffer[1] = static_cast<float>(g.bufferH);
    focusW = g.focusW;
    focusH = g.focusH;
    mapEye = -1;
    cutPhase = g.cut;
    roomPhase = false;
    roomScale = 1;
    hzbSize[0] = static_cast<UINT>((g.bufferW / 2 + 15) / 16 * 16);
    hzbSize[1] = static_cast<UINT>((g.bufferH / 2 + 15) / 16 * 16);
    fogGrid[0] = static_cast<UINT>((g.eyeW + 15) / 16);
    fogGrid[1] = static_cast<UINT>((g.eyeH + 15) / 16);
    valueMap = ValueMap{};
    build_value_map();
    build_scan_filter(valueMap);  // (outside the timing)
    const ValueMap& vm = valueMap;

    // A buffer's floats: the map's values exact and at its tolerances' edges, its pairs side by side, screen-to-UV rules,
    // round values, pixel counts as integers' bits, specials, and ordinary floats over many magnitudes
    uint64_t rng = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(seed) * 0xD1B54A32D192ED03ull);
    const auto next = [&rng]() {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return rng * 2685821657736338717ull;
    };
    const auto uni = [&]() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); };
    const auto pick = [&](size_t n) { return static_cast<size_t>(next() % (n ? n : 1)); };
    const auto sign = [&](double v) { return (next() & 7) == 0 ? -v : v; };
    const auto bits_float = [](uint32_t u) {
        float f;
        std::memcpy(&f, &u, 4);
        return f;
    };
    const double edges[] = {0.5e-6, 1e-6, 1.5e-6, 1.9e-6, 1.99e-6, 2e-6, 2.01e-6, 2.1e-6, 3e-6, 5e-6, 9.9e-6, 1e-5, 2e-5};
    const auto beside = [&](double v) {
        const double k = edges[pick(std::size(edges))] * ((next() & 1) ? 1 : -1);
        float f = static_cast<float>(v * (1 + k));
        const int steps = static_cast<int>(pick(5)) - 2;  // and a few floats beside
        for (int s = 0; s < std::abs(steps); ++s)
            f = std::nextafter(f, steps > 0 ? std::numeric_limits<float>::infinity() : 0.0f);
        return f;
    };
    const auto ordinary = [&](bool plain) {
        const int kind = static_cast<int>(pick(plain ? 6 : 4));
        if (kind == 0)  // magnitudes from 1e-6 to 1e6
            return static_cast<float>(sign(std::pow(10.0, uni() * 12 - 6)));
        if (kind == 1) {  // round values (weights, flags)
            const float round[] = {0, 1, 2, 0.5f, 0.25f, 0.125f, 3, 4, 8, 16, -1, 1e-4f, 1000, 0.1f};
            return round[pick(std::size(round))];
        }
        if (kind == 2)  // colours, UVs
            return static_cast<float>(uni());
        if (kind == 3) {  // specials
            const float sp[] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                                -std::numeric_limits<float>::infinity(), -0.0f, std::numeric_limits<float>::denorm_min(),
                                std::numeric_limits<float>::max(), std::numeric_limits<float>::min(), bits_float(15),
                                bits_float(16), bits_float(65536), bits_float(65537)};
            return sp[pick(std::size(sp))];
        }
        return static_cast<float>(sign(uni() * 2000 - 1000));  // positions
    };
    const auto fill = [&](std::vector<float>& f, bool plain) {
        for (size_t i = 0; i < f.size(); ++i) {
            const int r = static_cast<int>(pick(100));
            const bool two = i + 1 < f.size();
            if (plain ? r < 97 : r < 25) {
                f[i] = ordinary(plain);
            } else if (r < 45 && !vm.entries.empty()) {  // the map's values: exact, or beside
                const double v = vm.entries[pick(vm.entries.size())].first;
                f[i] = (next() & 1) ? static_cast<float>(sign(v)) : beside(sign(v));
            } else if (r < 52 && !vm.pixels.empty()) {  // pixel counts: as floats or as integers' bits
                const double v = vm.pixels[pick(vm.pixels.size())].first;
                const uint32_t n = static_cast<uint32_t>(std::lround(v)) + static_cast<uint32_t>(pick(3)) - 1;
                f[i] = (next() & 1) ? static_cast<float>(v) : bits_float(n);
            } else if (r < 60 && two && !vm.pairs.empty()) {  // the round pairs (extent / 64)
                const ValueMap::Pair& p = vm.pairs[pick(vm.pairs.size())];
                f[i] = (next() & 3) ? static_cast<float>(p.eye[0]) : beside(p.eye[0]);
                f[i + 1] = (next() & 3) ? static_cast<float>(p.eye[1]) : beside(p.eye[1]);
                ++i;
            } else if (r < 70 && two && !vm.eyePairMaps.empty()) {  // the eye's float2s
                const auto& e = vm.eyePairMaps[pick(vm.eyePairMaps.size())];
                f[i] = (next() & 3) ? static_cast<float>(e[0]) : beside(e[0]);
                f[i + 1] = (next() & 3) ? static_cast<float>(e[1]) : beside(e[1]);
                ++i;
            } else if (r < 76 && two && (!vm.bufferPairs.empty() || !vm.eyePairs.empty())) {  // the cut's pairs
                const auto& v = vm.bufferPairs.empty() || (!vm.eyePairs.empty() && (next() & 1)) ? vm.eyePairs : vm.bufferPairs;
                const auto& e = v[pick(v.size())];
                f[i] = static_cast<float>(e[0]);
                f[i + 1] = (next() & 3) ? static_cast<float>(e[1]) : static_cast<float>(uni());
                ++i;
            } else if (r < 80 && !vm.buffers.empty()) {  // the targets' own values
                f[i] = static_cast<float>(vm.buffers[pick(vm.buffers.size())]);
            } else if (r < 88 && i + 3 < f.size()) {  // screen-to-UV rules: the eye's own (W/2BW, H/2BH) or another
                const double sx = (next() & 1) ? g.eyeW / (2.0 * g.bufferW) : uni() * 8;
                const double sy = (next() & 1) ? g.eyeH / (2.0 * g.bufferH) : uni() * 8;
                f[i] = static_cast<float>(sx);
                f[i + 1] = static_cast<float>(-sy);
                f[i + 2] = (next() & 7) ? static_cast<float>(sx) : beside(sx);
                f[i + 3] = static_cast<float>(sy);
                i += 3;
            } else if (r < 92 && i + 1 < f.size() && g.bufferW > 0) {  // the right eye's UV offset (the cut)
                f[i] = static_cast<float>(static_cast<double>(g.eyeX1) / g.bufferW);
                f[i + 1] = 0;
                ++i;
            } else if (r < 96 && g.cut && (i & 1) == 0 && i + 3 < f.size()) {  // an eye's rectangle (acc_cut_uv_rewrite)
                const int e = static_cast<int>(pick(2)), k = static_cast<int>(pick(4));
                const bool norm = (next() & 1) != 0;
                const double x0 = e ? g.eyeX1 : 0, sx = norm ? g.bufferW / static_cast<double>(1 << k) : 1.0,
                             sy = norm ? g.bufferH / static_cast<double>(1 << k) : 1.0;
                const auto d = [&]() { return (next() & 1) ? (uni() * 6 - 3) : 0.5 * static_cast<double>(pick(3)); };
                f[i] = static_cast<float>((halved(x0, k) + d()) / sx);
                f[i + 1] = static_cast<float>(d() / sy);
                f[i + 2] = static_cast<float>((halved(x0, k) + halved(g.eyeW, k) + d()) / sx);
                f[i + 3] = static_cast<float>((halved(g.eyeH, k) + d()) / sy);
                i += 3;
            } else {
                f[i] = ordinary(false);
            }
        }
    };
    struct One {
        std::vector<float> out;
        std::vector<uint32_t> screens;
        ScanCounts counts;
        int changed = 0;
    };
    const auto run = [&](const std::vector<float>& src, int eye, int toClipAt, int fromSvAt, int rectAt, bool prefilter,
                         One& r, double& ms) {
        r.out = src;
        r.screens.clear();
        r.counts = ScanCounts{};
        const double t0 = qpc_ms();
        r.changed = scan_floats(src, r.out, eye, toClipAt, fromSvAt, rectAt, r.screens, r.counts, prefilter);
        ms += qpc_ms() - t0;
    };
    const auto same = [](const One& a, const One& b) {
        return a.changed == b.changed && a.screens == b.screens && a.out.size() == b.out.size() &&
               std::memcmp(a.out.data(), b.out.data(), a.out.size() * 4) == 0 &&
               a.counts.screenRules == b.counts.screenRules && a.counts.cutRulesKept == b.counts.cutRulesKept &&
               a.counts.cutBufferKept == b.counts.cutBufferKept && a.counts.cutPairsMapped == b.counts.cutPairsMapped &&
               a.counts.roundPairsMapped == b.counts.roundPairsMapped && a.counts.cutUvRects == b.counts.cutUvRects;
    };
    out = ApiFocusScanCheck{};
    std::vector<float> src;
    One a, b;  // a: the old scan, b: the prefiltered one
    for (int n = 0; n < buffers; ++n) {
        src.assign(4 * (1 + pick(128)), 0.0f);
        fill(src, false);
        const int at = static_cast<int>(pick(src.size()));
        const int box = static_cast<int>(pick(8));  // now and then a draw's box matrices in it
        const int toClipAt = box == 1 && (at & ~3) + 16 <= static_cast<int>(src.size()) ? at & ~3 : -1;
        const int fromSvAt = box == 2 && (at & ~3) + 16 <= static_cast<int>(src.size()) ? at & ~3 : -1;
        const int rectAt = box == 3 && at + 6 <= static_cast<int>(src.size()) ? at : -1;
        for (const int eye : {0, 1, -1})
            for (const bool reads : {false, true}) {
                if (reads && !g.cut)
                    continue;
                cutReadsLastOutput = reads;
                double unused = 0;
                run(src, eye, toClipAt, fromSvAt, rectAt, false, a, unused);
                run(src, eye, toClipAt, fromSvAt, rectAt, true, b, unused);
                ++out.buffers;
                out.floats += src.size();
                out.changed += static_cast<uint64_t>(a.changed);
                out.tested += b.counts.tested;
                out.cutUvRects += a.counts.cutUvRects;
                if (!same(a, b)) {
                    ++out.mismatches;
                    if (out.first.empty()) {
                        size_t k = 0;
                        while (k < src.size() && std::memcmp(&a.out[k], &b.out[k], 4) == 0)
                            ++k;
                        char line[256];
                        std::snprintf(line, sizeof(line), "buffer %d eye %d reads %d: %d vs %d changed; first float apart [%zu] "
                                      "%.9g -> %.9g (old) / %.9g (prefilter)", n, eye, reads ? 1 : 0, a.changed, b.changed, k,
                                      k < src.size() ? src[k] : 0.0f, k < src.size() ? a.out[k] : 0.0f,
                                      k < src.size() ? b.out[k] : 0.0f);
                        out.first = line;
                    }
                }
            }
    }
    // Plain buffers (most of a frame's full scans: a car's buffer, ordinary floats with a few of the map's), checked the
    // same way and timed: each mode first half of the time
    cutReadsLastOutput = false;
    for (int n = 0; n < buffers; ++n) {
        src.assign(4 * (8 + pick(120)), 0.0f);
        fill(src, true);
        for (const int eye : {0, 1}) {
            const bool onFirst = ((n + eye) & 1) != 0;
            run(src, eye, -1, -1, -1, onFirst, onFirst ? b : a, onFirst ? out.plainMsOn : out.plainMsOff);
            run(src, eye, -1, -1, -1, !onFirst, onFirst ? a : b, onFirst ? out.plainMsOff : out.plainMsOn);
            out.plainFloats += src.size();
            out.plainTested += b.counts.tested;
            out.plainChanged += static_cast<uint64_t>(a.changed);
            if (!same(a, b)) {
                ++out.mismatches;
                if (out.first.empty())
                    out.first = "a plain buffer";
            }
        }
    }
    // [experiment] acc_rt_layout_ops: buffers scanned frame after frame from their layout entry against the full scan.
    // Each a layout of the map's values at fixed floats (the camera's, the eye's: as fill makes them) and floats that
    // change every frame (a car's transform: ordinary values, now and then one of the map's, so a step starts or ends
    // there); the gaze remap moved each frame (the screen rules made again). Now and then the layout itself moves
    // (its contents shifted by a few floats, or the buffer refilled whole: another layout in the same buffer), which
    // the entry must give up on (more than a quarter changed) or follow (fewer).
    for (int n = 0; n < layouts; ++n) {
        src.assign(4 * (2 + pick(96)), 0.0f);
        fill(src, false);
        std::vector<uint8_t> moving(src.size(), 0);
        const size_t share = 1 + pick(10);  // 1 in 2 to 1 in 11 of the float4s change (a matrix's rows)
        for (size_t i = 0; i < src.size(); i += 4)
            if (pick(share + 1) == 0)
                for (size_t k = i; k < i + 4; ++k)
                    moving[k] = 1;
        const int at = static_cast<int>(pick(src.size()));
        const int box = static_cast<int>(pick(8));
        const int toClipAt = box == 1 && (at & ~3) + 16 <= static_cast<int>(src.size()) ? at & ~3 : -1;
        const int rectAt = box == 3 && at + 6 <= static_cast<int>(src.size()) ? at : -1;
        const int eye = static_cast<int>(pick(3)) - 1;  // -1, 0, 1
        cutReadsLastOutput = g.cut && (next() & 1) != 0;
        LayoutScan L, L4, L5;  // (L4, L5: a hit timed round 4's way and round 5's, acc_rt_layout_fast)
        bool have = false, have4 = false, have5 = false;
        for (int fr = 0; fr < 24; ++fr) {
            if (fr > 0) {
                const unsigned r = static_cast<unsigned>(pick(40));
                if (r == 0) {  // the buffer refilled whole
                    fill(src, false);
                } else if (r == 1) {  // its contents shifted by a few floats
                    const size_t by = 1 + pick(3);
                    std::vector<float> was = src;
                    for (size_t i = 0; i < src.size(); ++i)
                        src[i] = was[(i + by) % src.size()];
                } else {
                    for (size_t i = 0; i < src.size(); ++i)
                        if (moving[i]) {
                            const unsigned c = static_cast<unsigned>(pick(16));
                            if (c < 11)
                                src[i] = ordinary(false);
                            else if (c < 14 && !vm.entries.empty())
                                src[i] = static_cast<float>(vm.entries[pick(vm.entries.size())].first);
                            else if (c == 14 && i + 1 < src.size() && !vm.pairs.empty()) {
                                const ValueMap::Pair& p = vm.pairs[pick(vm.pairs.size())];
                                src[i] = static_cast<float>(p.eye[0]);
                                src[i + 1] = static_cast<float>(p.eye[1]);
                            }  // (else: unchanged this frame)
                        }
                }
                for (int e = 0; e < 2; ++e) {  // the gaze moves
                    eyes[e].now.b += (uni() - 0.5) * 0.01;
                    eyes[e].now.d += (uni() - 0.5) * 0.01;
                }
            }
            // The full scan as the reference
            run(src, eye, toClipAt, -1, rectAt, true, a, out.layoutMsFull);
            ++out.layoutFrames;
            const double l0 = qpc_ms();
            // As focus_cb: from the entry when it fits, else (or when it gives up) the full scan into it
            b.out = src;
            b.screens.clear();
            b.counts = ScanCounts{};
            int changed = -1;
            if (have && layout_fits(L, src.size(), eye, toClipAt, -1, rectAt)) {
                size_t rerun = 0;
                changed = scan_layout(L, src, b.out, eye, toClipAt, -1, rectAt, b.screens, b.counts, (fr & 1) != 0, rerun);
                if (changed >= 0) {
                    ++out.layoutHits;
                    out.layoutRerun += rerun;
                    out.layoutFloats += src.size();
                } else {
                    ++out.layoutFails;
                }
            }
            if (changed < 0) {
                L.steps.resize(src.size());
                b.out = src;
                changed = scan_floats(src, b.out, eye, toClipAt, -1, rectAt, b.screens, b.counts, true, L.steps.data());
                layout_keep(L, src, b.out, b.screens, changed, eye, toClipAt, -1, rectAt);
                have = true;
            }
            out.layoutMsLayout += qpc_ms() - l0;
            {  // acc_rt_layout_fast: round 4's hit (the key's hash, the scratch copy, the word-by-word compare) and round 5's
                ScanCounts c4, c5;
                std::vector<float> o4, o5;
                std::vector<uint32_t> s4, s5;
                size_t rr = 0;
                int ch4 = -1, ch5 = -1;
                if (have4 && layout_fits(L4, src.size(), eye, toClipAt, -1, rectAt)) {
                    const double t0 = qpc_ms();
                    volatile uint64_t key = hash_words(src.data(), src.size() * 4, valueMap.stamp);
                    (void)key;
                    o4.assign(src.begin(), src.end());
                    ch4 = scan_layout(L4, src, o4, eye, toClipAt, -1, rectAt, s4, c4, true, rr, false);
                    if (ch4 >= 0)
                        out.layoutHitMsRound4 += qpc_ms() - t0;
                }
                if (ch4 < 0) {
                    L4.steps.resize(src.size());
                    o4 = src;
                    ch4 = scan_floats(src, o4, eye, toClipAt, -1, rectAt, s4, c4, true, L4.steps.data());
                    layout_keep(L4, src, o4, s4, ch4, eye, toClipAt, -1, rectAt);
                    have4 = true;
                }
                if (have5 && layout_fits(L5, src.size(), eye, toClipAt, -1, rectAt)) {
                    const double t0 = qpc_ms();
                    ch5 = scan_layout(L5, src, o5, eye, toClipAt, -1, rectAt, s5, c5, true, rr, true);
                    if (ch5 >= 0) {
                        out.layoutHitMsRound5 += qpc_ms() - t0;
                        ++out.layoutFastHits;
                    }
                }
                if (ch5 < 0) {
                    L5.steps.resize(src.size());
                    o5 = src;
                    ch5 = scan_floats(src, o5, eye, toClipAt, -1, rectAt, s5, c5, true, L5.steps.data());
                    layout_keep(L5, src, o5, s5, ch5, eye, toClipAt, -1, rectAt);
                    have5 = true;
                }
                std::vector<uint32_t> sa5 = a.screens;
                std::sort(sa5.begin(), sa5.end());
                std::sort(s5.begin(), s5.end());
                if (ch5 != a.changed || s5 != sa5 || o5.size() != a.out.size() ||
                    std::memcmp(o5.data(), a.out.data(), o5.size() * 4) != 0) {
                    ++out.layoutFastMismatches;
                    ++out.mismatches;
                    if (out.first.empty())
                        out.first = "layout_fast: layout " + std::to_string(n) + " frame " + std::to_string(fr) +
                                    " differs from the full scan";
                }
            }
            b.changed = changed;
            std::vector<uint32_t> sa = a.screens, sb = b.screens;
            std::sort(sa.begin(), sa.end());
            std::sort(sb.begin(), sb.end());
            if (a.changed != b.changed || sa != sb || a.out.size() != b.out.size() ||
                std::memcmp(a.out.data(), b.out.data(), a.out.size() * 4) != 0) {
                ++out.layoutMismatches;
                ++out.mismatches;
                if (out.first.empty()) {
                    size_t k = 0;
                    while (k < src.size() && std::memcmp(&a.out[k], &b.out[k], 4) == 0)
                        ++k;
                    char line[256];
                    std::snprintf(line, sizeof(line), "layout %d frame %d eye %d: %d vs %d changed, %zu vs %zu screens; "
                                  "first float apart [%zu] %.9g -> %.9g (full) / %.9g (layout)", n, fr, eye, a.changed,
                                  b.changed, sa.size(), sb.size(), k, k < src.size() ? src[k] : 0.0f,
                                  k < src.size() ? a.out[k] : 0.0f, k < src.size() ? b.out[k] : 0.0f);
                    out.first = line;
                }
            }
        }
    }
    out.entries = vm.entries.size();
    out.pairSets = vm.pairs.size() + vm.eyePairMaps.size() + vm.bufferPairs.size() + vm.eyePairs.size();
    out.bufferValues = vm.buffers.size();

    valueMap = savedMap;
    eyes[0] = savedEyes[0];
    eyes[1] = savedEyes[1];
    preGeometry[0] = savedGeom[0];
    preGeometry[1] = savedGeom[1];
    eyeBuffer[0] = savedBuffer[0];
    eyeBuffer[1] = savedBuffer[1];
    focusW = savedW;
    focusH = savedH;
    mapEye = savedMapEye;
    cutPhase = savedCut;
    roomPhase = savedRoom;
    roomScale = savedScale;
    cutReadsLastOutput = savedReads;
    hzbSize[0] = savedHzb[0];
    hzbSize[1] = savedHzb[1];
    fogGrid[0] = savedFog[0];
    fogGrid[1] = savedFog[1];
    fixCutUv = savedUv;
    return out.mismatches == 0;
}

int api_focus_test_cut_floats(const ApiFocusTestGeometry& g, bool uv, int outW_, int outH_, int eye, const float* in, float* out,
                              int n) {
    std::lock_guard guard(mutex);
    const ValueMap savedMap = valueMap;
    const float savedBuffer[2] = {eyeBuffer[0], eyeBuffer[1]}, savedOut[2] = {cutOutput[0], cutOutput[1]};
    const int savedW = focusW, savedH = focusH, savedMapEye = mapEye;
    const bool savedCut = cutPhase, savedRoom = roomPhase, savedUv = fixCutUv.load();
    const double savedScale = roomScale;
    const UINT savedHzb[2] = {hzbSize[0], hzbSize[1]}, savedFog[2] = {fogGrid[0], fogGrid[1]};
    const EyeGeometry savedGeom[2] = {preGeometry[0], preGeometry[1]};
    const EyeFocus savedEyes[2] = {eyes[0], eyes[1]};
    preGeometry[0].post = preGeometry[1].post = false;
    for (int e = 0; e < 2; ++e) {
        eyes[e].valid = true;
        eyes[e].eyeSize[0] = static_cast<float>(g.eyeW);
        eyes[e].eyeSize[1] = static_cast<float>(g.eyeH);
        eyes[e].eyeRectMin[0] = e ? static_cast<float>(g.eyeX1) : 0.0f;
        eyes[e].eyeRectMin[1] = 0;
    }
    eyes[0].now.a = 1;
    eyeBuffer[0] = static_cast<float>(g.bufferW);
    eyeBuffer[1] = static_cast<float>(g.bufferH);
    focusW = g.focusW;
    focusH = g.focusH;
    mapEye = -1;
    cutPhase = true;
    roomPhase = false;
    roomScale = 1;
    hzbSize[0] = hzbSize[1] = 0;
    fogGrid[0] = fogGrid[1] = 0;
    fixCutUv = uv;
    cutOutput[0] = static_cast<float>(outW_);
    cutOutput[1] = static_cast<float>(outH_);
    valueMap = ValueMap{};
    build_value_map();
    int changed = 0;
    std::memcpy(out, in, sizeof(float) * n);
    // as focus_cb's cut branches, in its order: the UV minimum beside its maximum, the targets' pairs kept, the eye's
    // pairs, the right eye's UV transform, then single values
    for (int i = 0; i < n; ++i) {
        if (valueMap.cutUv && (i & 1) == 0 && cut_edge_rect(in, static_cast<size_t>(i), static_cast<size_t>(n), eye, out)) {
            changed += 4;
            i += 3;
            continue;
        }
        if ((i & 1) == 0 && i + 1 < n) {
            const int cls = pair_class(in[i], in[i + 1]);
            double mx, my;
            if (cls == 1) {
                ++i;
                continue;
            }
            if (cls == 2 && eye_pair_map(in[i], in[i + 1], mx, my)) {
                set_like(in[i], mx, out[i]);
                set_like(in[i + 1], my, out[i + 1]);
                changed += 2;
                ++i;
                continue;
            }
        }
        double m;
        if (in[i] != 0 && std::isfinite(in[i]) && map_value(valueMap.entries, in[i], m, 2e-6)) {
            out[i] = static_cast<float>(m);
            ++changed;
        }
    }
    lastTestMap.entries = valueMap.entries;
    lastTestMap.pixels = valueMap.pixels;
    lastTestMap.ambiguous = valueMap.ambiguous;
    valueMap = savedMap;
    eyes[0] = savedEyes[0];
    eyes[1] = savedEyes[1];
    preGeometry[0] = savedGeom[0];
    preGeometry[1] = savedGeom[1];
    eyeBuffer[0] = savedBuffer[0];
    eyeBuffer[1] = savedBuffer[1];
    cutOutput[0] = savedOut[0];
    cutOutput[1] = savedOut[1];
    focusW = savedW;
    focusH = savedH;
    mapEye = savedMapEye;
    cutPhase = savedCut;
    roomPhase = savedRoom;
    roomScale = savedScale;
    hzbSize[0] = savedHzb[0];
    hzbSize[1] = savedHzb[1];
    fogGrid[0] = savedFog[0];
    fogGrid[1] = savedFog[1];
    fixCutUv = savedUv;
    return changed;
}


bool api_focus_test_grid(int e, std::vector<uint32_t>& values, uint32_t (&dims)[6]) {
    hooks::Bypass through;  // our Map below is no game's: our observers (which take `mutex`) stay out of it
    std::lock_guard guard(mutex);
    if (e < 0 || e > 1 || focusGrids[e].empty() || !lastGrid.found)
        return false;
    FocusGrid& fg = focusGrids[e].begin()->second;
    D3D11_BUFFER_DESC bd{};
    fg.buffer->GetDesc(&bd);
    bd.Usage = D3D11_USAGE_STAGING;
    bd.BindFlags = 0;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> staging;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (fg.format != DXGI_FORMAT_R32_UINT || FAILED(device->CreateBuffer(&bd, nullptr, &staging)))
        return false;
    context1->CopyResource(staging.Get(), fg.buffer.Get());
    if (FAILED(context1->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return false;
    values.assign(static_cast<const uint32_t*>(m.pData), static_cast<const uint32_t*>(m.pData) + bd.ByteWidth / 4);
    context1->Unmap(staging.Get(), 0);
    const uint32_t d[6] = {lastGrid.focus[0], lastGrid.focus[1], lastGrid.eye[2], lastGrid.focusShift, lastGrid.eye[0],
                           lastGrid.shift};
    std::memcpy(dims, d, sizeof(d));
    return true;
}

void api_focus_test_remake() {
    std::lock_guard guard(mutex);
    outputSizeChanged = true;
    softRemake = false;
}

void api_focus_test_more_gates(unsigned n) {
    std::lock_guard guard(mutex);
    config.gateSamples = gatesTaken + n;
    config.gateFirst = 0;
    config.gateEvery = 1;
}

void api_focus_test_switch(int which) {
    std::lock_guard guard(mutex);
    flip_switch(which);
}

void api_focus_test_dump() {
    std::lock_guard guard(mutex);
    dumpArmed = true;
}

void api_focus_test_set_composed(bool on) {
    std::lock_guard guard(mutex);
    config.composed = on;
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

namespace {
DXGI_FORMAT typeless_of(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        default: return f;
    }
}

// A typeless family's UNORM (or float) view format: a format whose value is copied as it is (no sRGB conversion either
// way: the bytes' encoding is the game's). UNKNOWN for one the atlas doesn't convert.
DXGI_FORMAT plain_view_of(DXGI_FORMAT typeless) {
    switch (typeless) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

// [experiment] acc_tone_any_final_format: a focus view's final image whose format can't be copied beside the eyes' (a
// 10-bit final image, the eyes' submitted images 8-bit, or the other way) is drawn into the atlas instead, texel for
// texel through plain views (plain_view_of: the values as they are, 10 bits to 8 rounded). False: not drawn.
ComPtr<ID3D11VertexShader> atlasConvertVs;
ComPtr<ID3D11PixelShader> atlasConvertPs;
ComPtr<ID3D11Buffer> atlasConvertParams;
ComPtr<ID3D11RasterizerState> atlasConvertRaster;
ComPtr<ID3D11RenderTargetView> atlasRtv;
unsigned atlasConvertLogged = 0;
bool atlas_convert(ID3D11Texture2D* src, const D3D11_BOX& box, UINT dx, UINT dy) {
    if (!atlasConvertPs) {
        static const char kHlsl[] = R"(
cbuffer P : register(b0) { int4 Offset; };  // xy: the source box's corner, zw: the atlas's
Texture2D<float4> Source : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }
float4 ps(float4 pos : SV_Position) : SV_Target { return Source.Load(int3(int2(pos.xy) - Offset.zw + Offset.xy, 0)); }
)";
        ComPtr<ID3DBlob> v, f, errors;
        const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "acc_atlas_convert", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &v, &errors)) ||
            FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "acc_atlas_convert", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &f, &errors)) ||
            FAILED(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &atlasConvertVs)) ||
            FAILED(device->CreatePixelShader(f->GetBufferPointer(), f->GetBufferSize(), nullptr, &atlasConvertPs)) ||
            FAILED(device->CreateBuffer(&bd, nullptr, &atlasConvertParams)) ||
            FAILED(device->CreateRasterizerState(&rd, &atlasConvertRaster))) {
            atlasConvertPs.Reset();
            simqvfr::log_line("acc api focus: the atlas's format conversion couldn't be made");
            return false;
        }
    }
    D3D11_TEXTURE2D_DESC sd{}, ad{};
    src->GetDesc(&sd);
    atlas->GetDesc(&ad);
    const DXGI_FORMAT in = plain_view_of(typeless_of(sd.Format)), out = plain_view_of(ad.Format);
    if (in == DXGI_FORMAT_UNKNOWN || out == DXGI_FORMAT_UNKNOWN || !(ad.BindFlags & D3D11_BIND_RENDER_TARGET))
        return false;
    if (!atlasRtv) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = out;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device->CreateRenderTargetView(atlas.Get(), &rv, &atlasRtv)))
            return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = in;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device->CreateShaderResourceView(src, &sv, &srv)))
        return false;
    const int32_t offset[4] = {static_cast<int32_t>(box.left), static_cast<int32_t>(box.top), static_cast<int32_t>(dx),
                               static_cast<int32_t>(dy)};
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    context1->UpdateSubresource(atlasConvertParams.Get(), 0, nullptr, offset, 0, 0);
    ID3D11RenderTargetView* rtv = atlasRtv.Get();
    context1->OMSetRenderTargets(1, &rtv, nullptr);
    context1->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context1->OMSetDepthStencilState(nullptr, 0);
    context1->IASetInputLayout(nullptr);
    context1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context1->VSSetShader(atlasConvertVs.Get(), nullptr, 0);
    context1->GSSetShader(nullptr, nullptr, 0);
    context1->HSSetShader(nullptr, nullptr, 0);
    context1->DSSetShader(nullptr, nullptr, 0);
    context1->PSSetShader(atlasConvertPs.Get(), nullptr, 0);
    ID3D11Buffer* cb = atlasConvertParams.Get();
    context1->PSSetConstantBuffers(0, 1, &cb);
    ID3D11ShaderResourceView* s0 = srv.Get();
    context1->PSSetShaderResources(0, 1, &s0);
    context1->RSSetState(atlasConvertRaster.Get());
    const D3D11_VIEWPORT vp = {static_cast<float>(dx), static_cast<float>(dy), static_cast<float>(box.right - box.left),
                               static_cast<float>(box.bottom - box.top), 0, 1};
    context1->RSSetViewports(1, &vp);
    context1->Draw(3, 0);
    if (atlasConvertLogged++ == 0)
        simqvfr::logf("acc api focus: the focus views' final image (format %d) drawn into the atlas (format %d, view %d) "
                      "texel for texel: its format can't be copied beside the eyes' (acc_tone_any_final_format)",
                      static_cast<int>(sd.Format), static_cast<int>(ad.Format), static_cast<int>(out));
    return true;
}

ID3D11Texture2D* refuse_atlas(const char* why) {
    ++atlasRefused;
    if (atlasRefusal != why)
        simqvfr::logf("acc api focus: not composed (%s): the headset shows ACC's eyes alone", why);
    atlasRefusal = why;
    return nullptr;
}
}  // namespace


// ---- The atlas ring (development builds): the last 120 frames' atlases (eyes and focus views) at 1/8 size, written
// at Ctrl+Alt+D to logs\captures\acc-atlas-ring-<frame>.raw (header 'QVRA', width, height, count, then the frames
// oldest first, RGBA8 rows). The road's black pieces in the focus views come and go within frames; the press after
// seeing one keeps it (2026-11-25).
constexpr UINT kRingFrames = 120, kRingScale = 8;
ComPtr<ID3D11ComputeShader> ringCs;
ComPtr<ID3D11Buffer> ringParams;
struct Ring {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11UnorderedAccessView> uav;
    UINT w = 0, h = 0;
    uint64_t pushed = 0;
    std::vector<uint64_t> frameOf;
};
Ring rings[4];  // 0 the atlas, 1 the focus views' shadow-mask twin, 2 the eyes' own shadow mask, 3 focus scene colour
const char* const kRingNames[4] = {"atlas", "mask-twin", "mask-eye", "focus-lit"};
void ring_push_into(Ring& r, ID3D11Texture2D* atlasTex, DXGI_FORMAT typed);
void ring_push(ID3D11Texture2D* atlasTex, DXGI_FORMAT typed) {
    ring_push_into(rings[0], atlasTex, typed);
    for (int k = 1; k < 4; ++k) {
        ID3D11Texture2D* t = k == 1 ? maskTwinNow.Get() : k == 2 ? maskGameNow.Get() : afterLights.Get();
        if (!t)
            continue;
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        ring_push_into(rings[k], t, d.Format);
    }
    maskTwinNow.Reset();
    maskGameNow.Reset();
}
void ring_push_into(Ring& r, ID3D11Texture2D* atlasTex, DXGI_FORMAT typed) {
    ComPtr<ID3D11Texture2D>& ringTex = r.tex;
    ComPtr<ID3D11UnorderedAccessView>& ringUav = r.uav;
    UINT& ringW = r.w;
    UINT& ringH = r.h;
    uint64_t& ringPushed = r.pushed;
    std::vector<uint64_t>& ringFrameOf = r.frameOf;
    if (!device || !context1)
        return;
    D3D11_TEXTURE2D_DESC ad{};
    atlasTex->GetDesc(&ad);
    const UINT w = ad.Width / kRingScale, h = ad.Height / kRingScale;
    if (!ringCs) {
        static const char kCs[] = R"(
Texture2D<float4> Source : register(t0);
RWTexture2DArray<unorm float4> Target : register(u0);
cbuffer P : register(b0) { uint4 SizeSlice; };
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= SizeSlice.x || id.y >= SizeSlice.y)
        return;
    float4 c = Source.Load(int3(id.xy * 8 + 4, 0));
    Target[uint3(id.xy, SizeSlice.z)] = saturate(c);
}
)";
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_atlas_ring", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ringCs)) ||
            FAILED(device->CreateBuffer(&bd, nullptr, &ringParams))) {
            ringCs.Reset();
            simqvfr::log_line("acc api focus: the atlas ring: its shader couldn't be made");
            return;
        }
    }
    if (!ringTex || ringW != w || ringH != h) {
        ringTex.Reset();
        ringUav.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = kRingFrames;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &ringTex)) ||
            FAILED(device->CreateUnorderedAccessView(ringTex.Get(), nullptr, &ringUav))) {
            ringTex.Reset();
            simqvfr::log_line("acc api focus: the atlas ring: its texture couldn't be made");
            return;
        }
        ringW = w;
        ringH = h;
        ringPushed = 0;
        ringFrameOf.assign(kRingFrames, 0);
    }
    // (the swapchain images may be typeless: a view needs a type)
    switch (typed) {
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: typed = DXGI_FORMAT_B8G8R8A8_UNORM; break;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: typed = DXGI_FORMAT_R8G8B8A8_UNORM; break;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: typed = DXGI_FORMAT_R10G10B10A2_UNORM; break;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: typed = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
        default: break;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = typed;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> src;
    if (const HRESULT hr = device->CreateShaderResourceView(atlasTex, &sd, &src); FAILED(hr)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            simqvfr::logf("acc api focus: the atlas ring: no view of the atlas (format %d, hr 0x%08lx)",
                          static_cast<int>(typed), static_cast<unsigned long>(hr));
        }
        return;
    }
    const UINT slice = static_cast<UINT>(ringPushed % kRingFrames);
    ringFrameOf[slice] = fs.frame;
    const UINT params[4] = {w, h, slice, 0};
    hooks::Bypass through;
    ID3D11ComputeShader* oldCs = nullptr;
    ID3D11ClassInstance* inst[256];
    UINT nInst = 256;
    context1->CSGetShader(&oldCs, inst, &nInst);
    ID3D11ShaderResourceView* oldSrv = nullptr;
    context1->CSGetShaderResources(0, 1, &oldSrv);
    ID3D11UnorderedAccessView* oldUav = nullptr;
    context1->CSGetUnorderedAccessViews(0, 1, &oldUav);
    ID3D11Buffer* oldCb = nullptr;
    context1->CSGetConstantBuffers(0, 1, &oldCb);
    context1->UpdateSubresource(ringParams.Get(), 0, nullptr, params, 0, 0);
    context1->CSSetShader(ringCs.Get(), nullptr, 0);
    ID3D11ShaderResourceView* s0 = src.Get();
    context1->CSSetShaderResources(0, 1, &s0);
    ID3D11UnorderedAccessView* u0 = ringUav.Get();
    context1->CSSetUnorderedAccessViews(0, 1, &u0, nullptr);
    ID3D11Buffer* b0 = ringParams.Get();
    context1->CSSetConstantBuffers(0, 1, &b0);
    context1->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    context1->CSSetShader(oldCs, inst, nInst);
    context1->CSSetShaderResources(0, 1, &oldSrv);
    context1->CSSetUnorderedAccessViews(0, 1, &oldUav, nullptr);
    context1->CSSetConstantBuffers(0, 1, &oldCb);
    if (oldCs) oldCs->Release();
    for (UINT i = 0; i < nInst; ++i)
        if (inst[i]) inst[i]->Release();
    if (oldSrv) oldSrv->Release();
    if (oldUav) oldUav->Release();
    if (oldCb) oldCb->Release();
    ++ringPushed;
}
void ring_write_one(int k);
void ring_write() {
    for (int k = 0; k < 4; ++k)
        ring_write_one(k);
}
void ring_write_one(int k) {
    Ring& r = rings[k];
    ComPtr<ID3D11Texture2D>& ringTex = r.tex;
    UINT& ringW = r.w;
    UINT& ringH = r.h;
    uint64_t& ringPushed = r.pushed;
    std::vector<uint64_t>& ringFrameOf = r.frameOf;
    if (!ringTex || !ringPushed) {
        simqvfr::logf("acc api focus: the %s ring: nothing to write (%s)", kRingNames[k], ringTex ? "no frame yet" : "not made");
        return;
    }
    hooks::Bypass through;
    D3D11_TEXTURE2D_DESC td{};
    ringTex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &staging)))
        return;
    context1->CopyResource(staging.Get(), ringTex.Get());
    const uint64_t count = std::min<uint64_t>(ringPushed, kRingFrames);
    const uint64_t newest = ringFrameOf[(ringPushed - 1) % kRingFrames];
    const std::string nm = kRingNames[k];
    const std::wstring path = std::wstring(simqvfr::log_directory()) + L"\\captures\\acc-" +
                              std::wstring(nm.begin(), nm.end()) + L"-ring-" + std::to_wstring(newest) + L".raw";
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f)
        return;
    const uint32_t head[4] = {0x41525651u, ringW, ringH, static_cast<uint32_t>(count)};
    std::fwrite(head, sizeof(head), 1, f);
    for (uint64_t ringAt = ringPushed - count; ringAt < ringPushed; ++ringAt) {
        const UINT slice = static_cast<UINT>(ringAt % kRingFrames);
        const uint64_t frameOf = ringFrameOf[slice];
        std::fwrite(&frameOf, sizeof(frameOf), 1, f);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context1->Map(staging.Get(), slice, D3D11_MAP_READ, 0, &m))) {
            for (UINT y = 0; y < ringH; ++y)
                std::fwrite(static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, 1, ringW * 4, f);
            context1->Unmap(staging.Get(), slice);
        }
    }
    std::fclose(f);
    simqvfr::logf("acc api focus: the last %llu frames' %s images (1/%u size) in %ls",
                  static_cast<unsigned long long>(count), kRingNames[k], kRingScale, path.c_str());
}

// ---- Phase 6 (accset5): the picture probe (C1) and the step pictures (C2) ---------------------------------------
// A compute pass that box-filters a rectangle of a texture into a smaller RGBA8 one (4 x 4 samples a texel), the values
// as stored (a plain view of the source: 8- or 10-bit as the eye sees them, floats clamped to 0..1). Read back:
// once a second its 64 x 64 of each of the atlas's four views (the brightness probe, without waiting: the copy read a
// frame or more later), and at a step's captures each view at 640 wide (written as PNG, waited for).
struct PictureGpu {
    ComPtr<ID3D11ComputeShader> cs;
    ComPtr<ID3D11Buffer> params;
    bool failed = false;
};
PictureGpu pictureGpu;
bool picture_gpu(ID3D11Device* dev) {
    if (pictureGpu.cs)
        return true;
    if (pictureGpu.failed)
        return false;
    static const char kCs[] = R"(
Texture2D<float4> Source : register(t0);
RWTexture2D<unorm float4> Target : register(u0);
cbuffer P : register(b0) { float4 SrcRect; uint4 DstRect; };  // source x, y, w, h (texels); target x, y, w, h
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= DstRect.z || id.y >= DstRect.w)
        return;
    float4 sum = 0;
    for (uint j = 0; j < 4; ++j)
        for (uint i = 0; i < 4; ++i) {
            float2 p = SrcRect.xy + (float2(id.xy) + (float2(i, j) + 0.5) / 4) * SrcRect.zw / float2(DstRect.zw);
            sum += Source.Load(int3(int2(p), 0));
        }
    Target[DstRect.xy + id.xy] = float4(saturate(sum.rgb / 16), 1);
}
)";
    ComPtr<ID3DBlob> code, errors;
    const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_picture", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
        FAILED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &pictureGpu.cs)) ||
        FAILED(dev->CreateBuffer(&bd, nullptr, &pictureGpu.params))) {
        pictureGpu = PictureGpu{};
        pictureGpu.failed = true;
        simqvfr::log_line("acc picture: the picture probe's compute pass couldn't be made (no picture lines)");
        return false;
    }
    return true;
}
struct PictureRect {
    UINT x = 0, y = 0, w = 0, h = 0;
};
// `src`'s rectangles into `dst` (an RGBA8 UAV texture): rects[i] into (dx[i], dy[i]) (dy null: 0) at dw[i] x dh[i].
// False: not drawn.
bool picture_draw(ID3D11Device* dev, ID3D11DeviceContext* c, ID3D11Texture2D* src, const PictureRect* rects, int n,
                  ID3D11UnorderedAccessView* dst, const UINT* dx, const UINT* dy, const UINT* dw, const UINT* dh) {
    if (!picture_gpu(dev))
        return false;
    D3D11_TEXTURE2D_DESC sd{};
    src->GetDesc(&sd);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = plain_view_of(typeless_of(sd.Format));
    if (sv.Format == DXGI_FORMAT_UNKNOWN)
        sv.Format = sd.Format;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (!(sd.BindFlags & D3D11_BIND_SHADER_RESOURCE) || sd.SampleDesc.Count != 1 ||
        FAILED(dev->CreateShaderResourceView(src, &sv, &srv)))
        return false;
    hooks::Bypass through;
    simqvfr::StateGuard guard(c);
    c->CSSetShader(pictureGpu.cs.Get(), nullptr, 0);
    ID3D11ShaderResourceView* s0 = srv.Get();
    c->CSSetShaderResources(0, 1, &s0);
    c->CSSetUnorderedAccessViews(0, 1, &dst, nullptr);
    ID3D11Buffer* cb = pictureGpu.params.Get();
    c->CSSetConstantBuffers(0, 1, &cb);
    for (int i = 0; i < n; ++i) {
        if (!rects[i].w || !rects[i].h || !dw[i] || !dh[i])
            continue;
        struct {
            float src[4];
            uint32_t dst[4];
        } prm = {{static_cast<float>(rects[i].x), static_cast<float>(rects[i].y), static_cast<float>(rects[i].w),
                  static_cast<float>(rects[i].h)},
                 {dx[i], dy ? dy[i] : 0u, dw[i], dh[i]}};
        c->UpdateSubresource(pictureGpu.params.Get(), 0, nullptr, &prm, 0, 0);
        c->Dispatch((dw[i] + 7) / 8, (dh[i] + 7) / 8, 1);
    }
    return true;
}
bool picture_target(ID3D11Device* dev, UINT w, UINT h, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11UnorderedAccessView>& uav,
                    ComPtr<ID3D11Texture2D>& staging) {
    if (tex) {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        if (d.Width == w && d.Height == h)
            return true;
    }
    tex.Reset();
    uav.Reset();
    staging.Reset();
    D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)) || FAILED(dev->CreateUnorderedAccessView(tex.Get(), nullptr, &uav)))
        return false;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging))) {
        tex.Reset();
        uav.Reset();
        return false;
    }
    return true;
}
constexpr UINT kProbeCell = 64;  // each view's 64 x 64 for the brightness probe
struct PictureProbe {
    ComPtr<ID3D11Texture2D> tex, staging;
    ComPtr<ID3D11UnorderedAccessView> uav;
    bool pending = false;
    int lastMirror = -1;  // the last sample's frame drew the mirror View
    bool valid[settings_trace::kPictureViews] = {};
    double lastMs = -1e18;
    ComPtr<ID3D11Texture2D> pngTex, pngStaging;
    ComPtr<ID3D11UnorderedAccessView> pngUav;
} pictureProbe;
// The probe's readback as a sample (the four 64 x 64 cells side by side).
settings_trace::PictureSample picture_stats_of(const D3D11_MAPPED_SUBRESOURCE& m, const bool (&valid)[settings_trace::kPictureViews]) {
    settings_trace::PictureSample s;
    for (int v = 0; v < settings_trace::kPictureViews; ++v) {
        if (!valid[v])
            continue;
        s.valid[v] = true;
        settings_trace::picture_stats(static_cast<const uint8_t*>(m.pData) + v * kProbeCell * 4, kProbeCell, kProbeCell,
                                      m.RowPitch, false, s.luma[v], s.black[v]);
    }
    return s;
}
// The four views' rectangles in the atlas, as api_focus_atlas lays them out.
void picture_rects(int cw, int ch, const XrRect2Di (&eyeRect)[2], PictureRect (&r)[settings_trace::kPictureViews]) {
    for (int e = 0; e < 2; ++e) {
        r[e] = {static_cast<UINT>(e * cw), 0, static_cast<UINT>(eyeRect[e].extent.width), static_cast<UINT>(eyeRect[e].extent.height)};
        r[e + 2] = {static_cast<UINT>(e * cw), static_cast<UINT>(ch), static_cast<UINT>(outW), static_cast<UINT>(outH)};
    }
}
// Once a second (the trace on): the four views' 64 x 64 drawn and copied; the copy read without waiting at a later frame.
void picture_probe(ID3D11Texture2D* src, const PictureRect (&rects)[settings_trace::kPictureViews]) {
    hooks::Bypass through;  // our Map and copies are no game's: our observers (which take `mutex`, held) stay out
    PictureProbe& p = pictureProbe;
    if (p.pending) {
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = context1->Map(p.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return;
        p.pending = false;
        if (SUCCEEDED(hr)) {
            settings_trace::PictureSample sample = picture_stats_of(m, p.valid);
            sample.mirror = p.lastMirror;
            context1->Unmap(p.staging.Get(), 0);
            focus_trace::picture_sample(sample);
        }
    }
    const double now = qpc_ms();
    if (now - p.lastMs < 1000)
        return;
    // (alternately a frame with ACC's mirror View and one without, waiting up to half a second for the other kind: the
    // focus views by those frames, the mirror flicker)
    const int mirrorNow = focus_trace::mirror_this_frame() ? 1 : 0;
    if (p.lastMirror >= 0 && mirrorNow == p.lastMirror && now - p.lastMs < 1500)
        return;
    p.lastMs = now;
    p.lastMirror = mirrorNow;
    if (!picture_target(device.Get(), kProbeCell * settings_trace::kPictureViews, kProbeCell, p.tex, p.uav, p.staging))
        return;
    UINT dx[settings_trace::kPictureViews], dw[settings_trace::kPictureViews], dh[settings_trace::kPictureViews];
    for (int v = 0; v < settings_trace::kPictureViews; ++v) {
        dx[v] = v * kProbeCell;
        dw[v] = dh[v] = kProbeCell;
        p.valid[v] = rects[v].w > 0 && rects[v].h > 0;
    }
    if (!picture_draw(device.Get(), context1.Get(), src, rects, settings_trace::kPictureViews, p.uav.Get(), dx, nullptr, dw, dh))
        return;
    context1->CopyResource(p.staging.Get(), p.tex.Get());
    p.pending = true;
}
// The step pictures asked for (focus_trace::picture_wanted): the four views and, at a Mirrors step, the mirror View's
// own image, each at most 640 wide, as launchN-stepK-fixesON|OFF-VIEW.png in logs\pictures. Drawn one below the other
// into one texture and read back with one wait; the PNGs written on a thread of their own (the frame isn't held for
// them); 60 MB a launch at most (pictureBytes: their files' sizes).
std::atomic<uint64_t> pictureBytes{0};
constexpr UINT kPicturesHigh = 4096;
void step_pictures(ID3D11Texture2D* src, const PictureRect (&rects)[settings_trace::kPictureViews]) {
    std::string lead;
    bool mirror = false;
    if (!focus_trace::picture_wanted(lead, mirror))
        return;
    hooks::Bypass through;  // (as picture_probe)
    if (pictureBytes.load() >= settings_trace::kPictureBudgetBytes) {
        focus_trace::picture_line("acc picture: the launch's 60 MB of pictures reached: none for " + lead);
        return;
    }
    struct Item {
        ID3D11Texture2D* tex;
        PictureRect r;
        std::string view;
        UINT y = 0, pw = 0, ph = 0;
    };
    std::vector<Item> items;
    UINT y = 0;
    std::string missing;
    const auto add = [&](ID3D11Texture2D* t, const PictureRect& r, const char* view) {
        unsigned pw = 0, ph = 0;
        settings_trace::picture_size(r.w, r.h, pw, ph);
        if (y + ph > kPicturesHigh)
            return;
        items.push_back({t, r, view, y, pw, ph});
        y += ph;
    };
    for (int v = 0; v < settings_trace::kPictureViews; ++v)
        if (rects[v].w && rects[v].h)
            add(src, rects[v], settings_trace::kPictureFiles[v]);
    if (mirror) {
        if (ID3D11Texture2D* m = focus_trace::mirror_image()) {
            D3D11_TEXTURE2D_DESC md{};
            m->GetDesc(&md);
            add(m, PictureRect{0, 0, md.Width, md.Height}, "mirror");
        } else {
            missing = "; no mirror View's image seen (none drawn yet this launch)";
        }
    }
    PictureProbe& p = pictureProbe;
    if (items.empty() || !picture_target(device.Get(), settings_trace::kPictureWidth, kPicturesHigh, p.pngTex, p.pngUav, p.pngStaging))
        return;
    std::string notDrawn;
    for (const Item& it : items) {
        const UINT dx = 0, dy = it.y, dw = it.pw, dh = it.ph;
        if (!picture_draw(device.Get(), context1.Get(), it.tex, &it.r, 1, p.pngUav.Get(), &dx, &dy, &dw, &dh))
            notDrawn += " " + it.view;
    }
    const D3D11_BOX box = {0, 0, 0, settings_trace::kPictureWidth, y, 1};
    context1->CopySubresourceRegion(p.pngStaging.Get(), 0, 0, 0, 0, p.pngTex.Get(), 0, &box);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(p.pngStaging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    struct Png {
        std::wstring path;
        std::vector<uint8_t> bgra;
        unsigned w, h;
    };
    std::vector<Png> pngs;
    const std::filesystem::path dir = std::filesystem::path(simqvfr::log_directory()) / L"pictures";
    for (const Item& it : items) {
        Png png;
        const std::string name = lead + "-" + it.view + ".png";
        png.path = (dir / std::wstring(name.begin(), name.end())).wstring();
        png.w = it.pw;
        png.h = it.ph;
        png.bgra.resize(static_cast<size_t>(it.pw) * it.ph * 4);
        for (unsigned yy = 0; yy < it.ph; ++yy) {
            const uint8_t* row = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(it.y + yy) * m.RowPitch;
            for (unsigned x = 0; x < it.pw; ++x) {
                uint8_t* o = &png.bgra[(static_cast<size_t>(yy) * it.pw + x) * 4];
                o[0] = row[x * 4 + 2];
                o[1] = row[x * 4 + 1];
                o[2] = row[x * 4 + 0];
                o[3] = 255;
            }
        }
        pngs.push_back(std::move(png));
    }
    context1->Unmap(p.pngStaging.Get(), 0);
    char t[240];
    std::snprintf(t, sizeof(t), "acc picture: %zu pictures %s-*.png going to logs\\pictures (the launch's pictures so far %.1f MB of 60)",
                  pngs.size(), lead.c_str(), pictureBytes.load() / 1048576.0);
    focus_trace::picture_line(std::string(t) + (notDrawn.empty() ? "" : "; not drawn:" + notDrawn) + missing);
    std::thread([dir, pngs = std::move(pngs)]() mutable {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        for (Png& png : pngs) {
            if (pictureBytes.load() >= settings_trace::kPictureBudgetBytes)
                break;
            if (!simqvfr::write_png_bgra(png.path, png.bgra, png.w, png.h))
                continue;
            const uint64_t bytes = std::filesystem::file_size(png.path, ec);
            if (!ec)
                pictureBytes += bytes;
        }
    }).detach();
}

unsigned atlasCornerLogged = 0, atlasUpscaledLogged = 0;
// The cut drew this frame's eyes in their corner (as cut_now's frame-wide conditions; not its per-draw phase)
bool cut_now_for_atlas() {
    return config.composed && (cutScale < 0.999 || roomScale > 1.001) && cutW > 16 && cutH > 16 && cut_runs() &&
           !cutSuppressed && !cutHeldOff;
}
// [experiment] acc_rt_mark (Ctrl+Alt+K: "acc mark: frame N, phase X" and this atlas's picture) and acc_rt_phase_pictures
// (one atlas picture halfway through each of the A/B's first nine phases): test packages only, off by default (no
// capture unless asked). The four views at most 640 wide each, one below the other, as one PNG in logs\captures; the
// frames they cost are left out of the A/B's counts (rtSkipFrames).
bool rtMarkOn = false, rtPhasePicturesOn = false;
std::string rtPictureWanted;  // the next atlas's picture (its file name without .png), empty: none
unsigned rtPicturesTaken = 0;
struct RtPicture {
    ComPtr<ID3D11Texture2D> tex, staging;
    ComPtr<ID3D11UnorderedAccessView> uav;
} rtPicture;
void rt_atlas_picture(ID3D11Texture2D* src, const PictureRect (&rects)[settings_trace::kPictureViews]) {
    const std::string name = std::move(rtPictureWanted);
    rtPictureWanted.clear();
    if (rtPicturesTaken >= 40) {
        simqvfr::logf("acc picture: %s not taken (40 pictures this launch already)", name.c_str());
        return;
    }
    hooks::Bypass through;
    rtSkipFrames = 3;
    UINT dx[settings_trace::kPictureViews], dy[settings_trace::kPictureViews], dw[settings_trace::kPictureViews],
        dh[settings_trace::kPictureViews];
    UINT y = 0;
    for (int v = 0; v < settings_trace::kPictureViews; ++v) {
        unsigned pw = 0, ph = 0;
        if (rects[v].w && rects[v].h)
            settings_trace::picture_size(rects[v].w, rects[v].h, pw, ph);
        dx[v] = 0;
        dy[v] = y;
        dw[v] = pw;
        dh[v] = ph;
        y += ph;
    }
    if (!y || !picture_target(device.Get(), settings_trace::kPictureWidth, y, rtPicture.tex, rtPicture.uav, rtPicture.staging) ||
        !picture_draw(device.Get(), context1.Get(), src, rects, settings_trace::kPictureViews, rtPicture.uav.Get(), dx, dy, dw, dh)) {
        simqvfr::logf("acc picture: %s not taken (the picture pass couldn't be made)", name.c_str());
        return;
    }
    context1->CopyResource(rtPicture.staging.Get(), rtPicture.tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(rtPicture.staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    const unsigned w = settings_trace::kPictureWidth;
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * y * 4);
    for (UINT yy = 0; yy < y; ++yy) {
        const uint8_t* row = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(yy) * m.RowPitch;
        for (unsigned x = 0; x < w; ++x) {
            uint8_t* o = &bgra[(static_cast<size_t>(yy) * w + x) * 4];
            o[0] = row[x * 4 + 2];
            o[1] = row[x * 4 + 1];
            o[2] = row[x * 4 + 0];
            o[3] = 255;
        }
    }
    context1->Unmap(rtPicture.staging.Get(), 0);
    ++rtPicturesTaken;
    const std::wstring path = captures_path(std::wstring(name.begin(), name.end()) + L".png");
    simqvfr::logf("acc picture: %s.png (the eyes, then the focus views, each at most %u wide) going to logs\\captures",
                  name.c_str(), w);
    std::thread([path, bgra = std::move(bgra), w, y]() mutable { simqvfr::write_png_bgra(path, bgra, w, y); }).detach();
}
ID3D11Texture2D* api_focus_atlas(ID3D11Texture2D* const (&eyesIn)[2], const XrRect2Di (&rects)[2], float (&uv)[4][4]) {
    std::lock_guard guard(mutex);
    if (GetCurrentThreadId() == renderThread)
        sticky_flush(kStickyFrameEnd);  // (acc_rt_mvr_sticky: the layer's work never under our MVR state)
    if (!config.composed || !device || !context1)
        return nullptr;
    if (!haveRecord || recordFrame != fs.frame || atlasTaken == recordFrame)
        return refuse_atlas("no focus views this frame");
    if (GetCurrentThreadId() != renderThread)
        return refuse_atlas("xrEndFrame is not on the thread ACC draws on");
    if (!eyesIn[0] || !eyesIn[1] || !focusSource[0] || !focusSource[1])
        return nullptr;
    D3D11_TEXTURE2D_DESC ed{}, fd{};
    eyesIn[0]->GetDesc(&ed);
    focusSource[0]->GetDesc(&fd);
    // (acc_tone_any_final_format: a focus image of another format family is drawn in, atlas_convert)
    const bool convert = typeless_of(ed.Format) != typeless_of(fd.Format);
    if ((convert && (!fixToneAny.load(std::memory_order_relaxed) || plain_view_of(typeless_of(ed.Format)) == DXGI_FORMAT_UNKNOWN ||
                     plain_view_of(typeless_of(fd.Format)) == DXGI_FORMAT_UNKNOWN)) ||
        ed.SampleDesc.Count != 1)
        return refuse_atlas("the eyes' and the focus views' images don't copy into one texture");
    // Without ACC's DLSS but with the room (api_focus_set_room_no_dlss): its final image holds each eye at the
    // periphery's size in its corner (the cut ran to the end), eye 1 at cutW + the gap; the rest is the room.
    XrRect2Di eyeRect[2] = {rects[0], rects[1]};
    // (acc_cut_uv_rewrite: each eye's size as handed over, the O of the cut's output ratios; the map is built again when
    // it changes)
    cutOutput[0] = static_cast<float>(rects[0].extent.width);
    cutOutput[1] = static_cast<float>(rects[0].extent.height);
    // ... unless ACC upscaled its eyes after the cut (FSR: their final image at the offered size, upscaled from the cut's
    // corner, 2026-12-02 phase 5 rig room-fsr-*): the eyes then as submitted, whole
    const bool upscaledAfterCut = std::fabs(rects[0].extent.width - eyes[0].eyeSize[0]) > 1.5f && eyes[0].eyeSize[0] > 16;
    if (roomNoDlss && upscaledAfterCut && atlasUpscaledLogged++ == 0)
        simqvfr::logf("acc api focus: the eyes taken whole from their final image (%dx%d at %d and %dx%d at %d): ACC upscaled "
                      "them after the cut (its eyes drawn at %gx%g, FSR)", rects[0].extent.width, rects[0].extent.height,
                      rects[0].offset.x, rects[1].extent.width, rects[1].extent.height, rects[1].offset.x, eyes[0].eyeSize[0],
                      eyes[0].eyeSize[1]);
    if (roomNoDlss && cut_now_for_atlas() && !upscaledAfterCut) {
        for (int e = 0; e < 2; ++e) {
            eyeRect[e].offset.x = e == 0 ? 0 : cutW + cutGap;
            eyeRect[e].offset.y = 0;
            eyeRect[e].extent.width = cutW;
            eyeRect[e].extent.height = cutH;
        }
        if (atlasCornerLogged++ == 0)
            simqvfr::logf("acc api focus: the eyes taken from their final image's corner (%dx%d, eye 1 at %d; ACC submitted "
                          "%dx%d at %d and %dx%d at %d)", cutW, cutH, cutW + cutGap, rects[0].extent.width,
                          rects[0].extent.height, rects[0].offset.x, rects[1].extent.width, rects[1].extent.height,
                          rects[1].offset.x);
    }
    int eyeW = 0, eyeH = 0;
    for (int e = 0; e < 2; ++e) {
        eyeW = std::max(eyeW, static_cast<int>(eyeRect[e].extent.width));
        eyeH = std::max(eyeH, static_cast<int>(eyeRect[e].extent.height));
    }
    const int cw = std::max(eyeW, outW), ch = std::max(eyeH, outH);
    D3D11_TEXTURE2D_DESC have{};
    if (atlas)
        atlas->GetDesc(&have);
    if (!atlas || have.Width != static_cast<UINT>(2 * cw) || have.Height != static_cast<UINT>(2 * ch) ||
        have.Format != typeless_of(ed.Format) || (convert && !(have.BindFlags & D3D11_BIND_RENDER_TARGET))) {
        atlas.Reset();
        atlasRtv.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(2 * cw);
        td.Height = static_cast<UINT>(2 * ch);
        td.MipLevels = td.ArraySize = 1;
        td.Format = typeless_of(ed.Format);
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (convert ? D3D11_BIND_RENDER_TARGET : 0u);
        if (FAILED(device->CreateTexture2D(&td, nullptr, &atlas)))
            return refuse_atlas("the atlas couldn't be made");
        cell[0] = cw;
        cell[1] = ch;
        simqvfr::logf("acc api focus: the layer composes from an atlas %ux%u (format %d): eyes %dx%d, focus views %dx%d",
                      td.Width, td.Height, static_cast<int>(td.Format), eyeW, eyeH, outW, outH);
    }
    // Each focus view's image holds it at its shown size: not on a frame where it is still at the drawn size (our DLSS
    // not run yet: the first frames, a new size). 2026-11-28: at 300% the shown 3114x2500 box was copied out of a
    // 3080x1248 drawn-size image (undefined, the device lost); no composition that frame.
    for (int e = 0; e < 2; ++e) {
        D3D11_TEXTURE2D_DESC sd{};
        focusSource[e]->GetDesc(&sd);
        if (static_cast<UINT>(out_x0(e) + outW) > sd.Width || static_cast<UINT>(outH) > sd.Height)
            return refuse_atlas("the focus views' images aren't at their shown size this frame (our DLSS not run yet)");
    }
    for (int e = 0; e < 2; ++e) {
        const XrRect2Di& r = eyeRect[e];
        const D3D11_BOX eyeBox = {static_cast<UINT>(r.offset.x), static_cast<UINT>(r.offset.y), 0,
                                  static_cast<UINT>(r.offset.x + r.extent.width), static_cast<UINT>(r.offset.y + r.extent.height), 1};
        simqvfr::copy_region(context1, atlas.Get(), 0, static_cast<UINT>(e * cw), 0, 0, eyesIn[e], 0, &eyeBox, "api_focus.cpp:12953");
        const D3D11_BOX focusBox = {static_cast<UINT>(out_x0(e)), 0, 0, static_cast<UINT>(out_x0(e) + outW),
                                    static_cast<UINT>(outH), 1};
        D3D11_TEXTURE2D_DESC sd{};
        focusSource[e]->GetDesc(&sd);
        if (typeless_of(sd.Format) == typeless_of(ed.Format))
            simqvfr::copy_region(context1, atlas.Get(), 0, static_cast<UINT>(e * cw), static_cast<UINT>(ch), 0, focusSource[e].Get(), 0,
                                 &focusBox, "api_focus.cpp:12956");
        else if (!atlas_convert(focusSource[e].Get(), focusBox, static_cast<UINT>(e * cw), static_cast<UINT>(ch)))
            return refuse_atlas("the focus views' final image couldn't be drawn into the atlas in the eyes' format");
        const float aw = 2.0f * cw, ah = 2.0f * ch;
        const float outer[4] = {e * cw / aw, 0.0f, r.extent.width / aw, r.extent.height / ah};
        const float focus[4] = {e * cw / aw, ch / ah, outW / aw, outH / ah};
        std::memcpy(uv[e], outer, sizeof(outer));
        std::memcpy(uv[e + 2], focus, sizeof(focus));
    }
    atlasTaken = recordFrame;
    if (focus_trace::on) {  // phase 6: the brightness probe each second, the step pictures when asked
        PictureRect pr[settings_trace::kPictureViews];
        picture_rects(cw, ch, eyeRect, pr);
        picture_probe(atlas.Get(), pr);
        step_pictures(atlas.Get(), pr);
    }
    if (!rtPictureWanted.empty()) {  // acc_rt_mark / acc_rt_phase_pictures
        PictureRect pr[settings_trace::kPictureViews];
        picture_rects(cw, ch, eyeRect, pr);
        rt_atlas_picture(atlas.Get(), pr);
    }
    if constexpr (simqvfr::kDevBuild)
        ring_push(atlas.Get(), ed.Format);
    dump_texture(atlas.Get(), "atlas");
    if (atlasFrames++ == 0) {
        simqvfr::logf("acc api focus: frame %llu: the first four views handed to the layer's compositor",
                      static_cast<unsigned long long>(recordFrame));
        simqvfr::gpu_marks::arm(600);  // the first composed frames
    }
    atlasRefusal = nullptr;
    return atlas.Get();
}

void api_focus_set_gaze(const float (&tan)[2][2], const bool (&valid)[2], bool tracked) {
    std::lock_guard guard(mutex);
    std::memcpy(latestGaze.tan, tan, sizeof(latestGaze.tan));
    latestGaze.valid[0] = valid[0];
    latestGaze.valid[1] = valid[1];
    latestGaze.tracked = tracked;
    ++totals.gazeSets;
    if (gazeLogged < 2 && (gazeLogged == 0 || tracked)) {  // the first one, and the first tracked one
        gazeLogged = tracked ? 2 : 1;
        simqvfr::logf("acc api focus: gaze %s: the left eye looks at tangents %.3f, %.3f, the right at %.3f, %.3f; the focus "
                      "boxes follow it",
                      tracked ? "tracked" : "not tracked (straight ahead)", tan[0][0], tan[0][1], tan[1][0], tan[1][1]);
    }
}

void api_focus_set_fixation_aim(const float (&tan)[2], bool valid) {
    std::lock_guard guard(mutex);
    latestGaze.aim[0] = tan[0];
    latestGaze.aim[1] = tan[1];
    latestGaze.aimValid = valid;
}

// This frame's fixation read (and a finished one taken in): in the left eye's rectangle along the gaze with no
// convergence (the frame's aim), else at the left focus box's centre. The box centre moves with the distance found, so
// read there the distance could chase itself at a depth edge (LMU, gazefix1 run 2026-11-30).
void fixation_request() {
    if (!fixationOn)
        return;
    fixation.frame_end();
    const EyeFocus& eye = eyes[0];
    const float* m = eye.proj;
    if (!fixationDepth || !eye.valid || !eye.box.valid || !(m[0] > 0) || !(m[5] > 0) || !(m[14] > 0))
        return;
    float dmin[2], dsize[2];
    drawn_eye(0, dmin, dsize);
    const int rect[4] = {static_cast<int>(dmin[0]), static_cast<int>(dmin[1]), static_cast<int>(dsize[0]),
                         static_cast<int>(dsize[1])};
    if (rect[2] < 16 || rect[3] < 16)
        return;
    const bool aimed = frameGaze.aimValid;
    const double tx = aimed ? frameGaze.aim[0] : 0.5 * (eye.box.focusTan[0] + eye.box.focusTan[1]);
    const double ty = aimed ? frameGaze.aim[1] : 0.5 * (eye.box.focusTan[2] + eye.box.focusTan[3]);
    const double xn = std::clamp(m[0] * tx + m[8], -1.0, 1.0), yn = std::clamp(m[5] * ty + m[9], -1.0, 1.0);  // UE's NDC (y up)
    const int px = std::clamp(rect[0] + static_cast<int>((xn + 1) / 2 * rect[2]), rect[0], rect[0] + rect[2] - 1);
    const int py = std::clamp(rect[1] + static_cast<int>((1 - yn) / 2 * rect[3]), rect[1], rect[1] + rect[3] - 1);
#ifdef SIM_QVFR_MOD_BUILD
    const int32_t r[4] = {rect[0], rect[1], rect[2], rect[3]};
    fixation.request(fixationDepth.Get(), r, px, py, std::max(2, rect[2] / 150), tx, ty, 0.0, m[14] / 100.0);
#else
    fixation.request(fixationDepth.Get(), rect, px, py, std::max(2, rect[2] / 150), tx, ty, 0.0, m[14] / 100.0);
#endif
}
double api_focus_fixation_m() { return fixationOn ? fixation.metres() : 0.0; }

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
    // The focus views' leaf edges: percent of the eye's coarseness (100: the periphery's, 0: as sharp as before)
    // ([quad] leaf_edges_trees / leaf_edges_fences: quad/qvfr_settings.h; live through api_focus_set_leaf_edges)
    leafMipPercent[0] = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"quad", L"leaf_edges_trees", 110, ini)), 0, 200);
    leafMipPercent[1] = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"quad", L"leaf_edges_fences", 0, ini)), 0, 200);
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
    rtAbMode = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_rt_ab", 0, ini)), 0, 3);
    rtAb = rtAbMode != 0;
    rtAbClock.phases = rtAbMode == 1 || rtAbMode == 3 ? 3 : 2;
    rtAbClock.phaseMs = rtAbMode == 3 ? rt::kRound5PhaseMs : rt::AbClock::kPhaseMs;
    // Round 5 (each default on but upload_ring, left out of this build; the A/B acc_rt_ab=3 switches them by phase)
    rtClockLeanOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_clock_lean", 1, ini) != 0;
    rtDispatchCutOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_dispatch_cut", 1, ini) != 0;
    rtUploadRingOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_upload_ring", 0, ini) != 0;
    rtUploadTopupOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_upload_topup", 1, ini) != 0;
    rtLayoutFastOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_layout_fast", 1, ini) != 0;
    rtSameFrameExactOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_same_frame_exact", 1, ini) != 0;
    rtExactOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_exact", 0, ini) != 0;
    rtMarkOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_mark", 0, ini) != 0;
    rtPhasePicturesOn = GetPrivateProfileIntW(L"experiment", L"acc_rt_phase_pictures", 0, ini) != 0;
    simqvfr::logf("experiment: acc render-thread round 5: acc_rt_srv_exact=%d acc_rt_same_frame_exact=%d acc_rt_clock_lean=%d "
                  "acc_rt_dispatch_cut=%d acc_rt_upload_ring=%d (left out of this build: not used) acc_rt_upload_topup=%d "
                  "acc_rt_layout_fast=%d; acc_rt_exact=%d acc_rt_mark=%d acc_rt_phase_pictures=%d%s",
                  rtSrvExactOn ? 1 : 0, rtSameFrameExactOn ? 1 : 0, rtClockLeanOn ? 1 : 0, rtDispatchCutOn ? 1 : 0,
                  rtUploadRingOn ? 1 : 0, rtUploadTopupOn ? 1 : 0, rtLayoutFastOn ? 1 : 0, rtExactOn ? 1 : 0,
                  rtMarkOn ? 1 : 0, rtPhasePicturesOn ? 1 : 0,
                  rtAbMode == 3 ? "; acc_rt_ab=3: \"All cuts OFF\", \"Rounds 1-4\", \"Round 5 ON\", 10 s each from the first "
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
    if (rtMvrStickyOn)  // (acc_rt_mvr_sticky: a game's command list never runs under our MVR state)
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
    if (rtMvrStickyOn)
        for (const E e : {E::kDrawIndexedInstancedIndirect, E::kDrawInstancedIndirect, E::kDrawAuto, E::kExecuteCommandList})
            wanted |= 1u << e;
    if (!hooks::install(ctx.Get(), wanted, o)) {
        simqvfr::log_line("acc api focus: the immediate context's hooks NOT installed: off");
        return false;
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

// [experiment] acc_rt_ab: the ended frame into its phase's totals (frames without a gate or a census, the first 30 after
// a switch left out), then the next frame's phase: at a switch the phase just ended logged and the headset told.
struct RtAbTotals {
    uint64_t frames = 0;
    double wallMs = 0, cpuMs = 0;
};
RtAbTotals rtAbTotals[3];  // the session's, by phase (acc_rt_ab=2: [0] cuts ON, [1] OFF; =1: round 4's three)
int rtSettle = 0;

// Round 5's per-phase totals (acc_rt_ab=3): counted frames, the game's draws and MVR draws, hooks CPU, frame time and
// the load buckets; the window's load buckets (every frame without a gate, a census, an exact compare or a picture)
struct Rt5Totals {
    uint64_t frames = 0, draws = 0, mvrDraws = 0;
    double hooksMs = 0, wallMs = 0;
    rt::LoadBuckets buckets;
};
Rt5Totals rt5Totals[3];
rt::LoadBuckets rtWindowBuckets;
int64_t rtPhasePictured = -1;  // acc_rt_phase_pictures: the last phase (counted from the A/B's start) pictured
std::string picture_slug(const char* s) {
    std::string out;
    for (; *s; ++s)
        out += *s == ' ' ? '-' : (*s >= 'A' && *s <= 'Z') ? static_cast<char>(*s - 'A' + 'a') : *s;
    return out;
}
const char* rt_ab_phase_name(int phase) {
    if (rtAbMode == 3)
        return rt::round5_phase_name(phase);
    if (rtAbMode == 1)
        return rt::round4_phase_name(phase);
    return phase == 0 ? "cuts ON" : "cuts OFF";
}
static void rt_ab_switch(int phase) {
    const uint64_t f = frame.load(std::memory_order_relaxed);
    const RtPhase& p = rtPhase;
    const int phases = rtAbClock.phases;
    if (p.frames && rtAbClock.phase >= 0) {
        const int ended = (phase + phases - 1) % phases;
        if (rtAbMode == 1 && ended >= 0 && ended < 3)
            rtPhasesDone |= 1u << ended;
        if (rtAbMode == 3 && ended >= 0 && ended < 3)
            rt5PhasesDone |= 1u << ended;
        const double n = static_cast<double>(p.frames);
        simqvfr::logf("acc rt ab: %s from frame %llu; the %s phase before it: %llu frames (the first frames after "
                      "its switch, gates and censuses left out): frame time %.2f ms, render-thread CPU in our hooks %.3f ms "
                      "a frame (observers %.3f, the cut's hooks %.3f), of it parameter buffers %.3f ms and the cut's "
                      "bound-state draws %.3f ms",
                      rt_ab_phase_name(phase), static_cast<unsigned long long>(f), rt_ab_phase_name(ended),
                      static_cast<unsigned long long>(p.frames), p.wallMs / n, (p.observerMs + p.cutMs) / n,
                      p.observerMs / n, p.cutMs / n, rtScale.ms(p.cbTicks) / n, rtScale.ms(p.cutTicks) / n);
        RtAbTotals& t = rtAbTotals[ended];
        t.frames += p.frames;
        t.wallMs += p.wallMs;
        t.cpuMs += p.observerMs + p.cutMs;
        bool all = true;
        for (int k = 0; k < phases; ++k)
            all = all && rtAbTotals[k].frames > 0;
        if (all) {
            std::string line;
            for (int k = 0; k < phases; ++k) {
                const RtAbTotals& x = rtAbTotals[k];
                char part[160];
                std::snprintf(part, sizeof(part), "%s%s %llu frames, frame time %.2f ms, render-thread CPU %.3f ms",
                              k ? "; " : "", rt_ab_phase_name(k), static_cast<unsigned long long>(x.frames),
                              x.wallMs / static_cast<double>(x.frames), x.cpuMs / static_cast<double>(x.frames));
                line += part;
            }
            const auto cpu = [](const RtAbTotals& x) { return x.cpuMs / static_cast<double>(x.frames); };
            if (rtAbMode == 3) {
                const double c0 = cpu(rtAbTotals[0]), c1 = cpu(rtAbTotals[1]), c2 = cpu(rtAbTotals[2]);
                simqvfr::logf("acc rt ab: so far: %s; rounds 1-4 save %.3f ms a frame (%.1f%%), round 5 %.3f ms more "
                              "(%.1f%% of rounds 1-4's)", line.c_str(), c0 - c1, c0 > 0 ? 100.0 * (c0 - c1) / c0 : 0.0,
                              c1 - c2, c1 > 0 ? 100.0 * (c1 - c2) / c1 : 0.0);
            } else if (phases == 2) {
                const double cOn = cpu(rtAbTotals[0]), cOff = cpu(rtAbTotals[1]);
                simqvfr::logf("acc rt ab: so far: %s; the cuts save %.3f ms a frame (%.1f%%)", line.c_str(), cOff - cOn,
                              cOff > 0 ? 100.0 * (cOff - cOn) / cOff : 0.0);
            } else {
                const double c0 = cpu(rtAbTotals[0]), c1 = cpu(rtAbTotals[1]), c2 = cpu(rtAbTotals[2]);
                simqvfr::logf("acc rt ab: so far: %s; round 4 saves %.3f ms a frame (%.1f%%), of it MVR per draw to sticky "
                              "%.3f ms", line.c_str(), c0 - c2, c0 > 0 ? 100.0 * (c0 - c2) / c0 : 0.0, c1 - c2);
            }
        }
    } else {
        simqvfr::logf("acc rt ab: %s from frame %llu (the A/B's start: %.0f s each, %d phases, the first %d frames after "
                      "each switch left out)", rt_ab_phase_name(phase), static_cast<unsigned long long>(f),
                      rtAbClock.phaseMs / 1000, phases, rtAbMode == 3 ? rt::kRound5Settle : 30);
    }
    rtPhase = RtPhase{};
    rtSettle = rtAbMode == 3 ? rt::kRound5Settle : 30;
    char title[64];
    std::snprintf(title, sizeof(title), "CPU test: %s", rt_ab_phase_name(phase));
    simqvfr::games::test_label_set(title, rtAbMode == 3   ? "Round 5 render-thread cuts, 10 s each (acc_rt_ab=3)"
                                          : rtAbMode == 1 ? "Round 4 render-thread cuts, 30 s each (acc_rt_ab)"
                                                          : "Render-thread cuts, 30 s each (acc_rt_ab)");
}

static void rt_frame_end() {
    const double nowMs = qpc_ms();
    if (rtSrvExactOn)
        srv_exact_trim(frame.load(std::memory_order_relaxed));
    if (rtScale.t0 == 0)
        rtScale.start(rt::ticks(), nowMs);
    const double cpu = windowObserverMs + windowMapMs, cut = cutHookMs;
    const uint64_t cbT = rtw.cbTicks;
    const uint64_t cutT = rtw.cutSlots + rtw.cutCbSet + rtw.cutFog + rtw.cutRs + rtw.cutMvrGets + rtw.cutMvrLookups +
                          rtw.cutMvrSets + rtw.cutNvOn + rtw.cutRestore + rtw.cutNvOff;
    // (round 5: the exact compare's frames and the pictures' left out too)
    const bool clean = rtLastFrameEnd > 0 && fs.frame == frame.load() && !fs.gateDue && !censusNow && !exactFrameNow &&
                       rtSkipFrames == 0;
    const double frameMs = nowMs - rtLastFrameEnd, hooksMs = (cpu - rtLastCpu) + (cut - rtLastCut);
    if (clean)
        rtWindowBuckets.add(rtDrawsFrame, frameMs, hooksMs);
    if (fs.frame == frame.load() && fs.gateDue)
        ++rtGates[rt5_slot()].gateFrames;
    if (exactFrameNow)
        ++rtExact[rt5_slot()].frames;
    if (rtAb && rtAbClock.phase >= 0 && clean) {
        if (rtSettle > 0) {
            --rtSettle;
        } else {
            ++rtPhase.frames;
            rtPhase.wallMs += frameMs;
            rtPhase.observerMs += cpu - rtLastCpu;
            rtPhase.cutMs += cut - rtLastCut;
            rtPhase.cbTicks += cbT - rtLastCb;
            rtPhase.cutTicks += cutT - rtLastCutTicks;
            if (rtAbMode == 3 && rt5PhaseNow >= 0 && rt5PhaseNow < 3) {
                Rt5Totals& x = rt5Totals[rt5PhaseNow];
                ++x.frames;
                x.draws += rtDrawsFrame;
                x.mvrDraws += rtMvrDrawsFrame;
                x.hooksMs += hooksMs;
                x.wallMs += frameMs;
                x.buckets.add(rtDrawsFrame, frameMs, hooksMs);
            }
        }
    }
    if (rtSkipFrames > 0)
        --rtSkipFrames;
    rtDrawsFrame = rtMvrDrawsFrame = 0;
    if (rtExactOn)
        exact_read_back();
    pool_topup(frame.load(std::memory_order_relaxed));
    rtLastFrameEnd = nowMs;
    rtLastCpu = cpu;
    rtLastCut = cut;
    rtLastCb = cbT;
    rtLastCutTicks = cutT;
    if (rtAb && (rtAbClock.phase >= 0 || (fs.frame == frame.load() && fs.base > 0))) {  // from the first scene frame
        bool switched = false;
        const int phase = rtAbClock.at(nowMs, switched);
        if (switched) {
            sticky_flush(kStickyFrameEnd);  // (a phase may turn acc_rt_mvr_sticky off)
            mvr_plan_stale();               // (acc_mvr_late_twins: the early shaders' twins follow the phase)
            rt_ab_switch(phase);
        }
        rtPhaseNow = rtAbMode == 1 ? phase : -1;
        rt5PhaseNow = rtAbMode == 3 ? phase : -1;
        if (rtAbMode == 1) {  // round 4's phases; rounds 1-3 on throughout
            rtCutsNow = true;
            rt4Now = rt::round4_phase(phase);
            rt5Now = true;
        } else if (rtAbMode == 3) {  // round 5's: every cut off, rounds 1-4, all five rounds
            const rt::Round5Phase p5 = rt::round5_phase(phase);
            rtCutsNow = p5.cuts;
            rt4Now = p5.cuts ? rt::Round4Phase{} : rt::Round4Phase{false, false};
            rt5Now = p5.round5;
        } else {
            rtCutsNow = phase == 0;
            rt4Now = rt::Round4Phase{};
            rt5Now = true;
        }
        // acc_rt_phase_pictures: an atlas picture halfway through each of the first nine phases (three rounds)
        if (rtPhasePicturesOn && rtAbMode == 3 && rtAbClock.startMs >= 0) {
            const double t = nowMs - rtAbClock.startMs;
            const int64_t idx = static_cast<int64_t>(t / rtAbClock.phaseMs);
            if (idx < 9 && idx != rtPhasePictured && t - static_cast<double>(idx) * rtAbClock.phaseMs >= rtAbClock.phaseMs / 2) {
                rtPhasePictured = idx;
                rtPictureWanted = "acc-ab-round" + std::to_string(idx / 3 + 1) + "-" + picture_slug(rt_ab_phase_name(phase)) +
                                  "-frame" + std::to_string(frame.load(std::memory_order_relaxed) + 1);
            }
        }
    }
    if (rtMarkOn) {  // acc_rt_mark: Ctrl+Alt+K, the moment the user saw something: logged and pictured
        static bool markDown = false;
        const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                          (GetAsyncKeyState('K') & 0x8000);
        if (held && !markDown) {
            const uint64_t f = frame.load(std::memory_order_relaxed);
            const char* ph = rtAb && rtAbClock.phase >= 0 ? rt_ab_phase_name(rtAbClock.phase) : "no A/B";
            simqvfr::logf("acc mark: frame %llu, phase %s", static_cast<unsigned long long>(f), ph);
            rtPictureWanted = "acc-mark-frame" + std::to_string(f + 1) + "-" + picture_slug(ph);
            std::thread([] { Beep(1320, 150); }).detach();
        }
        markDown = held;
    }
    {  // acc_rt_exact: the next frame an exact frame (every 300th, 150 after the gates'; not while copies wait)
        const uint64_t next = frame.load(std::memory_order_relaxed) + 1;
        exactFrameNow = rtExactOn && next >= 300 && next % 300 == 150 && !exactGpu.waiting;
    }
    {  // acc rt test INVALID: told in the headset every 10 s (over the A/B's own labels)
        static double lastInvalidMs = -1e9;
        if (!rtTestProblems.empty() && nowMs - lastInvalidMs > 10000) {
            lastInvalidMs = nowMs;
            simqvfr::games::test_label_set("CPU test INVALID", rtTestProblems.c_str());
        }
    }
}

// Why a vertex shader has no MVR twin (the "acc mvr no twin:" line)
const char* no_twin_why(void* vs) {
    if (mvrShunned.count(static_cast<ID3D11VertexShader*>(vs)))
        return "shunned (its view 1 found unzoomed by the raster probe)";
    bool code = false, early = false;
    {
        std::lock_guard guard(shaderMutex);
        code = shaderCode.count(vs) != 0;
        early = earlyShaders.count(vs) != 0;
    }
    if (!code)
        return lateTwinsOn ? "no code: made before D3D11's device creation was hooked (or by a device not hooked)"
                           : "no code: made before the session's shader hook (UE makes them with its device, before "
                             "xrCreateInstance; no D3D11 call gives a shader's code back)";
    if (early && !(lateTwinsOn && rtCutsNow && rt4Now.fixes))
        return "made before the session, its code kept: its twin off in this phase (round 4 off)";
    const auto it = mvrTwins.find(static_cast<ID3D11VertexShader*>(vs));
    if (it == mvrTwins.end())
        return early ? "made before the session, its code kept: no twin asked for yet" : "no twin asked for yet";
    if (!it->second)
        return "its twin refused (NVAPI or D3D11 refused the converted shader)";
    return "its twin made: left out for the frame's boxes or SMVR's layout";
}
// "acc mvr no twin:" once a window: the vertex shaders whose two-eye prepass/base draws went without a twin
static void rt_no_twin_log(double n) {
    if (noTwinStats.empty()) {
        simqvfr::log_line("acc mvr no twin: none this window");
        return;
    }
    std::vector<std::pair<void*, NoTwinStat>> rows(noTwinStats.begin(), noTwinStats.end());
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.draws > b.second.draws; });
    uint64_t all = 0;
    for (const auto& r : rows)
        all += r.second.draws;
    std::string line;
    for (size_t k = 0; k < rows.size() && k < 24; ++k) {
        const NoTwinStat& st = rows[k].second;
        char layout[48];
        if (st.layoutElems >= 0)
            std::snprintf(layout, sizeof(layout), "layout %d elements", st.layoutElems);
        else
            std::snprintf(layout, sizeof(layout), "layout unknown (made before our hook)");
        char part[400];
        std::snprintf(part, sizeof(part), "%svs %p: %.1f draws a frame (%s), counts %u-%u, %s, %s", k ? "; " : "", rows[k].first,
                      static_cast<double>(st.draws) / n,
                      st.base && st.prepass ? "prepass and base" : st.base ? "base pass" : "prepass", st.minCount,
                      st.maxCount, layout, no_twin_why(rows[k].first));
        line += part;
    }
    simqvfr::logf("acc mvr no twin: %zu vertex shaders, %.1f draws a frame (their room redraws); %llu shaders kept before the "
                  "session (acc_mvr_late_twins %s), %.1f MVR draws a frame of theirs: %s",
                  rows.size(), static_cast<double>(all) / n, static_cast<unsigned long long>(earlyKept),
                  lateTwinsOn ? "on" : "off", static_cast<double>(rtw.lateTwinDraws) / n, line.c_str());
    noTwinStats.clear();
}
// "acc rt test:" the run's self-check: at the first window on track (the static checks), then once the A/B has run all
// three phases (the whole check); INVALID also shown in the headset, every 10 s (rt_frame_end)
uint64_t rtChecksMade() {
    return rtCheckInfo.checked + rtCheckPlan.checked + rtCheckSticky.checked + rtCheckUpload.checked + rtCheckRecord.checked;
}
rt::Round4TestFacts rt_test_facts(bool full) {
    rt::Round4TestFacts f;
    f.abMode = rtAbMode;
    f.phasesDone = rtPhasesDone;
    std::memcpy(f.uses, rtPhaseUses, sizeof(f.uses));
    const bool keys[6] = {rtBufInfoOn, rtMvrPlanOn, rtMvrStickyOn, rtUploadReuseOn, rtRecordLeanOn, lateTwinsOn};
    std::memcpy(f.keys, keys, sizeof(keys));
    f.earlyShaders = earlyKept;
    f.multiView = rtMultiViewSeen;
    f.dlss = simqvfr::ngx::built_in();
    f.checkOn = rtCheck;
    f.checked = rtChecksMade();
    f.full = full;
    return f;
}
void rt_test_log(const rt::Round4TestFacts& f, const char* when) {
    rtTestProblems = rt::round4_test_problems(f);
    std::string uses;
    for (int ph = 0; ph < 3; ++ph) {
        char part[160];
        std::snprintf(part, sizeof(part), "%s%s %llu/%llu/%llu/%llu/%llu/%llu", ph ? ", " : "", rt::round4_phase_name(ph),
                      static_cast<unsigned long long>(f.uses[ph][0]), static_cast<unsigned long long>(f.uses[ph][1]),
                      static_cast<unsigned long long>(f.uses[ph][2]), static_cast<unsigned long long>(f.uses[ph][3]),
                      static_cast<unsigned long long>(f.uses[ph][4]), static_cast<unsigned long long>(f.uses[ph][5]));
        uses += part;
    }
    if (rtTestProblems.empty())
        simqvfr::logf("acc rt test: valid (%s; uses by phase, buffer_info/mvr_plan/mvr_sticky/upload_reuse/record_lean/late "
                      "twins: %s; checks made %llu; MVR or SMVR %s; DLSS built in %s)",
                      when, uses.c_str(), static_cast<unsigned long long>(f.checked), f.multiView ? "yes" : "not yet",
                      f.dlss ? "yes" : "no");
    else
        simqvfr::logf("acc rt test: INVALID (%s) (%s; uses by phase: %s)", rtTestProblems.c_str(), when, uses.c_str());
}
rt::Round5TestFacts rt5_test_facts(bool full) {
    rt::Round5TestFacts f;
    f.abMode = rtAbMode;
    f.phasesDone = rt5PhasesDone;
    std::memcpy(f.uses, rt5Uses, sizeof(f.uses));
    for (int ph = 0; ph < 3; ++ph) {
        for (int k = 0; k < RtGateTally::kKinds; ++k)
            f.gates[ph] += rtGates[ph].runs[k];
        f.exact[ph] = rtExact[ph].compared;
    }
    const bool keys[5] = {rtClockLeanOn, rtDispatchCutOn, rtUploadRingOn, rtUploadTopupOn, rtLayoutFastOn};
    std::memcpy(f.keys, keys, sizeof(keys));
    f.multiView = rtMultiViewSeen;
    f.dlss = simqvfr::ngx::built_in();
    f.checkOn = rtCheck;
    f.checked = rtChecksMade() + rtCheckRound5.checked;
    f.full = full;
    return f;
}
void rt5_test_log(const rt::Round5TestFacts& f, const char* when) {
    rtTestProblems = rt::round5_test_problems(f);
    std::string uses;
    for (int ph = 0; ph < 3; ++ph) {
        char part[200];
        std::snprintf(part, sizeof(part), "%s%s %llu/%llu/%llu/%llu/%llu (gates %llu, exact %llu)", ph ? ", " : "",
                      rt::round5_phase_name(ph), static_cast<unsigned long long>(f.uses[ph][0]),
                      static_cast<unsigned long long>(f.uses[ph][1]), static_cast<unsigned long long>(f.uses[ph][2]),
                      static_cast<unsigned long long>(f.uses[ph][3]), static_cast<unsigned long long>(f.uses[ph][4]),
                      static_cast<unsigned long long>(f.gates[ph]), static_cast<unsigned long long>(f.exact[ph]));
        uses += part;
    }
    if (rtTestProblems.empty())
        simqvfr::logf("acc rt test: valid (%s; uses by phase, clock_lean/dispatch_cut/upload_ring/upload_topup/layout_fast: "
                      "%s; checks made %llu; MVR or SMVR %s; DLSS built in %s)",
                      when, uses.c_str(), static_cast<unsigned long long>(f.checked), f.multiView ? "yes" : "not yet",
                      f.dlss ? "yes" : "no");
    else
        simqvfr::logf("acc rt test: INVALID (%s) (%s; uses by phase: %s)", rtTestProblems.c_str(), when, uses.c_str());
}
static void rt_test_check(double n) {
    if (mvrDraws || smvrDraws)
        rtMultiViewSeen = true;
    if (!rtAb && !rtCheck)
        return;  // (not a test run)
    if (rtAbMode == 3) {  // round 5's run: its own self-check
        const bool onTrack = static_cast<double>(rtw.cutBoundDraws) / n > 100;
        if (!rtTestStaticDone && onTrack) {
            rtTestStaticDone = true;
            rt5_test_log(rt5_test_facts(false), "the first window on track: the static checks; the whole check after the "
                                                "A/B's first round of three phases with a gate and an exact compare in each");
        }
        bool evidence = rt5PhasesDone == 7;
        for (int ph = 0; ph < 3 && evidence; ++ph) {
            uint64_t gates = 0;
            for (int k = 0; k < RtGateTally::kKinds; ++k)
                gates += rtGates[ph].runs[k];
            evidence = gates && rtExact[ph].compared;
        }
        static double fullAtMs = -1;
        if (!rtTestFullDone && rt5PhasesDone == 7 && fullAtMs < 0)
            fullAtMs = qpc_ms();
        // (whole once every phase has its gates and exact compares, or 3 minutes after the first round: then INVALID)
        if (!rtTestFullDone && (evidence || (fullAtMs >= 0 && qpc_ms() - fullAtMs > 180000))) {
            rtTestFullDone = true;
            rt5_test_log(rt5_test_facts(true), "after the A/B's phases each had a gate and an exact compare");
        }
        return;
    }
    const bool onTrack = static_cast<double>(rtw.cutBoundDraws) / n > 100;
    if (!rtTestStaticDone && onTrack) {
        rtTestStaticDone = true;
        rt_test_log(rt_test_facts(false), "the first window on track: the static checks; the whole check after the A/B's "
                                          "first round of three phases");
    }
    if (!rtTestFullDone && rtPhasesDone == 7) {
        rtTestFullDone = true;
        rt_test_log(rt_test_facts(true), "after the A/B's first round of three phases");
    }
}

// Round 4's lines in the 900-frame block (each starts with its words, for a search): "acc rt round 4:", "acc rt check:",
// "acc rt layout verify failures:", "acc rt cut hooks besides:", "acc rt two-eye recording:"
static void rt_round4_log(double n) {
    const RtWindow& w = rtw;
    const auto per = [n](uint64_t c) { return static_cast<double>(c) / n; };
    const auto ms = [n](uint64_t t) { return rtScale.ms(t) / n; };
    const auto us = [](uint64_t t, uint64_t k) { return k ? rtScale.ms(t) * 1000 / static_cast<double>(k) : 0.0; };
    simqvfr::logf("acc rt round 4: keys now buffer_info %d, mvr_plan %d, mvr_sticky %d, upload_reuse %d, record_lean %d%s%s; "
                  "buffer_info: %.1f two-eye slot looks a frame (%.2f us each, %.1f kept as nothing to do, %.1f answers kept), "
                  "View tests %.1f made, %.1f kept; mvr_plan: %.1f plans a frame (%.2f us each, %.1f resolved again), boxes "
                  "decided once %.1f times; mvr_sticky: %.1f MVR draws kept their state, %.1f sets left out, %.1f put backs "
                  "(%.2f us each); upload_reuse: %.1f refilled (%.2f us each) against %.1f made (%.2f us each), %.1f "
                  "refused, %zu let-go buffers held; record_lean: %.1f draws recorded, %.1f views' resources from the cache",
                  rt_bufinfo() ? 1 : 0, rt_mvr_plan() ? 1 : 0, rt_mvr_sticky() ? 1 : 0, rt_upload_reuse() ? 1 : 0,
                  rt_record_lean() ? 1 : 0, rtAbMode == 1 ? ", A/B phase " : "",
                  rtAbMode == 1 && rtAbClock.phase >= 0 ? rt::round4_phase_name(rtAbClock.phase) : "",
                  per(w.infoSlotLooks), us(w.infoTicks, w.infoSlotLooks), per(w.infoNoneHits), per(w.infoNoneSet),
                  per(w.infoViewTests), per(w.infoViewCached), per(w.planHits + w.planMisses),
                  us(w.planTicks, w.planHits + w.planMisses), per(w.planMisses), per(w.boxesSkipped), per(w.stickyKept),
                  per(w.stickySetsSkipped), per(w.stickyFlushes), us(w.stickyFlushTicks, w.stickyFlushes), per(w.reuses),
                  us(w.reuseTicks, w.reuses), per(w.uploads), us(w.uploadTicks, w.uploads), per(w.reuseRefused), cbFreeCount,
                  per(w.recDraws), per(w.recCached));
    if (w.stickyFlushes) {
        std::string why;
        for (int k = 0; k < kStickyWhyCount; ++k)
            if (w.flushWhy[k]) {
                char part[96];
                std::snprintf(part, sizeof(part), "%s%s %.1f", why.empty() ? "" : ", ", kStickyWhy[k], per(w.flushWhy[k]));
                why += part;
            }
        simqvfr::logf("acc rt round 4: mvr_sticky's put backs a frame, by what came next: %s", why.c_str());
    }
    if (rtCheck) {
        const rt::DiffNotes* const notes[5] = {&rtCheckInfo, &rtCheckPlan, &rtCheckSticky, &rtCheckUpload, &rtCheckRecord};
        const char* const names[5] = {"buffer_info", "mvr_plan", "mvr_sticky", "upload_reuse", "record_lean"};
        std::string line;
        for (int k = 0; k < 5; ++k) {
            char part[96];
            std::snprintf(part, sizeof(part), "%s%s checked %llu, differ %llu", k ? "; " : "", names[k],
                          static_cast<unsigned long long>(notes[k]->checked), static_cast<unsigned long long>(notes[k]->differ));
            line += part;
        }
        simqvfr::logf("acc rt check: since the start (every 16th use made the old way too): %s", line.c_str());
        static unsigned printed[5] = {};
        for (int k = 0; k < 5; ++k)
            for (; printed[k] < notes[k]->kept; ++printed[k])
                simqvfr::logf("acc rt check: %s differs (%u of the first %u): %s", names[k], printed[k] + 1,
                              rt::DiffNotes::kKeep, notes[k]->first[printed[k]].c_str());
    }
    {  // the layout scans' failures: the five most a frame
        static const char* const kReason[4] = {"its entry sized apart", "25-50% of the floats changed",
                                               "50-90% of the floats changed", "over 90% of the floats changed"};
        static const char* const kSize[8] = {"<=256 B", "<=1 KB", "<=4 KB", "<=16 KB", "<=64 KB", "<=256 KB", "<=1 MB", "larger"};
        struct Row {
            uint64_t count;
            int reason, size;
        };
        std::vector<Row> rows;
        for (int r = 0; r < 4; ++r)
            for (int z = 0; z < 8; ++z)
                if (w.layoutFailBy[r][z])
                    rows.push_back({w.layoutFailBy[r][z], r, z});
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.count > b.count; });
        std::string line;
        for (size_t k = 0; k < rows.size() && k < 5; ++k) {
            char part[128];
            std::snprintf(part, sizeof(part), "%s%s, %s: %.1f a frame", k ? "; " : "", kReason[rows[k].reason],
                          kSize[rows[k].size], per(rows[k].count));
            line += part;
        }
        simqvfr::logf("acc rt layout verify failures: %.1f a frame (the full scan made instead); the most: %s",
                      per(w.layoutFails), line.empty() ? "none" : line.c_str());
    }
    {  // the cut's hooks outside the bound-state path, and the clocks' own cost
        static double tickNs = -1, qpcNs = -1;
        if (tickNs < 0) {
            const double q0 = qpc_ms();
            const uint64_t t0 = rt::ticks();
            uint64_t sink = 0;
            for (int i = 0; i < 1000; ++i)
                sink += rt::ticks();
            const uint64_t t1 = rt::ticks();
            const double q1 = qpc_ms();
            double qs = 0;
            for (int i = 0; i < 1000; ++i)
                qs += qpc_ms();
            const double q2 = qpc_ms();
            tickNs = rtScale.ms(t1 - t0) * 1e6 / 1000 + (sink == 1 ? 1e-9 : 0);
            qpcNs = (q2 - q1) * 1e6 / 1000 + (qs == 0 ? 1e-9 : 0);
            (void)q0;
        }
        const uint64_t restBefore = w.hookBefore > w.hookNewFrame + w.hookGpu ? w.hookBefore - w.hookNewFrame - w.hookGpu : 0;
        const uint64_t restorePieces = w.cutRestore + w.cutNvOff;
        const uint64_t restAfter = w.hookAfter > restorePieces ? w.hookAfter - restorePieces : 0;
        // QPC reads: each ObserverClock reads it twice; a draw's cut hooks hold four (before) and four (after)
        const double clocks = (static_cast<double>(w.hookDraws + w.hookAfters) * 4 + windowObserverCalls * 2) / n;
        simqvfr::logf("acc rt cut hooks besides: per frame the lock %.3f ms (before %.1f, after %.1f a frame), "
                      "new_frame_if_needed %.3f ms, the GPU timer's labels %.3f ms, the draw hook's rest %.3f ms, the "
                      "after hook's rest %.3f ms, the dispatches' cut hooks %.3f ms; on_bind %.3f ms (%.1f binds), "
                      "viewports/scissors hooks %.3f ms (%.1f); the clocks: a tick read %.1f ns, a QPC read %.1f ns, "
                      "%.0f QPC reads a frame in the observers' clocks = %.3f ms",
                      ms(w.hookLock + w.hookAfterLock), per(w.hookDraws), per(w.hookAfters), ms(w.hookNewFrame),
                      ms(w.hookGpu), ms(restBefore), ms(restAfter), ms(w.hookDispatch), ms(w.hookBind), per(w.hookBinds),
                      ms(w.hookVp), per(w.hookVps), tickNs, qpcNs, clocks, clocks * qpcNs / 1e6);
    }
    rt_no_twin_log(n);
    rt_test_check(n);
    {
        const uint64_t d = w.recDraws;
        simqvfr::logf("acc rt two-eye recording: %.1f draws a frame, us a draw: state reads %.2f (shaders, targets, input "
                      "assembly), constant buffers %.2f (mirrors mapped), inputs %.2f, samplers %.2f, the rest %.2f "
                      "(rasterizer, blend, depth, the draw); record_lean %s",
                      per(d), us(w.recState, d), us(w.recCbs, d), us(w.recSrvs, d), us(w.recSamplers, d), us(w.recRest, d),
                      rt_record_lean() ? "on" : "off");
    }
}

// Round 5's lines in the 900-frame block (each starts with its words, for a search): "acc rt round 5:", "acc rt dispatch
// cut:", "acc rt per-eye redraw:", "acc rt load buckets:", "acc rt per 1000 draws:", "acc rt light gates:", "acc rt
// exact:", "acc rt check: round5"
void log_long(const std::string& s) { simqvfr::log_line(s.c_str()); }
static void rt_round5_log(double n) {
    const RtWindow& w = rtw;
    const auto per = [n](uint64_t c) { return static_cast<double>(c) / n; };
    const auto us = [](uint64_t t, uint64_t k) { return k ? rtScale.ms(t) * 1000 / static_cast<double>(k) : 0.0; };
    char b[1400];
    // The clocks: what a read costs here (a few reads of each, timed by the other)
    double tickNs = 0, qpcNs = 0;
    {
        const double q0 = qpc_ms();
        uint64_t sink = 0;
        for (int i = 0; i < 64; ++i)
            sink += rt::ticks();
        const double q1 = qpc_ms();
        const uint64_t t0 = rt::ticks();
        double qs = 0;
        for (int i = 0; i < 64; ++i)
            qs += qpc_ms();
        const uint64_t t1 = rt::ticks();
        tickNs = (q1 - q0) * 1e6 / 64 + (sink == 1 ? 1e-9 : 0);
        qpcNs = rtScale.ms(t1 - t0) * 1e6 / 64 + (qs == 0 ? 1e-9 : 0);
    }
    static uint64_t leanSeen = 0, qpcSeen = 0;
    const uint64_t lean = rtLeanClocks - leanSeen, qpcC = rtQpcClocks - qpcSeen;
    leanSeen = rtLeanClocks;
    qpcSeen = rtQpcClocks;
    const double readsMs = (per(lean) * 2 * tickNs + per(qpcC) * 2 * qpcNs) / 1e6;
    const uint64_t made = w.uploads, refilled = w.reuses;
    std::snprintf(b, sizeof(b),
                  "acc rt round 5: keys now clock_lean %d, dispatch_cut %d, upload_ring %d (left out), upload_topup %d, "
                  "layout_fast %d, srv_exact %d, same_frame_exact %d%s%s; clocks: %.0f lean and %.0f QPC a frame (a tick "
                  "read %.1f ns, a QPC read %.1f ns: %.4f ms a frame in reads); layout_fast: %.1f scans asked of the layout "
                  "entry first a frame, %.1f held, %.1f didn't; layout scans %.2f us each (%.1f a frame); uploads: %.1f "
                  "refilled, %.1f made a frame: refill share %.1f%%; the top-up let go %.1f copies a frame, the free list "
                  "%zu buffers (%.2f MB); srv_exact: %zu views held (resources), %zu (fog answers), %llu let go, %llu "
                  "cleared at the bound; same frame: %llu copies not reused for another value map since the start",
                  rt_clock_lean() ? 1 : 0, rt_dispatch_cut() ? 1 : 0, rtUploadRingOn ? 1 : 0, rt_upload_topup() ? 1 : 0,
                  rt_layout_fast() ? 1 : 0, rtSrvExactOn ? 1 : 0, rtSameFrameExactOn ? 1 : 0,
                  rtAbMode == 3 ? ", A/B phase " : "",
                  rtAbMode == 3 && rtAbClock.phase >= 0 ? rt::round5_phase_name(rtAbClock.phase) : "", per(lean), per(qpcC),
                  tickNs, qpcNs, readsMs, per(w.layoutFirstHits + w.layoutFirstFails), per(w.layoutFirstHits),
                  per(w.layoutFirstFails), us(w.layoutTicks, w.layoutHits), per(w.layoutHits), per(refilled), per(made),
                  made + refilled ? 100.0 * static_cast<double>(refilled) / static_cast<double>(made + refilled) : 0.0,
                  per(w.topupLetGo), cbFreeCount, cbFreeBytes / 1048576.0, srvResourceHeld.size(), srvIsFogHeld.size(),
                  static_cast<unsigned long long>(srvExactEvicted), static_cast<unsigned long long>(srvExactCleared),
                  static_cast<unsigned long long>(sameFrameStampMisses));
    simqvfr::log_line(b);
    {
        const uint64_t d = w.dspCut;
        std::snprintf(b, sizeof(b),
                      "acc rt dispatch cut: %.1f dispatch hooks a frame (the cut on), %.1f dispatches cut; us per hook: "
                      "state reads %.2f (the views, b0-13, the eye); us per dispatch cut: last output %.2f, value map %.2f, "
                      "focus_cbs %.2f (%.2f calls, %.2f scans, %.2f uploads, %.0f bytes hashed), fog volume swaps %.2f "
                      "(%.2f swapped), sets %.2f, the dispatch %.2f, restore %.2f (%.1f a frame); dispatch_cut %s",
                      per(w.dspCount), per(d), us(w.dspRead, w.dspCount), us(w.dspLastOut, d), us(w.dspMap, d),
                      us(w.dspCbs, d), d ? static_cast<double>(w.dspCbCalls) / d : 0.0,
                      d ? static_cast<double>(w.dspCbScans) / d : 0.0, d ? static_cast<double>(w.dspCbUploads) / d : 0.0,
                      d ? static_cast<double>(w.dspCbBytes) / d : 0.0, us(w.dspFog, d),
                      d ? static_cast<double>(w.dspFogSwaps) / d : 0.0, us(w.dspSets, d), us(w.dspDispatch, d),
                      us(w.dspRestore, w.dspRestores), per(w.dspRestores), rt_dispatch_cut() ? "on" : "off");
        simqvfr::log_line(b);
    }
    {
        const uint64_t d = w.eyeRedraws;
        const auto each = [d](uint64_t c) { return d ? static_cast<double>(c) / d : 0.0; };
        std::string kinds;
        for (int k = 0; k < 6; ++k) {
            char part[96];
            std::snprintf(part, sizeof(part), "%s%s %.1f (%.2f us)", k ? ", " : "", kPassKinds[k], per(w.kindCount[k]),
                          us(w.kindTicks[k], w.kindCount[k]));
            kinds += part;
        }
        std::snprintf(b, sizeof(b),
                      "acc rt per-eye redraw: %.1f a frame; us each: flush_batch %.2f, value map %.2f, twin lookups %.2f, "
                      "state reads %.2f, focus_cbs %.2f, sets %.2f, draw %.2f, restore %.2f; focus_cbs per redraw: same "
                      "frame %.2f, memo %.2f, layout %.2f, ops %.2f, worked out %.2f, uploaded %.2f; by kind, a frame (us "
                      "each): %s (fog: in \"acc rt dispatch cut:\")",
                      per(d), us(w.eyeFlush, d), us(w.eyeMap, d), us(w.eyeTwins, d), us(w.eyeReads, d), us(w.eyeCbs, d),
                      us(w.eyeSets, d), us(w.eyeDraw, d), us(w.eyeRestore, d), each(w.eyePath[kCbPathSame]),
                      each(w.eyePath[kCbPathMemo]), each(w.eyePath[kCbPathLayout]), each(w.eyePath[kCbPathOps]),
                      each(w.eyePath[kCbPathFull]), each(w.eyeUploads), kinds.c_str());
        simqvfr::log_line(b);
    }
    log_long("acc rt load buckets: this window (frames without a gate, census, exact compare or picture): " +
             rtWindowBuckets.text());
    rtWindowBuckets.clear();
    if (rtAbMode == 3) {
        std::string line;
        for (int ph = 0; ph < 3; ++ph)
            if (rt5Totals[ph].frames)
                line += std::string(line.empty() ? "" : " | ") + rt::round5_phase_name(ph) + ": " + rt5Totals[ph].buckets.text();
        if (!line.empty())
            log_long("acc rt load buckets: by A/B phase since the start: " + line);
        line.clear();
        for (int ph = 0; ph < 3; ++ph) {
            const Rt5Totals& x = rt5Totals[ph];
            if (!x.frames)
                continue;
            const double f = static_cast<double>(x.frames);
            char part[400];
            std::snprintf(part, sizeof(part),
                          "%s%s: %llu frames, %.0f game draws and %.0f MVR draws a frame, frame time %.2f ms, hooks %.3f ms "
                          "a frame = %.3f ms per 1000 game draws, %.3f ms per 1000 MVR draws",
                          line.empty() ? "" : "; ", rt::round5_phase_name(ph), static_cast<unsigned long long>(x.frames),
                          static_cast<double>(x.draws) / f, static_cast<double>(x.mvrDraws) / f, x.wallMs / f, x.hooksMs / f,
                          x.draws ? x.hooksMs * 1000 / static_cast<double>(x.draws) : 0.0,
                          x.mvrDraws ? x.hooksMs * 1000 / static_cast<double>(x.mvrDraws) : 0.0);
            line += part;
        }
        if (!line.empty())
            log_long("acc rt per 1000 draws: since the start, by A/B phase: " + line);
    }
    {
        std::string line;
        for (int s = 0; s < 4; ++s) {
            const RtGateTally& t = rtGates[s];
            uint64_t runs = 0;
            for (int k = 0; k < RtGateTally::kKinds; ++k)
                runs += t.runs[k];
            if (!runs && !t.gateFrames)
                continue;
            char part[600];
            int at = std::snprintf(part, sizeof(part), "%s%s: %llu gate frames", line.empty() ? "" : " | ",
                                   s < 3 ? rt::round5_phase_name(s) : "outside the A/B",
                                   static_cast<unsigned long long>(t.gateFrames));
            for (int k = 0; k < RtGateTally::kKinds && at > 0 && at < static_cast<int>(sizeof(part)); ++k)
                if (t.runs[k])
                    at += std::snprintf(part + at, sizeof(part) - at, "; %s %llu runs, agree mean %.2f%% worst %.2f%%",
                                        kGateKinds[k], static_cast<unsigned long long>(t.runs[k]),
                                        100.0 * t.sum[k] / static_cast<double>(t.runs[k]), 100.0 * t.worst[k]);
            if (at > 0 && at < static_cast<int>(sizeof(part)))
                std::snprintf(part + at, sizeof(part) - at, "; lit scene colour focus/eye brightness %.3f (%llu eyes)",
                              t.brightN ? t.brightSum / static_cast<double>(t.brightN) : 0.0,
                              static_cast<unsigned long long>(t.brightN));
            line += part;
        }
        if (!line.empty())
            log_long("acc rt light gates: since the start: " + line);
    }
    if (rtExactOn) {
        std::string line;
        for (int s = 0; s < 4; ++s) {
            const RtExactTally& x = rtExact[s];
            if (!x.frames && !x.compared)
                continue;
            char part[700];
            int at = std::snprintf(part, sizeof(part),
                                   "%s%s: %llu exact frames, %llu buffers compared (%llu read back from the GPU, %llu not "
                                   "read), %llu differ; by path compared/differ:",
                                   line.empty() ? "" : " | ", s < 3 ? rt::round5_phase_name(s) : "outside the A/B",
                                   static_cast<unsigned long long>(x.frames), static_cast<unsigned long long>(x.compared),
                                   static_cast<unsigned long long>(x.gpu), static_cast<unsigned long long>(x.notRead),
                                   static_cast<unsigned long long>(x.differ));
            for (int k = 1; k < kCbPathCount && at > 0 && at < static_cast<int>(sizeof(part)); ++k)
                at += std::snprintf(part + at, sizeof(part) - at, " %s %llu/%llu", kCbPathNames[k],
                                    static_cast<unsigned long long>(x.byPath[k]),
                                    static_cast<unsigned long long>(x.differByPath[k]));
            if (at > 0 && at < static_cast<int>(sizeof(part)))
                std::snprintf(part + at, sizeof(part) - at,
                              ", refilled pool buffers %llu/%llu; slot keep %llu/%llu; none-verdicts %llu/%llu",
                              static_cast<unsigned long long>(x.refills), static_cast<unsigned long long>(x.refillDiffer),
                              static_cast<unsigned long long>(x.keepChecked), static_cast<unsigned long long>(x.keepDiffer),
                              static_cast<unsigned long long>(x.noneChecked), static_cast<unsigned long long>(x.noneDiffer));
            line += part;
        }
        log_long("acc rt exact: since the start: " + (line.empty() ? std::string("no exact frame yet") : line));
        for (; rtExactPrinted < rtExactFirst.size(); ++rtExactPrinted)
            log_long("acc rt exact: differs (" + std::to_string(rtExactPrinted + 1) + " of the first 10): " +
                     rtExactFirst[rtExactPrinted]);
    }
    if (rtCheck) {
        std::snprintf(b, sizeof(b), "acc rt check: round5 (dispatch_cut's fog swap; srv_exact's in record_lean) checked %llu, "
                      "differ %llu", static_cast<unsigned long long>(rtCheckRound5.checked),
                      static_cast<unsigned long long>(rtCheckRound5.differ));
        simqvfr::log_line(b);
        static unsigned printed = 0;
        for (; printed < rtCheckRound5.kept; ++printed)
            log_long("acc rt check: round5 differs (" + std::to_string(printed + 1) + "): " + rtCheckRound5.first[printed]);
    }
}

// The 900-frame window's lines on the render thread's pieces (rt_cpu.h); then the window's counters from zero.
static void rt_window_log(double n) {
    rtScale.end(rt::ticks(), qpc_ms());
    const auto ms = [n](uint64_t t) { return rtScale.ms(t) / n; };
    const auto per = [n](uint64_t c) { return static_cast<double>(c) / n; };
    const RtWindow& w = rtw;
    const uint64_t pieces =
        w.memoTicks + w.hashTicks + w.hitTicks + w.missTicks + w.layoutLapTicks + w.poolTicks + w.uploadTicks;
    const uint64_t worked = windowRewriteHits + windowRewriteMisses;
    simqvfr::logf("acc api focus: parameter buffers per frame: %.3f ms over %.1f calls: the prelude (the copy's "
                  "lookup, d3d11's size, the View test, the same frame's) %.3f ms; %.1f the same frame's, %.1f from the "
                  "memo %.3f ms; key hash %.3f ms (%.1f KB); %.1f replayed %.3f ms; %.1f worked out %.3f ms (%.1f KB, "
                  "%.2f us each); layout hits %.1f %.3f ms (verify %.2f us each, %.1f%% of their floats run again), "
                  "verify failures %.1f; the pool %.3f ms over %.1f, %.1f uploaded %.3f ms (%.2f us each); since the last "
                  "line the ops cleared %llu times, %llu let go by age, the pool cleared %llu times, %llu let go by age",
                  ms(w.cbTicks), per(w.cbCalls), ms(w.cbTicks > pieces ? w.cbTicks - pieces : 0), per(w.sameFrame),
                  per(w.memoHits), ms(w.memoTicks), ms(w.hashTicks), per(w.hashBytes) / 1024.0, per(windowRewriteHits),
                  ms(w.hitTicks), per(windowRewriteMisses), ms(w.missTicks), per(w.missBytes) / 1024.0,
                  windowRewriteMisses ? rtScale.ms(w.missTicks) * 1000 / static_cast<double>(windowRewriteMisses) : 0.0,
                  per(w.layoutHits), ms(w.layoutLapTicks),
                  w.layoutHits + w.layoutFails
                      ? rtScale.ms(w.layoutTicks) * 1000 / static_cast<double>(w.layoutHits + w.layoutFails)
                      : 0.0,
                  w.layoutFloats ? 100.0 * static_cast<double>(w.layoutRerun) / static_cast<double>(w.layoutFloats) : 0.0,
                  per(w.layoutFails), ms(w.poolTicks), per(w.poolCalls), per(w.uploads), ms(w.uploadTicks),
                  w.uploads ? rtScale.ms(w.uploadTicks) * 1000 / static_cast<double>(w.uploads) : 0.0,
                  static_cast<unsigned long long>(w.opsCleared), static_cast<unsigned long long>(w.opsEvicted),
                  static_cast<unsigned long long>(w.poolCleared), static_cast<unsigned long long>(w.poolEvicted));
    simqvfr::logf("acc api focus: the skip of buffers with nothing to rewrite (8 scans, checked every 30 frames; "
                  "counted, not applied): of %.1f scans a frame (%.1f worked out or replayed) it would leave out %.1f "
                  "(%.3f ms a frame), %.2f of them rewrote something (the skip would draw those wrong)",
                  per(w.plainScans), per(worked), per(w.skipScans), ms(w.skipTicks), per(w.skipWrong));
    {  // round 2 (accfg9): the prefilter, the caches' size, the cut's slot loop apart from what it calls
        size_t opsBytes = 0;
        for (const auto& [k, o] : rewriteCache)
            opsBytes += sizeof(std::pair<const uint64_t, RewriteOps>) + 16 + o.sets.capacity() * 8 + o.screens.capacity() * 4;
        const double d = std::max<double>(1.0, static_cast<double>(w.cutBoundDraws));
        simqvfr::logf("acc api focus: round 2: the full scans' floats %.0f a frame, %.1f%% of them let through the prefilter "
                      "(acc_rt_scan_prefilter %s now; %llu filter builds so far); the ops cache %zu entries (%.1f MB, bound "
                      "%zu), the pool %zu buffers (%.1f MB of contents, held twice with the GPU's copies; bound %zu, %.0f "
                      "MB); the cut's slot loop %.2f us a draw, of it %.2f us in %.2f calls (focus_cb, twin_view, "
                      "pair_params_cb), its own %.2f us; slots kept by acc_rt_slot_keep %.1f a frame (checked against the "
                      "old way %llu, differ %llu)",
                      per(w.scanFloats), w.scanFloats ? 100.0 * static_cast<double>(w.scanTested) / static_cast<double>(w.scanFloats) : 0.0,
                      rt_prefilter() ? "on" : "off", static_cast<unsigned long long>(scanFilterBuilds), rewriteCache.size(),
                      static_cast<double>(opsBytes) / (1 << 20), ops_bound(), cbPool.size(),
                      static_cast<double>(cbPoolBytes) / (1 << 20), pool_bound(),
                      pool_byte_bound() == ~size_t(0) ? 0.0 : static_cast<double>(pool_byte_bound()) / (1 << 20),
                      rtScale.ms(w.cutSlots) * 1000 / d, rtScale.ms(w.slotCallTicks) * 1000 / d,
                      static_cast<double>(w.slotCalls) / d,
                      rtScale.ms(w.cutSlots > w.slotCallTicks ? w.cutSlots - w.slotCallTicks : 0) * 1000 / d,
                      per(w.slotKept), static_cast<unsigned long long>(w.slotChecked),
                      static_cast<unsigned long long>(w.slotDiffer));
    }
    if (w.cutBoundDraws) {
        const double d = static_cast<double>(w.cutBoundDraws);
        const double mvr = std::max(1.0, static_cast<double>(mvrDraws));
        const auto us = [](uint64_t t, double k) { return rtScale.ms(t) * 1000 / k; };
        const uint64_t cutT = w.cutSlots + w.cutCbSet + w.cutFog + w.cutRs + w.cutMvrGets + w.cutMvrLookups +
                              w.cutMvrSets + w.cutNvOn + w.cutRestore + w.cutNvOff;
        simqvfr::logf("acc api focus: the cut's bound-state pieces (%.1f draws a frame, %.1f of them MVR): a draw: slots "
                      "%.2f us, constant buffers set %.2f, fog views %.2f (%.0f%% from the last draw's), viewports %.2f, "
                      "put back after %.2f; an MVR draw: state read back (VS/GS/HS/DS/PS shaders, layout, PS buffers) "
                      "%.2f us, lookups (twins, boxes, remap, leaf/position twins) %.2f, sets %.2f, NVIDIA's two views "
                      "on %.2f, off %.2f; per frame: these %.3f ms, the bound-state path's rest %.3f ms, the cut's "
                      "hooks besides it %.3f ms",
                      per(w.cutBoundDraws), mvrDraws / n, us(w.cutSlots, d), us(w.cutCbSet, d), us(w.cutFog, d),
                      100.0 * static_cast<double>(w.cutFogCached) / d, us(w.cutRs, d), us(w.cutRestore, d),
                      us(w.cutMvrGets, mvr), us(w.cutMvrLookups, mvr), us(w.cutMvrSets, mvr), us(w.cutNvOn, mvr),
                      us(w.cutNvOff, mvr), ms(cutT), std::max(0.0, cutFastMs / n - ms(cutT)),
                      std::max(0.0, (cutHookMs - cutFastMs) / n));
    }
    rt_round4_log(n);
    rt_round5_log(n);
    rtw = RtWindow{};
    rtLastCb = rtLastCutTicks = 0;
}

void api_focus_frame_end() {
    if (!hooks::installed())
        return;
    hooks::rescan();
    std::lock_guard guard(mutex);
    sticky_flush(kStickyFrameEnd);  // (acc_rt_mvr_sticky: never left past the game's frame)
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
        // Ctrl+Alt+L (foliage) / Ctrl+Alt+K (the rest: fences, grilles): the focus views' leaf edges,
        // 0% (sharp) -> 100% (the periphery's coarseness) -> 50% -> 150% -> 0%
        static bool leafKeyDown[2] = {false, false};
        for (int k = 0; k < 2; ++k) {
            // (Ctrl+Alt+K is the settings trace's marker while acc_settings_trace is on)
            const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                              (GetAsyncKeyState(k == 0 ? 'L' : 'K') & 0x8000) && !(k == 1 && (focus_trace::on || rtMarkOn));
            if (held && !leafKeyDown[k]) {
                int& v = leafMipPercent[k];
                v = v >= 150 ? 0 : v >= 100 ? 50 : v >= 50 ? 150 : 100;
                leafCbFrame = ~0ull;
                simqvfr::logf("acc api focus: switch %c (frame %llu): the focus views' leaf edges (%s) at %d%% of the eye's "
                              "coarseness", k == 0 ? 'L' : 'K',
                              static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                              k == 0 ? "foliage" : "fences and the rest", v);
                const int tone = v == 0 ? 440 : v == 50 ? 660 : v == 100 ? 880 : 1320;
                std::thread([tone] { Beep(static_cast<DWORD>(tone), 150); }).detach();
            }
            leafKeyDown[k] = held;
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

bool api_focus_test_picture(ID3D11Device* dev, ID3D11DeviceContext* c, ID3D11Texture2D* texture, const ApiFocusPictureRects& rects,
                            double (&luma)[4], double (&black)[4]) {
    std::lock_guard guard(mutex);
    hooks::Bypass through;
    ComPtr<ID3D11Texture2D> tex, staging;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (!picture_target(dev, kProbeCell * settings_trace::kPictureViews, kProbeCell, tex, uav, staging))
        return false;
    PictureRect pr[settings_trace::kPictureViews];
    UINT dx[settings_trace::kPictureViews], dw[settings_trace::kPictureViews], dh[settings_trace::kPictureViews];
    bool valid[settings_trace::kPictureViews] = {};
    for (int v = 0; v < settings_trace::kPictureViews; ++v) {
        pr[v] = {rects.r[v][0], rects.r[v][1], rects.r[v][2], rects.r[v][3]};
        dx[v] = v * kProbeCell;
        dw[v] = dh[v] = kProbeCell;
        valid[v] = pr[v].w && pr[v].h;
    }
    if (!picture_draw(dev, c, texture, pr, settings_trace::kPictureViews, uav.Get(), dx, nullptr, dw, dh))
        return false;
    c->CopyResource(staging.Get(), tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(c->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return false;
    const settings_trace::PictureSample sample = picture_stats_of(m, valid);
    c->Unmap(staging.Get(), 0);
    for (int v = 0; v < settings_trace::kPictureViews; ++v) {
        luma[v] = sample.luma[v];
        black[v] = sample.black[v];
    }
    return true;
}

// Tests (acc_rt_round4_log_test): round 4's logging path run dry, without a device or a game: the A/B's three phases
// switched as rt_frame_end switches them (rt_ab_switch), each fix's uses counted in its phases, a shader without a twin
// noted, then the 900-frame lines (rt_round4_log) and the self-check (rt_test_check). The log file holds the lines.
void api_focus_test_round4_dry_run() {
    std::lock_guard guard(mutex);
    rtAbMode = 1;
    rtAb = true;
    rtCheck = true;
    rtBufInfoOn = rtMvrPlanOn = rtMvrStickyOn = rtUploadReuseOn = rtRecordLeanOn = true;
    lateTwinsOn = false;  // (its default)
    rtAbClock = rt::AbClock{};
    rtAbClock.phases = 3;
    rtPhasesDone = 0;
    std::memset(rtPhaseUses, 0, sizeof(rtPhaseUses));
    rtTestStaticDone = rtTestFullDone = false;
    rtAbTotals[0] = rtAbTotals[1] = rtAbTotals[2] = RtAbTotals{};
    double t = 1000;
    for (int step = 0; step < 4; ++step) {  // phases 0, 1, 2, then 0 again: every phase ended once
        bool switched = false;
        const int phase = rtAbClock.at(t, switched);
        if (switched) {
            if (step > 0) {  // (the phase just ended: its numbers, made up: OFF 13 ms, per draw 12, ON 11)
                const int ended = (phase + 2) % 3;
                rtPhase.frames = 900;
                rtPhase.wallMs = 900 * 30.0;
                rtPhase.observerMs = 900 * (8.0 - ended);
                rtPhase.cutMs = 900 * 5.0;
            }
            rt_ab_switch(phase);
        }
        rtPhaseNow = phase;
        rt4Now = rt::round4_phase(phase);
        if (step < 3)  // each fix used where its phase runs it (as the hooks count them)
            for (int k = 0; k < 6; ++k)
                if (rt4Now.fixes && (k != 2 || rt4Now.sticky))
                    phase_use(k);
        t += rt::AbClock::kPhaseMs;
    }
    rtCheckInfo.note(true, "dry run");
    rtMultiViewSeen = true;
    rtw.cutBoundDraws = 900 * 1200;  // (on track)
    rtw.infoSlotLooks = rtw.planHits = rtw.stickyKept = rtw.reuses = rtw.recDraws = 900;
    rtw.layoutFails = 90;
    rtw.layoutFailBy[1][2] = 90;
    NoTwinStat& st = noTwinStats[reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000))];
    st.draws = 900 * 108;
    st.prepass = st.draws;
    st.minCount = 36;
    st.maxCount = 2376;
    st.layoutElems = -1;
    rt_round4_log(900);
    rtw = RtWindow{};
}

void api_focus_test_round5_dry_run() {
    std::lock_guard guard(mutex);
    rtAbMode = 3;
    rtAb = true;
    rtCheck = true;
    rtExactOn = true;
    rtClockLeanOn = rtDispatchCutOn = rtUploadTopupOn = rtLayoutFastOn = true;
    rtUploadRingOn = false;
    rtAbClock = rt::AbClock{};
    rtAbClock.phases = 3;
    rtAbClock.phaseMs = rt::kRound5PhaseMs;
    rt5PhasesDone = 0;
    std::memset(rt5Uses, 0, sizeof(rt5Uses));
    rtTestStaticDone = rtTestFullDone = false;
    rtAbTotals[0] = rtAbTotals[1] = rtAbTotals[2] = RtAbTotals{};
    double t = 1000;
    for (int step = 0; step < 4; ++step) {  // phases 0, 1, 2, then 0 again: every phase ended once
        bool switched = false;
        const int phase = rtAbClock.at(t, switched);
        if (switched) {
            if (step > 0) {  // (the phase just ended: made up, all cuts OFF 13 ms, rounds 1-4 12, round 5 11)
                const int ended = (phase + 2) % 3;
                rtPhase.frames = 300;
                rtPhase.wallMs = 300 * 25.0;
                rtPhase.observerMs = 300 * (8.0 - ended);
                rtPhase.cutMs = 300 * 5.0;
            }
            rt_ab_switch(phase);
        }
        if (step == 3)
            break;
        rt5PhaseNow = phase;
        const rt::Round5Phase p5 = rt::round5_phase(phase);
        rtCutsNow = p5.cuts;
        rt5Now = p5.round5;
        Rt5Totals& x = rt5Totals[phase];
        for (int f = 0; f < 300; ++f) {
            const uint64_t draws = 500 + 4 * static_cast<uint64_t>(f);
            x.buckets.add(draws, 20.0 + f / 30.0, 13.0 - phase);
            rtWindowBuckets.add(draws, 20.0 + f / 30.0, 13.0 - phase);
            ++x.frames;
            x.draws += draws;
            x.mvrDraws += draws / 2;
            x.hooksMs += 13.0 - phase;
            x.wallMs += 25.0;
        }
        for (int k = 0; k < 5; ++k)  // each fix used where its phase runs it (as the hooks count them)
            if (k != 2 && rt5Now && rtCutsNow)
                phase5_use(k);
        rt_gate_note(0, 0.999);
        rt_gate_note(3, 0.97, 1.01);
        ++rtGates[phase].gateFrames;
        RtExactTally& e = rtExact[phase];
        ++e.frames;
        e.compared += 1200;
        e.gpu += 1100;
        e.byPath[kCbPathMemo] += 900;
        e.byPath[kCbPathLayout] += 300;
        if (phase == 2) {  // one that differs: its line
            const float want[2] = {1.0f, 2.0f}, got[2] = {1.0f, 2.5f};
            exact_differ(phase, kCbPathLayout, false, "a focus view, lights, eye 0, 8 bytes, path layout", want, got, 2);
        }
        t += rt::kRound5PhaseMs;
    }
    rtCheckInfo.note(true, "dry run");
    rtCheckRound5.note(true, "dry run");
    rtMultiViewSeen = true;
    rtw.cutBoundDraws = 900 * 1200;  // (on track)
    rtw.dspCount = rtw.dspCut = 900 * 40;
    rtw.eyeRedraws = 900 * 300;
    rtw.kindCount[0] = 900 * 4;
    rt_round4_log(900);
    rt_round5_log(900);
    rtw = RtWindow{};
}

// The settings resilience trace's side here (api_focus_trace.h): it reads this file's state.
#include "api_focus_trace.inl"

}  // namespace acc
