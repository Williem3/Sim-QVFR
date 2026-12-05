#include "views.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include <windows.h>

#include "../../engine/code_patch.h"
#include "../../log.h"
#include "../../quad/frame_records.h"
#include "../../quad/offaxis_focus.h"
#include "abi.h"
#include "views_map.h"

namespace acc {
namespace {

// The engine's signatures, `this` first (x64: one calling convention). Passes are EStereoscopicPass (int);
// GetStereoProjectionMatrix returns its FMatrix through a hidden pointer after `this`.
struct FMatrix {
    float m[4][4];
};
using AdjustViewRectFn = void (*)(void* self, int pass, int* x, int* y, unsigned* sizeX, unsigned* sizeY);
using ProjectionFn = FMatrix* (*)(const void* self, FMatrix* out, int pass);
using EyePoseFn = bool (*)(void* self, int deviceId, int pass, void* orientation, void* position);

AdjustViewRectFn originalAdjust = nullptr;
ProjectionFn originalProjection = nullptr;
EyePoseFn originalEyePose = nullptr;
simqvfr::Views4Layout layout;
ViewsFixes fixes;  // views_start's
std::atomic<double> focusX{0}, focusY{0};  // the focus box (views_set_focus); 0: the focus views copy the eyes
std::atomic<std::uint64_t> focused{0};      // side-pass projections narrowed to it
std::atomic<int> targetWidth{0}, targetHeight{0};
std::atomic<std::uint64_t> adjustCalls[5], projectionCalls[5], poseCalls[5];
std::atomic<std::uint64_t> steamProjections{0}, steamPoses{0};  // calls that reached SteamVR (OpenComposite)
std::uint64_t frames = 0;

void count(std::atomic<std::uint64_t> (&calls)[5], int pass) {
    if (pass >= 0 && pass < 5)
        calls[pass].fetch_add(1, std::memory_order_relaxed);
}

int desired_views(void*, bool stereo) { return views_for(stereo); }
// The renderer's final rect per pass (FIntRect: min x, min y, max x, max y): what each view renders (after the focus
// render rewrite, views_set_focus_render), and UE's own before it (one fraction for every view: match_layout's).
std::atomic<int> finalRect[5][4];
std::atomic<int> ueFinalRect[5][4];
// Each pass's output rect as adjust_view_rect placed it (x, y, width, height; width 0: not yet).
std::atomic<int> outputRect[5][4];
// The render thread's frame boundary: SetFinalViewRect for the right side pass, once per frame, from the main
// renderer only (FSceneRenderer::PrepareViewRectsForRendering, after the late update; planar reflections render
// views 0-1 alone). The next view the render thread hands over (primary_view) records the frame.
std::atomic<bool> recordArmed{false};
std::atomic<unsigned long> renderThread{0}, composeThread{0};
// Instanced stereo's viewport per pair (abi.h [Instanced width per pair]): UE draws an instanced pair from x = 0,
// InstancedStereoWidth wide, halved, and gives every view the family's widest right edge (ComputeFamilySize) just
// before it reports the views' final rects here, in order. Each pair's two views get their own right view's edge
// instead, so the outer and focus pairs each draw at their own width. `rect` is the FViewInfo's own ViewRect.
std::atomic<bool> pairWidths{false};
std::atomic<const int*> pairLeftRect[2];
std::atomic<int> pairWidth[2];
std::atomic<std::uint64_t> pairWidthsSet{0}, pairWidthsMissed{0};
void set_pair_width(int pass, const int* rect) {
    if (!pairWidths.load(std::memory_order_relaxed) || pass < kPassLeft || pass > kPassRightSide)
        return;
    const int pair = pass >= kPassLeftSide ? 1 : 0;
    if (pass == kPassLeft || pass == kPassLeftSide) {
        pairLeftRect[pair].store(rect, std::memory_order_relaxed);
        return;
    }
    // The right view of a pair: its left one must be the view reported just before it, the previous FViewInfo.
    auto* right = reinterpret_cast<unsigned char*>(const_cast<int*>(rect)) - kViewRect;
    unsigned char* left = right - kViewInfoSize;
    if (pairLeftRect[pair].exchange(nullptr, std::memory_order_relaxed) != reinterpret_cast<const int*>(left + kViewRect) ||
        *reinterpret_cast<const int*>(right + kViewStereoPass) != pass ||
        *reinterpret_cast<const int*>(left + kViewStereoPass) != pass - 1) {
        pairWidthsMissed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const int width = rect[2];  // the right view's max x: the pair's viewport from x = 0
    *reinterpret_cast<int*>(left + kViewInstancedStereoWidth) = width;
    *reinterpret_cast<int*>(right + kViewInstancedStereoWidth) = width;
    pairWidth[pair].store(width, std::memory_order_relaxed);
    pairWidthsSet.fetch_add(1, std::memory_order_relaxed);
}
// The focus views' temporal phase (abi.h [Temporal state]): at the right focus view's final rect (PrepareViewRects-
// ForRendering, before InitViews' PreVisibilityFrameSetup steps each view state's counters), each focus view's state
// takes its eye's frame index and TAA sample index, so both step from the same values. The family's FViewInfos are one
// array: the right focus view's, then the three before it, each checked by its StereoPass.
std::atomic<bool> temporalShare{false};
std::atomic<std::uint64_t> temporalSynced{0}, temporalMissed{0};
// Whether the share does anything: focus states whose counters differed from their eye's before being set (frame index,
// sample index), and the last such difference (focus minus eye).
std::atomic<std::uint64_t> temporalDiffered{0};
std::atomic<int> temporalFrameDelta{0}, temporalSampleDelta{0};
// The family's four FViewInfos from the right focus view's ViewRect (`rect`, as SetFinalViewRect gets it), each checked
// by its StereoPass: only a four-view family whose views are this array, this view last (as record_rendered checks);
// another family's right side view (a reflection capture's) has no three FViewInfos before it to read. False: not one.
bool family_views(const int* rect, unsigned char* (&views)[4]) {
    auto* right = reinterpret_cast<unsigned char*>(const_cast<int*>(rect)) - kViewRect;
    if (*reinterpret_cast<const int*>(right + kViewStereoPass) != kPassRightSide)
        return false;
    const auto* family = *reinterpret_cast<const unsigned char* const*>(right);  // FSceneView::Family
    const auto* const* familyViews =
        family ? *reinterpret_cast<const unsigned char* const* const*>(family) : nullptr;  // Views.Data
    if (!familyViews || *reinterpret_cast<const int*>(family + 8) != kViews)  // Views.Num
        return false;
    for (int v = 0; v < 4; ++v) {
        views[v] = right - static_cast<std::ptrdiff_t>(3 - v) * kViewInfoSize;
        if (familyViews[v] != views[v] || *reinterpret_cast<const int*>(views[v] + kViewStereoPass) != kPassLeft + v)
            return false;
    }
    return true;
}

// Sim-QVFR's DLSS on the focus views (views_set_focus_render): at the right focus view's final rect, the last of the
// family's, the focus pair's ViewRects made smaller inside UE's (focus_render_rects), both or neither: the family
// checked first (family_views), the rule's answer for both views before either is written, so a frame's views never
// mix fractions. Before set_pair_width reads the right view's new edge for the pair's instanced width, and before
// InitViews sets each view's jitter and uniforms from its ViewRect.
std::atomic<int> focusRenderPermille{0};  // 0: off (UE's rects as they are)
std::atomic<std::uint64_t> focusRenderWritten{0}, focusRenderUnchanged{0}, focusRenderRefused{0};
std::atomic<int> focusRenderSize[2] = {0, 0};   // the last size written (width, height)
std::atomic<int> focusRenderLogged[2] = {0, 0}; // ... and logged
std::atomic<bool> focusRenderRefusedLogged{false}, focusRenderFamilyLogged{false};
// views_focus_render_renew: one frame with the focus views 2 pixels narrower, so ACC's DLSS remakes their features
// (it does when a view's render size changes) with the presets set since, then the next at their size again.
std::atomic<int> focusRenderRenew{0};
void focus_render(const int* rect) {
    const int permille = focusRenderPermille.load(std::memory_order_relaxed);
    if (permille <= 0)
        return;
    unsigned char* views[4];
    const char* why = nullptr;
    int ue[2][4], output[2][4], out[2][4];
    FocusRender answer = FocusRender::Refused;
    if (!family_views(rect, views)) {
        why = "the four views' family wasn't found from the right focus view (its FViewInfos or their StereoPass)";
    } else {
        for (int v = 0; v < 2; ++v) {
            std::memcpy(ue[v], views[2 + v] + kViewRect, sizeof(ue[v]));
            for (int i = 0; i < 4; ++i)
                output[v][i] = outputRect[kPassLeftSide + v][i].load(std::memory_order_relaxed);
        }
        answer = focus_render_rects(ue, output, permille / 1000.0, out, &why);
    }
    if (answer == FocusRender::Refused) {
        focusRenderRefused.fetch_add(1, std::memory_order_relaxed);
        if (!focusRenderRefusedLogged.exchange(true))
            simqvfr::logf("acc views: focus render at %.3f NOT written this frame (nor the other focus view): %s; UE's "
                          "rects kept (logged once, counted every 900 frames)", permille / 1000.0, why ? why : "?");
        return;
    }
    const bool renew = focusRenderRenew.load(std::memory_order_relaxed) > 0 && out[0][2] - out[0][0] > kFocusRenderMin + 2;
    if (renew) {
        focusRenderRenew.fetch_sub(1, std::memory_order_relaxed);
        for (int v = 0; v < 2; ++v)
            out[v][2] -= 2;
        simqvfr::log_line("acc views: focus render: one frame 2 px narrower, so ACC's DLSS remakes the focus views' "
                          "features with the presets set since");
    } else if (answer == FocusRender::Unchanged) {
        focusRenderUnchanged.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    for (int v = 0; v < 2; ++v) {
        std::memcpy(views[2 + v] + kViewRect, out[v], sizeof(out[v]));
        for (int i = 0; i < 4; ++i)
            finalRect[kPassLeftSide + v][i].store(out[v][i], std::memory_order_relaxed);
    }
    focusRenderWritten.fetch_add(1, std::memory_order_relaxed);
    const int w = out[0][2] - out[0][0], h = out[0][3] - out[0][1];
    focusRenderSize[0].store(w, std::memory_order_relaxed);
    focusRenderSize[1].store(h, std::memory_order_relaxed);
    if (focusRenderLogged[0].exchange(w) != w || focusRenderLogged[1].exchange(h) != h) {
        int eye[4];
        std::memcpy(eye, views[0] + kViewRect, sizeof(eye));
        simqvfr::logf("acc views: focus render: the focus views drawn %dx%d of their %dx%d output (fraction %.3f; UE's "
                      "rects %dx%d at %d,%d and %d,%d); eyes %dx%d of %dx%d (%s); written through the views' ViewRects",
                      w, h, output[0][2], output[0][3], permille / 1000.0, ue[0][2] - ue[0][0], ue[0][3] - ue[0][1],
                      ue[0][0], ue[0][1], ue[1][0], ue[1][1], eye[2] - eye[0], eye[3] - eye[1],
                      outputRect[kPassLeft][2].load(), outputRect[kPassLeft][3].load(),
                      eye[2] - eye[0] == outputRect[kPassLeft][2].load() ? "DLAA: at their output size"
                                                                          : "NOT at their output size: ACC's DLSS upscales them");
    }
    if (!focusRenderFamilyLogged.exchange(true)) {
        // (d) the memory side: UE sized its scene targets for the family's rects at 1.0
        int maxX = 0, maxY = 0;
        for (int v = 0; v < 4; ++v) {
            int r[4];
            std::memcpy(r, views[v] + kViewRect, sizeof(r));
            maxX = std::max(maxX, v >= 2 ? ue[v - 2][2] : r[2]);
            maxY = std::max(maxY, v >= 2 ? ue[v - 2][3] : r[3]);
        }
        simqvfr::logf("acc views: focus render: UE's scene targets hold the family's rects at %dx%d (the views' own "
                      "union), in a %dx%d output target", maxX, maxY, targetWidth.load(), targetHeight.load());
    }
}

void share_temporal_state(const int* rect) {
    unsigned char* views[4];
    if (!family_views(rect, views)) {
        temporalMissed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    for (int e = 0; e < 2; ++e) {
        auto* eye = *reinterpret_cast<unsigned char**>(views[e] + kViewState);
        auto* focus = *reinterpret_cast<unsigned char**>(views[e + 2] + kViewState);
        if (!eye || !focus || eye == focus) {
            temporalMissed.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        std::uint32_t eyeIndex = 0, focusIndex = 0;
        std::memcpy(&eyeIndex, eye + kStateFrameIndex, 4);
        std::memcpy(&focusIndex, focus + kStateFrameIndex, 4);
        const int sampleDelta = static_cast<std::int8_t>(focus[kStateTemporalAASampleIndex]) -
                                static_cast<std::int8_t>(eye[kStateTemporalAASampleIndex]);
        if (eyeIndex != focusIndex || sampleDelta != 0) {
            temporalDiffered.fetch_add(1, std::memory_order_relaxed);
            temporalFrameDelta.store(static_cast<int>(focusIndex - eyeIndex), std::memory_order_relaxed);
            temporalSampleDelta.store(sampleDelta, std::memory_order_relaxed);
        }
        std::memcpy(focus + kStateFrameIndex, eye + kStateFrameIndex, 4);
        std::memcpy(focus + kStateTemporalAASampleCount, eye + kStateTemporalAASampleCount, 4);
        focus[kStateTemporalAASampleIndex] = eye[kStateTemporalAASampleIndex];
        temporalSynced.fetch_add(1, std::memory_order_relaxed);
    }
}

void final_view_rect(void*, int pass, const int* rect) {
    if (pass >= 0 && pass < 5)
        for (int i = 0; i < 4; ++i) {
            finalRect[pass][i].store(rect[i], std::memory_order_relaxed);
            ueFinalRect[pass][i].store(rect[i], std::memory_order_relaxed);
        }
    if (pass == kPassRightSide)
        focus_render(rect);  // (both focus views or neither; before the pair's width is read from the right one)
    set_pair_width(pass, rect);
    if (pass == kPassRightSide && temporalShare.load(std::memory_order_relaxed))
        share_temporal_state(rect);
    if (pass == kPassRightSide) {
        renderThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        recordArmed.store(true, std::memory_order_release);
    }
}
bool primary(void*, int pass) { return primary_pass(pass); }
void record_rendered(const unsigned char* view);
bool primary_view(void*, const unsigned char* view) {
    if (recordArmed.load(std::memory_order_acquire) &&
        GetCurrentThreadId() == renderThread.load(std::memory_order_relaxed))
        record_rendered(view);
    return primary_pass(*reinterpret_cast<const int*>(view + kViewStereoPass));
}
int view_pass(const void*, bool stereo, unsigned view) { return pass_for_view(stereo, view); }
unsigned pass_view(const void*, int pass) { return view_for_pass(pass); }
// No visible-area mesh (abi.h): its draws index the HMD's two meshes by view, past their end for the focus views, so
// the renderer draws rectangles instead, as with a runtime that offers no mesh.
bool no_visible_area_mesh(const void*) { return false; }

// Live resolution (views_set_live_layout): the layout asked for, the one this frame's views get (the game thread
// latches it at the left eye's rect, the first of a frame's), and the last layouts handed out, for the render thread
// to tell which one each frame it records was rendered with (match_layout).
struct LiveLayouts {
    std::mutex mutex;
    simqvfr::Views4Layout pending, frame;
    bool pendingSet = false;
    static constexpr int kKept = 8;
    HandedLayout handed[kKept];  // oldest first
    int count = 0;
    std::uint64_t matched = 0, unmatched = 0;  // records, since the last report
};
LiveLayouts liveLayouts;

// Under liveLayouts.mutex: `h` handed out from now on, unless its sizes are the newest's.
void remember_layout(const HandedLayout& h) {
    LiveLayouts& l = liveLayouts;
    if (l.count > 0 && same_sizes(l.handed[l.count - 1], h))
        return;
    if (l.count == LiveLayouts::kKept) {
        for (int i = 1; i < l.count; ++i)
            l.handed[i - 1] = l.handed[i];
        --l.count;
    }
    l.handed[l.count++] = h;
}

// The target's size from the engine's own code: it gives the left eye half of it (CeilToInt(ideal size x
// pixel density)); then the pass's view in the four-view layout (the launch one, or a live one from the frame's
// left eye on).
void adjust_view_rect(void* self, int pass, int* x, int* y, unsigned* sizeX, unsigned* sizeY) {
    count(adjustCalls, pass);
    if (pass == kPassFull) {
        originalAdjust(self, pass, x, y, sizeX, sizeY);
        return;
    }
    int x0 = 0, y0 = 0;
    unsigned half = 0, height = 0;
    originalAdjust(self, kPassLeft, &x0, &y0, &half, &height);
    const int width = static_cast<int>(2 * half);
    targetWidth.store(width, std::memory_order_relaxed);
    targetHeight.store(static_cast<int>(height), std::memory_order_relaxed);
    simqvfr::Views4Layout frameLayout;
    {
        std::lock_guard guard(liveLayouts.mutex);
        if (pass == kPassLeft) {
            if (liveLayouts.pendingSet) {
                liveLayouts.frame = liveLayouts.pending;
                liveLayouts.pendingSet = false;
            }
            remember_layout(handed_layout(liveLayouts.frame, width, static_cast<int>(height)));
        }
        frameLayout = liveLayouts.frame;
    }
    const PassRect r = pass_rect(frameLayout, pass, width, static_cast<int>(height));
    *x += r.x;
    *y += r.y;
    *sizeX = static_cast<unsigned>(r.width);
    *sizeY = static_cast<unsigned>(r.height);
    if (pass >= 0 && pass < 5) {
        const int placed[4] = {*x, *y, r.width, r.height};
        for (int i = 0; i < 4; ++i)
            outputRect[pass][i].store(placed[i], std::memory_order_relaxed);
    }
}

// A side pass starts from its eye: it takes what its eye got last (the eyes come first in every frame) instead of
// asking SteamVR again: OpenComposite aborts when asked while it rebuilds its session (no cached views;
// docs/recon-acc.md), so the side views keep its calls to what ACC makes without them. Its projection is then narrowed
// to the focus box; its pose stays its eye's.
struct EyeCache {
    std::mutex mutex;
    bool projection[3] = {}, pose[3] = {}, poseOk[3] = {};
    FMatrix matrix[3] = {};
    unsigned char orientation[3][16] = {}, position[3][12] = {};  // FQuat, FVector
};
EyeCache cache;
// OpenXR's session runs (views_session_running): only then is SteamVR (OpenComposite) asked.
std::atomic<bool> sessionRunning{false};
std::atomic<std::uint64_t> served{0};  // answers from the cache while no session ran

// The frame's focus boxes: each eye's chosen at the frame's first side pass (UE asks for a view's eye pose, then its
// projection, on the game thread: ULocalPlayer::GetProjectionData) and kept for both side passes, until the right side
// pass's projection (once per frame, after its pose). Off-axis (the default): the box centred on the gaze, the camera
// the eye's. acc_focus_turn=1: the box centred, the camera turned (focus_turn.h, as ACE's), applied to both side passes'
// poses. The late update on the render thread only adds the head's movement since (DefaultXRCamera.cpp), so the box
// chosen here is the one rendered; the composition takes it from the rendered views (record_rendered), not from here:
// the game thread runs a frame or two ahead of the composition by an amount no count tells.
struct FocusFrame {
    std::mutex mutex;
    float gaze[2][2] = {};  // tangents of each eye's view, the latest from xrLocateViews (views_set_gaze)
    bool gazeValid[2] = {};
    bool latched = false;
    double centre[2][2] = {};  // off-axis: each eye's box centre this frame, as tangents (kept inside the eye later)
    simqvfr::Views4Frame frame{};
};
FocusFrame focusFrame;
std::atomic<std::uint64_t> turned{0};  // side poses turned
// Recorded by the render thread as it renders a frame (record_rendered), taken at that frame's xrEndFrame on the
// same thread (D3D11 has no RHI thread here): none in flight at a composition.
simqvfr::FrameRecords<simqvfr::Views4Frame> records{0, 3};

// This frame's tangents and turns (under focusFrame.mutex): the eyes' cached projections, the focus box, the gaze.
void latch_frame() {
    float matrix[2][16] = {};
    bool have[2] = {};
    {
        std::lock_guard guard(cache.mutex);
        for (int e = 0; e < 2; ++e) {
            have[e] = cache.projection[kPassLeft + e];
            std::memcpy(matrix[e], cache.matrix[kPassLeft + e].m, sizeof(matrix[e]));
        }
    }
    simqvfr::Views4Frame& f = focusFrame.frame;
    f = {};
    const double boxX = focusX.load(std::memory_order_relaxed), boxY = focusY.load(std::memory_order_relaxed);
    for (int e = 0; e < 2; ++e) {
        f.turn[e] = {0, 0, 0, 1};
        focusFrame.centre[e][0] = focusFrame.gazeValid[e] ? focusFrame.gaze[e][0] : 0.0;
        focusFrame.centre[e][1] = focusFrame.gazeValid[e] ? focusFrame.gaze[e][1] : 0.0;
        if (!have[e] || !ue_projection_tangents(matrix[e], f.outerTan[e]))
            continue;  // no projection yet: an empty record (the composition uses the submitted FOV)
        if (boxX <= 0) {
            std::memcpy(f.focusTan[e], f.outerTan[e], sizeof(f.focusTan[e]));
            continue;
        }
        if (!fixes.turnFocus) {  // off-axis: the box where offaxis_projection puts it (the log's "chosen" line)
            float eye[16];
            std::memcpy(eye, matrix[e], sizeof(eye));
            double cx = focusFrame.centre[e][0], cy = focusFrame.centre[e][1];
            simqvfr::FocusBox box;
            float focus[16];
            if (simqvfr::clamp_focus_centre(eye, boxX, boxY, cx, cy) &&
                simqvfr::focus_projection(eye, boxX, boxY, cx, cy, box, focus))
                ue_projection_tangents(focus, f.focusTan[e]);
            continue;
        }
        double hw = 0, hh = 0;
        simqvfr::focus_extents(f.outerTan[e], boxX, boxY, hw, hh);
        const float focusTan[4] = {static_cast<float>(-hw), static_cast<float>(hw), static_cast<float>(hh),
                                   static_cast<float>(-hh)};
        std::memcpy(f.focusTan[e], focusTan, sizeof(focusTan));
        if (focusFrame.gazeValid[e])
            f.turn[e] = simqvfr::focus_turn(f.outerTan[e], boxX, boxY, focusFrame.gaze[e][0], focusFrame.gaze[e][1]);
    }
    focusFrame.latched = true;
}

// Off-axis (the default): the side pass `pass`'s projection, its eye's in `m`, narrowed to the frame's box for that
// eye, centred on the eye's gaze and kept inside the eye (quad/offaxis_focus.h; UE's projection has that shape, the
// off-centre terms' signs included: views_map.h ue_projection_tangents). False, `m` unchanged: no box (the focus
// views copy the eyes) or not such a projection.
bool offaxis_projection(float (&m)[16], int pass) {
    const double boxX = focusX.load(std::memory_order_relaxed), boxY = focusY.load(std::memory_order_relaxed);
    if (!(boxX > 0) || !(boxY > 0))
        return false;
    double cx = 0, cy = 0;
    {
        std::lock_guard guard(focusFrame.mutex);
        if (!focusFrame.latched)
            latch_frame();
        const int e = eye_pass(pass) - kPassLeft;
        cx = focusFrame.centre[e][0];
        cy = focusFrame.centre[e][1];
    }
    float eye[16], focus[16];
    std::memcpy(eye, m, sizeof(eye));
    simqvfr::FocusBox box;
    if (!simqvfr::clamp_focus_centre(eye, boxX, boxY, cx, cy) ||
        !simqvfr::focus_projection(eye, boxX, boxY, cx, cy, box, focus))
        return false;
    std::memcpy(m, focus, sizeof(focus));
    return true;
}

// Diagnostics: each view's projection as projection() handed it to UE, and as the rendered view holds it (with and
// without the temporal jitter), as tangents (left, right, up, down), logged every kReportFrames.
struct ProjectionLog {
    std::mutex mutex;
    float handed[4][16] = {}, stored[4][16] = {}, jittered[4][16] = {};
};
ProjectionLog projectionLog;

void eye_projection(const void* self, FMatrix* out, int pass, int eye) {
    const bool idle = !sessionRunning.load(std::memory_order_acquire);
    if ((pass != eye || idle) && (eye == kPassLeft || eye == kPassRight)) {
        std::lock_guard guard(cache.mutex);
        if (cache.projection[eye]) {
            *out = cache.matrix[eye];
            served.fetch_add(idle ? 1 : 0, std::memory_order_relaxed);
            return;
        }
    }
    steamProjections.fetch_add(1, std::memory_order_relaxed);
    originalProjection(self, out, eye);
    if (eye == kPassLeft || eye == kPassRight) {
        std::lock_guard guard(cache.mutex);
        cache.matrix[eye] = *out;
        cache.projection[eye] = true;
    }
}
FMatrix* projection(const void* self, FMatrix* out, int pass) {
    count(projectionCalls, pass);
    const int eye = eye_pass(pass);
    eye_projection(self, out, pass, eye);
    auto& m = reinterpret_cast<float(&)[16]>(out->m);
    if (pass != eye && (fixes.turnFocus ? focus_projection(m, focusX.load(std::memory_order_relaxed),
                                                           focusY.load(std::memory_order_relaxed))
                                        : offaxis_projection(m, pass)))
        focused.fetch_add(1, std::memory_order_relaxed);
    if (pass >= kPassLeft && pass <= kPassRightSide) {
        std::lock_guard guard(projectionLog.mutex);
        std::memcpy(projectionLog.handed[pass - kPassLeft], out->m, sizeof(projectionLog.handed[0]));
    }
    if (pass == kPassRightSide) {  // the frame's last view: the next side pose chooses the next frame's turn
        std::lock_guard guard(focusFrame.mutex);
        focusFrame.latched = false;
    }
    return out;
}
// The frame being rendered, recorded from its views as they are drawn (the render thread, after the late update):
// the composition, at the same frame's xrEndFrame, places the focus views exactly where they were rendered whatever
// the game thread chose meanwhile. Only a family of four views is the main one (captures and reflections have one
// or two); a mirrored or unreadable one is skipped (rendered_frame).
std::atomic<std::uint64_t> renderedRecords{0}, renderedSkipped{0};
std::atomic<unsigned long long> renderedTotal{0};  // views_rendered_frames
std::atomic<bool> familyOrderLogged{false};
void record_rendered(const unsigned char* view) {
    const auto* family = *reinterpret_cast<const unsigned char* const*>(view);  // FSceneView::Family
    if (!family)
        return;
    const auto* const* views = *reinterpret_cast<const unsigned char* const* const*>(family);  // Views.Data
    if (*reinterpret_cast<const int*>(family + 8) != kViews || !views)  // Views.Num
        return;
    if (!recordArmed.exchange(false, std::memory_order_acq_rel))
        return;
    // Each view by its own StereoPass, not by its place in the family: view v is pass kPassLeft + v.
    float matrices[4][16], projections[4][16];
    int order[4] = {};
    bool seen[4] = {};
    for (int i = 0; i < 4; ++i) {
        const int pass = *reinterpret_cast<const int*>(views[i] + kViewStereoPass);
        order[i] = pass;
        const int v = pass - kPassLeft;
        if (v < 0 || v > 3 || seen[v]) {
            renderedSkipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        seen[v] = true;
        std::memcpy(matrices[v], views[i] + kViewMatrix, sizeof(matrices[v]));
        std::memcpy(projections[v], views[i] + kViewProjectionNoAA, sizeof(projections[v]));
        std::lock_guard guard(projectionLog.mutex);
        std::memcpy(projectionLog.stored[v], projections[v], sizeof(projectionLog.stored[v]));
        std::memcpy(projectionLog.jittered[v], views[i] + kViewProjection, sizeof(projectionLog.jittered[v]));
    }
    if (!familyOrderLogged.exchange(true))
        simqvfr::logf("acc views: the rendered family's views are passes %d, %d, %d, %d", order[0], order[1], order[2],
                    order[3]);
    simqvfr::Views4Frame frame{};
    if (rendered_frame(matrices, projections, frame)) {
        // The layout it was rendered with, from its final rects (stored by this frame's SetFinalViewRect calls, on
        // this thread): a live one goes into the record, so the composition reads its views where they were drawn.
        int finals[kViews][4];
        for (int v = 0; v < kViews; ++v)
            for (int i = 0; i < 4; ++i)
                finals[v][i] = ueFinalRect[kPassLeft + v][i].load(std::memory_order_relaxed);  // (one fraction)
        {
            std::lock_guard guard(liveLayouts.mutex);
            int found = match_layout(liveLayouts.handed, liveLayouts.count, finals);
            if (found >= 0)
                ++liveLayouts.matched;
            else
                ++liveLayouts.unmatched;
            if (found < 0)
                found = liveLayouts.count - 1;  // none (a frame of two layouts): the newest
            if (found >= 0 && liveLayouts.handed[found].layout.live) {
                const simqvfr::Views4Layout& l = liveLayouts.handed[found].layout;
                frame.live = true;
                std::memcpy(frame.width, l.width, sizeof(frame.width));
                std::memcpy(frame.height, l.height, sizeof(frame.height));
                std::memcpy(frame.renderWidth, l.width, sizeof(frame.renderWidth));
                std::memcpy(frame.renderHeight, l.height, sizeof(frame.renderHeight));
            }
        }
        records.push(frame);
        renderedRecords.fetch_add(1, std::memory_order_relaxed);
        renderedTotal.fetch_add(1, std::memory_order_relaxed);
    } else {
        renderedSkipped.fetch_add(1, std::memory_order_relaxed);
    }
}

bool eye_pose(void* self, int deviceId, int pass, void* orientation, void* position) {
    count(poseCalls, pass);
    const int eye = eye_pass(pass);
    const bool hmdEye = deviceId == 0 && (eye == kPassLeft || eye == kPassRight);
    const bool idle = !sessionRunning.load(std::memory_order_acquire);
    bool ok = false, cached = false;
    if (hmdEye && (pass != eye || idle)) {
        std::lock_guard guard(cache.mutex);
        if (cache.pose[eye]) {
            std::memcpy(orientation, cache.orientation[eye], sizeof(cache.orientation[eye]));
            std::memcpy(position, cache.position[eye], sizeof(cache.position[eye]));
            served.fetch_add(idle ? 1 : 0, std::memory_order_relaxed);
            ok = cache.poseOk[eye];
            cached = true;
        }
    }
    if (!cached) {
        steamPoses.fetch_add(1, std::memory_order_relaxed);
        ok = originalEyePose(self, deviceId, eye, orientation, position);
        if (hmdEye) {
            std::lock_guard guard(cache.mutex);
            std::memcpy(cache.orientation[eye], orientation, sizeof(cache.orientation[eye]));
            std::memcpy(cache.position[eye], position, sizeof(cache.position[eye]));
            cache.poseOk[eye] = ok;
            cache.pose[eye] = true;
        }
    }
    if (fixes.turnFocus && hmdEye && pass != eye && ok && focusX.load(std::memory_order_relaxed) > 0) {
        UeQuat turn;
        {
            std::lock_guard guard(focusFrame.mutex);
            if (!focusFrame.latched)
                latch_frame();
            turn = ue_quat(focusFrame.frame.turn[eye - kPassLeft]);
        }
        UeQuat o;
        std::memcpy(&o, orientation, sizeof(o));
        o = ue_mul(o, turn);  // turned in the eye's own frame
        std::memcpy(orientation, &o, sizeof(o));
        turned.fetch_add(1, std::memory_order_relaxed);
    }
    return ok;
}

std::atomic<bool> started{false};

// The 7 bytes at a kRightEyePicks site, and that GetStereoEyeView is called right after (directly, or after
// `mov rcx, [rcx]`).
bool right_eye_picks_match() {
    const std::uintptr_t base = simqvfr::module_base();
    for (const RightEyePick& p : kRightEyePicks) {
        const std::uint8_t pick[7] = {0xf6, 0xd8, 0x1b, 0xd2, 0x83, 0xe2, 0x02};
        std::uint8_t anchor[7];
        std::memcpy(anchor, pick, sizeof(anchor));
        if (p.passInEax)
            anchor[0] = 0xf7;  // neg eax
        const std::uint8_t loadFamily[3] = {0x48, 0x8b, 0x09};
        const std::uintptr_t call = p.rva + 7 + (simqvfr::code_matches(p.rva + 7, loadFamily, 3) ? 3 : 0);
        std::int32_t rel = 0;
        const bool ok = simqvfr::code_matches(p.rva, anchor, sizeof(anchor)) &&
                        *reinterpret_cast<const std::uint8_t*>(base + call) == 0xe8 &&
                        (std::memcpy(&rel, reinterpret_cast<const void*>(base + call + 1), 4), call + 5 + rel == kGetStereoEyeView);
        if (!ok) {
            simqvfr::logf("acc views: no right-eye pick at 0x%llx", static_cast<unsigned long long>(p.rva));
            return false;
        }
    }
    return true;
}

// What views_start wrote (code and vtable slots), oldest first, with the bytes it replaced: a start that fails part
// way puts them all back, so the game never runs half patched. Every site is anchor-checked (readable) beforehand.
struct Undo {
    std::uintptr_t rva;
    std::vector<std::uint8_t> bytes;
};
std::vector<Undo> undo;
std::vector<std::uint8_t> bytes_at(std::uintptr_t rva, std::size_t size) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(simqvfr::module_base() + rva);
    return std::vector<std::uint8_t>(p, p + size);
}
bool patch_write(std::uintptr_t rva, const void* bytes, std::size_t size) {
    std::vector<std::uint8_t> before = bytes_at(rva, size);
    if (!simqvfr::code_write(rva, bytes, size))
        return false;
    undo.push_back({rva, std::move(before)});
    return true;
}
bool patch_redirect(std::uintptr_t rva, const std::uint8_t* anchor, std::size_t size, const std::uint8_t* stub,
                    std::size_t stubSize) {
    if (!simqvfr::code_redirect(rva, anchor, size, stub, stubSize))
        return false;
    undo.push_back({rva, std::vector<std::uint8_t>(anchor, anchor + size)});  // the anchor: the bytes replaced
    return true;
}
bool patch_slot(std::uintptr_t slotRva, std::uintptr_t expectedRva, const void* replacement) {
    std::vector<std::uint8_t> before = bytes_at(slotRva, sizeof(void*));
    if (!simqvfr::vtable_slot_replace(slotRva, expectedRva, replacement))
        return false;
    undo.push_back({slotRva, std::move(before)});
    return true;
}
// Newest first. A redirect's stub stays allocated (unreached once its jump is gone).
void undo_patches() {
    for (auto it = undo.rbegin(); it != undo.rend(); ++it)
        if (!simqvfr::code_write(it->rva, it->bytes.data(), it->bytes.size()))
            simqvfr::logf("acc views: putting back 0x%llx failed", static_cast<unsigned long long>(it->rva));
    undo.clear();
}

// Each kRightEyePicks site: edx = (al, or eax) ? (View.StereoPass + 1) & ~1 : 0.
bool pair_right_views() {
    bool ok = true;
    for (const RightEyePick& p : kRightEyePicks) {
        std::uint8_t anchor[7] = {0xf6, 0xd8, 0x1b, 0xd2, 0x83, 0xe2, 0x02};
        if (p.passInEax)
            anchor[0] = 0xf7;
        std::uint8_t stub[24];
        std::size_t n = 0;
        stub[n++] = p.passInEax ? 0x85 : 0x84;  // test eax, eax / test al, al
        stub[n++] = 0xc0;
        stub[n++] = 0x74;  // jz zero (offset below)
        const std::size_t jz = n++;
        if (p.view >= 8)
            stub[n++] = 0x41;
        stub[n++] = 0x8b;  // mov edx, [view + 0xad0]
        stub[n++] = static_cast<std::uint8_t>(0x90 | (p.view & 7));
        const std::uint32_t disp = static_cast<std::uint32_t>(kViewStereoPass);
        std::memcpy(stub + n, &disp, 4);
        n += 4;
        const std::uint8_t pairRight[] = {0xff, 0xc2, 0x83, 0xe2, 0xfe, 0xeb, 0x02};  // inc edx; and edx, -2; jmp done
        std::memcpy(stub + n, pairRight, sizeof(pairRight));
        n += sizeof(pairRight);
        stub[jz] = static_cast<std::uint8_t>(n - (jz + 1));
        stub[n++] = 0x33;  // zero: xor edx, edx
        stub[n++] = 0xd2;
        ok = patch_redirect(p.rva, anchor, sizeof(anchor), stub, n) && ok;
    }
    return ok;
}

bool counts_match() {
    for (const CountRead& r : kInstancedViewCounts)
        if (!simqvfr::code_matches(r.rva, r.bytes, r.size)) {
            simqvfr::logf("acc views: no instanced view count read at 0x%llx", static_cast<unsigned long long>(r.rva));
            return false;
        }
    for (const HeldCvar& c : kHeldCvars)
        if (!simqvfr::code_matches(c.ref, c.refAnchor, sizeof(c.refAnchor)) ||
            !simqvfr::code_matches(c.store, c.storeAnchor, sizeof(c.storeAnchor)))
            return false;
    if (!simqvfr::code_matches(kPreExposureSecondary, kPreExposureSecondaryAnchor, sizeof(kPreExposureSecondaryAnchor)) ||
        !simqvfr::code_matches(kPreExposurePrimary[0], kPreExposurePrimaryAnchor[0], sizeof(kPreExposurePrimaryAnchor[0])) ||
        !simqvfr::code_matches(kPreExposurePrimary[1], kPreExposurePrimaryAnchor[1], sizeof(kPreExposurePrimaryAnchor[1])))
        return false;
    if (!simqvfr::code_matches(kTonemapperVignette, kTonemapperVignetteAnchor, sizeof(kTonemapperVignetteAnchor)))
        return false;
    for (std::uintptr_t rva : kFoliageLodProjection)
        if (!simqvfr::code_matches(rva, kFoliageLodProjectionAnchor, sizeof(kFoliageLodProjectionAnchor)))
            return false;
    if (!simqvfr::code_matches(kFoliageShaderLodProjection, kFoliageShaderLodProjectionAnchor,
                             sizeof(kFoliageShaderLodProjectionAnchor)))
        return false;
    if (!simqvfr::code_matches(kShadowCascadesCreate, kShadowCascadesCreateAnchor, sizeof(kShadowCascadesCreateAnchor)) ||
        !simqvfr::code_matches(kShadowVisibilitySecondary, kShadowVisibilitySecondaryAnchor,
                             sizeof(kShadowVisibilitySecondaryAnchor)) ||
        !simqvfr::code_matches(kShadowVisibilityPrimary, kShadowVisibilityPrimaryAnchor, sizeof(kShadowVisibilityPrimaryAnchor)))
        return false;
    if (!simqvfr::code_matches(kExposureSecondary, kExposureSecondaryAnchor, sizeof(kExposureSecondaryAnchor)) ||
        !simqvfr::code_matches(kExposurePrimary[0], kExposurePrimaryAnchor[0], sizeof(kExposurePrimaryAnchor[0])) ||
        !simqvfr::code_matches(kExposurePrimary[1], kExposurePrimaryAnchor[1], sizeof(kExposurePrimaryAnchor[1])))
        return false;
    return simqvfr::code_matches(kViewInstancedCount, kViewInstancedCountAnchor, sizeof(kViewInstancedCountAnchor)) &&
           simqvfr::code_matches(kStereoPassIndexCall, kStereoPassIndexCallAnchor, sizeof(kStereoPassIndexCallAnchor)) &&
           simqvfr::code_matches(kStereoPassIndexStore, kStereoPassIndexStoreAnchor, sizeof(kStereoPassIndexStoreAnchor)) &&
           right_eye_picks_match() &&
           simqvfr::code_matches(kFoliageUnionGate, kFoliageUnionGateAnchor, sizeof(kFoliageUnionGateAnchor)) &&
           simqvfr::code_matches(kFoliageLeftView, kFoliageLeftViewAnchor, sizeof(kFoliageLeftViewAnchor)) &&
           simqvfr::code_matches(kFoliageRightView, kFoliageRightViewAnchor, sizeof(kFoliageRightViewAnchor)) &&
           simqvfr::code_matches(kFoliageRightViewRead, kFoliageRightViewReadAnchor, sizeof(kFoliageRightViewReadAnchor));
}

// The instanced width per pair's code (abi.h [Instanced width per pair]) is this build's.
bool width_per_pair_match() {
    for (const WidthRead& r : kInstancedWidthReads)
        if (!simqvfr::code_matches(r.rva, r.anchor, r.size)) {
            simqvfr::logf("acc views: no instanced stereo width read at 0x%llx", static_cast<unsigned long long>(r.rva));
            return false;
        }
    if (!simqvfr::code_matches(kEyePaddingViews, kEyePaddingViewsAnchor, sizeof(kEyePaddingViewsAnchor))) {
        simqvfr::log_line("acc views: the eye padding's views aren't where this build had them");
        return false;
    }
    return true;
}

// Each instanced pair at its own width (abi.h [Instanced width per pair]): the renderer-wide width's readers take
// the view's (set per pair by set_pair_width), and HMDEyePaddingOffset comes from the view's own pair.
bool width_per_pair() {
    bool ok = true;
    for (const WidthRead& r : kInstancedWidthReads)
        ok = (r.viewSize == r.size ? patch_write(r.rva, r.view, r.size)
                                   : patch_redirect(r.rva, r.anchor, r.size, r.view, r.viewSize)) && ok;
    // HMDEyePaddingOffset = (right.Max.X - left.Min.X - (right.Min.X - left.Max.X)) / (right.Max.X - left.Min.X), from
    // Family->Views[0] and [1] for every view (rax: Views.Data, r14: the view): a focus view's from Views[2] and [3],
    // in a family of four.
    const std::uint8_t pairViews[] = {
        0x41, 0x83, 0xbe, 0xd0, 0x0a, 0x00, 0x00, 0x03,  // cmp dword [r14 + 0xad0], 3
        0x72, 0x13,                                      // jb eyes
        0x49, 0x8b, 0x16,                                // mov rdx, [r14]           (Family)
        0x83, 0x7a, 0x08, 0x04,                          // cmp dword [rdx + 8], 4   (Views.Num)
        0x7c, 0x0a,                                      // jl eyes
        0x48, 0x8b, 0x50, 0x18,                          // mov rdx, [rax + 0x18]    (Views[3])
        0x48, 0x8b, 0x48, 0x10,                          // mov rcx, [rax + 0x10]    (Views[2])
        0xeb, 0x07,                                      // jmp done
        0x48, 0x8b, 0x50, 0x08,                          // eyes: mov rdx, [rax + 8] (Views[1])
        0x48, 0x8b, 0x08};                               // mov rcx, [rax]           (Views[0]); done
    ok = patch_redirect(kEyePaddingViews, kEyePaddingViewsAnchor, sizeof(kEyePaddingViewsAnchor), pairViews,
                        sizeof(pairViews)) && ok;
    return ok;
}

// Two views per instanced draw (abi.h), so the family's four views draw as two instanced pairs.
bool pairs_per_draw() {
    bool ok = true;
    for (const CountRead& r : kInstancedViewCounts) {
        const std::uint8_t reg = (r.bytes[r.size - 2] >> 3) & 7;  // ModRM reg
        const std::uint8_t three[3] = {0x6a, 0x02, static_cast<std::uint8_t>(0x58 + reg)};        // push 2; pop r64
        const std::uint8_t four[4] = {0x6a, 0x02, 0x41, static_cast<std::uint8_t>(0x58 + reg)};   // push 2; pop r8-r15
        ok = patch_write(r.rva, r.size == 3 ? three : four, r.size) && ok;
    }
    // cmp ecx, 2; jle +5; mov ecx, 2; then the moved `mov rdi, [rbp + 0xe8]`.
    const std::uint8_t clamp[] = {0x83, 0xf9, 0x02, 0x7e, 0x05, 0xb9, 0x02, 0x00, 0x00, 0x00,
                                  0x48, 0x8b, 0xbd, 0xe8, 0x00, 0x00, 0x00};
    ok = patch_redirect(kViewInstancedCount, kViewInstancedCountAnchor, sizeof(kViewInstancedCountAnchor), clamp,
                        sizeof(clamp)) && ok;
    // StereoPassIndex: the eye within its pair (and eax, 1; then the moved store).
    const std::uint8_t pairEye[] = {0x83, 0xe0, 0x01, 0x89, 0x86, 0x5c, 0x0c, 0x00, 0x00};
    ok = patch_redirect(kStereoPassIndexStore, kStereoPassIndexStoreAnchor, sizeof(kStereoPassIndexStoreAnchor),
                        pairEye, sizeof(pairEye)) && ok;
    ok = pair_right_views() && ok;
    simqvfr::logf("acc views: %s", ok ? "two views per instanced draw (21 count reads, view constants clamped, "
                                      "StereoPassIndex the eye within its pair, 12 right-eye picks per pair)"
                                    : "a views-per-draw patch failed");
    return ok;
}

// Contact shadows held off (ViewsFixes::contactShadowsOff): through the diagnostic hold (kDiagCvars[3],
// r.ContactShadows; its value saved and put back when switched on again), so the gate's A/B and Ctrl+Alt+5 switch it live.
bool contactOffIn = false;

// The catalogue fixes (ViewsFixes), each one only if asked; logged as one line.
bool catalogue_fixes() {
    bool ok = true;
    const std::uint8_t secondary[] = {0x83, 0xb9, 0xd0, 0x0a, 0x00, 0x00, 0x02, 0x0f, 0x9d, 0xc0};  // cmp [rcx+ad0],2; setge al
    const std::uint8_t primary[] = {0x83, 0xb9, 0xd0, 0x0a, 0x00, 0x00, 0x01, 0x0f, 0x9e, 0xc0};    // cmp [rcx+ad0],1; setle al
    if (fixes.exposure) {
        // Exposure (abi.h): every view but the left eye takes its exposure, and only the left eye computes it.
        ok = patch_redirect(kExposureSecondary, kExposureSecondaryAnchor, sizeof(kExposureSecondaryAnchor),
                            secondary, sizeof(secondary)) && ok;
        for (int i = 0; i < 2; ++i)
            ok = patch_redirect(kExposurePrimary[i], kExposurePrimaryAnchor[i], sizeof(kExposurePrimaryAnchor[i]),
                                primary, sizeof(primary)) && ok;
        // Pre-exposure (abi.h): the left eye's reaches every other view.
        ok = patch_redirect(kPreExposureSecondary, kPreExposureSecondaryAnchor, sizeof(kPreExposureSecondaryAnchor),
                            secondary, sizeof(secondary)) && ok;
        for (int i = 0; i < 2; ++i)
            ok = patch_redirect(kPreExposurePrimary[i], kPreExposurePrimaryAnchor[i],
                                sizeof(kPreExposurePrimaryAnchor[i]), primary, sizeof(primary)) && ok;
    }
    if (fixes.vignette) {
        // No tonemapper vignette (abi.h): `xor al, al` and an 8-byte nop in place of the test.
        const std::uint8_t noVignette[] = {0x32, 0xc0, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
        ok = patch_write(kTonemapperVignette, noVignette, sizeof(noVignette)) && ok;
    }
    if (fixes.shadows) {
        // The sun's cascades (abi.h): only the left eye creates them, and every view projects them.
        const std::uint8_t leftEyeCascades[] = {0x41, 0x83, 0xbe, 0xd0, 0x0a, 0x00, 0x00, 0x01, 0x0f, 0x96, 0xc0};
        ok = patch_write(kShadowCascadesCreate, leftEyeCascades, sizeof(leftEyeCascades)) && ok;
        ok = patch_redirect(kShadowVisibilitySecondary, kShadowVisibilitySecondaryAnchor,
                            sizeof(kShadowVisibilitySecondaryAnchor), secondary, sizeof(secondary)) && ok;
        ok = patch_redirect(kShadowVisibilityPrimary, kShadowVisibilityPrimaryAnchor,
                            sizeof(kShadowVisibilityPrimaryAnchor), primary, sizeof(primary)) && ok;
    }
    if (fixes.foliageCull) {
        // Foliage: each pair's primary culls with its own left plane and its partner's right (abi.h).
        const std::uint8_t gate[] = {0xf7, 0x44, 0x24, 0x38, 0xfd, 0xff, 0xff, 0xff};  // test dword [rsp + 0x38], ~2
        const std::uint8_t left[] = {0x48, 0x63, 0x44, 0x24, 0x38,  // movsxd rax, dword [rsp + 0x38]
                                     0x48, 0x8b, 0x04, 0xc1,        // mov rax, [rcx + rax*8]
                                     0x41, 0x0f, 0x28, 0xe7};       // movaps xmm4, xmm15
        const std::uint8_t right[] = {0x48, 0x63, 0x44, 0x24, 0x38,  // movsxd rax, dword [rsp + 0x38]
                                      0x48, 0x83, 0xc0, 0x02,        // add rax, 2
                                      0x0f, 0x59, 0xc7};             // mulps xmm0, xmm7
        ok = patch_redirect(kFoliageUnionGate, kFoliageUnionGateAnchor, sizeof(kFoliageUnionGateAnchor), gate,
                            sizeof(gate)) && ok;
        ok = patch_redirect(kFoliageLeftView, kFoliageLeftViewAnchor, sizeof(kFoliageLeftViewAnchor), left,
                            sizeof(left)) && ok;
        ok = patch_redirect(kFoliageRightView, kFoliageRightViewAnchor, sizeof(kFoliageRightViewAnchor), right,
                            sizeof(right)) && ok;
    }
    if (fixes.foliageLod) {
        // Foliage LOD distances from the left eye's projection in the focus views, on the CPU and in the shader (abi.h).
        const std::uint8_t cpuLod[] = {0x4d, 0x8d, 0x87, 0x80, 0x02, 0x00, 0x00,        // lea r8, [r15 + 0x280]
                                       0x41, 0x83, 0xbf, 0xd0, 0x0a, 0x00, 0x00, 0x03,  // cmp dword [r15 + 0xad0], 3
                                       0x72, 0x10,                                      // jb done
                                       0x4d, 0x8b, 0x07,                                // mov r8, [r15]  (Family)
                                       0x4d, 0x8b, 0x00,                                // mov r8, [r8]   (Views.Data)
                                       0x4d, 0x8b, 0x00,                                // mov r8, [r8]   (Views[0])
                                       0x49, 0x81, 0xc0, 0x80, 0x02, 0x00, 0x00};       // add r8, 0x280
        for (std::uintptr_t rva : kFoliageLodProjection)
            ok = patch_redirect(rva, kFoliageLodProjectionAnchor, sizeof(kFoliageLodProjectionAnchor), cpuLod,
                                sizeof(cpuLod)) && ok;
        const std::uint8_t shaderLod[] = {0x41, 0x83, 0xbe, 0xd0, 0x0a, 0x00, 0x00, 0x03,  // cmp dword [r14 + 0xad0], 3
                                          0x72, 0x09,                                      // jb own
                                          0x4d, 0x8b, 0x36,                                // mov r14, [r14]  (Family)
                                          0x4d, 0x8b, 0x36,                                // mov r14, [r14]  (Views.Data)
                                          0x4d, 0x8b, 0x36,                                // mov r14, [r14]  (Views[0])
                                          0x49, 0x81, 0xc6, 0x80, 0x02, 0x00, 0x00};       // own: add r14, 0x280
        ok = patch_redirect(kFoliageShaderLodProjection, kFoliageShaderLodProjectionAnchor,
                            sizeof(kFoliageShaderLodProjectionAnchor), shaderLod, sizeof(shaderLod)) && ok;
    }
    if (fixes.temporal) {
        // The view state's counters where this build has them (abi.h [Temporal state]): read and written in
        // final_view_rect, no code changed.
        const bool here =
            simqvfr::code_matches(kViewStateLoad, kViewStateLoadAnchor, sizeof(kViewStateLoadAnchor)) &&
            simqvfr::code_matches(kFrameIndexStep, kFrameIndexStepAnchor, sizeof(kFrameIndexStepAnchor)) &&
            simqvfr::code_matches(kSampleCountStep, kSampleCountStepAnchor, sizeof(kSampleCountStepAnchor)) &&
            simqvfr::code_matches(kSampleIndexStore, kSampleIndexStoreAnchor, sizeof(kSampleIndexStoreAnchor));
        if (!here)
            simqvfr::log_line("acc views: the view state's temporal counters aren't where this build had them: the "
                              "temporal share is off");
        temporalShare.store(here, std::memory_order_relaxed);
    }
    if (fixes.contactShadowsOff) {
        contactOffIn = views_diag_start();  // false: r.ContactShadows isn't where this build had it (logged)
        if (contactOffIn)
            views_set_diag(3, true);
    }
    const auto on = [](bool b) { return b ? "on" : "OFF"; };
    simqvfr::logf("acc views: fixes %s: exposure share %s, vignette off %s, shadow share %s, foliage per pair %s, "
                  "foliage LOD share %s, bloom and lens flares off %s, temporal share %s, contact shadows off %s; "
                  "focus views %s",
                  ok ? "in" : "FAILED", on(fixes.exposure), on(fixes.vignette), on(fixes.shadows), on(fixes.foliageCull),
                  on(fixes.foliageLod), on(fixes.lensEffects), on(temporalShare.load()), on(contactOffIn),
                  fixes.turnFocus ? "turned towards the gaze, box centred (acc_focus_turn=1)"
                                  : "off-axis: the eye's camera, the box at the gaze");
    return ok;
}

}  // namespace

ViewsFixes views_fixes(const wchar_t* ini) {
    ViewsFixes f;
    if (!ini)
        return f;
    const auto key = [&](const wchar_t* name, bool fallback) {
        return GetPrivateProfileIntW(L"experiment", name, fallback ? 1 : 0, ini) != 0;
    };
    f.exposure = key(L"acc_exposure_share", true);
    f.vignette = key(L"acc_vignette_off", true);
    f.shadows = key(L"acc_shadow_share", true);
    f.foliageCull = key(L"acc_foliage_pairs", true);
    f.foliageLod = key(L"acc_foliage_lod", true);
    f.lensEffects = key(L"acc_lens_effects_off", false);
    f.temporal = key(L"acc_temporal_share", true);
    f.contactShadowsOff = key(L"acc_contact_shadows_off", true);
    f.turnFocus = key(L"acc_focus_turn", false);
    return f;
}

unsigned long long views_rendered_frames() { return renderedTotal.load(std::memory_order_relaxed); }

bool views_contact_shadows_held() { return contactOffIn; }

bool views_eye_projection(int eye, float (&m)[16]) {
    if (eye < 0 || eye > 1)
        return false;
    std::lock_guard guard(cache.mutex);
    if (!cache.projection[kPassLeft + eye])
        return false;
    std::memcpy(m, cache.matrix[kPassLeft + eye].m, sizeof(m));
    return true;
}

bool views_eye_gaze(int eye, float (&tan)[2]) {
    if (eye < 0 || eye > 1)
        return false;
    std::lock_guard guard(focusFrame.mutex);
    tan[0] = focusFrame.gazeValid[eye] ? focusFrame.gaze[eye][0] : 0.0f;
    tan[1] = focusFrame.gazeValid[eye] ? focusFrame.gaze[eye][1] : 0.0f;
    return true;
}

bool views_start(const simqvfr::Views4Layout& l, double boxX, double boxY, const ViewsFixes& f) {
    if (started.load())
        return true;
    fixes = f;
    const Slot slots[] = {kGetDesiredNumberOfViews, kGetViewPassForIndex, kGetViewIndexForPass, kAdjustViewRect,
                          kGetStereoProjectionMatrix, kGetRelativeEyePose, kDeviceIsAPrimaryPass, kDeviceIsAPrimaryView,
                          kSetFinalViewRect, kHasVisibleAreaMesh};
    for (const Slot& s : slots)
        if (simqvfr::vtable_slot(s.rva) != s.function) {
            simqvfr::logf("acc views: slot 0x%llx holds 0x%llx, expected 0x%llx: not the build these addresses are "
                        "from; nothing patched",
                        static_cast<unsigned long long>(s.rva), static_cast<unsigned long long>(simqvfr::vtable_slot(s.rva)),
                        static_cast<unsigned long long>(s.function));
            return false;
        }
    if (!simqvfr::code_matches(kAllowSubPrimitiveQueriesRef, kAllowSubPrimitiveQueriesRefAnchor,
                             sizeof(kAllowSubPrimitiveQueriesRefAnchor))) {
        simqvfr::log_line("acc views: r.AllowSubPrimitiveQueries' registration isn't this build's; nothing patched");
        return false;
    }
    if (!counts_match()) {
        simqvfr::log_line("acc views: the views-per-draw code isn't this build's; nothing patched");
        return false;
    }
    // The layer offered the eye size for a column as wide as the wider pair: without each pair at its own width the
    // narrower one would be drawn stretched across the wider one's (acc_shared_width=1 lays them out without it).
    if (!l.sharedColumnWidth && !width_per_pair_match()) {
        simqvfr::log_line("acc views: the instanced stereo width code isn't this build's; nothing patched");
        return false;
    }
    const std::uintptr_t base = simqvfr::module_base();
    // Foliage's per-cluster occlusion results crash with the side views on track (abi.h): one query per proxy.
    auto* subPrimitiveQueries = reinterpret_cast<volatile std::int32_t*>(base + kAllowSubPrimitiveQueries);
    simqvfr::logf("acc views: r.AllowSubPrimitiveQueries %d -> 0 (foliage occlusion per proxy, not per cluster)",
                static_cast<int>(*subPrimitiveQueries));
    const std::int32_t subPrimitiveQueriesBefore = *subPrimitiveQueries;
    *subPrimitiveQueries = 0;
    undo.clear();
    layout = l;
    {
        std::lock_guard guard(liveLayouts.mutex);
        liveLayouts.frame = l;
        liveLayouts.pendingSet = false;
        liveLayouts.count = 0;
    }
    views_set_focus(boxX, boxY);
    originalAdjust = reinterpret_cast<AdjustViewRectFn>(base + kAdjustViewRect.function);
    originalProjection = reinterpret_cast<ProjectionFn>(base + kGetStereoProjectionMatrix.function);
    originalEyePose = reinterpret_cast<EyePoseFn>(base + kGetRelativeEyePose.function);
    // Pose, projection, rects and pairs before the count, so no frame sees four views without them.
    bool ok = pairs_per_draw();
    ok = catalogue_fixes() && ok;
    if (!l.sharedColumnWidth) {
        ok = width_per_pair() && ok;
        pairWidths.store(ok, std::memory_order_relaxed);  // before final_view_rect is in its slot
    }
    ok = ok && patch_slot(kHasVisibleAreaMesh.rva, kHasVisibleAreaMesh.function,
                          reinterpret_cast<void*>(&no_visible_area_mesh));
    if (ok)
        simqvfr::log_line("acc views: the HMD's visible-area mesh off (it holds two views; post-processing draws "
                          "rectangles)");
    ok = ok && patch_slot(kGetRelativeEyePose.rva, kGetRelativeEyePose.function,
                          reinterpret_cast<void*>(&eye_pose));
    ok = ok && patch_slot(kGetStereoProjectionMatrix.rva, kGetStereoProjectionMatrix.function,
                          reinterpret_cast<void*>(&projection));
    ok = ok && patch_slot(kAdjustViewRect.rva, kAdjustViewRect.function,
                          reinterpret_cast<void*>(&adjust_view_rect));
    ok = ok && patch_slot(kSetFinalViewRect.rva, kSetFinalViewRect.function,
                          reinterpret_cast<void*>(&final_view_rect));
    ok = ok && patch_slot(kDeviceIsAPrimaryView.rva, kDeviceIsAPrimaryView.function,
                          reinterpret_cast<void*>(&primary_view));
    ok = ok && patch_slot(kDeviceIsAPrimaryPass.rva, kDeviceIsAPrimaryPass.function,
                          reinterpret_cast<void*>(&primary));
    ok = ok && patch_slot(kGetViewIndexForPass.rva, kGetViewIndexForPass.function,
                          reinterpret_cast<void*>(&pass_view));
    ok = ok && patch_slot(kGetViewPassForIndex.rva, kGetViewPassForIndex.function,
                          reinterpret_cast<void*>(&view_pass));
    ok = ok && patch_slot(kGetDesiredNumberOfViews.rva, kGetDesiredNumberOfViews.function,
                          reinterpret_cast<void*>(&desired_views));
    simqvfr::logf("acc views: %s; eye columns: outer views %.3f and focus views %.3f of the column wide (%s), outer rows "
                "%.3f of its height",
                ok ? (boxX > 0 ? (fixes.turnFocus ? "four views patched in (views 2-3 focus views, centred, turned)"
                                                  : "four views patched in (views 2-3 focus views, off-axis)")
                               : "four views patched in (views 2-3 copy the eyes)")
                   : "a patch failed",
                l.column_share(0), l.column_share(2),
                l.sharedColumnWidth ? "one width for all four views, acc_shared_width=1"
                                    : "instanced stereo width per pair, HMD eye padding per pair",
                l.outer_height() / l.column_eye_height());
    if (!ok) {  // everything this start did put back: the game runs as it shipped, two views
        pairWidths.store(false, std::memory_order_relaxed);
        temporalShare.store(false, std::memory_order_relaxed);
        if (contactOffIn)
            views_set_diag(3, false);
        contactOffIn = false;
        undo_patches();
        *subPrimitiveQueries = subPrimitiveQueriesBefore;
        simqvfr::logf("acc views: a patch failed: every patch put back, r.AllowSubPrimitiveQueries back to %d",
                      static_cast<int>(subPrimitiveQueriesBefore));
    }
    undo.clear();
    started.store(ok);
    return ok;
}

void views_set_gaze(const float (&tan)[2][2], const bool (&valid)[2]) {
    std::lock_guard guard(focusFrame.mutex);
    std::memcpy(focusFrame.gaze, tan, sizeof(focusFrame.gaze));
    std::memcpy(focusFrame.gazeValid, valid, sizeof(focusFrame.gazeValid));
}

bool views_take_frame(simqvfr::Views4Frame& frame) {
    composeThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    bool drifted = false;
    std::uint64_t behind = 0;
    const bool any = records.take(frame, &drifted, &behind);
    if (drifted)
        simqvfr::logf("acc views: frame records stayed %llu behind the compositions: resynced",
                    static_cast<unsigned long long>(behind));
    return any;
}

bool views_latest_frame(simqvfr::Views4Frame& frame) { return records.latest(frame); }

void views_set_focus(double boxX, double boxY) {
    const double y = boxY > 0 ? boxY : boxX;
    const double oldX = focusX.exchange(boxX, std::memory_order_relaxed);
    const double oldY = focusY.exchange(y, std::memory_order_relaxed);
    if (oldX == boxX && oldY == y)
        return;  // the layer passes the live box again now and then
    simqvfr::logf("acc views: focus box %.0f%% x %.0f%% of each eye's tangent extent%s", boxX * 100,
                y * 100,
                boxX > 0 ? (fixes.turnFocus ? ", centred" : ", at the gaze") : " (none: the focus views copy the eyes)");
}

void views_set_live_layout(const simqvfr::Views4Layout& l) {
    {
        std::lock_guard guard(liveLayouts.mutex);
        liveLayouts.pending = l;
        liveLayouts.pendingSet = true;
    }
    simqvfr::logf("acc views: live layout: every view %.3f of the target wide, outer %.3f and focus %.3f of its height "
                "(from the next frame UE sets up)",
                l.width[0], l.height[0], l.height[2]);
}

void views_session_running(bool running) {
    sessionRunning.store(running, std::memory_order_release);
    simqvfr::logf("acc views: OpenXR session %s; %llu projection/pose answers came from the cache while none ran",
                running ? "running: SteamVR answers again" : "not running: answers from the cache",
                static_cast<unsigned long long>(served.exchange(0)));
}

void views_target(int (&size)[2]) {
    size[0] = targetWidth.load(std::memory_order_relaxed);
    size[1] = targetHeight.load(std::memory_order_relaxed);
}

bool views_output_rect(int view, int (&rect)[4]) {
    if (view < 0 || view >= kViews)
        return false;
    for (int i = 0; i < 4; ++i)
        rect[i] = outputRect[kPassLeft + view][i].load(std::memory_order_relaxed);
    return rect[2] > 0 && rect[3] > 0;
}

bool views_view_rect(int view, int (&rect)[4]) {
    if (view < 0 || view >= kViews)
        return false;
    const auto& r = finalRect[kPassLeft + view];
    const int x0 = r[0].load(std::memory_order_relaxed), y0 = r[1].load(std::memory_order_relaxed);
    const int x1 = r[2].load(std::memory_order_relaxed), y1 = r[3].load(std::memory_order_relaxed);
    if (x1 <= x0 || y1 <= y0)
        return false;
    rect[0] = x0;
    rect[1] = y0;
    rect[2] = x1 - x0;
    rect[3] = y1 - y0;
    return true;
}

void views_set_focus_render(double fraction) {
    // (1.0: on at DLAA, UE's rects left as they are but views_focus_render_renew still works; 0: off)
    const int permille = fraction > 0 ? static_cast<int>(std::lround(std::clamp(fraction, 0.25, 1.0) * 1000)) : 0;
    if (focusRenderPermille.exchange(permille) != permille) {
        focusRenderRefusedLogged = false;
        if (permille)
            simqvfr::logf("acc views: focus render: the focus views at %.3f of their output each way, from the next frame",
                          permille / 1000.0);
        else
            simqvfr::log_line("acc views: focus render off: the focus views as UE sizes them, from the next frame");
    }
}

bool views_family_union(int (&size)[2], bool asUeSetThem) {
    size[0] = size[1] = 0;
    for (int pass = kPassLeft; pass <= kPassRightSide; ++pass) {
        const auto& r = asUeSetThem ? ueFinalRect[pass] : finalRect[pass];
        size[0] = std::max(size[0], r[2].load(std::memory_order_relaxed));
        size[1] = std::max(size[1], r[3].load(std::memory_order_relaxed));
    }
    return size[0] > 0 && size[1] > 0;
}

void views_focus_render_renew() { focusRenderRenew.store(1, std::memory_order_relaxed); }

bool views_focused() { return started.load(std::memory_order_relaxed) && focusX.load(std::memory_order_relaxed) > 0; }

// abi.h kHeldCvars: each held at its value, both threads' copies, looked at every frame since ACC's graphics settings
// set them whenever they apply. The first change of each is logged.
std::atomic<bool> cvarLogged[std::size(kHeldCvars)];
void hold_cvars() {
    if (!started.load(std::memory_order_relaxed) || !fixes.lensEffects)
        return;
    for (std::size_t i = 0; i < std::size(kHeldCvars); ++i) {
        const HeldCvar& c = kHeldCvars[i];
        auto* data = *reinterpret_cast<int* const*>(simqvfr::module_base() + c.data);
        if (!data || (data[0] == c.value && data[1] == c.value))
            continue;
        if (!cvarLogged[i].exchange(true))
            simqvfr::logf("acc views: %s %d -> %d (screen-space lens effects off while QVFR runs)", c.name, data[1], c.value);
        data[0] = data[1] = c.value;
    }
}

// abi.h kDiagCvars, switched off live (views_set_diag): held at 0, the game's value kept to put back. Both threads'
// copies, as hold_cvars. Only this thread (xrEndFrame) reads or writes `diagSaved` / `diagHeld`.
std::atomic<bool> diagReady{false}, diagOff[std::size(kDiagCvars)];
int diagSaved[std::size(kDiagCvars)][2];
bool diagHeld[std::size(kDiagCvars)];
void hold_diag_cvars() {
    if (!diagReady.load(std::memory_order_relaxed))
        return;
    for (std::size_t i = 0; i < std::size(kDiagCvars); ++i) {
        const HeldCvar& c = kDiagCvars[i];
        auto* data = *reinterpret_cast<int* const*>(simqvfr::module_base() + c.data);
        if (!data)
            continue;
        // Held only while QVFR runs (views_start succeeded): a switch or launch hold-off never outlasts it.
        if (started.load(std::memory_order_relaxed) && diagOff[i].load(std::memory_order_relaxed)) {
            if (!diagHeld[i]) {
                diagSaved[i][0] = data[0];
                diagSaved[i][1] = data[1];
                diagHeld[i] = true;
                simqvfr::logf("acc diagnostics: %s %d -> %d (switched off)", c.name, data[1], c.value);
            }
            data[0] = data[1] = c.value;
        } else if (diagHeld[i]) {
            data[0] = diagSaved[i][0];
            data[1] = diagSaved[i][1];
            diagHeld[i] = false;
            simqvfr::logf("acc diagnostics: %s back to %d", c.name, data[1]);
        }
    }
}

void views_frame_end() {
    hold_cvars();
    hold_diag_cvars();
    if (!started.load() || ++frames % 900 != 0)
        return;
    const auto line = [](const char* what, std::atomic<std::uint64_t> (&calls)[5]) {
        simqvfr::logf("acc views: %s per pass full/left/right/left side/right side = %llu/%llu/%llu/%llu/%llu", what,
                    static_cast<unsigned long long>(calls[0].exchange(0)), static_cast<unsigned long long>(calls[1].exchange(0)),
                    static_cast<unsigned long long>(calls[2].exchange(0)), static_cast<unsigned long long>(calls[3].exchange(0)),
                    static_cast<unsigned long long>(calls[4].exchange(0)));
    };
    line("AdjustViewRect", adjustCalls);
    line("projection", projectionCalls);
    line("eye pose", poseCalls);
    for (int pass = 1; pass < 5; ++pass)
        simqvfr::logf("acc views: renderer's final rect for pass %d: %d,%d - %d,%d", pass, finalRect[pass][0].load(),
                    finalRect[pass][1].load(), finalRect[pass][2].load(), finalRect[pass][3].load());
    {  // Each view rendered against its output: the eyes at their output size = DLAA (the family at 1.0)
        const auto w = [](std::atomic<int> (&r)[4]) { return r[2].load() - r[0].load(); };
        const auto h = [](std::atomic<int> (&r)[4]) { return r[3].load() - r[1].load(); };
        const int ew = w(finalRect[kPassLeft]), eh = h(finalRect[kPassLeft]), ow = outputRect[kPassLeft][2].load(),
                  oh = outputRect[kPassLeft][3].load();
        simqvfr::logf("acc views: rendered vs output: eyes %dx%d of %dx%d (%s), focus views %dx%d of %dx%d (%.3f)", ew, eh,
                      ow, oh, ew == ow && eh == oh ? "at their output size: DLAA with ACC's DLSS on"
                                                   : "below their output: ACC's DLSS upscales them",
                      w(finalRect[kPassLeftSide]), h(finalRect[kPassLeftSide]), outputRect[kPassLeftSide][2].load(),
                      outputRect[kPassLeftSide][3].load(),
                      outputRect[kPassLeftSide][2].load() > 0 ? static_cast<double>(w(finalRect[kPassLeftSide])) / outputRect[kPassLeftSide][2].load() : 0.0);
    }
    if (focusRenderPermille.load(std::memory_order_relaxed) || focusRenderWritten.load() || focusRenderRefused.load())
        simqvfr::logf("acc views: focus render over the last 900 frames: written %llu, unchanged %llu, refused %llu "
                      "(fraction %.3f, the focus views %dx%d)",
                      static_cast<unsigned long long>(focusRenderWritten.exchange(0)),
                      static_cast<unsigned long long>(focusRenderUnchanged.exchange(0)),
                      static_cast<unsigned long long>(focusRenderRefused.exchange(0)),
                      focusRenderPermille.load() / 1000.0, focusRenderSize[0].load(), focusRenderSize[1].load());
    if (pairWidths.load(std::memory_order_relaxed))
        simqvfr::logf("acc views: instanced stereo width per pair: eyes %d, focus views %d (pairs set %llu, missed %llu)",
                    pairWidth[0].load(), pairWidth[1].load(),
                    static_cast<unsigned long long>(pairWidthsSet.exchange(0)),
                    static_cast<unsigned long long>(pairWidthsMissed.exchange(0)));
    if (temporalShare.load(std::memory_order_relaxed))
        simqvfr::logf("acc views: temporal share: %llu focus view states set from their eye's, %llu missed; %llu had "
                      "differed (last: frame index %+d, sample index %+d, focus minus eye)",
                      static_cast<unsigned long long>(temporalSynced.exchange(0)),
                      static_cast<unsigned long long>(temporalMissed.exchange(0)),
                      static_cast<unsigned long long>(temporalDiffered.exchange(0)), temporalFrameDelta.load(),
                      temporalSampleDelta.load());
    simqvfr::logf("acc views: target %dx%d over the last 900 frames; %llu projection and %llu eye pose calls reached "
                "SteamVR", targetWidth.load(), targetHeight.load(), static_cast<unsigned long long>(steamProjections.exchange(0)),
                static_cast<unsigned long long>(steamPoses.exchange(0)));
    simqvfr::logf("acc views: %llu side-pass projections narrowed to the focus box, %llu side poses turned",
                static_cast<unsigned long long>(focused.exchange(0)), static_cast<unsigned long long>(turned.exchange(0)));
    {
        std::lock_guard guard(liveLayouts.mutex);
        if (liveLayouts.count > 1 || liveLayouts.unmatched)
            simqvfr::logf("acc views: records matched to the layout they were rendered with: %llu, unmatched %llu "
                        "(given the newest); %d layouts kept",
                        static_cast<unsigned long long>(liveLayouts.matched),
                        static_cast<unsigned long long>(liveLayouts.unmatched), liveLayouts.count);
        liveLayouts.matched = liveLayouts.unmatched = 0;
    }
    const auto n = records.counts();
    simqvfr::Views4Frame last{};
    records.latest(last);
    // The latest rendered turns against what the game thread chose, as yaw / pitch in degrees (OpenXR: yaw left +).
    simqvfr::Views4Frame chosen{};
    {
        std::lock_guard guard(focusFrame.mutex);
        chosen = focusFrame.frame;
    }
    const auto yaw_pitch = [](const XrQuaternionf& q, double& yaw, double& pitch) {
        float m[9];
        simqvfr::to_matrix(q, m);  // the turned camera's forward is -column 2
        const double fx = -m[2], fy = -m[5], fz = -m[8];
        yaw = std::atan2(-fx, -fz) * 57.29577951;
        pitch = std::atan2(fy, std::sqrt(fx * fx + fz * fz)) * 57.29577951;
    };
    double ry[2], rp[2], cy[2], cp[2];
    for (int e = 0; e < 2; ++e) {
        yaw_pitch(last.turn[e], ry[e], rp[e]);
        yaw_pitch(chosen.turn[e], cy[e], cp[e]);
    }
    simqvfr::logf("acc views: focus turns, yaw/pitch deg: rendered left %.1f/%.1f right %.1f/%.1f; chosen left %.1f/%.1f "
                "right %.1f/%.1f",
                ry[0], rp[0], ry[1], rp[1], cy[0], cp[0], cy[1], cp[1]);
    {
        std::lock_guard guard(projectionLog.mutex);
        const auto tangents = [](const float (&m)[16], char* text, size_t size) {
            float t[4] = {};
            if (ue_projection_tangents(m, t))
                std::snprintf(text, size, "%.4f/%.4f/%.4f/%.4f", t[0], t[1], t[2], t[3]);
            else
                std::snprintf(text, size, "none");
        };
        for (int v = 0; v < 4; ++v) {
            char handed[64], stored[64], jittered[64];
            tangents(projectionLog.handed[v], handed, sizeof(handed));
            tangents(projectionLog.stored[v], stored, sizeof(stored));
            tangents(projectionLog.jittered[v], jittered, sizeof(jittered));
            simqvfr::logf("acc views: view %d projection tangents l/r/u/d: handed to UE %s; rendered view's %s, jittered %s",
                        v, handed, stored, jittered);
        }
    }
    simqvfr::logf("acc views: rendered frames recorded %llu (skipped %llu); render thread %lu, composing thread %lu",
                static_cast<unsigned long long>(renderedRecords.exchange(0)),
                static_cast<unsigned long long>(renderedSkipped.exchange(0)), renderThread.load(), composeThread.load());
    simqvfr::logf("acc views: frames recorded %llu, composed %llu (backlog %llu, resyncs %llu, composed before "
                "recording %llu); eye 0 turn %.3f,%.3f,%.3f,%.3f",
                static_cast<unsigned long long>(n.pushed), static_cast<unsigned long long>(n.taken),
                static_cast<unsigned long long>(n.pushed - n.taken), static_cast<unsigned long long>(n.resyncs),
                static_cast<unsigned long long>(n.emptyTakes), last.turn[0].x, last.turn[0].y, last.turn[0].z,
                last.turn[0].w);
}

bool views_diag_start() {
    for (const HeldCvar& c : kDiagCvars)
        if (!simqvfr::code_matches(c.ref, c.refAnchor, sizeof(c.refAnchor)) ||
            !simqvfr::code_matches(c.store, c.storeAnchor, sizeof(c.storeAnchor))) {
            simqvfr::logf("acc diagnostics: %s isn't where this build had it: the switches do nothing", c.name);
            return false;
        }
    diagReady = true;
    return true;
}

void views_set_diag(int which, bool off) {
    if (which >= 0 && which < static_cast<int>(std::size(kDiagCvars)))
        diagOff[which] = off;
}

}  // namespace acc
