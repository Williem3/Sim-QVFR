// ACC's API route: the focus box, the pair's layout, the gaze and the fixation depth.
// What the rest of the route (src/games/acc/api_focus/) uses from focus_box.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <atomic>
#include <vector>
#include <cstdint>

#include "games/acc/api_focus.h"
#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/view_buffers.h"

namespace acc {

namespace api_focus_impl {

// ---- The focus box and layout --------------------------------------------------------------------------------------

struct EyeFocus {
    bool valid = false;
    uint64_t frame = ~0ull;
    simqvfr::ClipRemap now, prev;
    bool hadPrev = false;
    float eyeRectMin[2] = {}, eyeSize[2] = {};
    float proj[16] = {};  // the deciding View's projection
    // Views of this eye taken later in a frame with another projection or rect, since the last gate (they get a
    // twin made with the deciding View's remap): the hand-off's suspect for eye 0's failing gates.
    unsigned others = 0, otherFrames = 0;
    uint64_t lastOtherFrame = ~0ull;
    // The eye's focus View as last made (the full-size one): what the focus view's DLAA takes (focus_dlaa.h).
    float focusClipToPrevClip[16] = {}, focusJitter[2] = {};
    uint64_t focusViewFrame = ~0ull;
    simqvfr::ClipRemap viewRemap;  // the eye's clip -> that focus View's, jitter included (fv::view_remap)
    // The focus view's top left pixel in the eye's output image, once the box is on that grid (-1: not yet).
    int boxPx[2] = {-1, -1};
    int lastBoxPx[2] = {-1, -1};  // the frame before's (counting the box's moves)
    float otherRect[2] = {}, otherSize[2] = {}, otherBuffer[2] = {}, otherProj[4] = {};
    simqvfr::FocusBox box;  // this frame's (composed: the record's tangents)
};

extern EyeFocus eyes[2];
extern int wantFocus[2];
extern double wantBox[2];
extern bool layoutWanted;
extern DWORD renderThread;
extern uint64_t toneMade[2];
extern simqvfr::Views4Frame record;
extern bool haveRecord;
extern uint64_t recordFrame;
extern uint64_t atlasTaken;
extern ComPtr<ID3D11Texture2D> focusSource[2];
extern ComPtr<ID3D11Texture2D> atlas;
extern int cell[2];
extern unsigned long long atlasFrames, atlasRefused;
extern const char* atlasRefusal;
extern int focusW, focusH;
extern int capW, capH;
extern int capOutW, capOutH;
extern bool softRemake;
extern int outW, outH;
extern int focusScale;
extern int focusPreset;
extern int wantScale, wantPreset;
extern int settledScale, lastAskedScale;
extern uint64_t askedScaleFrames;
constexpr uint64_t kScaleSettleFrames = 45;
extern uint64_t accEvalSeen;
extern bool accDlssRunning;
extern bool roomNoDlss;
bool cut_runs();
extern std::atomic<bool> fixToneNoGap, fixToneSingle;
extern std::atomic<bool> fixCutUv;
extern std::atomic<bool> fixMirrorStale;
extern std::atomic<bool> fixDlaaOutFormat;
extern float cutOutput[2];
extern uint64_t toneClaimFrame[2];
extern bool roomEverFit, roomOffNotified;
extern double roomLostMs;
int effective_focus_scale();
bool acc_dlss_now();
extern uint64_t accEyeSeen[2];
bool acc_dlss_done(int e);
extern double roomScale;
extern int chosenOut[2];
extern int roomMaxFocus[2];
extern float eyeBuffer[2];
extern UINT mainHzb[2];
extern int mapEye;

struct EyeGeometry {
    float size[2] = {}, rectMin[2] = {};
    bool post = false;
};
extern EyeGeometry preGeometry[2];
void room_post_geometry();
void room_pre_geometry();
int out_x0(int e);
int out_pair_width();

// The gaze (R1 step 7): as last handed over at xrLocateViews (another thread: under `mutex`), and this frame's copy,
// taken at the frame's first observed call so both eyes' boxes are of one sample.
struct Gaze {
    float tan[2][2] = {};
    bool valid[2] = {false, false};
    bool tracked = false;
    float aim[2] = {};  // the fixation read's aim: the left eye's gaze with no convergence (api_focus_set_fixation_aim)
    bool aimValid = false;
};
extern Gaze latestGaze, frameGaze;
extern unsigned gazeLogged;
extern float outputSize[2];
extern bool outputSizeChanged;
const float* vec(const std::vector<float>& f, int v);
bool looks_like_view(const std::vector<float>& f);
bool shadow_view(Shadow& s);
int eye_of(const std::vector<float>& f);
EyeFocus* focus_for(const std::vector<float>& f);
int pair_width();
int pair_buffer_width();
int pair_buffer_height();

}  // namespace api_focus_impl

void fixation_request();

}  // namespace acc
