#include "adapter.h"

#include "../../log.h"
#include "focus_images.h"
#include "game.h"
#include "replay_probe.h"

namespace ace {
namespace {

using simqvfr::Views4Frame;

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
};

}  // namespace

simqvfr::games::GameAdapter& adapter() {
    static AceAdapter a;
    return a;
}

}  // namespace ace
