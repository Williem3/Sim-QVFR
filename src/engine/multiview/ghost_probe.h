// What other files use from ghost_probe.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draw_binds.h"

namespace simqvfr::mv12 {
namespace impl {

enum GhostShotKind : int {
    kShotFlagsMade,
    kShotFlagsSeen,
    kShotFade,
    kShotScene,
    kShotSceneSeen,
    kShotAa,
    kShotVel,
    kShotRows,
    kShots
};
constexpr int kGhostSlots = 4;
constexpr uint32_t kGhostRowsBytes = 512;  // one packing dispatch's rows (kProjCopyCs: 20 rows and its stamp)
struct GhostShot {
    ComPtr<ID3D12Resource> rb;  // our readback buffer (kept across windows)
    uint64_t bytes = 0;
    UINT w = 0, h = 0, bpp = 0, pitch = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool taken = false;
    const void* src = nullptr;   // (naming only)
    const void* list = nullptr;  // the list and its recording it was taken in
    uint64_t gen = 0;
    uint32_t marker = 0;  // the list's marker clears before it
    uint64_t ourFrame = 0, record = 0;
    uint64_t frame = 0, submit = 0;  // ACE's frame by GPU order and its list's submission (0: not submitted)
    uint32_t rows = 0;               // (kShotRows) packing dispatches copied
};
struct GhostWindow {
    GhostShot shot[kShots][kGhostSlots];
    int n[kShots] = {};
    const char* why[kShots] = {};  // the last reason one wasn't taken
    uint64_t opened = 0;
    int phase = -1;                                         // the bisect's phase (-2: it changed within the window)
    UINT x0 = 0, y0 = 0, w = 0, h = 0, eyeW = 0, eyeH = 0;  // the region: the left eye's central half
    const char* aaRoute = nullptr;                          // how the AA's depth was taken
    dxil::CameraMotionEncoding enc;                         // the packing pass's (its rows' meaning)
    bool encSet = false;
    const void* otherQueue = nullptr;  // a list with shots submitted on a queue other than the marker's
};
extern std::mutex ghostLock;
extern GhostWindow ghostWin;
extern int ghostState;
extern std::atomic<bool> ghostTaking;
extern uint64_t ghostClosedAt, ghostNext, ghostRecord;
extern ComPtr<ID3D12Resource> ghostCopyTex;
extern ComPtr<ID3D12Resource> ghostDepthTex;
extern ComPtr<ID3D12Resource> ghostRowsBuf;
extern ComPtr<ID3D12RootSignature> ghostDepthRoot;
extern ComPtr<ID3D12PipelineState> ghostDepthPso[2];
extern ID3D12Resource* ghostSceneRoom;
struct GhostPhaseStats {
    uint32_t windows = 0;
    uint32_t flagsPairs = 0, flagsDropped = 0, crossFrame = 0;
    uint64_t flagsN = 0, flagsM = 0, flagsU = 0;
    uint32_t depthPairs[3] = {};  // fade, scene at the reader, AA
    uint64_t depthM[3] = {}, depthU[3] = {}, depthD[3] = {};
    uint32_t velFrames = 0;
    uint64_t velCompared = 0, velDisagree = 0;
    double velMag = 0;
};
extern GhostPhaseStats ghostStats[ghost::kPhases];
// The window's region: the left eye's central half (even sizes). (ghostLock)
inline bool ghost_region(GhostWindow& g) {
    Geometry geo;
    if (!geometry_now(geo) || geo.eyeW < 8 || geo.eyeH < 8) return false;
    g.eyeW = geo.eyeW, g.eyeH = geo.eyeH;
    g.w = (geo.eyeW / 2) & ~1u, g.h = (geo.eyeH / 2) & ~1u;
    g.x0 = geo.eyeW / 4, g.y0 = geo.eyeH / 4;
    return true;
}
GhostShot* ghost_slot(int k, List* l, const ListState& s, bool again);
bool ghost_rb(GhostShot& sh, uint64_t bytes, const char*& why);
inline void ghost_tagged(GhostShot& sh) {  // (ghostLock) a copy recorded into the shot
    sh.taken = true;
    sh.record = ++ghostRecord;
    ghostShotsTaken.fetch_add(1, std::memory_order_relaxed);
}
bool ghost_shot(List* l, ID3D12Resource* src, UINT sub, D3D12_RESOURCE_STATES st, GhostShot& sh, const char*& why);
bool ghost_depth_shot(List* l, ListState& s, ID3D12Resource* r, D3D12_RESOURCE_STATES st, GhostShot& sh,
                      const char*& why);
void ghost_submitted(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds);

}  // namespace impl
}  // namespace simqvfr::mv12
