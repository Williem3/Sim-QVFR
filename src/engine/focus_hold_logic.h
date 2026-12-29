// The focus views' size while their focus textures settle (focus_frame.cpp comp_frame): a size that doesn't fit slice
// 1 waits its settle before its textures are made. Drawing that wait at slice 1's capped size makes the mod's upscaler
// a feature for a size thrown away half a second later; the size drawn before is kept instead, when nothing else moved
// (the box, the eye), and the new size comes once, straight from it. Pure logic (no D3D12 calls).
#pragma once

#include <cstdint>

namespace simqvfr::mv12 {

// The focus views as the last frame drew them in slice 1 (no focus textures).
struct FocusDrawn {
    bool have = false;
    uint32_t w = 0, h = 0, eyeW = 0, eyeH = 0;
    double box = 0, boxY = 0;
};
// Whether this frame keeps `last`'s size in place of the capped one: the key on, focus textures needed and none in use,
// the plan waiting (not made, not failed, not refused), the capped size about to be drawn, the box and eye unchanged.
struct FocusHoldFacts {
    bool key = true, need = false, haveSet = false, keep = false, failed = false, refused = false, capped = false;
    uint32_t eyeW = 0, eyeH = 0;
    double box = 0, boxY = 0;
};
inline bool focus_hold_old(const FocusHoldFacts& f, const FocusDrawn& last) {
    return f.key && f.need && !f.haveSet && f.keep && !f.failed && !f.refused && f.capped && last.have && last.w &&
           last.h && last.eyeW == f.eyeW && last.eyeH == f.eyeH && last.box == f.box && last.boxY == f.boxY;
}

}  // namespace simqvfr::mv12
