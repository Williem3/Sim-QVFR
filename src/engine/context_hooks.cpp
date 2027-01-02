#include "context_hooks.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <MinHook.h>

#include <atomic>
#include <mutex>
#include <tuple>
#include <utility>

#include "../log.h"
#include "code_patch.h"

#if defined(SIM_QVFR_VERIFY_BATCH)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "../../tests/verification_batch.h"
#endif

namespace simqvfr::context_hooks {
namespace {

using Microsoft::WRL::ComPtr;

// d3d11.h order: IUnknown 3 + ID3D11DeviceChild 4, then ID3D11DeviceContext's own.
constexpr unsigned kSlot[kEntries] = {33, 34, 12, 13, 20, 21, 39, 40, 58, 44, 45, 119, 123, 15, 57, 14, 48, 41,
                                      42, 38, 50, 53, 7, 16, 71, 124, 8, 67, 110, 47, 46, 115};
constexpr const char* kName[kEntries] = {"OMSetRenderTargets",   "OMSetRenderTargetsAndUnorderedAccessViews",
                                         "DrawIndexed",          "Draw",
                                         "DrawIndexedInstanced", "DrawInstanced",
                                         "DrawIndexedInstancedIndirect", "DrawInstancedIndirect",
                                         "ExecuteCommandList",   "RSSetViewports",
                                         "RSSetScissorRects",    "VSSetConstantBuffers1",
                                         "PSSetConstantBuffers1", "Unmap",
                                         "ResolveSubresource",
                                         "Map",                  "UpdateSubresource",
                                         "Dispatch",             "DispatchIndirect",
                                         "DrawAuto",             "ClearRenderTargetView",
                                         "ClearDepthStencilView", "VSSetConstantBuffers",
                                         "PSSetConstantBuffers", "CSSetConstantBuffers",
                                         "CSSetConstantBuffers1", "PSSetShaderResources",
                                         "CSSetShaderResources", "ClearState",
                                         "CopyResource",         "CopySubresourceRegion",
                                         "CopySubresourceRegion1"};
constexpr int kFunctions = 4;  // per entry: LMU's measurements found 4 on WARP and an RTX 5070 Ti

struct Functions {
    void* target[kFunctions] = {};
    void* real[kFunctions] = {};
    int count = 0;
    bool full = false;
};

struct State {
    // Raw: the game's, alive while its session is. Atomic: the detours read it on game threads while uninstall clears it.
    std::atomic<ID3D11DeviceContext*> context{nullptr};
    uint32_t wanted = 0;
    Observers observers;
    Functions functions[kEntries];
    Stats stats;
    std::mutex mutex;  // install, rescan and uninstall (the game's thread, and the layer's at session end)
} g;

// Calls inside an observer, and one d3d11 function calling another of the same entry, go straight through.
thread_local int depth = 0;
// Observed detour calls, for uninstall to wait out (a caller frees its observers' state after it).
std::atomic<int> inFlight{0};
struct InFlight {
    ~InFlight() { inFlight.fetch_sub(1); }
};

template <Entry E, typename... A>
struct Detours {
    template <int N>
    static void STDMETHODCALLTYPE fn(ID3D11DeviceContext* context, A... a) {
        using Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, A...);
        const Fn real = reinterpret_cast<Fn>(g.functions[E].real[N]);
        if (depth != 0) {
            ++depth;
            real(context, a...);
            --depth;
            return;
        }
        // Counted only for the game's context (other threads' deferred contexts never touch the counter): counted, then
        // checked again, so a call uninstall's wait didn't see has seen the cleared context.
        bool observed = context == g.context.load(std::memory_order_relaxed);
        if (observed) {
            inFlight.fetch_add(1);
            observed = context == g.context.load();
            if (!observed)
                inFlight.fetch_sub(1);
        }
        if (!observed) {
            ++depth;
            if constexpr (E == kOMSetRenderTargets || E == kOMSetRenderTargetsAndUavs)
                other_targets(context, a...);
            real(context, a...);
            --depth;
            return;
        }
        const InFlight counted;
        if constexpr (E == kRSSetViewports || E == kRSSetScissorRects) {
            filter<E>(real, context, a...);
        } else if constexpr (E == kVSSetConstantBuffers1 || E == kPSSetConstantBuffers1) {
            const auto args = std::make_tuple(a...);
            const UINT start = std::get<0>(args), count = std::get<1>(args);
            ID3D11Buffer* out[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
            ++depth;
            if (g.observers.bind)
                g.observers.bind(context, E, start, count, reinterpret_cast<void* const*>(std::get<2>(args)),
                                 std::get<3>(args), std::get<4>(args));
            if (g.observers.constant_buffers && std::get<2>(args) && count <= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT &&
                g.observers.constant_buffers(context, E == kPSSetConstantBuffers1, start, count, std::get<2>(args), out))
                real(context, start, count, out, std::get<3>(args), std::get<4>(args));
            else
                real(context, a...);
            --depth;
        } else {
            ++depth;
            observe<E>(context, a...);
            bool replaced = false;
            if constexpr (E == kDrawIndexed || E == kDraw || E == kDrawIndexedInstanced || E == kDrawInstanced) {
                if (g.observers.draw_replace)
                    replaced = g.observers.draw_replace(context, E, call<E>(a...));
            }
            if constexpr (E == kDispatch) {
                if (g.observers.dispatch_replace) {
                    const auto args = std::make_tuple(a...);
                    replaced = g.observers.dispatch_replace(context, std::get<0>(args), std::get<1>(args), std::get<2>(args));
                }
            }
            if constexpr (E == kResolveSubresource) {
                if (g.observers.resolve_replace) {
                    const auto args = std::make_tuple(a...);
                    replaced = g.observers.resolve_replace(context, std::get<0>(args), std::get<1>(args),
                                                           std::get<2>(args), std::get<3>(args), std::get<4>(args));
                }
            }
            if constexpr (E == kCopyResource || E == kCopySubresourceRegion || E == kCopySubresourceRegion1) {
                if (g.observers.copy || g.observers.copy_after) {
                    const CopyCall cc = copy_call<E>(a...);
                    if (g.observers.copy)
                        replaced = g.observers.copy(context, cc);
                    if (!replaced)
                        real(context, a...);
                    if (g.observers.copy_after)
                        g.observers.copy_after(context, cc, replaced);
                    --depth;
                    return;
                }
            }
            if (!replaced)
                real(context, a...);
            if constexpr (E == kResolveSubresource) {
                const auto args = std::make_tuple(a...);
                if (g.observers.resolved)
                    g.observers.resolved(context, std::get<0>(args), std::get<1>(args), std::get<2>(args), std::get<3>(args),
                                         std::get<4>(args));
            }
            if constexpr (E == kDrawIndexed || E == kDraw || E == kDrawIndexedInstanced || E == kDrawInstanced ||
                          E == kDrawIndexedInstancedIndirect || E == kDrawInstancedIndirect || E == kDrawAuto) {
                if (g.observers.draw_after)
                    after<E>(context, a...);
                if (g.observers.draw_call_after)
                    g.observers.draw_call_after(context, full_call<E>(a...));
            }
            if constexpr (E == kDispatch || E == kDispatchIndirect) {
                if (g.observers.dispatch_after)
                    g.observers.dispatch_after(context);
            }
            --depth;
        }
    }

    template <Entry X, typename Fn>
    static void filter(Fn real, ID3D11DeviceContext* c, A... a) {
        const auto args = std::make_tuple(a...);
        const UINT count = std::get<0>(args);
        ++depth;
        if constexpr (X == kRSSetViewports) {
            D3D11_VIEWPORT out[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
            if (g.observers.viewports && count <= D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE &&
                g.observers.viewports(c, count, std::get<1>(args), out))
                real(c, count, out);
            else
                real(c, a...);
        } else {
            D3D11_RECT out[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
            if (g.observers.scissors && count <= D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE &&
                g.observers.scissors(c, count, std::get<1>(args), out))
                real(c, count, out);
            else
                real(c, a...);
        }
        --depth;
    }

    // Another immediate context's target bind (Observers::other_targets), while one is observed.
    static void other_targets(ID3D11DeviceContext* c, A... a) {
        if (!g.observers.other_targets || !g.context.load(std::memory_order_relaxed) ||
            c->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
            return;
        const auto args = std::make_tuple(a...);
        if (std::get<0>(args) != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
            g.observers.other_targets(c, std::get<0>(args), std::get<1>(args), std::get<2>(args));
    }

    template <Entry X>
    static DrawCall call(A... a) {
        const auto args = std::make_tuple(a...);
        DrawCall d;
        d.count = std::get<0>(args);
        if constexpr (X == kDrawIndexed) {
            d.start = std::get<1>(args);
            d.baseVertex = std::get<2>(args);
        } else if constexpr (X == kDraw) {
            d.start = std::get<1>(args);
        } else if constexpr (X == kDrawIndexedInstanced) {
            d.instances = std::get<1>(args);
            d.start = std::get<2>(args);
            d.baseVertex = std::get<3>(args);
            d.startInstance = std::get<4>(args);
        } else if constexpr (X == kDrawInstanced) {
            d.instances = std::get<1>(args);
            d.start = std::get<2>(args);
            d.startInstance = std::get<3>(args);
        }
        return d;
    }

    // A copy's arguments (CopyResource: dst, src; CopySubresourceRegion: dst, sub, x, y, z, src, sub, box; the 1 form
    // with its flags last).
    template <Entry X>
    static CopyCall copy_call(A... a) {
        const auto args = std::make_tuple(a...);
        CopyCall cc;
        cc.entry = X;
        if constexpr (X == kCopyResource) {
            cc.dst = std::get<0>(args);
            cc.src = std::get<1>(args);
        } else {
            cc.dst = std::get<0>(args);
            cc.dstSub = std::get<1>(args);
            cc.dstX = std::get<2>(args);
            cc.dstY = std::get<3>(args);
            cc.dstZ = std::get<4>(args);
            cc.src = std::get<5>(args);
            cc.srcSub = std::get<6>(args);
            cc.box = std::get<7>(args);
            if constexpr (X == kCopySubresourceRegion1)
                cc.flags = std::get<8>(args);
        }
        return cc;
    }

    // Any draw's arguments, with its entry (indirect: the buffer and offset, counts 0; DrawAuto: none).
    template <Entry X>
    static DrawCall full_call(A... a) {
        DrawCall d;
        if constexpr (X == kDrawIndexed || X == kDraw || X == kDrawIndexedInstanced || X == kDrawInstanced) {
            d = call<X>(a...);
        } else if constexpr (X == kDrawIndexedInstancedIndirect || X == kDrawInstancedIndirect) {
            const auto args = std::make_tuple(a...);
            d.instances = 0;
            d.indirect = std::get<0>(args);
            d.indirectOffset = std::get<1>(args);
        } else {
            d.instances = 0;
        }
        d.entry = X;
        return d;
    }

    template <Entry X>
    static void after(ID3D11DeviceContext* c, A... a) {
        if constexpr (X == kDraw) {
            const auto args = std::make_tuple(a...);
            g.observers.draw_after(c, X, std::get<0>(args), 1, std::get<1>(args));
        } else if constexpr (X == kDrawIndexed) {
            g.observers.draw_after(c, X, std::get<0>(std::make_tuple(a...)), 1, 0);
        } else if constexpr (X == kDrawIndexedInstanced || X == kDrawInstanced) {
            const auto args = std::make_tuple(a...);
            g.observers.draw_after(c, X, std::get<0>(args), std::get<1>(args), 0);
        } else {
            g.observers.draw_after(c, X, 0, 0, 0);
        }
    }
    template <std::size_t... N>
    static void* get(int n, std::index_sequence<N...>) {
        void* const table[] = {reinterpret_cast<void*>(&fn<static_cast<int>(N)>)...};
        return table[n];
    }
    static void* get(int n) { return get(n, std::make_index_sequence<kFunctions>{}); }

    template <Entry X>
    static void observe(ID3D11DeviceContext* c, A... a) {
        const Observers& o = g.observers;
        if constexpr (X == kOMSetRenderTargets || X == kOMSetRenderTargetsAndUavs) {
            const auto args = std::make_tuple(a...);
            const UINT count = std::get<0>(args);
            if (o.targets && count != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
                o.targets(c, count, std::get<1>(args), std::get<2>(args));
        } else if constexpr (X == kDrawIndexed || X == kDraw) {
            if (o.draw)
                o.draw(c, X, std::get<0>(std::make_tuple(a...)), 1);
        } else if constexpr (X == kDrawIndexedInstanced || X == kDrawInstanced) {
            const auto args = std::make_tuple(a...);
            if (o.draw)
                o.draw(c, X, std::get<0>(args), std::get<1>(args));
        } else if constexpr (X == kDrawIndexedInstancedIndirect || X == kDrawInstancedIndirect || X == kDrawAuto) {
            if (o.draw)
                o.draw(c, X, 0, 0);
        } else if constexpr (X == kDispatch) {
            const auto args = std::make_tuple(a...);
            if (o.dispatch)
                o.dispatch(c, std::get<0>(args), std::get<1>(args), std::get<2>(args));
        } else if constexpr (X == kDispatchIndirect) {
            if (o.dispatch)
                o.dispatch(c, 0, 0, 0);
        } else if constexpr (X == kClearRenderTargetView) {
            const auto args = std::make_tuple(a...);
            if (o.clear_target)
                o.clear_target(c, std::get<0>(args), std::get<1>(args));
        } else if constexpr (X == kClearDepthStencilView) {
            const auto args = std::make_tuple(a...);
            if (o.clear_depth)
                o.clear_depth(c, std::get<0>(args), std::get<1>(args), std::get<2>(args), std::get<3>(args));
        } else if constexpr (X == kUpdateSubresource) {
            const auto args = std::make_tuple(a...);
            if (o.update)
                o.update(c, std::get<0>(args), std::get<1>(args), std::get<2>(args), std::get<3>(args), std::get<4>(args),
                         std::get<5>(args));
        } else if constexpr (X == kExecuteCommandList) {
            if (o.execute)
                o.execute(c, std::get<0>(std::make_tuple(a...)));
        } else if constexpr (X == kUnmap) {
            const auto args = std::make_tuple(a...);
            if (o.unmap)
                o.unmap(c, std::get<0>(args), std::get<1>(args));
        } else if constexpr (X == kResolveSubresource) {
            const auto args = std::make_tuple(a...);
            if (o.resolve)
                o.resolve(c, std::get<0>(args), std::get<1>(args), std::get<2>(args), std::get<3>(args), std::get<4>(args));
        } else if constexpr (X == kVSSetConstantBuffers || X == kPSSetConstantBuffers || X == kCSSetConstantBuffers ||
                             X == kPSSetShaderResources || X == kCSSetShaderResources) {
            const auto args = std::make_tuple(a...);
            if (o.bind)
                o.bind(c, X, std::get<0>(args), std::get<1>(args), reinterpret_cast<void* const*>(std::get<2>(args)),
                       nullptr, nullptr);
        } else if constexpr (X == kCSSetConstantBuffers1) {
            const auto args = std::make_tuple(a...);
            if (o.bind)
                o.bind(c, X, std::get<0>(args), std::get<1>(args), reinterpret_cast<void* const*>(std::get<2>(args)),
                       std::get<3>(args), std::get<4>(args));
        } else if constexpr (X == kClearState) {
            if (o.bind)
                o.bind(c, X, 0, 0, nullptr, nullptr, nullptr);
        }
    }
};

// Map returns its HRESULT: observed before (map_before) and after it went on (the observer wants the mapped place).
struct MapDetours {
    template <int N>
    static HRESULT STDMETHODCALLTYPE fn(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource,
                                        D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* mapped) {
        using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT,
                                               D3D11_MAPPED_SUBRESOURCE*);
        const Fn real = reinterpret_cast<Fn>(g.functions[kMap].real[N]);
        bool observed = depth == 0 && context == g.context.load(std::memory_order_relaxed);
        if (observed) {  // counted for uninstall's wait, as the other detours
            inFlight.fetch_add(1);
            observed = context == g.context.load();
            if (!observed)
                inFlight.fetch_sub(1);
        }
        if (!observed) {
            ++depth;
            const HRESULT hr = real(context, resource, subresource, type, flags, mapped);
            --depth;
            return hr;
        }
        const InFlight counted;
        ++depth;
        if (g.observers.map_before)
            g.observers.map_before(context, resource, subresource, type);
        const HRESULT hr = real(context, resource, subresource, type, flags, mapped);
        if (SUCCEEDED(hr) && mapped && g.observers.map)
            g.observers.map(context, resource, subresource, type, *mapped);
        --depth;
        return hr;
    }
    template <std::size_t... N>
    static void* get(int n, std::index_sequence<N...>) {
        void* const table[] = {reinterpret_cast<void*>(&fn<static_cast<int>(N)>)...};
        return table[n];
    }
    static void* get(int n) { return get(n, std::make_index_sequence<kFunctions>{}); }
};

void* detour_for(int e, int n) {
    using RTVs = ID3D11RenderTargetView* const*;
    switch (e) {
        case kOMSetRenderTargets:
            return Detours<kOMSetRenderTargets, UINT, RTVs, ID3D11DepthStencilView*>::get(n);
        case kOMSetRenderTargetsAndUavs:
            return Detours<kOMSetRenderTargetsAndUavs, UINT, RTVs, ID3D11DepthStencilView*, UINT, UINT,
                           ID3D11UnorderedAccessView* const*, const UINT*>::get(n);
        case kDrawIndexed: return Detours<kDrawIndexed, UINT, UINT, INT>::get(n);
        case kDraw: return Detours<kDraw, UINT, UINT>::get(n);
        case kDrawIndexedInstanced: return Detours<kDrawIndexedInstanced, UINT, UINT, UINT, INT, UINT>::get(n);
        case kDrawInstanced: return Detours<kDrawInstanced, UINT, UINT, UINT, UINT>::get(n);
        case kDrawIndexedInstancedIndirect: return Detours<kDrawIndexedInstancedIndirect, ID3D11Buffer*, UINT>::get(n);
        case kDrawInstancedIndirect: return Detours<kDrawInstancedIndirect, ID3D11Buffer*, UINT>::get(n);
        case kExecuteCommandList: return Detours<kExecuteCommandList, ID3D11CommandList*, BOOL>::get(n);
        case kRSSetViewports: return Detours<kRSSetViewports, UINT, const D3D11_VIEWPORT*>::get(n);
        case kRSSetScissorRects: return Detours<kRSSetScissorRects, UINT, const D3D11_RECT*>::get(n);
        case kVSSetConstantBuffers1:
            return Detours<kVSSetConstantBuffers1, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*>::get(n);
        case kPSSetConstantBuffers1:
            return Detours<kPSSetConstantBuffers1, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*>::get(n);
        case kUnmap: return Detours<kUnmap, ID3D11Resource*, UINT>::get(n);
        case kResolveSubresource:
            return Detours<kResolveSubresource, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT>::get(n);
        case kMap: return MapDetours::get(n);
        case kUpdateSubresource:
            return Detours<kUpdateSubresource, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT>::get(n);
        case kDispatch: return Detours<kDispatch, UINT, UINT, UINT>::get(n);
        case kDispatchIndirect: return Detours<kDispatchIndirect, ID3D11Buffer*, UINT>::get(n);
        case kDrawAuto: return Detours<kDrawAuto>::get(n);
        case kClearRenderTargetView:
            return Detours<kClearRenderTargetView, ID3D11RenderTargetView*, const FLOAT*>::get(n);
        case kClearDepthStencilView:
            return Detours<kClearDepthStencilView, ID3D11DepthStencilView*, UINT, FLOAT, UINT8>::get(n);
        case kVSSetConstantBuffers: return Detours<kVSSetConstantBuffers, UINT, UINT, ID3D11Buffer* const*>::get(n);
        case kPSSetConstantBuffers: return Detours<kPSSetConstantBuffers, UINT, UINT, ID3D11Buffer* const*>::get(n);
        case kCSSetConstantBuffers: return Detours<kCSSetConstantBuffers, UINT, UINT, ID3D11Buffer* const*>::get(n);
        case kCSSetConstantBuffers1:
            return Detours<kCSSetConstantBuffers1, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*>::get(n);
        case kPSSetShaderResources:
            return Detours<kPSSetShaderResources, UINT, UINT, ID3D11ShaderResourceView* const*>::get(n);
        case kCSSetShaderResources:
            return Detours<kCSSetShaderResources, UINT, UINT, ID3D11ShaderResourceView* const*>::get(n);
        case kClearState: return Detours<kClearState>::get(n);
        case kCopyResource: return Detours<kCopyResource, ID3D11Resource*, ID3D11Resource*>::get(n);
        case kCopySubresourceRegion:
            return Detours<kCopySubresourceRegion, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT,
                           const D3D11_BOX*>::get(n);
        case kCopySubresourceRegion1:
            return Detours<kCopySubresourceRegion1, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT,
                           const D3D11_BOX*, UINT>::get(n);
        default: return nullptr;
    }
}

// Entries whose detours take the same arguments and mean the same to the observers (an indirect draw is reported as
// 0 vertices, 0 instances either way).
int signature(int e) { return e == kDrawInstancedIndirect ? kDrawIndexedInstancedIndirect : e; }

// The entry other than `e` already hooked on `fn`, or -1. Under g.mutex.
int owner_of(int e, void* fn) {
    for (int o = 0; o < kEntries; ++o)
        for (int i = 0; o != e && i < g.functions[o].count; ++i)
            if (g.functions[o].target[i] == fn)
                return o;
    return -1;
}

// The function entry `e` holds now, hooked if new. Under g.mutex.
void hook_entry(int e) {
    if (!(g.wanted & (1u << e)))
        return;
    void* fn = (*reinterpret_cast<void** const*>(g.context.load()))[kSlot[e]];
    Functions& f = g.functions[e];
    for (int i = 0; i < f.count; ++i)
        if (f.target[i] == fn)
            return;
    if (f.count == kFunctions) {
        if (!f.full) {
            f.full = true;
            ++g.stats.full;
            logf("context hooks: the context's %s entry holds a fifth function: calls through it aren't seen", kName[e]);
        }
        return;
    }
    const int n = f.count;
    f.target[n] = fn;
    // One d3d11 function in two entries: one detour only (MinHook refuses a second), so calls through this entry reach
    // the other entry's. Kept when they read the same arguments; otherwise neither is observed there, since the
    // detour would read this entry's arguments as its own.
    if (const int other = owner_of(e, fn); other >= 0) {
        f.real[n] = fn;
        ++g.stats.failed;
        if (signature(other) != signature(e) && MH_DisableHook(fn) == MH_OK)
            logf("context hooks: the context's %s and %s entries share function %p: unhooked, calls through both pass "
                 "on unobserved", kName[other], kName[e], fn);
        else
            logf("context hooks: the context's %s entry shares function %p with %s: its calls are seen as %s'", kName[e],
                 fn, kName[other], kName[other]);
        ++f.count;
        return;
    }
    const MH_STATUS created = MH_CreateHook(fn, detour_for(e, n), &f.real[n]);
    if (created == MH_OK && MH_EnableHook(fn) == MH_OK) {
        ++g.stats.functions;
    } else {
        f.real[n] = fn;
        ++g.stats.failed;
        // ALREADY_CREATED here: hooked by other code of ours (not this file's): its detour gets the calls, not ours.
        logf("context hooks: the context's %s function %p couldn't be hooked%s", kName[e], fn,
             created == MH_ERROR_ALREADY_CREATED ? " (another hook of ours is on it)" : "");
    }
    ++f.count;  // last: the detours read real[] up to it
}

#if defined(SIM_QVFR_VERIFY_BATCH)
// The queue is process-wide. Only the isolated probe installs these observers alone, on its own WARP context.
// Keep the individual path for every other test, all rescans, and any shared or already owned target.
bool batch_probe() {
    char test[64] = {};
    char enabled[2] = {};
    if (GetEnvironmentVariableA("SQVFR_VERIFY_BATCH", enabled, sizeof(enabled)) != 1 || enabled[0] != '1' ||
        !GetEnvironmentVariableA("SIM_QVFR_TEST", test, sizeof(test)) ||
        std::strcmp(test, "scs_pass_probe_test") != 0 || GetEnvironmentVariableA("SQVFR_VERIFY_NO_BATCH", nullptr, 0))
        return false;
    using verification_batch::Result;
    verification_batch::Entry entriesToInstall[kEntries] = {};
    int indices[kEntries] = {};
    int count = 0;
    for (int e = 0; e < kEntries; ++e) {
        if (g.functions[e].count) return false;
        if (!(g.wanted & (1u << e))) continue;
        indices[count] = e;
        void* fn = (*reinterpret_cast<void** const*>(g.context.load()))[kSlot[e]];
        entriesToInstall[count++] = {fn, detour_for(e, 0), &g.functions[e].real[0]};
    }
    struct Operations {
        bool create(const verification_batch::Entry& e) {
            return MH_CreateHook(e.target, e.observer, e.original) == MH_OK;
        }
        bool queue(void* target) { return MH_QueueEnableHook(target) == MH_OK; }
        bool apply() { return MH_ApplyQueued() == MH_OK; }
        bool remove(void* target) { return MH_RemoveHook(target) == MH_OK; }
    } ops;
    const auto result = verification_batch::install(entriesToInstall, count, ops);
    if (result == Result::Individual) {
        std::printf("context hooks test: first pass refused, using individual enables\n");
        return false;
    }
    if (result == Result::Stop) {
        std::fprintf(stderr, "context hooks test: incomplete batch, stopping the probe\n");
        std::fflush(nullptr);
        std::_Exit(EXIT_FAILURE);
    }
    for (int i = 0; i < count; ++i) {
        Functions& f = g.functions[indices[i]];
        f.target[0] = entriesToInstall[i].target;
        f.count = 1;
    }
    g.stats.functions += count;
    std::printf("context hooks test: first pass applied %d entries in one batch\n", count);
    return true;
}
#endif

void hook_entries() {
#if defined(SIM_QVFR_VERIFY_BATCH)
    if (batch_probe()) return;
#endif
    for (int e = 0; e < kEntries; ++e)
        hook_entry(e);
}

// Every function `context`'s wanted entries hold, idle and busy, with and without multithread protection. Under g.mutex,
// with g.context already `context`.
void scan(ID3D11DeviceContext* context) {
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    // A command of ours that changes nothing the game sees: a 16-byte constant buffer of our own updated.
    ComPtr<ID3D11Buffer> scratch;
    const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (device)
        device->CreateBuffer(&bd, nullptr, &scratch);
    const float zero[4] = {};
    const auto idle_and_busy = [&] {
        hook_entries();
        context->Flush();
        hook_entries();
        if (scratch) {
            ++depth;  // our own command: not observed
            context->UpdateSubresource(scratch.Get(), 0, nullptr, zero, 0, 0);
            --depth;
        }
        hook_entries();
    };
    idle_and_busy();
    ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&multithread))) && !multithread->GetMultithreadProtected()) {
        multithread->SetMultithreadProtected(TRUE);
        idle_and_busy();
        multithread->SetMultithreadProtected(FALSE);
        hook_entries();
        g.stats.protectionTried = true;
    }
}

}  // namespace

bool install(ID3D11DeviceContext* context, uint32_t wanted, const Observers& observers) {
    std::lock_guard lock(g.mutex);
    if (ID3D11DeviceContext* const current = g.context.load(); !context || current)
        return current == context && context;
    if (!minhook_ready("context hooks", ": off"))
        return false;
    g.wanted = wanted;
    g.observers = observers;
    g.context.store(context);  // last: the detours start observing once it's set
    scan(context);
    logf("context hooks: %d d3d11 functions hooked for %d entries%s%s", g.stats.functions,
         [&] {
             int n = 0;
             for (int e = 0; e < kEntries; ++e)
                 n += (wanted >> e) & 1;
             return n;
         }(),
         g.stats.failed ? " (some refused)" : "", g.stats.protectionTried ? "" : " (protection already on: its plain functions at rescans)");
    return true;
}

void rescan() {
    std::lock_guard lock(g.mutex);
    if (g.context.load())
        hook_entries();
}

bool retarget(ID3D11DeviceContext* context) {
    std::lock_guard lock(g.mutex);
    ID3D11DeviceContext* const current = g.context.load();
    if (!current || !context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return false;
    if (current == context)
        return true;
    const int before = g.stats.functions;
    g.context.store(context);
    ++depth;  // the scan's own commands on the context: not observed
    scan(context);
    --depth;
    logf("context hooks: observing context %p now (was %p), %d more d3d11 functions hooked", static_cast<void*>(context),
         static_cast<void*>(current), g.stats.functions - before);
    return true;
}

ID3D11DeviceContext* observed_context() { return g.context.load(); }

// The hooks stay in d3d11's code (a game thread may be inside one): with no context they pass every call straight on.
// The detours themselves (this file's state) live for the process. Calls already inside an observer are waited out
// (bounded) so the caller may free its observers' state after this returns; never from inside an observer.
void uninstall() {
    std::lock_guard lock(g.mutex);
    g.context.store(nullptr);
    if (depth != 0)
        return;  // inside a detour on this thread: waiting would wait on ourselves
    const ULONGLONG start = GetTickCount64();
    while (inFlight.load() != 0) {
        if (GetTickCount64() - start > 500) {
            log_line("context hooks: uninstall: a call still inside an observer after 500 ms: going on");
            return;
        }
        Sleep(0);
    }
}

Bypass::Bypass() { ++depth; }
Bypass::~Bypass() { --depth; }

Stats stats() {
    std::lock_guard lock(g.mutex);
    return g.stats;
}

bool installed() {
    std::lock_guard lock(g.mutex);
    return g.context.load() != nullptr;
}

}  // namespace simqvfr::context_hooks
