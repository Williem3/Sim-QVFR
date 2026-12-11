// ACC's API route: the own room census and the two-eye re-issues batched per pass (step 8).
// What the rest of the route (src/games/acc/api_focus/) uses from batch.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <unordered_set>
#include <cstdint>

#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/rt_cpu.h"
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

bool room_census_now();
void room_census_bound(UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv);
void room_census_cleared(ID3D11View* v);
void room_census_reads(void* const* items, UINT count);
void room_census_mvr(ID3D11DeviceContext* context);

// ---- R1 step 8: the two-eye re-issues batched per pass (acc_api_focus_batch, default 1) -----------------------------
// Runs 4-6 (2026-11-16, recon "Step 8 run 6"): switching the game's targets to the twins and back around each re-issued
// draw cost ~2.8 ms a frame by itself. So the two-eye draws (prepass, base pass, velocity, translucency) are recorded on
// a deferred context of ours, each with its whole pipeline state as the game left it (our twins in place of its eye-size
// targets, Views and screen inputs), and executed once: when the game changes its targets (the pass ends), and before
// anything that could change what a recorded draw reads or writes: a Map or UpdateSubresource of a resource one binds
// (vertex, index, shader-resource buffers, a parameter buffer we hold no copy of), a clear, a dispatch, any work of
// ours on the immediate context, the frame's end. Parameter buffers are not bound as the game's: their contents of the
// moment (the CPU copies, the View twins' synthesis) go into dynamic copies of ours mapped on the deferred context, so
// the game rewriting its pooled buffers for the next draw, or us a View twin, doesn't reach a recorded draw.
constexpr int kBatchCbs = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;  // 14

constexpr int kBatchSrvs = 32, kBatchSamplers = 16, kBatchVbs = 16;
extern bool highSrvTwins;
extern unsigned long long highSrvSwaps;

struct CbMirror {
    ComPtr<ID3D11Buffer> buffer;
    UINT bytes = 0;  // acc_rt_trims: its size as made
    uint64_t version = ~0ull, batch = ~0ull;  // the contents mapped, in which list
};

// What the list being recorded has set (raw pointers: the deferred context holds them while the list lives).
struct BatchState {
    bool valid = false;
    ID3D11InputLayout* layout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibFormat{};
    UINT ibOffset = 0;
    ID3D11Buffer* vbs[kBatchVbs] = {};
    UINT strides[kBatchVbs] = {}, offsets[kBatchVbs] = {};
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* vsCbs[kBatchCbs] = {};
    ID3D11Buffer* psCbs[kBatchCbs] = {};
    UINT vsFirst[kBatchCbs] = {}, vsNum[kBatchCbs] = {}, psFirst[kBatchCbs] = {}, psNum[kBatchCbs] = {};
    ID3D11ShaderResourceView* vsSrvs[kBatchSrvs] = {};
    ID3D11ShaderResourceView* psSrvs[kBatchSrvs] = {};
    ID3D11SamplerState* vsSamplers[kBatchSamplers] = {};
    ID3D11SamplerState* psSamplers[kBatchSamplers] = {};
    ID3D11RasterizerState* rs = nullptr;
    ID3D11BlendState* blend = nullptr;
    FLOAT factor[4] = {};
    UINT mask = 0;
    ID3D11DepthStencilState* dss = nullptr;
    UINT ref = 0;
    D3D11_VIEWPORT vp{};
    D3D11_RECT sc{};
};

struct Batch {
    ComPtr<ID3D11DeviceContext1> dc;
    BatchState last;
    bool failed = false;
    unsigned draws = 0;
    uint64_t id = 0;
    UINT rtCount = 0;
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};  // the game's, compared only
    ID3D11DepthStencilView* dsv = nullptr;
    std::unordered_set<ID3D11Resource*> refs;  // what recorded draws read as the game's own (a write: execute first)
    rt::FlatPtrSet refsFlat;  // acc_rt_record_lean: the same, flat (refs then only for acc_rt_check's comparison)
    bool lean = false;        // this list recorded lean (latched at its first draw)
    PtrMap<ID3D11Buffer*, CbMirror> mirrors;
};
extern Batch batch;
extern uint64_t windowBatches, windowBatched, windowBatchFallback;
extern uint64_t windowFlushWhy[8];

const char* const kFlushWhy[8] = {"targets", "a write", "a clear", "a dispatch", "our work", "the frame's end",
                                  "the twins made again", "the A/B"};

void flush_batch(int why);               // the batched two-eye draws executed (why: kFlushWhy)

bool batch_open();                       // a recorded two-eye list still to run

uint64_t hook_frame();                   // the frame the hooks are in (fs.frame)

bool batch_reads(ID3D11Resource* r);     // a batched draw reads it as the game's own

bool depth_writes(ID3D11DepthStencilState* d);
ComPtr<ID3D11DepthStencilState> tolerant_depth(ID3D11DepthStencilState* d);
ComPtr<ID3D11RasterizerState> tolerant_raster(ID3D11RasterizerState* r);
ComPtr<ID3D11RasterizerState> receding_raster(ID3D11RasterizerState* r);

bool record_two_eye(ID3D11DeviceContext* c, const hooks::DrawCall& call, int rtTop, ID3D11RenderTargetView* const* gameRtvs,
                    ID3D11DepthStencilView* gameDsv, ID3D11RenderTargetView* const* rtvTwin, ID3D11DepthStencilView* dsvTwin,
                    ID3D11Buffer* const* cbVs, const UINT* vsFirst, const UINT* vsNum, ID3D11Buffer* const* cbPs,
                    const UINT* psFirst, const UINT* psNum, ID3D11ShaderResourceView* const* psSrvs,
                    const D3D11_VIEWPORT& vp, const D3D11_RECT& sc);

void on_targets(ID3D11DeviceContext*, UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv);
void on_map_before(ID3D11DeviceContext*, ID3D11Resource* r, UINT, D3D11_MAP);

// R2's cut on ACC's own draws and dispatches: before the call its constant buffers (the eye Views, parameter buffers
// through the cut's value map), viewports and scissors (or compute groups) are the cut's; after it, the game's again.
struct CutSaved {
    bool active = false, compute = false;
    // the fog views swapped for the cut's volumes (compute: UAV and SRV slots; draws: none here)
    ID3D11UnorderedAccessView* uav[8] = {};
    ID3D11ShaderResourceView* srv[32] = {};
    bool uavSwapped = false, srvSwapped = false;
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    ID3D11Buffer* cs[kSlots] = {};
    UINT vsFirst[kSlots] = {}, vsNum[kSlots] = {}, psFirst[kSlots] = {}, psNum[kSlots] = {}, csFirst[kSlots] = {},
         csNum[kSlots] = {};
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nVp = 0, nSc = 0;
};
extern CutSaved cutSaved;
extern unsigned cutLogged;
void note_last_output(ID3D11DeviceContext* context, bool compute);
D3D11_VIEWPORT cut_viewport(const D3D11_VIEWPORT& game, int e, int level);

}  // namespace api_focus_impl

}  // namespace acc
