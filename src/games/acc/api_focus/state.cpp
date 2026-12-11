// ACC's API route: the state every part shares (config, device, the frame's counters and pending work).

#include "games/acc/api_focus/state.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <cstdint>

#include "log.h"

namespace acc {

namespace api_focus_impl {

// GPU progress marks (engine/gpu_marks.h): counters for their details
uint64_t marksDraws = 0, marksDispatches = 0, marksBatches = 0;

// fopen for writing a dump file (null when it can't be opened).
FILE* open_write(const wchar_t* path, const wchar_t* mode) {
    FILE* f = nullptr;
    return _wfopen_s(&f, path, mode) == 0 ? f : nullptr;
}

ApiFocusConfig config;

ComPtr<ID3D11Device> device;

ComPtr<ID3D11DeviceContext1> context1;

std::mutex mutex;  // the context's observers (UE's render thread) and the frame end

ApiFocusTotals totals;

std::atomic<uint64_t> frame{0};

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

int cutW = 0, cutH = 0;  // each eye's drawn size while cut (its corner: eye 0 at 0,0, eye 1 at cutW + 2, 0)

int cutW_() { return cutW; }

int cutH_() { return cutH; }

double abCpuMs[kAbGroups] = {}, abWallMs[kAbGroups] = {}, abGpuMs[kAbGroups] = {}, abFrameCpuStart = 0, abLastFrameEnd = 0;

uint64_t abFrames[kAbGroups] = {}, abGpuFrames[kAbGroups] = {};

bool abWasOff = false, abResetDlaa = false;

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

}  // namespace api_focus_impl

}  // namespace acc
