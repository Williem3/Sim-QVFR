// A game's D3D11 immediate context observed at the API level, game-neutral (first used by ATS's pass probe; LMU's
// mvr_pass.cpp has its own copy of the same mechanism, to move here when it is next touched).
//
// d3d11's immediate context keeps its vtable inside itself and rewrites entries as it runs: every command's as the
// context goes idle (a flush) and busy (a command), and ~130 as multithread protection goes on or off. A hook on one
// function an entry held misses the calls through the others, so every function each wanted entry is seen holding is
// hooked in d3d11's code (MinHook), with a detour of its own: those found at install (as is, after a Flush, after a
// command; then the same with protection on) and at every rescan (call it at points the game's mode may have changed:
// each frame end). A vtable copy is wrong for the context (it freezes the entries; docs/recon-lmu.md).
//
// The observers run before the game's call goes on, on the game's thread, and must not call the context's hooked
// functions themselves (calls made from inside an observer, or from one d3d11 function into another, go straight
// through).
#pragma once

#include <d3d11.h>

#include <cstdint>

namespace simqvfr::context_hooks {

// The entries that can be observed (d3d11.h vtable order in kSlot).
enum Entry : int {
    kOMSetRenderTargets,
    kOMSetRenderTargetsAndUavs,
    kDrawIndexed,
    kDraw,
    kDrawIndexedInstanced,
    kDrawInstanced,
    kDrawIndexedInstancedIndirect,
    kDrawInstancedIndirect,
    kExecuteCommandList,
    kRSSetViewports,
    kRSSetScissorRects,
    kVSSetConstantBuffers1,
    kPSSetConstantBuffers1,
    kUnmap,
    // ACC's API-level probe (games/acc/api_probe.h): how its constant buffers are filled, its compute passes, the
    // draws with no instance count to double.
    kMap,
    kUpdateSubresource,
    kDispatch,
    kDispatchIndirect,
    kDrawAuto,
    // ACC's focus views (games/acc/api_focus.h): its targets' twins cleared with them.
    kClearRenderTargetView,
    kClearDepthStencilView,
    kEntries
};

// A draw as the game made it: enough to make it again (the instanced and plain forms' arguments in d3d11.h order;
// the indirect forms' buffer and offset).
struct DrawCall {
    Entry entry = kDraw;
    UINT count = 0, instances = 1, start = 0, startInstance = 0;  // vertex or index count, instance count, first
                                                                  // vertex or index, first instance
    INT baseVertex = 0;                                           // the indexed forms'
    ID3D11Buffer* indirect = nullptr;
    UINT indirectOffset = 0;
};

struct Observers {
    // OMSetRenderTargets and the render-target half of OMSetRenderTargetsAndUnorderedAccessViews (count
    // D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL: unchanged, not reported).
    void (*targets)(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* rtvs,
                    ID3D11DepthStencilView* dsv) = nullptr;
    // Any draw: which entry, and its vertex or index count and instance count (1 for the plain ones, 0 if indirect or
    // DrawAuto).
    void (*draw)(ID3D11DeviceContext* context, Entry entry, UINT count, UINT instances) = nullptr;
    // ExecuteCommandList, before it runs (d3d11 replays the list through the context's own functions: those calls are
    // seen too, inside it).
    void (*execute)(ID3D11DeviceContext* context, ID3D11CommandList* list) = nullptr;
    // After any draw went on (the same arguments as `draw`): to put back what the observer changed before it.
    void (*draw_after)(ID3D11DeviceContext* context, Entry entry, UINT count, UINT instances) = nullptr;
    // RSSetViewports / RSSetScissorRects, as filters: the game's array in `in`; return true to pass `out` (room for
    // D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE entries, `count` of them used) on instead.
    bool (*viewports)(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* in, D3D11_VIEWPORT* out) = nullptr;
    bool (*scissors)(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* in, D3D11_RECT* out) = nullptr;
    // ID3D11DeviceContext1::VSSetConstantBuffers1 / PSSetConstantBuffers1 (`pixel`), as a filter on the buffers alone
    // (the ranges pass on as the game gave them): return true to pass `out` (`count` entries) instead.
    bool (*constant_buffers)(ID3D11DeviceContext* context, bool pixel, UINT start, UINT count, ID3D11Buffer* const* in,
                             ID3D11Buffer** out) = nullptr;
    // Unmap, before it goes on: the resource the game just wrote.
    void (*unmap)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource) = nullptr;
    // Map, before it goes on (to finish work that reads the resource first).
    void (*map_before)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP type) = nullptr;
    // Map, after it succeeded: where the game will write (`mapped`).
    void (*map)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP type,
                const D3D11_MAPPED_SUBRESOURCE& mapped) = nullptr;
    // UpdateSubresource, before it goes on.
    void (*update)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box,
                   const void* data, UINT rowPitch, UINT depthPitch) = nullptr;
    // Dispatch (its group counts) and DispatchIndirect (counts 0), before they go on.
    void (*dispatch)(ID3D11DeviceContext* context, UINT x, UINT y, UINT z) = nullptr;
    // After any draw went on, with all its arguments (to make it again; calls from the observer go straight on).
    void (*draw_call_after)(ID3D11DeviceContext* context, const DrawCall& call) = nullptr;
    // ClearRenderTargetView / ClearDepthStencilView, before they go on.
    void (*clear_target)(ID3D11DeviceContext* context, ID3D11RenderTargetView* rtv, const FLOAT* color) = nullptr;
    void (*clear_depth)(ID3D11DeviceContext* context, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth,
                        UINT8 stencil) = nullptr;
};

struct Stats {
    int functions = 0;        // d3d11 functions hooked over all entries
    int failed = 0;           // functions MinHook refused (passed on unobserved)
    int full = 0;             // entries that held more functions than the hooks have room for
    bool protectionTried = false;  // install also found the functions multithread protection switches to
};

// Hooks the entries `wanted` (bits of Entry) on `context` (the game's immediate context). False: nothing hooked
// (MinHook unavailable, no context, or already installed on another one).
bool install(ID3D11DeviceContext* context, uint32_t wanted, const Observers& observers);
// The entries' current functions hooked if new (the game's thread, between its commands: an xrEndFrame).
void rescan();
// Observing stops (session end): the hooks stay in d3d11's code and pass every call straight on. A later install on
// the same context hooks again only what's new.
void uninstall();
Stats stats();
bool installed();
// Our own calls on the game's thread outside an observer (at xrEndFrame): they pass straight through while one lives.
struct Bypass {
    Bypass();
    ~Bypass();
};

}  // namespace simqvfr::context_hooks
