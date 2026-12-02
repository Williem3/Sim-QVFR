#include "adapter.h"

#include <atomic>
#include <cmath>
#include <string>

#include "../../log.h"
#include "../../probe/focus_ngx.h"
#include "../../probe/framegen_copy.h"
#include "focus_images.h"
#include "game.h"
#include "replay_probe.h"

namespace ace {
namespace {

using simqvfr::Views4Frame;

// ACE's near plane where its projection hasn't been read yet (the replay's fixation reads it: 0.1 m in every ACE log
// so far, reversed depth = -0.000007 + 0.100001 / distance).
constexpr double kAssumedNearM = 0.1;

// ACE's QVFR is the API path (replay_probe.h): ACE renders its own two eyes, the focus views are replayed at the
// Direct3D 12 level, and the layer runs as mode=off underneath (layer/config.cpp). Nothing of the layer's views4 runs for
// ACE, so its views4 calls here have nothing to do.
class AceAdapter final : public simqvfr::games::GameAdapter {
public:
    const simqvfr::games::GameInfo* info() const override { return &kGame; }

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
        simqvfr::focus_ngx::FramegenCopy c;
        if (view < 0 || view > 3 || !simqvfr::focus_ngx::framegen_copy(view, c))
            return false;
        const bool focusView = view >= 2;
        const int eye = view & 1;
        out.motion12 = c.motion;
        out.depth12 = c.depth;
        out.motionState = out.depthState = static_cast<int>(simqvfr::focus_ngx::kFramegenState);
        // The reactive mask (particles, smoke, spray: kept where frame N drew them): ACE's own DLSS bias mask, copied
        // with the eye's vectors; none for the focus views (our focus DLSS gets none: the core reads the eye's there).
        out.reactive12 = c.reactive.texture;
        out.reactiveState = static_cast<int>(simqvfr::focus_ngx::kFramegenState);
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
                          "before; %llu without a reactive mask), %llu %s",
                          static_cast<unsigned long long>(n), focusView ? "focus views" : "eyes",
                          static_cast<unsigned long long>(stale_[focusView]),
                          static_cast<unsigned long long>(noReactive_[focusView]),
                          static_cast<unsigned long long>(focusView ? simqvfr::focus_ngx::framegen_focus_copies_made()
                                                                    : simqvfr::focus_ngx::framegen_copies_made()),
                          focusView ? "focus frames copied after our focus DLSS" : "copies made after ACE's evaluations");
        return true;
    }

private:
    mutable std::atomic<bool> vectorsSaid_{false};
    uint64_t handed_[4] = {};
    bool said_[4] = {}, reactiveSaid_[4] = {};
    uint64_t handOvers_[2] = {}, stale_[2] = {}, noReactive_[2] = {};  // the eyes', the focus views'
    uint64_t endFrames_ = 0;
};

}  // namespace

simqvfr::games::GameAdapter& adapter() {
    static AceAdapter a;
    return a;
}

}  // namespace ace
