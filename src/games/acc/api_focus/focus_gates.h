// ACC's API route: read-backs, texel decoding and the gates that compare focus views with the eyes.
// What the rest of the route (src/games/acc/api_focus/) uses from focus_gates.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <atomic>
#include <string>
#include <vector>
#include <cstdint>

#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

// ---- Read-backs and texel decoding ---------------------------------------------------------------------------------

struct Readback {
    std::vector<uint8_t> bytes;
    UINT rowPitch = 0, width = 0, height = 0;
    int left = 0, top = 0;  // where in the texture it starts
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

bool read_back(ID3D11Texture2D* tex, const D3D11_BOX* box, Readback& out);
extern ComPtr<ID3D11ComputeShader> depthCopy;
extern ComPtr<ID3D11Buffer> depthCopyOrigin;
DXGI_FORMAT depth_srv_format(DXGI_FORMAT f);
bool read_depth_box(ID3D11Texture2D* tex, const D3D11_BOX& box, Readback& out);
bool depth_at(const Readback& r, int x, int y, float& out);
bool colour_supported(DXGI_FORMAT f);
bool colour_at(const Readback& r, int x, int y, float (&c)[4]);
void eye_texel(int e, double x, double y, int& ex, int& ey);
D3D11_BOX eye_box(int e, ID3D11Texture2D* tex);
int focus_x0(int e);
uint8_t tone(float v);
std::wstring captures_path(const std::wstring& name);

struct FrameState {
    uint64_t frame = ~0ull;
    uint64_t prepass = 0, base = 0, velocity = 0, translucent = 0, eyeDraws = 0, eyeDispatches = 0, hzbDispatches = 0;
    double ms = 0;
    bool abOff = false;  // acc_api_focus_ab: this frame without the focus views' work (all of it)
    int abSkip = 0;      // 0: everything; 1 the scene draws, 2 the per-eye passes, 3 DLAA + tone + paste left out; 4 all
    int abGroup = 0;     // the A/B group this frame counts in; -1: none (a window's first frames, gates)
    int64_t abWindow = -1;  // its A/B window (-1: before the A/B)
    bool gateDue = false, depthDone = false, depthCounted = false, depthSky = false, gbufferDone = false, velocityDone = false,
         lightDone = false, dlaaDone = false, dlaaGated[2] = {false, false}, toneDone[2] = {false, false};
};
extern FrameState fs;

bool frame_ab_off();  // this frame without the focus views' work (acc_api_focus_ab)

bool ab_skips(int part);  // this frame leaves out that part (1 scene draws, 2 per-eye passes, 3 post)

bool ab_no_uploads();     // this frame leaves out our buffer uploads

bool ab_no_targets();     // this frame leaves out our target switches (render targets, depth, UAVs)

bool ab_no_binds();       // and every other bind of ours

extern ComPtr<ID3D11Texture2D> frameColourTwin, frameVelocityTwin;
extern std::atomic<bool> fixSceneAny, fixToneAny;
extern ComPtr<ID3D11Resource> frameScene;
bool is_frame_scene(ID3D11View* v);
extern ComPtr<ID3D11Texture2D> gameVectors;
extern uint64_t windowDlaaRuns;
extern double windowDlaaMs;
extern int dlaaImages[2];
extern uint64_t previousPrepass, previousBase, previousVelocity;
extern uint64_t windowFrames, windowPrepass, windowBase, windowNoView, windowNoTwin, windowOtherDepth, windowSrvs, windowVelocity, windowTranslucent, windowEyeDraws, windowEyeDispatches, windowEyeSkipped, windowCbsRewritten;
extern double windowMs;
extern ComPtr<ID3D11Texture2D> eyeDepth, twinDepth;
extern ComPtr<ID3D11Texture2D> eyeTargets[8], twinTargets[8];
extern ComPtr<ID3D11Texture2D> eyeVelocity, twinVelocity;

// This gate frame's other eye-size targets the per-eye passes drawn again wrote (AO, reflections): the stage gate's.
struct StageTarget {
    ComPtr<ID3D11Texture2D> eye, twin;
    unsigned writes = 0;
    char last[40] = "";  // the last pass into it
};

extern std::vector<StageTarget> stageTargets;
extern uint64_t extraGates[2];
bool gate_guard_ok(uint64_t f);
void vram_estimate_line(double w, double h);
bool is_gate_frame(uint64_t f);
extern uint64_t poseCheckFrame;
void dump_pose_check();
bool depth_gate();
int twins_refresh();
void gbuffer_gate();
void velocity_gate();

}  // namespace api_focus_impl

}  // namespace acc
