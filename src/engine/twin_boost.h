// The twin workers' priority (engine/multiview/twins.cpp): below normal beside the game's own load, as before; at
// normal once the game draws and its stereo draws wait for twins still queued (they get no focus views until theirs
// land: with the machine busy, threads below normal can starve for a minute), back below normal when the queue is
// empty. While they run at normal the headset says shaders are being prepared and how many are left. Pure logic: the
// step the frame thread runs each frame, tested offline (tests/twin_boost_test.cpp).
#pragma once

#include <cstddef>
#include <cstdint>

namespace simqvfr::mv12 {

struct TwinBoostState {
    bool on = false;
    uint64_t onAtMs = 0, noticeAtMs = 0;
    uint64_t madeAtOn = 0;
    uint64_t pendingSeen = 0;  // the count of stereo draws that waited for a twin, at the last step
};
enum class TwinBoostStep : uint8_t { kNone, kStart, kNotice, kEnd };
// `drawn`: the game has drawn its first frame; `left`: twins queued or being made; `pending`: the count (since the
// session) of stereo draws that went without focus views because their twin wasn't made yet; `made`: twins made.
// kStart: to normal priority (say so, show the notice); kNotice: show how many are left again (every `noticeMs`);
// kEnd: the queue empty, back below normal (say so, the notice that the focus view is ready).
inline TwinBoostStep twin_boost_step(TwinBoostState& s, bool drawn, size_t left, uint64_t pending, uint64_t made,
                                     uint64_t nowMs, uint64_t noticeMs = 5000) {
    const bool waited = pending > s.pendingSeen;
    s.pendingSeen = pending;
    if (!s.on) {
        if (!drawn || !left || !waited) return TwinBoostStep::kNone;
        s.on = true;
        s.onAtMs = s.noticeAtMs = nowMs;
        s.madeAtOn = made;
        return TwinBoostStep::kStart;
    }
    if (!left) {
        s.on = false;
        return TwinBoostStep::kEnd;
    }
    if (nowMs - s.noticeAtMs < noticeMs) return TwinBoostStep::kNone;
    s.noticeAtMs = nowMs;
    return TwinBoostStep::kNotice;
}

}  // namespace simqvfr::mv12
