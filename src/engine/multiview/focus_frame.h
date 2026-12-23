// What other files use from focus_frame.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/start.h"

namespace simqvfr::mv12 {

extern std::atomic<uint32_t> compFailNext;
extern std::atomic<uint64_t> compSettleMs;
extern FocusTexturesPlan compPlan;
extern std::shared_ptr<const CompSet> compNow;
extern std::weak_ptr<const CompSet> compFreedWatch;
// Video memory short at a set's size change: the old set let go first, the new one made once the GPU is done with it
// (DropFirst), the last good focus image held meanwhile (final_publish reads compDropHold).
extern DropFirst compDropFirst;
extern std::atomic<bool> compDropHold;
extern std::atomic<int> compDropShortForTests;     // (the tests) 0 measured, 1 short, 2 room
extern std::atomic<bool> compDropHoldOffForTests;  // (the tests' control: the image not held while it waits)
extern std::atomic<bool> compModWaitOffForTests;   // (the tests' control: the mod's waits not allowed for)
// A set replaced (frame()'s publication): said once when lists closed and not submitted still hold it kCompHeldFrames
// later (a list that used a set keeps it until it is submitted or reset: it may still be executed).
struct CompRetired {
    std::weak_ptr<const CompSet> set;
    uint64_t at = 0, epoch = 0, bytes = 0;
    uint32_t w = 0, h = 0;
};
extern std::vector<CompRetired> compRetired;
void comp_watch_retired(const std::shared_ptr<const CompSet>& old);
extern bool liveWantsSet;
extern const char* liveSetWhy;
extern std::atomic<uint64_t> liveAtlasSig;  // (live eyes: the eye atlas's rooms as comp_frame last saw them)
extern std::atomic<bool> liveAtlasMsaa;     // (... and whether any of them is multisampled)
extern std::atomic<bool> compMsaaOn;        // ([experiment] ace_multiview_focus_textures_msaa)
extern std::atomic<bool> compTooSmallOld, liveOrderOld;
extern std::atomic<bool> focusUpscaleKey, focusJitterKey, focusMipKey;
extern std::atomic<uint8_t> upGateHold;
extern std::atomic<bool> upStateSeen;
extern std::atomic<float> upStateAsked;
extern std::atomic<uint8_t> upStateOff;
extern std::atomic<uint32_t> upStateDrawn, upStateOut;
extern std::atomic<uint32_t> upStateAskedSize;  // (width << 16 | height; 0: not capped)
extern std::atomic<bool> upStateMsaa;
extern UpscaleGate upGate;
extern std::atomic<bool> upGateOpenForTests;
extern std::atomic<bool> upMsaaCheckOffForTests;
void up_second_log();
extern std::atomic<bool> upIdleRuleOffForTests;
extern std::atomic<uint64_t> upGateRuns;
extern std::atomic<bool> upStaleGateForTests;
float comp_share(const Geometry& g);
void comp_frame(Geometry& g);

namespace impl {

void group_said(bool change);
void group_second();

}  // namespace impl
void comp_second();
extern LiveSettle liveSettle;

}  // namespace simqvfr::mv12
