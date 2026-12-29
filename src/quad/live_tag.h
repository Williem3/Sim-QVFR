// The live periphery on ACE's API path: the size each released eye image's final pass was drawn at (the core's
// image_live_tag). A frame that isn't composed goes out at that size (the eyes packed side by side at the live width),
// and the compositor reads the eyes by it rather than by the frame's shares, which can be another frame's.
#pragma once

#include <cstdint>
#include <cstring>

namespace simqvfr {

struct LiveTag {
    uint32_t w = 0, h = 0, launchW = 0, launchH = 0;  // (w, h 0: the launch size)
    bool known = false;                               // (false: never tagged; the frame's shares stand)
    bool below() const { return known && launchW && launchH && w && h && (w < launchW || h < launchH); }
    // (as the core's LiveEyes::fx/fy: the same float the frame's shares give for the same region)
    float fx() const { return below() ? static_cast<float>(static_cast<double>(w) / launchW) : 1.0f; }
    float fy() const { return below() ? static_cast<float>(static_cast<double>(h) / launchH) : 1.0f; }
};

// Eye e's rect in the packed image (x, y, w, h): at e x the live width.
inline void live_tag_rect(const LiveTag& t, uint32_t eye, int32_t (&r)[4]) {
    r[0] = static_cast<int32_t>(eye * t.w), r[1] = 0, r[2] = static_cast<int32_t>(t.w),
    r[3] = static_cast<int32_t>(t.h);
}

// The shares the compositor reads each eye by: the tag's when the image was drawn below its launch size, else the
// frame's (eye_region) as before: a launch-size tag never overrides them.
inline void live_tag_shares(const LiveTag& t, float regionX, float regionY, float& fx, float& fy) {
    if (t.below())
        fx = t.fx(), fy = t.fy();
    else
        fx = regionX, fy = regionY;
}

// Eye e's region of the two-eye image (u0, v0, du, dv) at those shares.
inline void live_tag_outer(int eye, float fx, float fy, float (&out)[4]) {
    out[0] = 0.5f * static_cast<float>(eye) * fx, out[1] = 0, out[2] = 0.5f * fx, out[3] = fy;
}

// A run of frames not composed with focus views while the eyes are below their launch size (sent at the tag's rects,
// or composed alone): one line when it ends (a composed frame, a frame at the launch size, another reason, way or
// size). `reason` must be a literal (null: no such frame). step: true when the run before ended (`ended` filled).
struct UncomposedRun {
    struct Frame {
        const char* why = nullptr;
        bool alone = false;  // (the eyes composed alone, else ACE's layer at the tag's rects)
        uint32_t w = 0, h = 0;
        int32_t rect[4] = {};  // (eye 0's rect sent)
    };
    struct Ended {
        Frame at;
        uint64_t frames = 0, run = 0;
    };
    Frame now;
    uint64_t frames = 0, runs = 0;
    bool step(const Frame& f, Ended& ended) {
        const bool same = now.why && f.why && std::strcmp(now.why, f.why) == 0 && now.alone == f.alone &&
                          now.w == f.w && now.h == f.h;
        if (same) {
            ++frames;
            return false;
        }
        const bool endedOne = now.why != nullptr;
        if (endedOne) ended = {now, frames, runs};
        now = f, frames = f.why ? 1 : 0;
        if (f.why) ++runs;
        return endedOne;
    }
};

}  // namespace simqvfr
