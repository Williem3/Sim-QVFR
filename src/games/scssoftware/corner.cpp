// QVFR for SCS Software's games at the D3D11 level (corner.h): the D3D11 observers that put each eye in the corner,
// the frame's end, install and session end. The parts: corner_internal.h.
#include "corner_internal.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "../../dev_build.h"
#include "../../engine/nvapi_stereo.h"
#include "../../engine/multi_view_shaders.h"
#include "../qvfr_off.h"
#include "../../log.h"
#include "../../probe/aftermath.h"
#include "../../probe/hang_watch.h"
#include "../../quad/corner_fit.h"
#include "../../quad/showcase.h"
#include "corner_rules.h"
#include "dlss_probe.h"
#include "fingerprint.h"
#include "fixation.h"
#include "pass_probe.h"

namespace scs {
namespace detail {

State g;

// The viewports and scissors as they should be now: cut or the game's own (inside an observer: straight through).
void apply_views() {
    D3D11_VIEWPORT vp[kMaxViews];
    D3D11_RECT sc[kMaxViews];
    const bool cutNow = g.active && g.cut;
    if (g.viewportCount) {
        if (cutNow)
            scale_viewports(g.viewportCount, g.viewports, vp);
        g.context->RSSetViewports(g.viewportCount, cutNow ? vp : g.viewports);
    }
    if (g.scissorCount) {
        if (cutNow)
            scale_scissors(g.scissorCount, g.scissors, sc);
        g.context->RSSetScissorRects(g.scissorCount, cutNow ? sc : g.scissors);
    }
}

// The fingerprint window's counters (fingerprint.h): the headset images' are counted under frameMutex.
fp::Counts fingerprint_counts() {
    fp::Counts c;
    c.frames = g.stats.frames;
    c.cornerFrames = g.stats.cornerFrames;
    c.rewritten = g.stats.rewritten;
    c.notRewritten = g.stats.notRewritten;
    std::lock_guard lock(g.frameMutex);
    c.scaledBack = g.upscaled;
    c.cutInstead = g.upscaleMisses;
    c.fullSize = g.fullImages;
    return c;
}

void take_frame_end() {
    const uint64_t ends = g.endFrames.load(std::memory_order_acquire);
    if (ends == g.seenEndFrames)
        return;
    g.seenEndFrames = ends;
    if (g.gpuTimes)
        gpu_times_frame_end();  // before the frame count moves on: the slot is this frame's
    mark(kMarkFrameEnd, 0);
    g.frameDraw = 0;
    ++g.stats.frames;
    mirror_diag_frame_end();
    anomaly_frame_end();
    fixation_frame_end();
    if (std::exchange(g.sceneThisFrame, false))  // the frame that ended drew the road (quad/showcase.h)
        simqvfr::note_scene_frame();
    if (g.stats.frames % kEvictFrames == 0)
        evict_unused();
    g.stats.cornerFrames += g.thisFrameCornered ? 1 : 0;
    if (!g.replayLogFrame && g.stats.cornerFrames == 300)
        g.replayLogFrame = g.stats.frames + 1;  // a frame well into driving: its replays named once
    g.frameReplay = 0;
    g.thisFrameCornered = false;
    g.gbufferPasses = 0;
    g.finalPasses = 0;
    g.stage = 0;
    g.blits = 0;
    g.blitEyes = 0;
    g.postPhase = false;
    g.remapEye = -1;
    g.frameImage = -1;
    if (const int want = g.livePercent.load(std::memory_order_relaxed); want > 0 && g.eyeW) {  // the menu's sizes
        // The menu's own rule too (quad/corner_fit.h): what the menu says is in effect is what is drawn.
        const simqvfr::CornerFit fit = simqvfr::corner_fit(
            want, g.focusPercent ? g.liveFocusPercent.load(std::memory_order_relaxed) : 0,
            g.liveFocusPercentY.load(std::memory_order_relaxed), g.liveDensity.load(std::memory_order_relaxed));
        const int wantFocus = fit.focusX, wantY = fit.focusY, corner = fit.periphery;
        const float density = static_cast<float>(fit.density);
        if (corner != static_cast<int>(std::lround(g.percent)) || wantFocus != g.focusPercent || wantY != g.focusPercentY ||
            density != g.density) {
            char why[96] = "";
            if (fit.peripheryRaised)
                snprintf(why, sizeof why, ": %d%% asked, raised to this path's least (%d%%)", want, simqvfr::kCornerMinPeriphery);
            else if (fit.peripheryByRoom)
                snprintf(why, sizeof why, ": %d%% asked, cut to what fits beside the focus region", want);
            simqvfr::logf("scs corner: live: the eye's corner %d%% (was %.0f%%), the focus box %d%% x %d%% at %.0f%% density "
                          "(was %d%% x %d%% at %.0f%%)%s%s",
                          corner, g.percent, wantFocus, wantY, density * 100, g.focusPercent, g.focusPercentY, g.density * 100,
                          why, fit.densityCapped ? "; the density held to what fits" : "");
            g.percent = static_cast<float>(corner);
            const float oldFx = g.focusPercent ? focus_fx_full() : 0, oldFy = g.focusPercent ? focus_fy_full() : 0;
            g.focusPercent = wantFocus;
            g.focusPercentY = wantY;
            g.density = density;
            if (wantFocus && (focus_fx_full() != oldFx || focus_fy_full() != oldFy)) {  // the twins are the old region's size
                g.texes.clear();
                g.twinViews.clear();
                g.twinBytes = 0;
                g.stretches.clear();  // and the scratches sized for them (else each slider step adds a set)
                g.crops.clear();
            }
            exact_fraction();
        }
    }
    if (g.focusPercent) {  // this frame's boxes
        for (int e = 0; e < 2; ++e)
            for (int a = 0; a < 2; ++a) {
                const float beta = a ? beta_y() : beta_x();
                g.prevBox[e][a] = g.box[e][a];
                const float centre = g.gaze[e][a].load(std::memory_order_relaxed);
                const float edge = std::min(std::max(centre - beta / 2, 0.0f), 1 - beta);
                // Whole texels of the full-size targets, so the box's edges fall between the same texels in every pass.
                const float size = static_cast<float>(a ? g.eyeH : g.eyeW);
                const float snapped = size > 0 ? std::round(edge * size) / size : edge;
                g.boxMoves += snapped != g.box[e][a] ? 1 : 0;
                g.box[e][a] = snapped;
            }
        float jump = 0;
        for (int e = 0; e < 2; ++e)
            for (int a = 0; a < 2; ++a)
                jump = std::max(jump, std::fabs(g.box[e][a] - g.prevBox[e][a]));
        if (jump > 0.08f && g.jumpBursts > 0 && g.burstFramesLeft == 0 && g.shots.empty()) {
            --g.jumpBursts;
            g.burstFramesLeft = kBurstFrames;
            g.burstStartFrame = g.stats.frames;
            simqvfr::logf("scs focus: the box jumped %.2f of the screen (view 0 %.3f,%.3f -> %.3f,%.3f): recording the next "
                          "%d frames (%d more armed)", jump, g.prevBox[0][0], g.prevBox[0][1], g.box[0][0], g.box[0][1],
                          kBurstFrames, g.jumpBursts);
        }
    }
    dlss_frame();  // Sim-QVFR's own DLSS (corner_dlss.cpp): the frame before's readbacks, this frame's boxes
    g.gbufferTex.Reset();
    if (g.active) {
        g.active = false;
        g.activeNow.store(false, std::memory_order_relaxed);
        two_views(false);
        apply_views();      // the next frame's shared work at the game's own sizes
        g.mirrorsBound = false;
        swap_bound(false);  // and the game's own constant buffers
    }
    if (g.stats.frames % kEvictFrames == 0)
        evict_mirrors();  // after our copies were swapped back out (above)
    release_orphans();    // every frame: what the game let go since the last
    // The showcase (quad/showcase.h): Stock from the next frame on, as a Scaling mismatch's frames are (the game's eyes
    // at the headset's size, no corner, no focus view, its frame submitted as it made it).
    // [experiment] qvfr_off_test=N (development builds; games/qvfr_off.h): N seconds into the corner's frames, the
    // game's frames as Stock's for the rest of the session, and the headset's "Sim-QVFR is off".
    static bool forcedOff = false;
    if (!forcedOff && simqvfr::games::qvfr_off_test_due()) {
        forcedOff = true;
        simqvfr::games::qvfr_off(simqvfr::games::QvfrOffReason::Rendering, "forced by [experiment] qvfr_off_test");
    }
    // A fingerprint failed on an untested build (fingerprint.cpp logged and reported it): Stock, as above.
    if (!forcedOff && fingerprint_judging() && fingerprint_frame(fingerprint_counts(), !g.stock && !g.scaleMismatch))
        forcedOff = true;
    if (const bool stock = simqvfr::stock_wanted() || forcedOff; stock != g.stock) {
        g.stock = stock;
        simqvfr::logf("scs corner: showcase: %s from frame %llu", stock ? "Stock" : "QVFR",
                      static_cast<unsigned long long>(g.stats.frames));
    }
    simqvfr::set_stock_active(g.stock);
    g.way.store(!g.focusPercent || (!g.mvr && !g.instanced) || g.scaleMismatch || g.stock ? 0
                : g.focusOff ? 3
                : g.instanced && (g.preferInstanced || !g.mvr) ? 2 : 1,
                std::memory_order_relaxed);
    if (g.stats.frames % 450 == 0)
        perf_line();
    if (g.stats.frames % 900 == 0 && g.tintRows)
        simqvfr::logf("scs corner: draws on a mirror's tinted copy (a constant row read as a colour, pairs' whites left "
                      "white): %llu",
                      static_cast<unsigned long long>(g.tintDraws));
    if (g.stats.frames % 900 == 0 && g.ownPixelLoads)
        simqvfr::logf("scs focus: own-pixel loads (the signs' forward pass): %llu draws with the twin, %llu left as they were "
                      "(a smaller eye-sized input bound)",
                      static_cast<unsigned long long>(g.ownLoadDraws), static_cast<unsigned long long>(g.ownLoadSkips));
    if (g.stats.frames % 900 == 0 && g.doubled)
        simqvfr::logf("scs focus: instancing: %llu draws doubled so far, %llu of them with a per-instance layout's twin",
                      static_cast<unsigned long long>(g.doubled), static_cast<unsigned long long>(g.doubledLayouts));
    if (g.stats.frames % 900 == 0)
        simqvfr::logf("scs corner: %llu frames, %llu with the eyes in the corner; draws rewritten %llu, nothing to rewrite "
                      "%llu; other targets skipped %llu; mirrors %zu, refreshed %llu times, written after their copy %llu, bound sets swapped %llu; eye images scaled back %llu, cut instead %llu, drawn at full size and sent as drawn %llu, images acquired ahead %llu; focus draws %llu, without a twin %llu (drawn again for the focus view %llu), non-indexed scene draws %llu, passes replayed %llu (%llu at the box's place), twins %zu (%.0f MB at most), region copies %llu, taken from the eye %llu, eye images composed %llu; boxes at %.3f,%.3f and %.3f,%.3f (moved %llu times); rewrites without the shader's declared constants %llu",
                      static_cast<unsigned long long>(g.stats.frames), static_cast<unsigned long long>(g.stats.cornerFrames),
                      static_cast<unsigned long long>(g.stats.rewritten), static_cast<unsigned long long>(g.stats.notRewritten),
                      static_cast<unsigned long long>(g.stats.skipped),
                      g.mirrors.size(), static_cast<unsigned long long>(g.mirrorRefreshes),
                      static_cast<unsigned long long>(g.midFrameWrites), static_cast<unsigned long long>(g.mirrorSwaps),
                      static_cast<unsigned long long>(g.upscaled), static_cast<unsigned long long>(g.upscaleMisses), static_cast<unsigned long long>(g.fullImages),
                      static_cast<unsigned long long>(g.heldTwo), static_cast<unsigned long long>(g.focusDraws),
                      static_cast<unsigned long long>(g.noTwin), static_cast<unsigned long long>(g.redraws), static_cast<unsigned long long>(g.geometryDraws), static_cast<unsigned long long>(g.replays), static_cast<unsigned long long>(g.positioned), g.twinViews.size(),
                      g.twinBytes / 1048576.0, static_cast<unsigned long long>(g.twinCopies),
                      static_cast<unsigned long long>(g.stretched), static_cast<unsigned long long>(g.composed), g.box[0][0], g.box[0][1],
                      g.box[1][0], g.box[1][1], static_cast<unsigned long long>(g.boxMoves),
                      static_cast<unsigned long long>(g.undeclared));
    if (g.stats.frames % 900 == 0 && g.focusPercent) {
        char table[64] = "";
        for (int i = 0; i < State::kOrderImages; ++i)
            if (g.firstEyeByImage[i] >= 0) {
                const size_t n = strlen(table);
                snprintf(table + n, sizeof(table) - n, " %d:%s", i, g.firstEyeByImage[i] ? "R" : "L");
            }
        simqvfr::logf("scs focus: the eye order: from the headset image %llu frames, from the frame before's %llu; first "
                      "eye by image index%s; conflicts %llu; frames whose first scene was drawn for the other eye %llu; "
                      "full-screen draws over an eye's blit %llu",
                      static_cast<unsigned long long>(g.orderHits), static_cast<unsigned long long>(g.orderMisses),
                      table[0] ? table : " (none yet)", static_cast<unsigned long long>(g.orderConflicts),
                      static_cast<unsigned long long>(g.orderChanges), static_cast<unsigned long long>(g.overBlits));
    }
    if (const DWORD w = g.otherWriter.load(std::memory_order_relaxed); w && !g.otherWriterLogged) {
        g.otherWriterLogged = true;
        simqvfr::logf("scs corner: thread %lu writes a mirrored constant buffer (the eyes are drawn on %lu): our copy can be "
                      "older than the game's buffer for the rest of that frame",
                      static_cast<unsigned long>(w), static_cast<unsigned long>(g.thread));
    }
    if (g.stats.frames % 900 == 0 && !g.mirrors.empty())
        simqvfr::logf("scs corner: mirrors %s (Ctrl+Alt+N); writes to them from other threads %llu, %llu with the eyes in "
                      "the corner",
                      g.mirrorsOff ? "OFF" : "on", static_cast<unsigned long long>(g.otherWrites.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g.otherWritesActive.load(std::memory_order_relaxed)));
}

void on_targets(ID3D11DeviceContext*, UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    dlss_probe_targets(count, rtvs, dsv);  // [experiment] scs_dlss_probe (log only, dev builds)
    if (session_ending())
        return;
    const DWORD self = GetCurrentThreadId();
    if (g.thread && self != g.thread)
        return;
    PassTracker::Bind b;
    b.depth = dsv != nullptr;
    for (UINT i = 0; i < count && rtvs; ++i)
        b.targets += rtvs[i] ? 1 : 0;
    unsigned w = 0, h = 0;
    size_of(count && rtvs && rtvs[0] ? static_cast<ID3D11View*>(rtvs[0]) : dsv, w, h);
    b.width = w;
    b.height = h;
    const bool gbuffer = PassTracker::gbuffer_shape(b);
    if (!g.thread) {
        if (!gbuffer)
            return;
        g.thread = self;
        g.seenEndFrames = g.endFrames.load(std::memory_order_acquire);
        simqvfr::logf("scs corner: following thread %lu (its first G-buffer bind)", static_cast<unsigned long>(self));
    }
    take_frame_end();
    dlss_targets(count, rtvs, dsv);  // Sim-QVFR's own DLSS: the passes' bounds and depth
    if (gbuffer && w * h >= g.eyeW * g.eyeH && (w != g.eyeW || h != g.eyeH)) {
        g.eyeW = w;
        g.eyeH = h;
        exact_fraction();
        unsigned imageW = 0, imageH = 0;
        {
            std::lock_guard lock(g.frameMutex);
            for (const State::Chain& c : g.chains)
                if (!c.images.empty() && c.images[0]) {
                    D3D11_TEXTURE2D_DESC d;
                    c.images[0]->GetDesc(&d);
                    imageW = d.Width;
                    imageH = d.Height;
                    break;
                }
        }
        // Within a few texels (ATS: 5192 against the recommended 5190).
        const bool mismatch = imageW && (imageW > w + 8 || w > imageW + 8 || imageH > h + 8 || h > imageH + 8);
        if (mismatch != g.scaleMismatch || mismatch)
            simqvfr::logf("scs corner: the eye's targets are %ux%u, the headset's images %ux%u: %s", w, h, imageW, imageH,
                          mismatch ? "the game's Scaling isn't 100%; QVFR stays OFF until it is (set Scaling to 100% in the "
                                     "game's graphics settings)"
                                   : "the same size");
        g.scaleMismatch = mismatch;
    }
    const bool eyeGbuffer = gbuffer && w == g.eyeW && h == g.eyeH;
    if (g.gbufferTex) {  // the G-buffer pass ends at this bind (unless it binds the same targets again)
        ComPtr<ID3D11Resource> res;
        if (eyeGbuffer)
            rtvs[0]->GetResource(&res);
        if (res.Get() != g.gbufferTex.Get()) {
            if (g.burstFramesLeft > 0) {
                wchar_t tag[32];
                swprintf_s(tag, L"gbuffer-pass%d", g.gbufferPasses);
                shoot(g.gbufferTex.Get(), 0, 0, false, false, tag);
            }
            g.gbufferTex.Reset();
            // The focus boxes' convergence: the left eye's depth read at its box centre before the right eye's pass
            // clears it (fixation.h).
            const float centre[2] = {g.box[0][0] + beta_x() / 2, g.box[0][1] + beta_y() / 2};
            fixation_gbuffer_end(g.context.Get(), centre, g.fx, g.fy, g.eyeW, g.eyeH);
        }
    }
    if (eyeGbuffer && !g.gbufferTex && g.focusPercent) {
        ComPtr<ID3D11Resource> res;
        rtvs[0]->GetResource(&res);
        res.As(&g.gbufferTex);
        ++g.gbufferPasses;
        g.postPhase = false;
        scene_eye();
        fixation_start(g.device.Get());  // (once a session)
        fixation_gbuffer_begin(current_eye() == 0 ? dsv : nullptr);
    }
    g.boundMarked = false;
    g.boundSwapchain = false;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        g.boundRt[i] = nullptr;
        if (rtvs && i < count && rtvs[i]) {  // the corner alone too: its final blit into the headset image (blitAs)
            ComPtr<ID3D11Resource> res;
            rtvs[i]->GetResource(&res);
            D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
            res->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)  // a 2D texture's (compared, and its desc read by the burst)
                g.boundRt[i] = static_cast<ID3D11Texture2D*>(res.Get());
        }
    }
    g.boundChainEye = -1;
    g.boundChain = -1;
    if (g.boundRt[0]) {
        std::lock_guard lock(g.frameMutex);
        for (size_t i = 0; i < g.chains.size(); ++i)
            for (size_t k = 0; k < g.chains[i].images.size(); ++k)
                if (g.chains[i].images[k] == g.boundRt[0]) {
                    g.boundSwapchain = true;
                    g.boundChainEye = g.chains[i].eye >= 0 ? g.chains[i].eye : static_cast<int>(i & 1);
                    g.boundChain = static_cast<int>(i);
                    g.boundImage = static_cast<uint32_t>(k);
                }
    }
    if (g.active && w > 0 && w * 3 < g.eyeW)
        g.postPhase = true;  // a quarter-size target or smaller: the exposure and bloom chain, past the eye's scene
    g.depthBound = dsv != nullptr;
    g.fullSize = g.eyeW && w == g.eyeW && h == g.eyeH;
    g.viewsDual = false;
    if (!(g.depthBound && g.fullSize))
        two_views(false);
    const bool wasCut = g.active && g.cut;
    if (gbuffer && w == g.eyeW && h == g.eyeH)
        g.sceneThisFrame = true;
    if (gbuffer && w == g.eyeW && h == g.eyeH && !g.active && !g.scaleMismatch && !g.stock) {
        g.active = true;
        g.thisFrameCornered = true;
        g.cornerNow.store(true, std::memory_order_release);
        g.activeNow.store(true, std::memory_order_relaxed);
        if (g.gpuTimes)
            gpu_pass_begin();
    }
    g.boundW = w;
    g.boundH = h;
    g.cut = eye_shaped(w, h);
    g.smallTarget = w > 0 && w <= 64 && h <= 64;
    mirrors_for_target();
    if ((g.active && g.cut) != wasCut || (g.active && g.cut))
        apply_views();
}

bool on_viewports(ID3D11DeviceContext*, UINT count, const D3D11_VIEWPORT* in, D3D11_VIEWPORT* out) {
    if (session_ending() || (g.thread && GetCurrentThreadId() != g.thread))
        return false;
    g.viewportCount = std::min(count, kMaxViews);
    g.viewsDual = false;
    if (in)
        std::memcpy(g.viewports, in, g.viewportCount * sizeof(D3D11_VIEWPORT));
    if (!(g.active && g.cut) || !in)
        return false;
    scale_viewports(g.viewportCount, in, out);
    return true;
}

bool on_scissors(ID3D11DeviceContext*, UINT count, const D3D11_RECT* in, D3D11_RECT* out) {
    if (session_ending() || (g.thread && GetCurrentThreadId() != g.thread))
        return false;
    g.scissorCount = std::min(count, kMaxViews);
    g.viewsDual = false;
    if (in)
        std::memcpy(g.scissors, in, g.scissorCount * sizeof(D3D11_RECT));
    if (!(g.active && g.cut) || !in)
        return false;
    scale_scissors(g.scissorCount, in, out);
    return true;
}

void on_draw(ID3D11DeviceContext*, ch::Entry entry, UINT count, UINT instances) {
    dlss_probe_draw(entry, count, instances);  // (log only)
    // Sim-QVFR's own DLSS takes this draw's place (the game's SMAA and TAA): not drawn, nor replayed (on_draw_after).
    g.dlssSkip = !session_ending() && dlss_draw(entry, count);
    g.instancedDraw = false;
    if (session_ending() || !g.active || GetCurrentThreadId() != g.thread)
        return;
    mirror_diag_draw();
    tint_draw();     // a shader that reads a constant row as a colour: the mirror's copy with pairs' whites left white
    anomaly_draw();  // (dev builds, scs_violet_log=1) which copy and range this draw reads
    if (entry == ch::kDrawIndexed || entry == ch::kDrawIndexedInstanced) {
        const bool focusDraw = focus_on() && !g.diagNoDraws && (g.mvr || g.instanced) && g.depthBound && g.fullSize;
        if (++g.frameDraw % kMarkEveryDraws == 1)  // sparse: one per draw slowed the frame enough to hide the hang (run 5)
            mark(kMarkDraw, (g.frameDraw & 0xFFFFFF) | 1u << 24 | (focusDraw ? 1u << 25 : 0));
        if (g.depthBound && g.fullSize)
            fixation_scene_draw(g.context.Get());  // now and then its matrix, for the convergence's depth terms
        if (focusDraw) {
            const Timed t(State::kTimeFocusDraws);
            focus_draw();
        } else if (g.twoViews) {  // switched off mid-frame: one view again
            two_views(false);
            g.viewsDual = false;
            apply_views();
        }
        return;
    }
    if (entry != ch::kDraw && entry != ch::kDrawInstanced)
        return;
    mark(kMarkDraw, ++g.frameDraw & 0xFFFFFF);  // the full-screen passes: few, each marked
    two_views(false);  // the full-screen passes: one view
    // The game's final blit into a headset image: into the corner (this frame's corner holds the eye) or at full size
    // (a frame the corner didn't take: its image must go out as drawn, not scaled back: the sky-flash).
    if (g.boundSwapchain && g.boundChain >= 0 && count == 3 && entry == ch::kDraw) {
        std::lock_guard lock(g.frameMutex);
        if (static_cast<size_t>(g.boundChain) < g.chains.size()) {
            State::Chain& c = g.chains[g.boundChain];
            if (c.blitAs.size() < c.images.size())
                c.blitAs.resize(c.images.size(), 0);
            if (g.boundImage < c.blitAs.size())
                c.blitAs[g.boundImage] = g.active && g.cut ? 1 : 2;
        }
    }
    if (g.focusPercent && g.boundSwapchain && g.burstFramesLeft > 0 && count == 3) {  // the eye's final image, whole
        ID3D11ShaderResourceView* v = nullptr;
        g.context->PSGetShaderResources(0, 1, &v);
        ComPtr<ID3D11Resource> res;
        if (v) {
            v->GetResource(&res);
            v->Release();
        }
        ComPtr<ID3D11Texture2D> tex;
        if (res && SUCCEEDED(res.As(&tex))) {
            wchar_t tag[32];
            swprintf_s(tag, L"final-pass%d", ++g.finalPasses);
            shoot(tex.Get(), 0, 0, false, false, tag);
        }
    }
    // A full-screen pass onto the headset's image (the final blit, the tiredness dim over it): at full size, the game's
    // own constants, as without the corner. Its corner then holds the eye 1:1 for the scale-back (upscale_now). Its
    // constants rewritten into the corner (rule V3) left ETS2's corner untouched on a Pimax Crystal Super (5288x5360,
    // taller than wide; pass trace: the pre-blit pass had the picture, the headset image's corner 0,0,0 a0):
    // the black periphery. The focus replay rewrites its own copy (replay), so it stays as it was.
    if (g.boundSwapchain && g.active && g.cut && count == 3 && entry == ch::kDraw) {
        g.blitFull = true;
        if (g.viewportCount)
            g.context->RSSetViewports(g.viewportCount, g.viewports);
        if (g.scissorCount)
            g.context->RSSetScissorRects(g.scissorCount, g.scissors);
        ++g.stats.notRewritten;
        if (g.blitFullLogged < 2)
            simqvfr::logf("scs corner: a full-screen pass onto the headset's image (%ux%u): at full size, the game's own "
                          "constants (%s)", g.boundW, g.boundH, g.blitFullLogged++ == 0 ? "the final blit" : "and further ones");
        return;
    }
    if (!g.cut && !g.smallTarget) {
        ++g.stats.skipped;
        return;
    }
    bool vs, ps;
    {
        const Timed t(State::kTimeRewrites);
        // A shader that turns its vertex into screen pixels (its position twin's rows): its size row keeps the eye's
        // size, so those are the eye's pixels, not the corner's (the light list's tiles: the periphery's night lights).
        int rows[2] = {-1, -1};
        bool haveRows = false;
        if (ID3D11VertexShader* s = nullptr; (g.context->VSGetShader(&s, nullptr, nullptr), s)) {
            UINT size = sizeof(rows);
            haveRows = SUCCEEDED(s->GetPrivateData(simqvfr::mvs::kFocusPositionRowsGuid, &size, rows)) && size == sizeof(rows);
            s->Release();
        }
        vs = rewrite(g.vs, false, false, haveRows ? rows : nullptr);
        ps = rewrite(g.ps, true);
    }
    // Scene geometry drawn without an index buffer (ATS's rain: a compute pass makes the drops, then Draw of thousands of
    // vertices into the full-size target with the scene's depth, no drops in the focus box): its focus
    // view too, as an indexed scene draw's. More than 6 vertices: not a full-screen pass (3) nor a UI quad (6).
    if (focus_on() && !g.diagNoDraws && (g.mvr || g.instanced) && g.depthBound && g.fullSize && !g.boundSwapchain && count > 6) {
        const Timed t(State::kTimeFocusDraws);
        focus_draw();
        ++g.geometryDraws;
    }
    // The UI panels drawn onto the headset's image (quads placed in the world): with two views, like the scene.
    if (focus_on() && !g.diagNoDraws && (g.mvr || g.instanced) && g.boundSwapchain && count != 3 && entry == ch::kDraw) {
        const Timed t(State::kTimeFocusDraws);
        if (g.forceUiRedraw)  // the dev test: the redraw instead of the shader's twin
            g.redrawFocus = true;
        else
            focus_draw();
    }
    ++(vs || ps ? g.stats.rewritten : g.stats.notRewritten);  // the rule itself is the GPU's (the first frames' log names the draws)
    if (g.loggedDraws < 60) {
        ++g.loggedDraws;
        simqvfr::logf("scs corner: draw %u vertices into %ux%u (%s): vertex range %u+%u, pixel range %u+%u rewritten",
                      count, g.boundW, g.boundH, g.cut ? "eye-shaped, cut" : "small", g.vs.first, g.vs.count, g.ps.first,
                      g.ps.count);
    }
}

void on_draw_after(ID3D11DeviceContext*, ch::Entry entry, UINT count, UINT, UINT start) {
    const bool skipped = std::exchange(g.dlssSkip, false);  // DLSS took the game's draw: no replay of it
    if (std::exchange(g.blitFull, false))  // the corner's viewports and scissors again, for the replay and what follows
        apply_views();
    if (g.gamePs) {  // the game's pixel shader again (its own-pixel-loads twin drew)
        g.context->PSSetShader(g.gamePs, nullptr, 0);
        g.gamePs->Release();
        g.gamePs = nullptr;
    }
    if (g.gameVs) {
        g.context->VSSetShader(g.gameVs, nullptr, 0);
        g.gameVs->Release();
        g.gameVs = nullptr;
        ID3D11Buffer* const cb13[] = {g.gameCb13.Get()};  // the game's b13 again (null if it had none)
        g.context->VSSetConstantBuffers(13, 1, cb13);
        g.gameCb13.Reset();
    }
    if (g.redrawFocus) {  // a draw onto the headset's image without a twin: again, for the focus view (UI panels)
        g.redrawFocus = false;
        redraw_focus(entry, count, start);
    }
    // The ranges on_draw rewrote, for the replay's log and timing (the put-backs clear them).
    const UINT vsFirst = g.vs.first, vsCount = g.vs.count, psFirst = g.ps.first, psCount = g.ps.count;
    if (g.vs.game || g.ps.game) {
        put_back(g.vs, false);
        put_back(g.ps, true);
    }
    // After the put-backs: what this draw's on_draw changed goes back even if the session ended in between.
    if (session_ending())
        return;
    // The focus view's turn: a full-screen triangle into a full-size target of the eye's. The quarter-size exposure and
    // bloom chain stays the eye's alone, and so does the half-size ambient occlusion chain (S6 run 2): its search
    // reaches up to a quarter of the eye's screen, most of a focus view's width, and the shader drops every sample
    // past its view's edge, so a focus view's own occlusion came out lighter and skewed towards its edges, differently
    // with every scene. The full-size upsample that follows is replayed, reading the eye's half-size occlusion and
    // depth through the box (twin_of fills a twin from the eye where the region has no content), against the focus
    // view's own full-size depth. Ctrl+Alt+A: the focus view's own occlusion again, live.
    if (!skipped && entry == ch::kDraw && count == 3 && focus_on() && g.active && g.cut &&
        (g.ownOcclusion ? g.boundW * 2 + 2 >= g.eyeW : g.boundW == g.eyeW) && GetCurrentThreadId() == g.thread) {
        const unsigned n = ++g.frameReplay;
        const bool large = psCount > kLargeRange;
        uint64_t psId = 0;  // the pass's pixel shader (simqvfr::mvs::kPixelIdGuid: the shader dump's file name)
        {
            ID3D11PixelShader* ps = nullptr;
            g.context->PSGetShader(&ps, nullptr, nullptr);
            if (ps) {
                UINT size = sizeof(psId);
                if (FAILED(ps->GetPrivateData(simqvfr::mvs::kPixelIdGuid, &size, &psId)))
                    psId = 0;
                ps->Release();
            }
        }
        const bool skipPs = psId && std::find(g.replaySkipPs.begin(), g.replaySkipPs.end(), psId) != g.replaySkipPs.end();
        if (psId && std::find(g.dumpPs.begin(), g.dumpPs.end(), psId) != g.dumpPs.end())
            dump_large_range(n, psId);
        g.skippedByPs += skipPs ? 1 : 0;
        const bool skip = g.diagNoReplays || (n <= 64 && ((g.replaySkip >> (n - 1)) & 1)) || (large && g.diagSkipLarge) || skipPs;
        if (large) {
            if (g.diagDumpLarge)
                dump_large_range(n);
            ++g.largeReplays;
            g.largeSkipped += skip ? 1 : 0;
            if (g.largeLogged < 12) {
                ++g.largeLogged;
                simqvfr::logf("scs focus: a large replay at frame %llu: replay %u of the frame into %ux%u, vertex range %u+%u, "
                              "pixel range %u+%u%s", static_cast<unsigned long long>(g.stats.frames), n, g.boundW, g.boundH,
                              vsFirst, vsCount, psFirst, psCount, skip ? ": SKIPPED" : "");
            }
        }
        if (g.stats.frames == g.replayLogFrame)
            simqvfr::logf("scs focus: replay %u of the frame: into %ux%u%s, vertex range %u+%u, pixel range %u+%u, pixel shader "
                          "PS_%016llx%s", n, g.boundW, g.boundH, g.boundSwapchain ? " (the headset's image)" : "", vsFirst, vsCount,
                          psFirst, psCount, static_cast<unsigned long long>(psId), skip ? ": SKIPPED" : "");
        if (!skip) {
            const Timed t(State::kTimeReplays);
            if (g.gpuTimes)
                gpu_replay_begin(psFirst, psCount, psId);
            mark(kMarkReplay, n << 16 | std::min<UINT>(psCount, 0xFFFF));
            replay(count, start);  // into the headset's image too: its final blit
            mark(kMarkReplayDone, n << 16);
            if (g.gpuTimes)
                gpu_replay_end();
        }
    }
    // A full-screen draw onto an image whose eye's blit already counted this frame: drawn over it (the tiredness dim),
    // not the other eye's blit.
    const bool overBlit = entry == ch::kDraw && count == 3 && g.boundSwapchain && g.active && g.boundChainEye >= 0 &&
                          (g.blitEyes >> g.boundChainEye & 1u);
    if (overBlit && g.overBlits++ == 0)
        simqvfr::logf("scs focus: a full-screen draw over view %d's final blit (the tiredness dim): not counted as the other "
                      "eye's blit", g.boundChainEye);
    if (entry == ch::kDraw && count == 3 && g.boundSwapchain && g.active && !overBlit) {
        if (g.boundChainEye >= 0)
            g.blitEyes |= 1u << g.boundChainEye;
        if (g.blits < 2 && g.boundChainEye >= 0) {
            // The first scene was drawn for the other eye's box: a frame whose focus view is the wrong one.
            if (g.blits == 0 && g.passEye[0] != g.boundChainEye) {
                ++g.orderChanges;
                if (g.passEyeLogs < 8) {
                    ++g.passEyeLogs;
                    simqvfr::logf("scs focus: the frame's first final blit is view %d's (%s eye), its scene was drawn as "
                                  "view %d's (headset image %d)%s",
                                  g.boundChainEye, g.boundChainEye == 0 ? "left" : "right", g.passEye[0], g.frameImage,
                                  g.passEyeLogs == 8 ? " (further ones counted in the summary)" : "");
                }
            }
            if (g.blits == 0)
                learn_order(g.boundChainEye);
            g.passEye[g.blits] = g.boundChainEye;
            g.passEye[1 - g.blits] = 1 - g.boundChainEye;
        }
        ++g.blits;  // an eye's final blit: the next post-processing is the other eye's
    }
}

bool make_resources() {
    const D3D11_BUFFER_DESC raw = {kMaxVectors * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0,
                                   D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
    D3D11_BUFFER_DESC rawOut = raw;
    rawOut.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    const D3D11_BUFFER_DESC cb = {kMaxVectors * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const D3D11_BUFFER_DESC params = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};  // run_cs's
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_TYPELESS;
    sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    sv.BufferEx = {0, kMaxVectors * 4, D3D11_BUFFEREX_SRV_FLAG_RAW};
    D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_TYPELESS;
    uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uv.Buffer = {0, kMaxVectors * 4, D3D11_BUFFER_UAV_FLAG_RAW};
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kCornerPatchCs, sizeof(kCornerPatchCs) - 1, "scs-corner", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors))) {
        simqvfr::logf("scs corner: the rewrite shader didn't compile: %s",
                      errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return false;
    }
    ComPtr<ID3DBlob> mirrorCode;
    errors.Reset();
    if (FAILED(D3DCompile(kCornerMirrorCs, sizeof(kCornerMirrorCs) - 1, "scs-corner-mirror", nullptr, nullptr, "main",
                          "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &mirrorCode, &errors))) {
        simqvfr::logf("scs corner: the mirror shader didn't compile: %s",
                      errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return false;
    }
    if (FAILED(g.device->CreateComputeShader(mirrorCode->GetBufferPointer(), mirrorCode->GetBufferSize(), nullptr,
                                             &g.mirrorCs)))
        return false;
    g.rewriteSets.assign(g.rewriteRing ? kRewriteSets : 1, {});
    for (State::RewriteSet& s : g.rewriteSets)
        if (FAILED(g.device->CreateBuffer(&raw, nullptr, &s.in)) || FAILED(g.device->CreateBuffer(&rawOut, nullptr, &s.out)) ||
            FAILED(g.device->CreateBuffer(&cb, nullptr, &s.cb)) ||
            FAILED(g.device->CreateShaderResourceView(s.in.Get(), &sv, &s.inView)) ||
            FAILED(g.device->CreateUnorderedAccessView(s.out.Get(), &uv, &s.outView))) {
            g.rewriteSets.clear();
            return false;
        }
    simqvfr::logf("scs corner: %zu rewrite buffer sets (%s)", g.rewriteSets.size(),
                  g.rewriteRing ? "a fresh one for every rewrite" : "one, reused: scs_rewrite_ring=0");
    const D3D11_BUFFER_DESC rowsDesc = {512, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    return SUCCEEDED(g.device->CreateBuffer(&params, nullptr, &g.params)) &&
           SUCCEEDED(g.device->CreateBuffer(&rowsDesc, nullptr, &g.rowsCb)) &&
           SUCCEEDED(g.device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g.patchCs));
}

// The game's own state back, on the render thread between its calls (inside an observer, or under a ch::Bypass):
// NVAPI's one view, its viewports and scissors as it set them, its constant buffers in our copies' place. Session end
// can come mid-frame, and no xrEndFrame may follow (flat mode, quit) to do it at a frame's end.
void restore_game_state() {
    g.active = false;
    g.activeNow.store(false, std::memory_order_relaxed);
    two_views(false);
    g.viewsDual = false;
    apply_views();  // not active: the game's own
    g.mirrorsBound = false;
    swap_bound(false);
}

constexpr uint64_t kRestoreMs = 2000;  // the render thread's next observed call, waited for this long at most

// At each observer's start. False: the session goes on. True: it ended (corner_session_end) and the observer returns
// at once (the game's call passes on as it is). The render thread's first call after it puts the game's state back
// and stops observing. Past kRestoreMs without one (the render thread no longer drawing), a call on another thread
// stops observing without it; end_now settles one still asked for.
bool session_ending() {
    const int s = g.restore.load(std::memory_order_acquire);
    if (s == 0)
        return false;
    if (s != 1)
        return true;
    const bool render = g.thread && GetCurrentThreadId() == g.thread;
    if (!render && GetTickCount64() < g.restoreDeadline.load(std::memory_order_relaxed))
        return true;
    int asked = 1;
    if (!g.restore.compare_exchange_strong(asked, 2, std::memory_order_acq_rel))
        return true;  // another thread took it
    if (render)
        restore_game_state();  // our calls pass straight through (inside an observer)
    ch::uninstall();
    simqvfr::logf("scs corner: after the session's end: %s, observing stopped (thread %lu)",
                  render ? "the game's views, viewports and constant buffers put back" : "no render-thread call came: "
                  "nothing put back", GetCurrentThreadId());
    g.restore.store(3, std::memory_order_release);
    return true;
}

// Everything tied to the device and the session, released and reset: at session end, and on every way out of
// install_now that leaves QVFR off (a second session may come on another thread or another device; every resource of
// ours keeps the device alive). What other threads set (the gaze, the live sizes, the look), the player's toggles and
// the running counts stay. On the thread that ends the frames (service_lifecycle); the context's hooks are off first.
void release_all() {
    if (g.context)
        two_views(false);
    fixation_stop();
    dlss_release();  // NGX's features and our textures belong to the session's device
    gpu_times_reset();
    simqvfr::aftermath::detach();
    if (g.gameVs) {
        g.gameVs->Release();
        g.gameVs = nullptr;
    }
    if (g.gamePs) {
        g.gamePs->Release();
        g.gamePs = nullptr;
    }
    g.gameCb13.Reset();
    g.thread = 0;
    g.active = false;
    g.activeNow.store(false, std::memory_order_relaxed);
    g.cornerNow.store(false, std::memory_order_relaxed);
    g.seenEndFrames = g.endFrames.load(std::memory_order_acquire);
    g.thisFrameCornered = false;
    g.cut = g.smallTarget = false;
    g.eyeW = g.eyeH = 0;  // learned again at the next session's first G-buffer bind
    g.scaleMismatch = false;
    g.viewportCount = g.scissorCount = 0;
    g.viewsDual = g.twoViews = false;
    g.instancedDraw = false;
    g.mvr = g.instanced = false;
    g.focusPercent = 0;
    g.boundSwapchain = g.boundMarked = false;
    g.blitFull = false;
    g.blitFullLogged = 0;
    g.boundChainEye = -1;
    std::fill(std::begin(g.boundRt), std::end(g.boundRt), nullptr);
    g.gbufferTex.Reset();
    g.gbufferPasses = g.blits = 0;
    g.blitEyes = 0;
    g.postPhase = false;
    g.remapEye = -1;
    // The eye order: new swapchains, learned again.
    g.acquiredIndex.store(-1, std::memory_order_relaxed);
    g.frameImage = -1;
    std::fill(std::begin(g.firstEyeByImage), std::end(g.firstEyeByImage), -1);
    g.orderLogged = false;
    // The rewrite's and the mirrors' resources.
    g.vs = Range{};
    g.ps = Range{};
    g.vsFocus = Range{};
    g.psFocus = Range{};
    g.params.Reset();
    g.rowsCb.Reset();
    g.rewriteSets.clear();
    g.nextRewriteSet = 0;
    g.patchCs.Reset();
    g.mirrorCs.Reset();
    g.mirrorIdCount.store(0, std::memory_order_release);  // first: the other threads stop comparing
    for (auto& id : g.mirrorIds)
        id.store(nullptr, std::memory_order_relaxed);
    g.mirrors.clear();
    g.bigIn.Reset(), g.bigOut.Reset(), g.bigInView.Reset(), g.bigOutView.Reset();
    g.bigBytes = 0;
    anomaly_release();
    // The focus view's.
    g.remapCb.Reset();
    g.lookCb.Reset();
    g.twinViews.clear();
    g.texes.clear();
    g.twinBytes = 0;
    g.stretches.clear();
    // The headset images' and the blits'.
    {
        std::lock_guard lock(g.frameMutex);
        g.chains.clear();
        g.targets.clear();
    }
    g.scratch.Reset(), g.scratchView.Reset();
    g.scratchDesc = {};
    g.focusScratch.Reset(), g.focusScratchView.Reset();
    g.focusScratchDesc = {};
    g.blitVs.Reset();
    g.blitPs.Reset(), g.featherPs.Reset(), g.squashPs.Reset(), g.gradePs.Reset();
    g.featherBlend.Reset();
    g.linear.Reset();
    g.raster.Reset();
    // The burst recorder's.
    g.shots.clear();
    g.crops.clear();
    g.sources.clear();
    g.burstTex.Reset(), g.burstRtv.Reset();
    g.burstDesc = {};
    g.burstFramesLeft = 0;
    g.context.Reset();
    device_watch_reset();
    g.device.Reset();
    g.restore.store(0, std::memory_order_release);  // the next session's end asks again
}

}  // namespace detail

using namespace detail;

namespace {

// Session start and end come on the game's main thread (xrCreateSession, xrDestroySession) while its render thread
// keeps drawing on the same immediate context, which isn't thread-safe: the install's probing (a Flush, a command of
// ours, multithread protection switched on and off) and the end's release of everything the observers use would run
// beside the render thread's own commands (ATS three session restarts in 13 s, then a freeze inside
// the runtime's xrEndFrame). So both are requests, done by the thread that ends the frames, at its next xrEndFrame
// (service_lifecycle): between its commands, with none of our code running beside it.
struct Lifecycle {
    std::mutex mutex;
    bool end = false;      // a session ended: release everything
    bool install = false;  // a session started: install on `device`
    ComPtr<ID3D11Device> device;
    int percent = 0, focusPercent = 0;
} lifecycle;

void end_now() {
    // The restore session end asked for, if no observed call took it: here (on the render thread, the game's state put
    // back between its calls; elsewhere not touched), and observing stopped before anything is released.
    int asked = 1;
    if (g.restore.compare_exchange_strong(asked, 2, std::memory_order_acq_rel)) {
        if (g.thread && GetCurrentThreadId() == g.thread) {
            const ch::Bypass bypass;  // our calls straight on, past the still-installed observers
            restore_game_state();
        }
        ch::uninstall();
        g.restore.store(3, std::memory_order_release);
    }
    // One being done inside an observer on another thread: a few calls; waited for (bounded) so the release doesn't
    // pull the context away under it.
    for (int i = 0; i < 500 && g.restore.load(std::memory_order_acquire) == 2; ++i)
        Sleep(1);
    ch::uninstall();  // (again: a no-op unless that wait ran out)
    dlss_probe_stop();
    simqvfr::logf("scs corner: at session end: %llu frames, %llu with the eyes in the corner",
                  static_cast<unsigned long long>(g.stats.frames), static_cast<unsigned long long>(g.stats.cornerFrames));
    release_all();  // the session's swapchains go with it (ATS makes new ones when its AA setting changes)
}

bool install_now(ID3D11Device* device, int percent, int focusPercent) {
    if (!device || percent <= 0 || percent >= 100 || g.context)
        return g.context != nullptr;
    g.device = device;
    ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    if (FAILED(context.As(&g.context))) {
        simqvfr::log_line("scs corner: no ID3D11DeviceContext1 (ranged constant buffers): off");
        release_all();
        return false;
    }
    D3D11_FEATURE_DATA_D3D11_OPTIONS opt{};
    device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &opt, sizeof(opt));
    if (!opt.ConstantBufferOffsetting || !opt.ConstantBufferPartialUpdate) {
        simqvfr::log_line("scs corner: the device can't bind or update part of a constant buffer: off");
        release_all();
        return false;
    }
    if (!make_resources()) {
        simqvfr::log_line("scs corner: its buffers or shader couldn't be made: off");
        release_all();
        return false;
    }
    g.percent = static_cast<float>(percent);
    simqvfr::hang_watch_on_fire(&hang_check);  // a frame stuck inside the runtime still logs the device's state
    if (simqvfr::aftermath::attach(device, g.context.Get()))  // [experiment] aftermath=1 (dev builds with the SDK)
        simqvfr::aftermath::set_marker_names(&marker_name);
    ch::Observers o;
    o.targets = &on_targets;
    o.draw = &on_draw;
    o.draw_after = &on_draw_after;
    o.draw_replace = &on_draw_replace;
    o.viewports = &on_viewports;
    o.scissors = &on_scissors;
    o.constant_buffers = &on_constant_buffers;
    o.unmap = &on_unmap;
    uint32_t wanted = (1u << ch::kOMSetRenderTargets) | (1u << ch::kOMSetRenderTargetsAndUavs) |
                      (1u << ch::kDraw) | (1u << ch::kDrawInstanced) | (1u << ch::kRSSetViewports) |
                      (1u << ch::kRSSetScissorRects) | (1u << ch::kVSSetConstantBuffers1) |
                      (1u << ch::kPSSetConstantBuffers1) | (1u << ch::kUnmap);
    g.focusPercent = 0;
    if (focusPercent > 0 && focusPercent + percent <= 100) {
        const simqvfr::nvapi::Support support = simqvfr::nvapi::query(device);
        // The focus view shares the eye's camera: its clip position is the eye's, x and y scaled about the centre.
        const float remap[4] = {100.0f / focusPercent, 0, 100.0f / focusPercent, 0};
        const D3D11_BUFFER_DESC rd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA ri = {remap, 0, 0};
        g.focusPercent = focusPercent;  // the full-screen passes' replays need neither way
        g.focusPercentY = focusPercent;
        g.density = 1;
        const D3D11_BUFFER_DESC ld = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        // The composed box's edge, its sharpening and the colour correction (the present shaders' b1): without it the
        // shaders would read whatever the game bound.
        const bool lookCb = SUCCEEDED(device->CreateBuffer(&ld, nullptr, &g.lookCb));
        const bool remapCb = lookCb && SUCCEEDED(device->CreateBuffer(&rd, &ri, &g.remapCb));
        // The two ways to the scene draws' second view: NVIDIA's (the probe attached its twins unless
        // multi_view_software=1), and instancing where a vertex shader may pick the viewport.
        const simqvfr::mvs::MvrBackend probed = simqvfr::mvs::mvr_probe_backend();
        D3D11_FEATURE_DATA_D3D11_OPTIONS3 o3{};
        g.instanced = remapCb && SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS3, &o3, sizeof(o3))) &&
                      o3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer;
        g.mvr = remapCb && support.xyzw && probed != simqvfr::mvs::MvrBackend::instanced;
        g.preferInstanced = g.instanced && !g.mvr;
        if (g.mvr || g.instanced) {
            wanted |= (1u << ch::kDrawIndexed) | (1u << ch::kDrawIndexedInstanced);
            simqvfr::logf("scs focus: on: each eye pass's indexed scene draws also draw the middle %d%% of the view beside "
                          "the corner, by %s (NVIDIA's %s, instancing %s%s)",
                          focusPercent, g.mvr ? "NVIDIA's multi-view rendering" : "Sim-QVFR's own multi-view rendering (instancing)",
                          g.mvr ? "there" : support.xyzw ? "not used (multi_view_software=1)" : "not on this device",
                          g.instanced ? "there" : "not on this device",
                          simqvfr::kDevBuild ? "; Ctrl+Alt+I switches where both are; Ctrl+Alt+B saves the G-buffers" : "");
        } else {  // no way to a second view on this GPU: the game is left as it is
            simqvfr::logf("scs focus: neither NVIDIA's two views (loaded %d, xyzw %d, %s) nor a viewport index from the "
                          "vertex shader on this device: QVFR stays off, the game draws as without Sim-QVFR",
                          support.loaded, support.xyzw, simqvfr::nvapi::status_name(support.status));
            release_all();
            return false;
        }
    } else if (focusPercent > 0) {
        simqvfr::logf("scs focus: off: %d%% doesn't fit beside a %d%% corner", focusPercent, percent);
    }
    wanted |= dlss_probe_entries();  // [experiment] scs_dlss_probe: Map, UpdateSubresource, command lists, indexed draws
    dlss_probe_observers(o);
    if (!ch::install(g.context.Get(), wanted, o)) {
        simqvfr::log_line("scs corner: the context couldn't be hooked: off");
        release_all();
        return false;
    }
    dlss_probe_start(device);
    simqvfr::logf("scs corner: on: each eye drawn into the top-left %d%% of its targets on each axis (log of the first "
                  "rewritten draws follows; a summary every 900 frames)",
                  percent);
    return true;
}

}  // namespace

void detail::service_lifecycle() {
    bool end = false, install = false;
    ComPtr<ID3D11Device> device;
    int percent = 0, focusPercent = 0;
    {
        std::lock_guard lock(lifecycle.mutex);
        if (!lifecycle.end && !lifecycle.install)
            return;
        end = lifecycle.end;
        install = lifecycle.install;
        device = std::move(lifecycle.device);
        percent = lifecycle.percent;
        focusPercent = lifecycle.focusPercent;
        lifecycle.end = lifecycle.install = false;
        g.lifecyclePending.store(false, std::memory_order_release);
    }
    if (end && g.context) {
        end_now();
        simqvfr::logf("scs corner: the session's end done on thread %lu, at its first xrEndFrame after", GetCurrentThreadId());
    }
    if (install && device && !g.context) {
        // [experiment] qvfr_off_test=1 (development builds): refused as on a build the corner can't run on.
        if (simqvfr::games::qvfr_off_test_start()) {
            simqvfr::log_line("scs corner: not installed: [experiment] qvfr_off_test=1");
            simqvfr::games::qvfr_off(simqvfr::games::QvfrOffReason::GameBuild, "forced by [experiment] qvfr_off_test");
        } else if (install_now(device.Get(), percent, focusPercent)) {
            simqvfr::logf("scs corner: installed on thread %lu, at the session's first xrEndFrame", GetCurrentThreadId());
        } else {  // (the line above says why): the game draws as without Sim-QVFR
            simqvfr::games::qvfr_off(simqvfr::games::QvfrOffReason::Rendering,
                                     "the SCS corner couldn't start on this device (the line above says why)");
        }
    }
}

bool corner_install(ID3D11Device* device, int percent, int focusPercent) {
    if (!device || percent <= 0 || percent >= 100)
        return false;
    std::lock_guard lock(lifecycle.mutex);
    lifecycle.install = true;
    lifecycle.device = device;
    lifecycle.percent = percent;
    lifecycle.focusPercent = focusPercent;
    g.lifecyclePending.store(true, std::memory_order_release);
    return true;
}

void corner_set_force_ui_redraw(bool on) { g.forceUiRedraw = on; }

void corner_mirror_diag(bool on) { mirror_diag_enable(on); }

void corner_violet_log(bool on) { anomaly_enable(on); }

void corner_tint_rows(bool on) { g.tintRows = on; }

void corner_own_pixel_loads(bool on) { g.ownPixelLoads = on; }

void corner_set_diag(bool noDraws, bool noReplays, uint64_t replaySkip, bool gpuTimes, bool skipLarge, bool dumpLarge,
                     bool rewriteRing, const std::vector<uint64_t>& skipPs, const std::vector<uint64_t>& dumpPs) {
    g.replaySkipPs = skipPs;
    g.dumpPs = dumpPs;
    g.gpuTimes = gpuTimes;
    g.diagSkipLarge = skipLarge;
    g.rewriteRing = rewriteRing;
    g.diagDumpLarge = dumpLarge;
    g.diagNoDraws = noDraws;
    g.diagNoReplays = noReplays;
    g.replaySkip = replaySkip;
}

bool corner_on() { return g.context != nullptr; }

void corner_set_gaze(const float (&screen)[2][2]) {
    for (int e = 0; e < 2; ++e)
        for (int a = 0; a < 2; ++a)
            if (screen[e][a] == screen[e][a])  // not NaN
                g.gaze[e][a].store(screen[e][a], std::memory_order_relaxed);
}

void corner_set_live(int percent, int focusPercent, int focusPercentY, int densityPercent) {
    g.liveFocusPercent.store(focusPercent, std::memory_order_relaxed);
    g.liveFocusPercentY.store(focusPercentY, std::memory_order_relaxed);
    g.liveDensity.store(densityPercent, std::memory_order_relaxed);
    g.livePercent.store(percent, std::memory_order_relaxed);
}

void corner_set_look(float feather, float cornerRadius, bool border, const float (&color)[4]) {
    g.lookFeather.store(feather, std::memory_order_relaxed);
    g.lookRadius.store(cornerRadius, std::memory_order_relaxed);
    g.lookBorder.store(border, std::memory_order_relaxed);
    for (int i = 0; i < 3; ++i)
        g.lookColor[i].store(color[i], std::memory_order_relaxed);
}

void corner_set_finish(float sharpness, const float (&grade)[3]) {
    g.sharpness.store(sharpness, std::memory_order_relaxed);
    for (int i = 0; i < 3; ++i)
        g.grade[i].store(grade[i], std::memory_order_relaxed);
}

int corner_way() { return g.context ? g.way.load(std::memory_order_relaxed) : 0; }

CornerStats corner_stats() { return g.stats; }

// At xrDestroySession, usually on the game's main thread. The session can end mid-frame (the views doubled, the
// viewports cut, our copies bound) with no xrEndFrame after it (flat mode, quit), and the main thread mustn't touch the
// render thread's context: so the game's state is put back by the render thread's next observed call (session_ending),
// which then stops observing; until then every observer passes calls straight on. On the render thread itself: here,
// at once. The release still waits for the next xrEndFrame (service_lifecycle). An install not done yet is dropped.
void corner_session_end() {
    std::lock_guard lock(lifecycle.mutex);
    lifecycle.install = false;
    lifecycle.device.Reset();
    if (!g.context)
        return;
    lifecycle.end = true;
    g.restoreDeadline.store(GetTickCount64() + kRestoreMs, std::memory_order_relaxed);
    int none = 0;
    g.restore.compare_exchange_strong(none, 1, std::memory_order_acq_rel);  // once per session
    if (g.thread && GetCurrentThreadId() == g.thread) {  // between the render thread's own calls: no wait
        int asked = 1;
        if (g.restore.compare_exchange_strong(asked, 2, std::memory_order_acq_rel)) {
            {
                const ch::Bypass bypass;
                restore_game_state();
            }
            ch::uninstall();
            g.restore.store(3, std::memory_order_release);
            simqvfr::log_line("scs corner: session end on the render thread: the game's state put back, observing stopped");
        }
    }
    g.lifecyclePending.store(true, std::memory_order_release);
}

}  // namespace scs
