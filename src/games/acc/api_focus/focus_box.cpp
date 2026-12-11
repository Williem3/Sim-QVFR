// ACC's API route: the focus box, the pair's layout, the gaze and the fixation depth.

#include "games/acc/api_focus/focus_box.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>
#include <cstdint>

#include "log.h"
#include "games/acc/focus_dlaa.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/room_plan.h"
#include "games/acc/api_focus/cut.h"
#include "games/acc/api_focus/pass_compare.h"
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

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

EyeGeometry preGeometry[2];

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

Gaze latestGaze, frameGaze;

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

int pair_width() { return 2 * focusW + kGap; }

int pair_buffer_width() {
    return cutPhase || roomPhase ? cut_buffer_dim(0) : 2 * std::max(focusW, postPhase ? capOutW : capW) + 2 * kGap;  // (pair_width() + kGap at capacity)
}  // UE's eye targets are 2 px wider than their viewport

// UE's targets are their views' extent rounded up to 16 (2781 -> 2784); the focus pair's the same (1251 -> 1264), so
// the half-size targets (UE's 3464x1392) halve exactly too.
int pair_buffer_height() {
    return cutPhase || roomPhase ? cut_buffer_dim(1) : (std::max(focusH, postPhase ? capOutH : capH) + 15) / 16 * 16;
}

}  // namespace api_focus_impl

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

}  // namespace acc
