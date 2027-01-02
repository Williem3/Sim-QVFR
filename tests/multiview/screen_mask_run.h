// What other files use from screen_mask_run.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

constexpr double kMaskEdgePx = 34.5;
// One run's switches: the masks; the material stereo (doubled by its twin through focus_pass: ACE's path) or per eye;
// its sampler linear; frames in flight (three lists, no wait per frame); once resolved, the mask texture let go by the
// game and made again at the same bindless index, then the lists moved to a heap made after that; the producer's depth
// a texture that isn't a room (its redraw must be refused).
struct MaskCase {
    bool on = true, stereo = false, linear = false, inFlight = false, churn = false, nonRoomDepth = false;
    // ACE's: the mask drawn at half resolution (half the atlas each way: never a room), and another pipeline reading
    // the depth room (the hi-Z) through the same register in turn with the materials.
    bool halfRes = false;
    bool hizFirst = false;  // (halfRes) the hi-Z reader always before the materials, one root signature for both
    bool decoy = false;     // (halfRes) a pass of the producer's shape into another plain target, a depth bound
    // ACE's: the producer also reads normals at the eye-atlas UV from a texture that isn't a room (the eye's size
    // only): read at the eye's resolution, the depth (a room) from slice 1
    bool normals = false;
    uint32_t tail = 0;   // the heap tail a grown heap gets (0: as without the tests' limit), as ACE's near the limit
    int postPasses = 0;  // then frames in flight with this many post passes each (doubled on slice 1, the chain on)
    bool p6 = false;     // then a few frames in the GPU profile's P6 (the masks off), then back to P0
    // (stereo) focus culling's split for the material (mode 2, its flag twin); then the producer no longer drawn (its
    // mask kept, never cleared): no slot resolved, as ACE's race; masksBlock the control (the old blocker)
    uint32_t split = 0;
    bool producerStops = false, masksBlock = false;
    bool writers = false;  // ace_multiview_mask_writers on for the run
    // ace_multiview_focus_textures on, the density past what the eye holds: the focus views in focus textures, the
    // mask's too (a room's, or ours one slice of their size); `scaleOff` the control: the store scale left at 1
    bool focusTextures = false, scaleOff = false;
    double density = 4.0;
    // (stereo) the material drawn by an ExecuteIndirect whose commands set its root CBV, two a call (ACE's scene);
    // `ungrouped`: focus groups off for the run (per draw)
    bool indirect = false, ungrouped = false;
    // (stereo, direct) the material drawn twice, the second through another copy of its constants: a mask index
    // copied while a group is open (drawn first, kGrpOurs); `sameBuffer` the control (the first buffer again)
    bool twoBuffers = false, sameBuffer = false;
    // live eyes at this share (0: off): the producer's uvScaleAndOffset ruled as ACE's (x, y by the share), the depth
    // pass and the material kept; the eyes drawn into the region, the focus views as at the launch size
    double live = 0;
    // ACE's screen-space reads that aren't SV_Position / k (an offset, a march): the material's mask read at
    // (SV_Position + a quarter pixel) / screen, never one of our mask reads (the game's read at the mapped position)
    bool offsetRead = false;
    // ([experiment] ace_multiview_shadow_dump) its live dump asked once the eyes are live; `dumpAfterFrame` the
    // after-frame read only (the control)
    bool dump = false, dumpAfterFrame = false;
    bool dumpEyeOnlyOff = false;  // (the refused rung's control: no read after a refused producer's eye draw)
    // ACE's under MSAA: the scene drawn into a multisampled depth, and the producer's depth made from it by a compute
    // pass, on a list closed before the producer's is recorded and submitted only with it (ACE records on several
    // threads), so no state is carried exactly into the producer's list. `fillOwnList` ace_msaa_depth_fill_own_list.
    bool msaa = false, fillOwnList = true;
};
struct MaskRun {
    int focusWrong = -1, eyesWrong = -1;
    int quadWrong[4] = {-1, -1, -1, -1};  // focus pixels wrong by quadrant of the focus view (top left, top right, ...)
    bool liveOn = false;                  // (live) the region drawn and not held at the end
    int dumpNotRead = -1, dumpWritten = -1;  // (dump) its shots not read, its files and row sets written
    int magnifiedWrong = -1;
    int launchLayoutWrong =
        -1;  // (live) ... against the eye mask at their eye pixel of the launch layout (the control)    // focus pixels that aren't the eye mask at their eye pixel (0: the eye mask magnified)
    int otherIndexWrong = -1;   // (on) the material's index changed to another slot naming the same texture
    double edge[2] = {-1, -1};  // each eye's edge (world x) as its focus view shows it
    uint32_t pixels = 0;
    mv::ScreenMaskCounts counts;
    uint64_t refused = 0;  // producer redraws refused in this run
    int errors = -1;
    bool held = false;     // (churn) the let-go texture still referenced by us when the game released it
    bool removed = false;  // the device removed
    int churnWrong = -1;   // (churn) focus pixels wrong at the end, after the new texture and the later heap
    int hizWrong = -1;     // (halfRes) the hi-Z reader's focus pixels that aren't its eye's texture at their eye pixel
    uint32_t hizPixels = 0;
    uint64_t postDoubled = 0, postRingFull = 0, postHeld = 0;  // (postPasses) over the loaded frames
    int postFrames = 0;
    bool tables = false;  // the heap got our mask tables
    // (p6) in P6: focus pixels against the analytic mask and the eye mask magnified, producer refusals counted; then
    // back in P0: focus pixels against the analytic mask
    int p6Wrong = -1, p6Magnified = -1, p6BackWrong = -1;
    uint64_t p6Refused = 0;
    // (producerStops) after it stopped: focus pixels against the eye mask magnified, the slots resolved, the blockers
    // and split draws with the eye masks over those frames, the focus views still shown
    int stopMagnified = -1;
    uint64_t stopBits = ~0ull, stopBlockers = 0, stopEyeMasks = 0, splitDraws = 0;
    bool stopReady = false;
    std::vector<float> focusPx;              // the focus views as measured
    uint64_t grouped = 0, keptIndirect = 0;  // focus draws drawn by groups, ExecuteIndirects kept per draw
    uint64_t oursFlushes = 0;                // groups drawn for our own work (a mask index copy)
};
MaskRun screen_mask_run(Run& r, const std::function<int(const char*)>& errors, const MaskCase& mc);

}  // namespace mv12test
