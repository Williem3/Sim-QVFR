// What other files use from draw_binds.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/state_hooks.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::atomic<bool> ghostProbeOn, ghostBisectOn, wholeClearKey, twoVpKey;
extern std::atomic<int> ghostPhase;
inline ghost::Switches switches_now() {
    ghost::Switches k;
    k.widen = flagsWidthOn.load(std::memory_order_relaxed);
    k.wholeClear = wholeClearKey.load(std::memory_order_relaxed);
    k.twoViewports = twoVpKey.load(std::memory_order_relaxed);
    k.composite = oitCompositeOn.load(std::memory_order_relaxed);
    return ghost::effective(ghostPhase.load(std::memory_order_relaxed), k);
}
extern std::atomic<uint64_t> ghostWholeClears, ghostDsvWhole, ghostUavWhole, ghostTwoVpPasses;
extern std::atomic<ID3D12Resource*> ghostFadeTex;
extern std::atomic<const void*> ghostMarker;
extern std::atomic<uint64_t> ghostProbes, ghostShotsTaken;
// The clears log: each flags room's clears (and copies into it) this second, by kind, rects, list and order.
struct GhostClear {
    int kind = 0;
    UINT rects = 0;
    D3D12_RECT first{};
    const void* list = nullptr;
    bool listDrewFlags = false;  // the list drew into a flags room before it
    const char* order = nullptr;
    uint32_t n = 0;
};
struct GhostRoomLog {
    const void* room = nullptr;
    uint64_t draws = 0;  // flags draws into it this second
    std::vector<GhostClear> clears;
    // (the game's own clear values: the whole clear's)
    bool depthValueSeen = false, colourSeen = false;
    float depthValue = 0, colour[4] = {};
    uint8_t stencilValue = 0;
};
extern std::mutex ghostLogLock;
extern std::vector<GhostRoomLog> ghostRooms;
extern std::atomic<uint64_t> ghostFlagsDrawFrame, ghostCompositeFrame;
void ghost_clear_seen(List* l, const ListState& s, const void* r, int kind, UINT n, const D3D12_RECT* rects);
void ghost_marker_clear(ListState& s, const void* r);                  // (the probe's frame marker, below)
extern std::atomic<uint64_t> plainWidenedPairs;
extern std::atomic<bool> flagsRectWhole;
void STDMETHODCALLTYPE scissorsHook(List* l, UINT n, const D3D12_RECT* r);
void STDMETHODCALLTYPE viewportsHook(List* l, UINT n, const D3D12_VIEWPORT* v);
void STDMETHODCALLTYPE scissorsHook(List* l, UINT n, const D3D12_RECT* r);

void finish_pass(List* l, ListState& s);  // (the debug compose, below)
void STDMETHODCALLTYPE omHook(List* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                              const D3D12_CPU_DESCRIPTOR_HANDLE* ds);
void STDMETHODCALLTYPE clearRtvHook(List* l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT c[4], UINT n,
                                    const D3D12_RECT* r);
void STDMETHODCALLTYPE clearDsvHook(List* l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT depth,
                                    UINT8 stencil, UINT n, const D3D12_RECT* r);
void not_doubled(const ListState& s, BlockCause cause, const char* why, bool counted = false, int key = -1);

// Before a draw: the twin when the draw can be doubled (a stereo pass whose bound targets are all rooms, the second
// draw on, its twin ready; in a doubling list a twin still pending is made or waited for now), else null. The caller
// doubles it only in a doubling list. `indirect`: an ExecuteIndirect (its draw counted by the caller, after its plan).
void proj_capture(List* l, ListState& s);
extern SRWLOCK flagsReadLock;
extern std::unordered_set<const void*> flagsChecked;
extern std::unordered_set<const void*> flagsReaders;
inline bool flags_reader_is(const void* pso) {
    AcquireSRWLockShared(&flagsReadLock);
    const bool is = flagsReaders.count(pso) != 0;
    ReleaseSRWLockShared(&flagsReadLock);
    return is;
}
void ghost_draw(List* l, ListState& s);  // (the spray ghost's bookkeeping at a draw, below)
ID3D12PipelineState* before_draw(List* l, ListState& s, uint32_t instances, bool indirect = false);
bool focus_pass(List* l, ListState& s, ID3D12PipelineState* twin, GroupDraw* rec = nullptr);

}  // namespace impl
}  // namespace simqvfr::mv12
