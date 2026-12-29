#include "adapter.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <mutex>
#include <string>

#include "../../log.h"
#include "../../mod_api/mod_api.h"
#include "../../probe/focus_ngx.h"
#include "../../probe/framegen_copy.h"
#include "focus_images.h"
#include "game.h"
#include "replay_probe.h"

namespace ace {
namespace {

using simqvfr::Views4Frame;

// ace_framegen_mask's ini (set_framegen_ini).
std::mutex iniMutex;
std::wstring framegenIni;

// ACE's near plane where its projection hasn't been read yet (the replay's fixation reads it: 0.1 m in every ACE log
// so far, reversed depth = -0.000007 + 0.100001 / distance).
constexpr double kAssumedNearM = 0.1;

// ACE's QVFR is the API path (replay_probe.h): ACE renders its own two eyes, the focus views are replayed at the
// Direct3D 12 level, and the layer runs as mode=off underneath (layer/config.cpp). Nothing of the layer's views4 runs for
// ACE, so its views4 calls here have nothing to do.
class AceAdapter final : public simqvfr::games::GameAdapter {
public:
    const simqvfr::games::GameInfo* info() const override { return &kGame; }
    // AC Evo's frames may be paced by the D3D12 paced frame generator, with framegen_engine_d3d12=paced (default core):
    // its begin, end and image calls come from one thread, its waits from any, on a DIRECT queue (recon:
    // framegen/paced-d3d12-design).
    bool framegen_paced_d3d12() const override { return true; }

    bool qvfr_start(const simqvfr::games::QvfrStart&) override {
        simqvfr::log_line("ace: the layer's views4 is not ACE's QVFR (the API path is): not started");
        return false;
    }
    void qvfr_set_gaze(const float (&)[2][2], const bool (&)[2], bool) override {}
    bool qvfr_take_frame(Views4Frame&) override { return false; }
    bool qvfr_latest_frame(Views4Frame&) override { return false; }
    void qvfr_set_live_layout(const simqvfr::Views4Layout&) override {}
    void qvfr_set_live(double, double, double, bool) override {}
    bool qvfr_dlss_held() override { return false; }
    void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override { render[0] = render[1] = output[0] = output[1] = 0; }
    void qvfr_note_views(const XrView*, uint32_t) override {}
    void qvfr_frame_end() override {}
    // The focus mask (quad/focus_mask.h) on the API path's focus views (replay_focus.cpp: drawn after their clear).
    void qvfr_set_focus_mask(bool on, const simqvfr::FocusArea& area, int marginTexels) override {
        simqvfr::replay_probe_set_focus_mask(on, area, marginTexels > 0 ? static_cast<unsigned>(marginTexels) : 0u);
    }
    // How far the eyes look on the API path (replay_fixation.cpp): the layer converges both eyes' focus boxes there.
    double qvfr_fixation_m() const override { return simqvfr::replay_probe_fixation_m(); }
    // The API path's focus views, drawn by the replay at the D3D12 level (focus_images.cpp), its fingerprints with them.
    simqvfr::FocusImages* focus_images() override { return &ace::focus_images(); }

    // The layer's xrEndFrame count (game->frame_end each xrEndFrame, before the frame is submitted): the frame the
    // vectors are handed over with, against the evaluation they came from (the hand-over lines).
    void frame_end() override { ++endFrames_; }

    // Frame generation (the core's, layer/framegen.h): ACE's own DLSS vectors and depth, copied after each of its
    // evaluations into textures of ours (focus_ngx FramegenCopy), handed over as D3D12 textures; and the focus views'
    // own (views 2-3), copied after our focus DLSS from the replay's packed vectors and focus depth (replay_post.cpp),
    // so the warp reads the cars ahead at the focus view's resolution. Only while ACE's DLSS runs (made and not
    // released); the focus views only while our focus DLSS runs (else the periphery's vectors in the box).
    simqvfr::games::FramegenCaps framegen_caps() const override {
        simqvfr::games::FramegenCaps caps;
        // The multi-view path: the core supplies the inputs (its framegen_caps), ACE's own copies don't run there.
        if (const SqvfrD3D12MultiView* t = multiview_framegen()) {
            SqvfrFramegenCaps c{sizeof(SqvfrFramegenCaps)};
            t->framegen_caps(&c);
            caps.vectors = c.vectors != 0;
            caps.depth = c.depth != 0;
            caps.focusVectors = c.focusVectors != 0;
            if (caps.vectors != vectorsSaid_.exchange(caps.vectors))
                simqvfr::logf("ace framegen: multi-view: the core's inputs %s",
                              caps.vectors
                                  ? (caps.focusVectors ? "copied (eyes and focus views): frame generation runs"
                                                       : "copied (eyes; focus views not yet): frame generation runs")
                                  : "not copied recently: no vectors (frame generation off until they are)");
            return caps;
        }
        const bool running = simqvfr::focus_ngx::framegen_running();
        caps.vectors = caps.depth = caps.focusVectors = running;
        if (running != vectorsSaid_.exchange(running))
            simqvfr::log_line(running ? "ace framegen: ACE's DLSS runs: its vectors and depth go to frame generation (the "
                                        "focus views' own with them while our focus DLSS runs)"
                                      : "ace framegen: ACE's DLSS off or released: no vectors (frame generation off "
                                        "until it runs again)");
        return caps;
    }
    bool framegen_view(int view, simqvfr::games::FramegenView& out) override {
        out = {};
        if (const SqvfrD3D12MultiView* t = multiview_framegen()) return core_view(t, view, out);
        simqvfr::focus_ngx::FramegenCopy c;
        if (view < 0 || view > 3 || !simqvfr::focus_ngx::framegen_copy(view, c))
            return false;
        const bool focusView = view >= 2;
        const int eye = view & 1;
        const int mask = mask_now();
        out.motion12 = c.motion;
        out.depth12 = c.depth;
        out.motionState = out.depthState = static_cast<int>(simqvfr::focus_ngx::kFramegenState);
        // The reactive mask (particles, smoke, spray: kept where frame N drew them): ACE's own DLSS bias mask, copied
        // with the eye's vectors; none for the focus views (our focus DLSS gets none: the core reads the eye's there).
        // ace_framegen_mask: glass hands the glass inputs, flags (the default) the bias mask, both both.
        out.reactive12 = (mask & simqvfr::focus_ngx::kAceMaskFlags) ? c.reactive.texture : nullptr;
        out.reactiveState = static_cast<int>(simqvfr::focus_ngx::kFramegenState);
        // Its default reading (framegen_reactive_bits in the ini overrides it): any of ACE's flags held (its dash
        // screens, side cameras and mirror; the core's own default, for other mods, is the mask off).
        out.reactiveBits = simqvfr::focus_ngx::kAceReactiveBits;
        // The glass inputs (FramegenGlass): the view's scene before and after its translucent layers; the core's warp
        // takes their difference as the glass mask (the windshield, rain on it, reflections in it).
        if (mask & simqvfr::focus_ngx::kAceMaskGlass) {
            out.glassOpaque12 = c.glass.opaque;
            out.glassComposed12 = c.glass.opaque ? c.glass.composed : nullptr;
            out.glassState = static_cast<int>(simqvfr::focus_ngx::kFramegenState);
        }
        out.width = out.viewWidth = c.width;
        out.height = out.viewHeight = c.height;
        // Reversed depth (ACE's DLSS feature: DepthInverted): depth = t0 + t1 / distance, from ACE's own projection as
        // the replay read it; else t0 0, t1 the near plane assumed. The focus views: the same (the eyes' near and far).
        double a = 0, b = 0;
        const bool fromGame = simqvfr::replay_probe_depth_terms(a, b);
        out.depthTerms[0] = fromGame ? a : 0.0;
        out.depthTerms[1] = fromGame ? b : kAssumedNearM;
        // The jitter as the content's shift in the vectors' texels (focus_ngx framegen_content_jitter).
        simqvfr::focus_ngx::framegen_content_jitter(eye, c.jitter, out.jitter);
        out.headRemoved = false;  // DLSS's vectors: the camera's motion, the head's with it
        out.frameTimeMs = c.frameTime;  // ACE's NGX evaluation frame delta (ms): matches the velocity buffer's span
        out.fresh = c.sequence != handed_[view];
        handed_[view] = c.sequence;
        if (!said_[view]) {
            said_[view] = true;
            simqvfr::logf("ace framegen: %s %d's first vectors handed over (view %d): %ux%u (ours at 0,0, copied from %s at "
                          "%u,%u and %s at %u,%u%s), format %d and %d (the sources' %d and %d, %u and %u sample(s)), the "
                          "render %ux%u; NGX's jitter %.4f,%.4f (told %.0f%% of x) -> the content's shift %.4f,%.4f texels; "
                          "MV scale %g,%g; depth = %.6g + %.6g / distance (%s); the head's motion left in (the core takes "
                          "it out%s)",
                          focusView ? "focus view" : "eye", eye, view, c.width, c.height, c.motionName.c_str(),
                          c.motionBase[0], c.motionBase[1], c.depth ? c.depthName.c_str() : "no depth", c.depthBase[0],
                          c.depthBase[1], c.depthStaged ? ", the depth-stencil source copied whole into a stage first" : "",
                          static_cast<int>(c.motion->GetDesc().Format),
                          c.depth ? static_cast<int>(c.depth->GetDesc().Format) : 0, c.motionFormat, c.depthFormat,
                          c.motionSamples, c.depthSamples, c.width, c.height, c.jitter[0], c.jitter[1],
                          100.0 * simqvfr::focus_ngx::jitter_x(), out.jitter[0], out.jitter[1], c.motionScale[0],
                          c.motionScale[1], out.depthTerms[0], out.depthTerms[1],
                          fromGame ? "ACE's projection, as the replay read it" : "near 0.1 m ASSUMED: ACE's projection not read yet",
                          focusView ? ", with the focus view's own turn and tangents" : "");
            if (!c.reactive.texture)
                simqvfr::logf("ace framegen: %s %d's first hand-over: no reactive mask (%s)%s",
                              focusView ? "focus view" : "eye", eye, *c.reactive.why ? c.reactive.why : "?",
                              focusView ? ": the core reads the eye's mask in the focus box, through the focus geometry"
                                        : ": its pixels pushed with the vectors (its own line when the mask comes)");
            if (c.motionScale[0] != 1.0f || c.motionScale[1] != 1.0f)
                simqvfr::logf("ace framegen: view %d's vectors carry an MV scale of %g,%g (not 1,1): NOT converted, the "
                              "warp reads them as render pixels towards the frame before",
                              view, c.motionScale[0], c.motionScale[1]);
            // Where the periphery's depth edge sits against its vectors': ACE's MSAA (a resolved depth against a
            // velocity of another sample would put a car's depth edge off its vectors' edge).
            if (view == 0) {
                const std::string targets = simqvfr::replay_probe_msaa_note();
                const bool multisampled = targets.find(" 2 sample(s)") != std::string::npos ||
                                          targets.find(" 4 sample(s)") != std::string::npos ||
                                          targets.find(" 8 sample(s)") != std::string::npos;
                simqvfr::logf("ace framegen: msaa: the periphery's depth %s is %u sample(s), its vectors %s %u sample(s); "
                              "ACE's %s%s",
                              c.depthName.c_str(), c.depthSamples, c.motionName.c_str(), c.motionSamples,
                              targets.empty() ? "targets not seen by the replay yet" : targets.c_str(),
                              multisampled ? " (multisampled targets: ACE resolves them itself into what DLSS reads; how it "
                                             "combines a pixel's samples isn't known here)"
                                           : "");
            }
        }
        // The reactive mask's source, logged with its first hand-over per view (it may come a frame or two after the
        // vectors: its state is seen in a transition of ACE's first).
        if (c.reactive.texture && !reactiveSaid_[view]) {
            reactiveSaid_[view] = true;
            simqvfr::logf("ace framegen: %s %d's reactive mask handed over (view %d, hand-over %llu): ACE's DLSS bias mask "
                          "%s, format %d (ours %d), %ux%u, its eye's %ux%u from %u,%u into ours at 0,0; the warp keeps frame "
                          "N's own pixel by its value where it's over framegen_reactive_threshold (its nonzero share: the "
                          "core's read-back line)",
                          focusView ? "focus view" : "eye", eye, view,
                          static_cast<unsigned long long>(handOvers_[focusView]), c.reactive.name.c_str(),
                          c.reactive.format, static_cast<int>(c.reactive.texture->GetDesc().Format), c.reactive.sourceW,
                          c.reactive.sourceH, c.width, c.height, c.reactive.base[0], c.reactive.base[1]);
        }
        noReactive_[focusView] += c.reactive.texture ? 0 : 1;
        // The glass inputs: their first hand-over per view (sources, formats, states, region), or why there are none (the
        // first time, then each time that changes: a breadcrumb per state, not per frame).
        if (mask & simqvfr::focus_ngx::kAceMaskGlass) {
            const std::string glassNow = c.glass.opaque ? std::string("with") : std::string(c.glass.why ? c.glass.why : "?");
            if (glassNow != glassSaid_[view]) {
                glassSaid_[view] = glassNow;
                if (c.glass.opaque)
                    simqvfr::logf("ace framegen: %s %d's glass inputs handed over (view %d, hand-over %llu): before its "
                                  "translucent layers %s (format %d, %ux%u, state 0x%x), after them %s (format %d, %ux%u, "
                                  "state 0x%x), the view's %ux%u from %u,%u into ours at 0,0 (ours format %d and %d): the "
                                  "warp's glass mask is where they differ (framegen_glass_mode, framegen_glass_threshold)",
                                  focusView ? "focus view" : "eye", eye, view,
                                  static_cast<unsigned long long>(handOvers_[focusView]), c.glass.opaqueName.c_str(),
                                  c.glass.opaqueFormat, c.glass.opaqueW, c.glass.opaqueH, c.glass.opaqueState,
                                  c.glass.composedName.c_str(), c.glass.composedFormat, c.glass.composedW,
                                  c.glass.composedH, c.glass.composedState, c.width, c.height, c.glass.base[0],
                                  c.glass.base[1], static_cast<int>(c.glass.opaque->GetDesc().Format),
                                  static_cast<int>(c.glass.composed->GetDesc().Format));
                else
                    simqvfr::logf("ace framegen: %s %d: no glass inputs (view %d, hand-over %llu): %s; its glass not held",
                                  focusView ? "focus view" : "eye", eye, view,
                                  static_cast<unsigned long long>(handOvers_[focusView]), glassNow.c_str());
            }
            noGlass_[focusView] += c.glass.opaque ? 0 : 1;
        }
        stale_[focusView] += out.fresh ? 0 : 1;
        // Which frame the vectors belong to: the evaluation's number against the xrEndFrame they go out with (one
        // evaluation per eye per frame: the numbers step by 2 a frame; a jump past that is a frame ahead or behind).
        uint64_t& n = handOvers_[focusView];
        if (n < 8 || n % 900 == 0)
            simqvfr::logf("ace framegen: hand-over %llu: %s %d, NGX evaluation %llu, the layer's xrEndFrame %llu, the "
                          "evaluation's frame time %.2f ms, %s",
                          static_cast<unsigned long long>(n), focusView ? "focus view" : "eye", eye,
                          static_cast<unsigned long long>(c.sequence), static_cast<unsigned long long>(endFrames_),
                          c.frameTime, out.fresh ? "fresh" : "NOT fresh (no new evaluation since the hand-over before)");
        if (++n % 900 == 0)
            simqvfr::logf("ace framegen: %llu %s handed over so far (%llu not fresh: no new evaluation since the one "
                          "before; %llu without a reactive mask, %llu without the glass inputs; mask %s), %llu %s",
                          static_cast<unsigned long long>(n), focusView ? "focus views" : "eyes",
                          static_cast<unsigned long long>(stale_[focusView]),
                          static_cast<unsigned long long>(noReactive_[focusView]),
                          static_cast<unsigned long long>(noGlass_[focusView]),
                          simqvfr::focus_ngx::ace_framegen_mask_name(mask),
                          static_cast<unsigned long long>(focusView ? simqvfr::focus_ngx::framegen_focus_copies_made()
                                                                    : simqvfr::focus_ngx::framegen_copies_made()),
                          focusView ? "focus frames copied after our focus DLSS" : "copies made after ACE's evaluations");
        return true;
    }

private:
    // The multi-view path's view `view` as the core supplies it; its first hand-over per view logged with ACE's own
    // NGX jitter as the content's shift beside the core's (their cross-check).
    bool core_view(const SqvfrD3D12MultiView* t, int view, simqvfr::games::FramegenView& out) {
        if (view < 0 || view > 3) return false;
        SqvfrFramegenView v{sizeof(SqvfrFramegenView)};
        if (!t->framegen_view(view, &v) || v.api != 1) return false;
        out.motion12 = static_cast<ID3D12Resource*>(v.motion);
        out.depth12 = static_cast<ID3D12Resource*>(v.depth);
        out.reactive12 = static_cast<ID3D12Resource*>(v.reactive);
        out.motionState = v.motionState;
        out.depthState = v.depthState;
        out.reactiveState = v.reactiveState;
        out.width = v.width;
        out.height = v.height;
        out.viewWidth = v.viewWidth;
        out.viewHeight = v.viewHeight;
        out.depthTerms[0] = v.depthTerms[0];
        out.depthTerms[1] = v.depthTerms[1];
        out.fresh = v.fresh != 0;
        out.headRemoved = v.headRemoved != 0;
        out.jitter[0] = v.jitter[0];
        out.jitter[1] = v.jitter[1];
        out.reactiveBits = v.reactiveBits;
        out.frameTimeMs = v.frameTimeMs;
        // (under ACE's FSR the core hands its dispatch's frame delta: an NGX evaluation of before isn't this frame's)
        const bool fsr = fsr_upscales_now();
        if (out.frameTimeMs <= 0 && !fsr) {
            simqvfr::focus_ngx::EyeEval ft;
            if (simqvfr::focus_ngx::latest(view & 1, ft) && ft.hasFrameTime && ft.frameTime > 0)
                out.frameTimeMs = ft.frameTime;
        }
        if (!coreSaid_[view]) {
            coreSaid_[view] = true;
            const int eye = view & 1;
            simqvfr::focus_ngx::EyeEval e;
            float content[2] = {};
            const bool ngx = !fsr && simqvfr::focus_ngx::latest(eye, e);
            if (ngx) simqvfr::focus_ngx::framegen_content_jitter(eye, e.jitter, content);
            simqvfr::logf(
                "ace framegen: multi-view: %s %d's first inputs from the core (view %d): %ux%u, depth %s "
                "(%.6g + %.6g / distance), reactive mask %s; jitter %.4f,%.4f texels (the core's, from ACE's "
                "drawn projections%s); ACE's NGX jitter %s%.4f,%.4f -> its content shift by the replay's rule "
                "%.4f,%.4f eye px (cross-check); %s",
                view >= 2 ? "focus view" : "eye", eye, view, v.width, v.height, v.depth ? "handed" : "NONE",
                v.depthTerms[0], v.depthTerms[1], v.reactive ? "handed" : "none", v.jitter[0], v.jitter[1],
                view >= 2 ? ", times the focus density" : "",
                fsr   ? "(none: ACE's FSR upscales, its told jitter checked in the core's focus aa lines) "
                : ngx ? ""
                      : "(not seen yet) ",
                e.jitter[0], e.jitter[1], content[0], content[1], v.fresh ? "fresh" : "not fresh");
        }
        return true;
    }
    bool coreSaid_[4] = {};
    // ace_framegen_mask as the ini has it now (read again about once a second; a change logged).
    int mask_now() {
        const ULONGLONG now = GetTickCount64();
        if (maskReadAt_ && now - maskReadAt_ < 1000)
            return mask_;
        maskReadAt_ = now;
        std::wstring ini;
        {
            std::lock_guard guard(iniMutex);
            ini = framegenIni;
        }
        wchar_t text[32] = {}, glassMode[32] = {};
        if (!ini.empty()) {
            GetPrivateProfileStringW(L"experiment", L"ace_framegen_mask", L"flags", text, 32, ini.c_str());
            GetPrivateProfileStringW(L"experiment", L"framegen_glass_mode", L"", glassMode, 32, ini.c_str());
        }
        const int mask = simqvfr::focus_ngx::ace_framegen_mask_of(text);
        // The glass inputs' per-frame copies only while something reads them (the mask hands them, or the hold is on).
        simqvfr::focus_ngx::set_framegen_glass(
            simqvfr::focus_ngx::ace_glass_copies_needed(mask, simqvfr::focus_ngx::ace_glass_mode_on(glassMode)));
        if (mask != mask_ || !maskSaid_) {
            simqvfr::logf("%sace framegen: ace_framegen_mask=%s: %s", maskSaid_ ? "live: " : "experiment: ",
                          simqvfr::focus_ngx::ace_framegen_mask_name(mask),
                          mask == simqvfr::focus_ngx::kAceMaskGlass
                              ? "the glass inputs (the scene before and after its translucent layers) to frame generation; "
                                "ACE's bias mask post_process_flags not handed over"
                          : mask == simqvfr::focus_ngx::kAceMaskFlags
                              ? "ACE's bias mask post_process_flags as the reactive mask (framegen_reactive_bits reads "
                                "it); no glass inputs"
                              : "both the glass inputs and ACE's bias mask post_process_flags");
            maskSaid_ = true;
        }
        mask_ = mask;
        return mask_;
    }
    ULONGLONG maskReadAt_ = 0;
    int mask_ = simqvfr::focus_ngx::kAceMaskFlags;
    bool maskSaid_ = false;
    std::string glassSaid_[4];
    uint64_t noGlass_[2] = {};
    mutable std::atomic<bool> vectorsSaid_{false};
    uint64_t handed_[4] = {};
    bool said_[4] = {}, reactiveSaid_[4] = {};
    uint64_t handOvers_[2] = {}, stale_[2] = {}, noReactive_[2] = {};  // the eyes', the focus views'
    uint64_t endFrames_ = 0;
};

}  // namespace

void set_framegen_ini(const wchar_t* ini) {
    std::lock_guard guard(iniMutex);
    framegenIni = ini ? ini : L"";
}

simqvfr::games::GameAdapter& adapter() {
    static AceAdapter a;
    return a;
}

}  // namespace ace
