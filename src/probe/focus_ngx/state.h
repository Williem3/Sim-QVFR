// The NGX focus DLSS (src/probe/focus_ngx/): the types, state and helpers its parts share. The state is defined in
// state.cpp, each helper in the part it came with.
#pragma once

#include "../focus_ngx.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#if defined(SIM_QVFR_NGX)
#include <nvsdk_ngx_params.h>

namespace simqvfr::focus_ngx {

namespace focus_ngx_impl {

using Bag = NVSDK_NGX_Parameter;
using CreateFn = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, Bag*, NVSDK_NGX_Handle**);
using EvaluateFn = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const Bag*, void*);
using AllocateFn = NVSDK_NGX_Result (*)(Bag**);
using DestroyFn = NVSDK_NGX_Result (*)(Bag*);
using ReleaseFn = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*);

extern CreateFn createOriginal;
extern EvaluateFn evaluateOriginal;
extern AllocateFn allocateFn;
extern DestroyFn destroyFn;
extern ReleaseFn releaseFn;
extern SRWLOCK lifeLock;
extern std::atomic<uint64_t> generation;
extern thread_local int lifeDepth;
void life_enter();
void life_leave();
struct LifeShared {
    LifeShared() { life_enter(); }
    ~LifeShared() { life_leave(); }
    LifeShared(const LifeShared&) = delete;
    LifeShared& operator=(const LifeShared&) = delete;
};
extern std::atomic<int> releasesLogged, staleLogged;
extern std::atomic<bool> hooked;
extern SRWLOCK lock;
extern std::atomic<uint64_t> evaluations;
extern std::atomic<int> eyePreset, focusPreset;
extern std::atomic<bool> eyeRemake;
extern std::atomic<bool> rightOwnInputs;
extern std::atomic<bool> fgCopies, fgPaused;
// The states the game left them in (note_transition): colour, motion, depth, output, bias mask, and (5) the opaque
// scene before its translucent layers (set_framegen_opaque). -1: no transition seen.
struct Watch {
    std::atomic<ID3D12Resource*> r{nullptr};
    std::atomic<int> state{-1};
};
// ACE 0.9 hands DLSS one double-wide texture for both eyes, 0.10 textures of each eye's own (dlss_velocity_view0 / _view1
// and the like): with one slot for both, each eye's evaluation put the other's state back to -1, and frame generation never
// copied an eye's vectors. So eye 1's colour, motion, depth, output and bias mask have slots of their own (6-10).
constexpr int kWatchOpaque = 5, kWatchEye1 = 6;
extern Watch watched[kWatchEye1 + 5];
extern std::atomic<bool> watchOn;
int watched_state(int slot, ID3D12Resource* r);

std::string name_of(ID3D12Resource* r);
// Ours replaced: released this many evaluations later (the GPU may still be copying into or out of them).
struct OldCopy {
    ID3D12Resource* ours;
    uint64_t due;
};
bool same_desc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b);
void transition(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b);
void copy_region(ID3D12GraphicsCommandList* l, ID3D12Resource* to, unsigned tx, unsigned ty, ID3D12Resource* from,
                 unsigned fx, unsigned fy, unsigned w, unsigned h);
extern std::atomic<bool> forcedDlaa, focusRunning;

// The game's own SuperSampling features (its eyes), as made: what a replacement with another preset needs.
struct GameFeature {
    const NVSDK_NGX_Handle* game = nullptr;
    CreateInfo info;            // as the game asked
    int quality = 0;            // as made (DLAA when forced)
    unsigned creationMask = 1, visibilityMask = 1;
    int subrects = 0;
    bool hasSubrects = false;
    int preset = 0;             // the preset override it runs with now (0: the game's own)
    NVSDK_NGX_Handle* ours = nullptr;  // our replacement (null: the game's own feature runs)
    int basePreset = 0;         // the override the game's own feature was made with
    // the live periphery: our feature at the size the eye is drawn now
    NVSDK_NGX_Handle* live = nullptr;
    unsigned liveW = 0, liveH = 0, liveOutW = 0, liveOutH = 0;
    int livePreset = 0;
};
extern std::vector<GameFeature> gameFeatures;
extern std::atomic<uint64_t> eyeLiveState;
void live_output(unsigned outW, unsigned outH, double fx, double fy, unsigned& ow, unsigned& oh);

// Features of ours that were replaced: released a few evaluations later (the GPU may still be running their last one).
struct OldFeature {
    NVSDK_NGX_Handle* handle;
    uint64_t generation, due;
};
extern std::vector<OldFeature> oldFeatures;

extern const char* const kPresetKeys[6];
bool ok(NVSDK_NGX_Result r);
unsigned get_ui(const Bag* b, const char* k);
int get_i(const Bag* b, const char* k, bool* has = nullptr);
float get_f(const Bag* b, const char* k, bool* has = nullptr);
using OptimalFn = NVSDK_NGX_Result (*)(Bag*);
extern OptimalFn optimalOriginal;  // NGX's optimal-settings query, not our detour (hooks.cpp, optimal_query)

const NVSDK_NGX_Handle* eye_feature(ID3D12GraphicsCommandList* l, const NVSDK_NGX_Handle* h, bool& fresh);
bool guarded_release(NVSDK_NGX_Handle* handle, Bag* bag);
void release_old_features();
const NVSDK_NGX_Handle* live_feature(ID3D12GraphicsCommandList* l, const NVSDK_NGX_Handle* h, double fx, double fy,
                                     bool& fresh);
NVSDK_NGX_Result evaluate_own(ID3D12GraphicsCommandList* l, const NVSDK_NGX_Handle* use, Bag* b, const EyeEval& e,
                              void* callback, unsigned outW = 0, unsigned outH = 0);
void framegen_after(ID3D12GraphicsCommandList* l, const EyeEval& e, int eye);

}  // namespace focus_ngx_impl

// The parts were one file's anonymous namespace; the public entry points (simqvfr::focus_ngx) use them as before.
using namespace focus_ngx_impl;

}  // namespace simqvfr::focus_ngx

#endif
