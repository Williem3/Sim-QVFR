// ACC's API route: GPU timing of our work and ACC's, per section (engine/d3d11_section_timer.h).

#include "games/acc/api_focus/gpu_cost.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <unordered_set>
#include <vector>
#include <cstdint>

#ifdef SIM_QVFR_MOD_BUILD
#include "mod_api/core_shim.h"
#include "mod_api/mod.hpp"
#endif
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

simqvfr::D3D11SectionTimer gpuTimer;

// ACC's own work timed (acc_api_gpu_game, sampled frames only): what R2's room made larger (2026-11-26 run 19:19: the
// GPU 14-18 ms a frame against ~13.5 before it). A clear is timed from its observer to the next observed call.
bool gamePieceOpen = false;

void end_game_piece(ID3D11DeviceContext* c) {
    if (!gamePieceOpen)
        return;
    gamePieceOpen = false;
    gpuTimer.end(c);
}

std::string target_label(ID3D11View* v) {
    if (!v)
        return "no target";
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    D3D11_RESOURCE_DIMENSION dim{};
    if (r)
        r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return "not 2D";
    D3D11_TEXTURE2D_DESC d{};
    static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
    char t[64];
    std::snprintf(t, sizeof(t), "%ux%u f%d", d.Width, d.Height, static_cast<int>(d.Format));
    return t;
}

void begin_game_piece(ID3D11DeviceContext* c, int section, const std::string& label) {
    if (!config.gpuGame || !gpuTimer.sampling() || gamePieceOpen)
        return;
    gpuTimer.begin(c, section, label);
    gamePieceOpen = true;
}

double windowObserverMs = 0, windowMapMs = 0, windowEyeCpuMs = 0, windowToneCpuMs = 0;

uint64_t windowObserverCalls = 0;

// acccpu3 change A ([experiment] acc_rt_state_once): the cut's state left in the context put back (why: SoWhy)

bool postPhase = false;                 // ACC's post chain's twins swapped in (swap_phase)

// MVR stage 2: the focus views' prepass and base pass come from the room (ACC's draws with their focus views, the rest
// redrawn into the room), copied into the twins after them; roomPhase: a redraw into the room (its Views' rectangles
// in the room, the game's own targets and buffer size).
bool roomPhase = false;

bool mvrOn = false;

// The last frame's way, for the overlay's badge: 0 none (multi-view off), 1 NVIDIA's, 2 instancing (SMVR), 3 on but not
// drawn (the focus views in passes of their own: the room didn't fit, or no twins).
std::atomic<int> multiViewWay{0};

bool mvrActive = false;   // this frame (taken from mvrOn at its start: Ctrl+Alt+M flips mvrOn)

// Ctrl+Alt+D with MVR on (2026-11-26, the broken focus views of run 20:24): three frames after the dump, each with
// one source of the focus views' prepass and base pass, the base pass's first target (room and twin) dumped:
// 1 MVR's draws alone (no redraws into the room), 2 the redraws into the room alone (no MVR), 3 MVR off (the twins).
int mvrIsolate = 0;            // this frame's (0: none)

uint64_t mvrIsolateAt[3] = {~0ull, ~0ull, ~0ull};

bool drawWasMvr = false;  // the draw being observed was drawn with its focus views (its redraw not needed)

bool mvrRoomDirty = false;

std::vector<ComPtr<ID3D11RenderTargetView>> roomCleared;  // targets whose room was cleared this frame

std::vector<ComPtr<ID3D11View>> roomTargets;               // the game's target views the room was drawn into this frame

uint64_t gbTargetsSerial = 1, roomTargetsSerial = 0, roomInputsSerial = 0;

std::vector<ComPtr<ID3D11Resource>> roomInputs;            // twins copied into the room this frame (DBuffer)

// acc_rt_room_inputs_once: the views room_inputs looked at this frame (held: no address reused within it) and the
// slots as its last call saw them
std::unordered_set<ID3D11ShaderResourceView*> roomInputViewSeen;

std::vector<ComPtr<ID3D11ShaderResourceView>> roomInputViewHeld;

ID3D11ShaderResourceView* roomInputLast[32] = {};

ComPtr<ID3D11Resource> roomDepth;

UINT gbRtCount = 0;  // the game's bound targets (on_targets): which pass a two-eye draw is

bool gbDsv = false;

// Where the eyes look, how far (quad/d3d11_fixation.h): ACC's scene depth (the base pass's depth target, bound beside
// three or more colour targets) read round the left focus box's centre in the left eye's rectangle (the cut's corner
// when the room runs), UE's reversed infinite depth (view z = near / depth, near = the projection's m[14] in cm). The
// layer aims both eyes' focus boxes at that point (GameAdapter::qvfr_fixation_m): what the old QVFR route did for ACC
// (2026-11-19), back on the API path (2026-11-28). [experiment] acc_fixation=0: parallel boxes.
#ifdef SIM_QVFR_MOD_BUILD
sqvfr::Fixation fixation;  // ACC's mod: the core's service (host->fixation_*), as any SDK mod
#else
simqvfr::D3D11Fixation fixation;
#endif

Microsoft::WRL::ComPtr<ID3D11Texture2D> fixationDepth;

bool fixationOn = false;

ComPtr<ID3D11Resource> mvrBaseTarget, mvrDepthTarget;  // what the MVR base pass drew into this frame (the dump)

bool mvrDumped = false;

}  // namespace api_focus_impl

}  // namespace acc
