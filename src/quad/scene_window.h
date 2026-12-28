// The frame that actually went to the runtime. Unsupported adapters may lack a record or usable UVs.
// Preserve their diagnostics rather than treating missing metadata as a menu.
#pragma once

#include <cstdint>

namespace simqvfr {

enum class SceneEvidence { Absent, Unknown, Present };

inline SceneEvidence scene_record(bool recorded, bool eyesOnly) {
    if (eyesOnly)
        return SceneEvidence::Absent;
    return recorded ? SceneEvidence::Present : SceneEvidence::Unknown;
}

// In an eyes-only atlas the focus views are crops of the eyes themselves. Inspect the adapter's
// existing (x, y, width, height) UVs without assuming a texture size or another call into the game.
inline SceneEvidence scene_atlas(const float (&uv)[4][4]) {
    constexpr float epsilon = 1e-5f;
    bool crops = true;
    for (int eye = 0; eye < 2; ++eye) {
        const float* outer = uv[eye];
        const float* focus = uv[eye + 2];
        for (int axis = 0; axis < 2; ++axis) {
            if (!(outer[axis + 2] > 0 && focus[axis + 2] > 0))
                return SceneEvidence::Unknown;
            crops &= focus[axis] >= outer[axis] - epsilon &&
                     focus[axis] + focus[axis + 2] <= outer[axis] + outer[axis + 2] + epsilon;
        }
    }
    return crops ? SceneEvidence::Absent : SceneEvidence::Present;
}

struct SceneFrame {
    SceneEvidence evidence = SceneEvidence::Absent;  // no projection at all, e.g. while loading

    void observe(SceneEvidence layer) {
        if (layer > evidence)
            evidence = layer;
    }
};

inline bool scene_window_excluded(bool menuOpen, uint64_t missing) {
    return menuOpen || missing > 0;
}

class SceneWindow {
  public:
    void submit(bool measured, SceneEvidence scene) {
        if (measured && scene == SceneEvidence::Absent)
            ++missing_;
    }

    uint64_t take() {
        const uint64_t n = missing_;
        missing_ = 0;
        return n;
    }

  private:
    uint64_t missing_ = 0;
};

}  // namespace simqvfr
