// ACC's room (api_focus.h, R2): the focus views drawn beside the eyes in ACC's own targets, so NVIDIA's multi-view
// rendering (or instancing) draws each eye and its focus view in one pass. ACC's targets are made larger than its eyes
// (its render size above its output with its DLSS on, or a larger size offered by the layer with it off), the eyes
// drawn at their output size in the corner, the focus pair beside them. Pure maths, tested over the settings' range
// (tests/acc_room_plan_test.cpp): every periphery, focus box and density a player can pick keeps the room (2026-11-28:
// a fixed 200% cap dropped MVR at a low periphery or a big focus box).
#pragma once

#include <algorithm>
#include <cmath>

namespace acc {

// The room's size: ACC's targets as a multiple of its eyes (both axes: UE scales them together), from the layout's
// fractions of the native eye (`outer*` the periphery, `focus*` each focus view as drawn), at most `maxFactor`. Beside
// the pair of eyes: room for the pair of focus views (5% more, for the box or density raised live) and a few pixels;
// the focus view's height within the targets' height.
struct RoomFactor {
    double factor = 1;    // ACC's targets / its eyes
    double asked = 1;     // what the layout asked for
    bool capped = false;  // asked above maxFactor: the focus views are drawn smaller to fit (room_fit_scale)
};
inline RoomFactor plan_room_factor(double outerW, double outerH, double focusW, double focusH, double maxFactor) {
    RoomFactor r;
    if (!(outerW > 0) || !(outerH > 0) || !(focusW > 0) || !(focusH > 0))
        return r;
    double f = std::max(1.0 + 1.05 * focusW / outerW + 0.01, 1.05 * focusH / outerH);
    f = std::ceil(f * 100) / 100;
    r.asked = f;
    r.capped = f > maxFactor;
    r.factor = std::max(1.0, std::min(f, maxFactor));
    return r;
}

constexpr int kRoomAlign = 16;  // the room's left edge on a 16-pixel step (api_focus/mvr.cpp mvr_room_x)
// The room's left edge in ACC's targets: past both eyes (drawn at `eyeW`, `gap` apart) and a margin.
inline int room_x(int eyeW, int gap) { return (2 * eyeW + gap + 16 + kRoomAlign - 1) / kRoomAlign * kRoomAlign; }

// How much the focus views' drawn size (each `focusW` x `focusH`, `pairGap` apart) must shrink to fit the room in
// targets of `bufferW` x `bufferH` holding eyes of `eyeW` (`gap` apart): 1 when they fit as they are. The focus
// views' upscaler (Sim-QVFR's DLSS on them) brings them to their shown size.
inline double room_fit_scale(double bufferW, double bufferH, int eyeW, int gap, int focusW, int focusH, int pairGap) {
    if (!(bufferW > 0) || !(bufferH > 0) || focusW <= 0 || focusH <= 0)
        return 1;
    const double availW = bufferW - room_x(eyeW, gap) - pairGap;
    const double s = std::min({1.0, availW / (2.0 * focusW), bufferH / focusH});
    return s > 0 ? s : 0;
}

// UE's PrevScreenPositionScaleBias (scale x, scale y, bias x, bias y) for a draw in R2's cut: last frame's colour the
// translucency's reflections read is ACC's previous DLSS OUTPUT, which the cut never shrinks (the eyes at their output
// size whatever the periphery), so the rule follows the output, not the cut: across, the eye's View width to its output
// width (as the cut at 100%); down, as ACC wrote it. 2026-11-28: taken through the cut's map it followed the cut, and
// below the launch periphery the glass read last frame's colour from the wrong place (frosted where the eye is glossy).
inline void cut_prev_screen_rule(const float (&src)[4], double outputW, double viewW, float (&out)[4]) {
    const double k = outputW > 0 && viewW > 0 ? outputW / viewW : 1.0;
    out[0] = static_cast<float>(src[0] * k);
    out[1] = src[1];
    out[2] = static_cast<float>(src[2] * k);
    out[3] = src[3];
}

// The focus views' sizes for one layout (api_focus/focus_box.cpp focus_for): each shown at outW x outH (the layer composes them
// there), drawn at the DLSS mode's share of it (focusScale percent) and smaller still to fit the room beside the eyes,
// the focus pair's HZB and the twins already made (a live change keeps them: capW..capOutH, 0: none yet), our DLSS
// bringing them up to 3x (`upscaler`); past that the shown size comes down too (the density limited). The twins'
// capacity only bounds the drawn size where our DLSS can still bring it up to the shown size: else the sizes go past the
// twins and everything is made again (withinCapacity false), rather than a lower density than asked.
struct FocusSizingIn {
    int outW = 0, outH = 0;  // asked (on the 4n+2 grid, within the atlas's limit)
    int focusScale = 100;    // the drawn share, percent (our DLSS's mode)
    bool room = false;       // ACC's targets hold the room beside the eyes
    double bufferW = 0, bufferH = 0;
    int eyeOut = 0, eyeGap = 2;  // the eyes' output width and the gap between them
    unsigned hzbW = 0, hzbH = 0;  // the main HZB (0: unknown)
    int roomMaxW = 0, roomMaxH = 0;  // the room as room_fits measured it (0: not yet)
    int capW = 0, capH = 0, capOutW = 0, capOutH = 0;  // the twins as made (0: none)
    bool upscaler = false;   // our DLSS runs (ACC's on): drawn sizes brought up to 3x
};
struct FocusSizing {
    int focusW = 0, focusH = 0, outW = 0, outH = 0;
    double fit = 1;              // the drawn size's shrink (1: none)
    bool densityLimited = false;  // outW below the asked
    bool withinCapacity = false;  // inside the twins as made (nothing made again)
};
inline int round_4n2(double w) { return std::max(16, 4 * static_cast<int>(std::lround((w - 2) / 4.0)) + 2); }
inline int floor_4n2(double w) { return std::max(16, 4 * static_cast<int>(std::floor((w - 2) / 4.0)) + 2); }
inline FocusSizing plan_focus_size(const FocusSizingIn& in, int pairGap = 2, int roomMargin = 16) {
    FocusSizing r;
    r.outW = in.outW;
    r.outH = in.outH;
    r.focusW = in.focusScale >= 100 ? in.outW : round_4n2(in.outW * in.focusScale / 100.0);
    r.focusH = in.focusScale >= 100 ? in.outH : std::max(16, static_cast<int>(std::lround(in.outH * in.focusScale / 100.0)));
    const bool cap = in.capW > 0 && in.capH > 0;
    if (in.room || (in.hzbW && in.hzbH) || cap) {
        double fit = in.room ? room_fit_scale(in.bufferW, in.bufferH, in.eyeOut, in.eyeGap + roomMargin, r.focusW, r.focusH,
                                              pairGap)
                             : 1.0;
        if (in.hzbW && in.hzbH)
            fit = std::min({fit, (static_cast<double>(in.hzbW) - 2) / r.focusW, 2.0 * in.hzbH / r.focusH});
        if (in.room && in.roomMaxW > 0 && in.roomMaxH > 0)
            fit = std::min({fit, static_cast<double>(in.roomMaxW) / r.focusW, static_cast<double>(in.roomMaxH) / r.focusH});
        const int maxUp = in.upscaler ? 3 : 1;  // (DLSS's ultra performance ratio)
        if (cap) {
            // Within the twins where our DLSS still brings the views to their shown size
            const double capFit = std::min({fit, static_cast<double>(in.capW) / r.focusW, static_cast<double>(in.capH) / r.focusH});
            const int w = floor_4n2(r.focusW * capFit), h = std::max(16, static_cast<int>(std::floor(r.focusH * capFit)));
            if (capFit < fit && maxUp * w >= r.outW && maxUp * h >= r.outH)
                fit = capFit;
        }
        if (fit < 0.999 && fit > 0) {
            const int shrunkW = floor_4n2(r.focusW * fit);
            const int shrunkH = std::max(16, static_cast<int>(std::floor(r.focusH * fit)));
            if (maxUp * shrunkW < r.outW || maxUp * shrunkH < r.outH) {
                r.outW = std::min(r.outW, floor_4n2(maxUp * shrunkW));
                r.outH = std::min(r.outH, maxUp * shrunkH);
            }
            r.fit = fit;
            r.focusW = shrunkW;
            r.focusH = shrunkH;
            r.densityLimited = r.outW < in.outW;
        }
    }
    r.withinCapacity = cap && r.focusW <= in.capW && r.focusH <= in.capH && r.outW <= in.capOutW && r.outH <= in.capOutH;
    return r;
}

}  // namespace acc
