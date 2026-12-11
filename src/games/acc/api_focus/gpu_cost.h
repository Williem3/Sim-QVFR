// ACC's API route: GPU timing of our work and ACC's, per section (engine/d3d11_section_timer.h).
// What the rest of the route (src/games/acc/api_focus/) uses from gpu_cost.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <atomic>
#include <string>
#include <unordered_set>
#include <vector>
#include <cstdint>

#include "engine/d3d11_section_timer.h"
#include "quad/d3d11_fixation.h"
#ifdef SIM_QVFR_MOD_BUILD
#include "mod_api/core_shim.h"
#include "mod_api/mod.hpp"
#endif
#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

// R1 step 8: what the focus views cost. GPU: timestamps around each piece of our work, one frame in
// acc_api_gpu_timing_every (engine/d3d11_section_timer.h); gate frames aren't sampled (their read-backs stall).
// CPU: every observer's time on the game's render thread (the CPU copies of its buffers, the decisions, our work).
enum GpuSection {
    kGpuPrepass, kGpuBase, kGpuVelocity, kGpuTranslucent, kGpuEyeDraw, kGpuEyeMask, kGpuEyeTrace, kGpuEyeDispatch,
    kGpuHzb, kGpuClear, kGpuFog, kGpuDlaa, kGpuVirtualCopy, kGpuTone, kGpuPaste, kGpuBatch, kGpuGameDraw,
    kGpuGameDispatch, kGpuGameClear, kGpuSections
};

const char* const kGpuSectionName[kGpuSections] = {
    "prepass", "base pass", "velocity", "translucency", "per-eye draws", "shadow masks", "reflections (traced)",
    "per-eye dispatches", "HZB", "twin clears", "fog volumes", "DLAA", "colour copy", "tone mapping", "paste",
    "two-eye draws (batched)", "ACC's draws", "ACC's dispatches", "ACC's clears"};

extern simqvfr::D3D11SectionTimer gpuTimer;
extern bool gamePieceOpen;
void end_game_piece(ID3D11DeviceContext* c);
std::string target_label(ID3D11View* v);
void begin_game_piece(ID3D11DeviceContext* c, int section, const std::string& label);
extern double windowObserverMs, windowMapMs, windowEyeCpuMs, windowToneCpuMs;
extern uint64_t windowObserverCalls;

// Per A/B group (0: the focus views on, 1: off), frames that count (no gate, no census): the render thread's time in
// our observers and the wall time from one frame end to the next.
// Group 0: ON; 1-3: one part left out (scene draws, per-eye passes, DLAA + tone + paste); 4: all of it left out.
// 5: every draw of ours left out (our buffer writes, binds and clears kept); 6: and our buffer uploads too.
constexpr int kAbGroups = 10;

const char* const kAbGroupName[kAbGroups] = {"ON", "without the scene draws", "without the per-eye passes",
                                             "without DLAA, tone mapping and paste", "OFF (all, the hooks still watching)",
                                             "without any draw (writes, binds, clears kept)",
                                             "without any draw or buffer upload (binds, clears kept)",
                                             "without any draw, upload or target switch (other binds kept)",
                                             "without any draw, upload or bind (clears kept)",
                                             "interleaved (the two-eye draws not batched)"};

// [experiment] acc_rt_mvr_sticky: the MVR state kept across back-to-back MVR draws put back (why: StickyWhy)
enum StickyWhy {
    kStickyNotMvr, kStickyNotCut, kStickyLegacy, kStickyTargets, kStickyClear, kStickyDispatch, kStickyMap,
    kStickyBind, kStickyOurWork, kStickyFrameEnd, kStickyOtherDraw, kStickyWhyCount
};

extern bool postPhase;
extern bool roomPhase;
extern bool mvrOn;
extern std::atomic<int> multiViewWay;
extern bool mvrActive;
extern int mvrIsolate;
extern uint64_t mvrIsolateAt[3];
extern bool drawWasMvr;
extern bool mvrRoomDirty;
extern std::vector<ComPtr<ID3D11RenderTargetView>> roomCleared;
extern std::vector<ComPtr<ID3D11View>> roomTargets;
extern uint64_t gbTargetsSerial, roomTargetsSerial, roomInputsSerial;
extern std::vector<ComPtr<ID3D11Resource>> roomInputs;
extern std::unordered_set<ID3D11ShaderResourceView*> roomInputViewSeen;
extern std::vector<ComPtr<ID3D11ShaderResourceView>> roomInputViewHeld;
extern ID3D11ShaderResourceView* roomInputLast[32];
extern ComPtr<ID3D11Resource> roomDepth;
extern UINT gbRtCount;
extern bool gbDsv;

#ifdef SIM_QVFR_MOD_BUILD
extern sqvfr::Fixation fixation;
#else
extern simqvfr::D3D11Fixation fixation;
#endif

extern Microsoft::WRL::ComPtr<ID3D11Texture2D> fixationDepth;
extern bool fixationOn;
extern ComPtr<ID3D11Resource> mvrBaseTarget, mvrDepthTarget;
extern bool mvrDumped;

}  // namespace api_focus_impl

}  // namespace acc
