// ACC's API route: the cut from the game's own bindings, and the state-once mirror.
// What the rest of the route (src/games/acc/api_focus/) uses from cut_bindings.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <cstdint>

#include "games/acc/rt_cpu.h"
#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

// ---- The cut from the bindings the game made (2026-11-26) -----------------------------------------------------------
// The per-draw cut read the game's state back (constant buffers, viewports, scissors, every pixel shader resource and
// its texture) and worked out each buffer's cut copy again at every one of ~900 draws a frame: ~3.5 ms of ACC's render
// thread (2026-11-25 11:03 run, 3.7 us a draw). Here the game's bindings are kept as it makes them (context hooks on
// the setters), each slot's cut copy is kept until the game binds or writes another, and only the slots whose copy
// differs are set (and put back after the draw, for the focus views' redraw that reads the game's state).
struct GameBindings {
    ID3D11Buffer* cb[3][kSlots] = {};  // VS, PS, CS: as the game bound them (not held: bound, d3d11 holds them)
    UINT first[3][kSlots] = {}, num[3][kSlots] = {};
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nVp = 0, nSc = 0;
    static constexpr int kSrvs = 32;
    ID3D11ShaderResourceView* psSrv[kSrvs] = {};
    uint64_t psSrvSerial = 1;
    uint64_t frame = ~0ull;  // read back from the context once a frame (anything we didn't see set is caught there)
};
extern GameBindings gb;

struct SlotCut {
    ID3D11Buffer* game = nullptr;
    ComPtr<ID3D11Buffer> out;  // held: a pooled copy may leave its pool
    int key = -1;
    uint64_t frame = ~0ull;
    uint64_t soft = 0;  // slotSoftSerial when made (acc_rt_slot_keep: kept past later view binds)
    bool stale = true;
};

extern SlotCut slotCut[2][kSlots];
extern uint64_t slotSoftSerial;
extern unsigned slotDifferLogged;
extern rt::HeldCache<ID3D11ShaderResourceView, ID3D11Resource*> srvResourceHeld;
extern rt::HeldCache<ID3D11ShaderResourceView, bool> srvIsFogHeld;
extern uint64_t srvExactEvicted, srvExactCleared;
void srv_exact_trim(uint64_t now);
void srv_exact_clear();
ID3D11Resource* srv_resource_cached(ID3D11ShaderResourceView* v);

struct FastCut {
    bool active = false;
    UINT lo[2] = {}, hi[2] = {};  // the slots set per stage: [lo, hi)
    uint32_t fogSrvSlots = 0;     // pixel shader slots given the cut's fog volume
    bool mvr = false;             // drawn with its focus views (NVIDIA's two views): put back after
    bool mvrSticky = false;       // acc_rt_mvr_sticky: the two views, viewports, scissors, VS and b13 left (MvrSticky)
    ComPtr<ID3D11VertexShader> mvrVs;
    bool mvrRsSet = false;        // its rasterizer state biased (a depth-testing draw): the game's put back after
    ComPtr<ID3D11RasterizerState> mvrRs;
    bool smvr = false;            // SMVR: the draw doubled in the game's place (draw_replace)
    bool smvrLayoutSet = false;   // the layout twin bound: the game's put back after
    ComPtr<ID3D11InputLayout> smvrLayout;
    bool leaf = false;            // the leaf-edge twin bound (its bias in the room): the game's shader and cb13 put back
    ComPtr<ID3D11PixelShader> leafPs;
    ComPtr<ID3D11Buffer> leafCb13;  // (the game's buffer in the twin's bias slot)
    UINT leafSlot = 13;
    bool pos = false;             // the position remap twin bound: the game's shader and the slot's buffer put back
    ComPtr<ID3D11PixelShader> posGamePs;
    ComPtr<ID3D11Buffer> posGameCb;
    UINT posSlot = 12;
    bool vpLeft = false;          // acc_rt_state_once: the cut's viewports left for the next draw (not put back after)
};
extern FastCut fastCut;
extern rt::StateMirror<kSlots> soMirror;
extern bool soVpOurs, soScOurs;
extern D3D11_VIEWPORT soVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
extern UINT soNVp;
extern D3D11_RECT soSc;

// The last state-once draw's signature and its slot work's answers (the old way's bindings: out[][], the fog views
// wanted); valid while the slot copies they name are the ones slotCut holds (any other slot work clears it)
struct SoSig {
    ID3D11Buffer* cb[2][kSlots];
    uint64_t frame, slotStamp, soft, srvSerial, fogEpoch, fogSerial;
    int64_t key;
};

extern SoSig soSig;
extern bool soSigValid;
extern ID3D11Buffer* soOut[2][kSlots];
extern uint64_t slotStaleSerial;
extern rt::DiffNotes rtCheckState;
bool state_left();
void state_put_back(int why);

// [experiment] acc_rt_mvr_sticky: what the last MVR draw left set for the next one (restore_cut_bound skips putting
// these back; sticky_flush does, once, before anything that isn't the next MVR draw). The vertex shader left bound is
// our twin: a draw that reads it back takes `gameVs` for the game's (the game's own bind replaces it, seen as the twin
// no longer bound).
struct MvrSticky {
    bool active = false;
    bool twoViews = false;  // NVIDIA's two views left on (NVIDIA's MVR; SMVR: none)
    bool vpLive = false, scLive = false;  // our three viewports / scissors still in the context (the game set none since)
    ID3D11VertexShader* twin = nullptr;   // our twin left bound (held by mvrTwins)
    ComPtr<ID3D11VertexShader> gameVs;    // the game's, put back while the twin is still bound
    ID3D11Buffer* cb13 = nullptr;         // our VS b13 left set (mvrRemapCb or a variant: held by us)
    D3D11_VIEWPORT vp[3] = {};
    D3D11_RECT sc[3] = {};
};
extern MvrSticky mvrSticky;
extern const char* const kStickyWhy[kStickyWhyCount];
void sticky_flush(int why);
bool srv_is_fog(ID3D11ShaderResourceView* v);
extern double cutFastMs, cutLegacyMs;
extern uint64_t cutFastDraws, cutLegacyDraws, cutSlotsWorked, cutSlotsSet;
extern uint64_t cutChecks, cutChecked, cutCheckMismatches;
void cut_buffer_written(ID3D11Buffer* b);
void read_bindings_back(ID3D11DeviceContext* context);

void on_bind(ID3D11DeviceContext*, hooks::Entry entry, UINT start, UINT count, void* const* items, const UINT* first,
             const UINT* num);

bool on_viewports_seen(ID3D11DeviceContext*, UINT count, const D3D11_VIEWPORT* in, D3D11_VIEWPORT*);
bool on_scissors_seen(ID3D11DeviceContext*, UINT count, const D3D11_RECT* in, D3D11_RECT*);
void note_last_output_bound();

}  // namespace api_focus_impl

}  // namespace acc
