#include "adapter.h"

#include <atomic>
#include <cmath>

#include "../../log.h"
#include "../../probe/focus_ngx.h"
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
    // evaluations into textures of ours (focus_ngx FramegenCopy), handed over as D3D12 textures. Only while ACE's DLSS
    // runs (made and not released); the eyes only (the focus views are the replay's, without vectors of their own).
    simqvfr::games::FramegenCaps framegen_caps() const override {
        simqvfr::games::FramegenCaps caps;
        const bool running = simqvfr::focus_ngx::framegen_running();
        caps.vectors = caps.depth = running;
        if (running != vectorsSaid_.exchange(running))
            simqvfr::log_line(running ? "ace framegen: ACE's DLSS runs: its vectors and depth go to frame generation"
                                      : "ace framegen: ACE's DLSS off or released: no vectors (frame generation off "
                                        "until it runs again)");
        return caps;
    }
    bool framegen_view(int view, simqvfr::games::FramegenView& out) override {
        out = {};
        simqvfr::focus_ngx::FramegenCopy c;
        if (view < 0 || view > 1 || !simqvfr::focus_ngx::framegen_copy(view, c))
            return false;
        out.motion12 = c.motion;
        out.depth12 = c.depth;
        out.motionState = out.depthState = static_cast<int>(simqvfr::focus_ngx::kFramegenState);
        out.width = out.viewWidth = c.width;
        out.height = out.viewHeight = c.height;
        // Reversed depth (ACE's DLSS feature: DepthInverted): depth = t0 + t1 / distance, from ACE's own projection as
        // the replay read it; else t0 0, t1 the near plane assumed.
        double a = 0, b = 0;
        const bool fromGame = simqvfr::replay_probe_depth_terms(a, b);
        out.depthTerms[0] = fromGame ? a : 0.0;
        out.depthTerms[1] = fromGame ? b : kAssumedNearM;
        // The jitter as the content's shift in the vectors' texels (FramegenView::jitter: the unjittered point at q is
        // drawn at q + jitter). NGX's offset is the sample's, so the content moves the other way; ACE's single-pass
        // stereo draws half the horizontal jitter it reports, and the right eye's vertical jitter the other way round.
        out.jitter[0] = -0.5f * c.jitter[0];
        out.jitter[1] = view == 1 ? c.jitter[1] : -c.jitter[1];
        out.headRemoved = false;  // DLSS's vectors: the camera's motion, the head's with it
        out.fresh = c.sequence != handed_[view];
        handed_[view] = c.sequence;
        if (!said_[view]) {
            said_[view] = true;
            simqvfr::logf("ace framegen: eye %d's first vectors handed over: %ux%u (ours at 0,0, copied from %s at %u,%u and "
                          "%s at %u,%u), format %d and %d, the render %ux%u; NGX's jitter %.4f,%.4f (told %.0f%% of x) -> "
                          "the content's shift %.4f,%.4f texels; MV scale %g,%g; depth = %.6g + %.6g / distance (%s); the "
                          "head's motion left in (the core takes it out)",
                          view, c.width, c.height, c.motionName.c_str(), c.motionBase[0], c.motionBase[1],
                          c.depth ? c.depthName.c_str() : "no depth", c.depthBase[0], c.depthBase[1],
                          static_cast<int>(c.motion->GetDesc().Format),
                          c.depth ? static_cast<int>(c.depth->GetDesc().Format) : 0, c.width, c.height, c.jitter[0],
                          c.jitter[1], 100.0 * simqvfr::focus_ngx::jitter_x(), out.jitter[0], out.jitter[1],
                          c.motionScale[0], c.motionScale[1], out.depthTerms[0], out.depthTerms[1],
                          fromGame ? "ACE's projection, as the replay read it" : "near 0.1 m ASSUMED: ACE's projection not read yet");
            if (c.motionScale[0] != 1.0f || c.motionScale[1] != 1.0f)
                simqvfr::logf("ace framegen: ACE's vectors carry an MV scale of %g,%g (not 1,1): NOT converted, the warp "
                              "reads them as render pixels towards the frame before",
                              c.motionScale[0], c.motionScale[1]);
        }
        stale_ += out.fresh ? 0 : 1;
        // Which frame the vectors belong to: the evaluation's number against the xrEndFrame they go out with (one
        // evaluation per eye per frame: the numbers step by 2 a frame; a jump past that is a frame ahead or behind).
        if (handOvers_ < 8 || handOvers_ % 900 == 0)
            simqvfr::logf("ace framegen: hand-over %llu: eye %d, NGX evaluation %llu, the layer's xrEndFrame %llu, the "
                          "evaluation's frame time %.2f ms, %s",
                          static_cast<unsigned long long>(handOvers_), view, static_cast<unsigned long long>(c.sequence),
                          static_cast<unsigned long long>(endFrames_), c.frameTime,
                          out.fresh ? "fresh" : "NOT fresh (no new evaluation since the hand-over before)");
        if (++handOvers_ % 900 == 0)
            simqvfr::logf("ace framegen: %llu views handed over so far (%llu not fresh: no new evaluation since the one "
                          "before), %llu copies made after ACE's evaluations",
                          static_cast<unsigned long long>(handOvers_), static_cast<unsigned long long>(stale_),
                          static_cast<unsigned long long>(simqvfr::focus_ngx::framegen_copies_made()));
        return true;
    }

private:
    mutable std::atomic<bool> vectorsSaid_{false};
    uint64_t handed_[2] = {};
    bool said_[2] = {};
    uint64_t handOvers_ = 0, stale_ = 0, endFrames_ = 0;
};

}  // namespace

simqvfr::games::GameAdapter& adapter() {
    static AceAdapter a;
    return a;
}

}  // namespace ace
