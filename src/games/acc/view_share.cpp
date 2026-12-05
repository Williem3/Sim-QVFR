#include "view_share.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include "../../engine/context_hooks.h"
#include "../../log.h"
#include "../../quad/d3d11_view_resample.h"
#include "../../quad/focus_turn.h"
#include "fixation.h"
#include "views.h"

namespace acc {
namespace {

using Microsoft::WRL::ComPtr;

// ID3D11DeviceContext's vtable (d3d11.h order: IUnknown 0-2, ID3D11DeviceChild 3-6, then the context's own).
constexpr std::size_t kSlotDrawIndexed = 12, kSlotOMSetRenderTargets = 33, kSlotOMSetRenderTargetsAndUavs = 34,
                      kSlotDispatch = 41;
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using SetTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                              ID3D11DepthStencilView*);
using SetTargetsAndUavsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                     ID3D11DepthStencilView*, UINT, UINT,
                                                     ID3D11UnorderedAccessView* const*, const UINT*);
// Each vtable hooked, with what it held: ACC can recreate its session on a context of another class (a log: the
// second session's context had another vtable), and a hook must reach the original of the context it is called on.
struct Hooked {
    void** vtable;
    DrawIndexedFn drawIndexed;
    DispatchFn dispatch;
    SetTargetsFn setTargets;
    SetTargetsAndUavsFn setTargetsAndUavs;
};
constexpr int kMaxHooked = 8;
Hooked hooked[kMaxHooked] = {};
std::atomic<int> hookedCount{0};
const Hooked* hooked_for_vtable(void** vtable) {
    const int n = hookedCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (hooked[i].vtable == vtable)
            return &hooked[i];
    return nullptr;
}
const Hooked* hooked_for(ID3D11DeviceContext* ctx) { return hooked_for_vtable(*reinterpret_cast<void***>(ctx)); }
// The last session's entry: the originals for a context whose vtable holds our hooks but was never hooked (a copy
// of a hooked one, another wrapper's). Entries are never dropped, so one exists whenever a hook can run.
std::atomic<int> sessionEntry{-1};
const Hooked* fallback_entry() {
    const int s = sessionEntry.load(std::memory_order_acquire);
    if (s >= 0)
        return &hooked[s];
    return hookedCount.load(std::memory_order_acquire) > 0 ? &hooked[0] : nullptr;
}
const Hooked& originals(ID3D11DeviceContext* ctx) {
    if (const Hooked* h = hooked_for(ctx))
        return *h;
    return *fallback_entry();
}

// D3D11's own immediate context keeps its vtable per context, on the heap beside it, and rewrites its draw and
// dispatch slots itself as state changes (a log, 2026-11-04: those two hooks never ran without RenderDoc, whose
// wrapper has a fixed vtable; OMSetRenderTargets, not rewritten, ran 400k times per 900 frames). So the target-set
// hooks, which run before every pass, put those two back on the session's context, keeping what D3D11 last wrote
// as the original to call. Same thread as D3D11's rewrites (the immediate context's), so no race.
std::atomic<std::uint64_t> rearms{0};
template <typename Fn>
void rearm_slot(void** vtable, std::size_t slot, void* hook, Fn& original) {
    void* now = vtable[slot];
    if (now == hook)
        return;
    // D3D11's per-context vtable is heap memory it writes itself: writable, no VirtualProtect per rearm.
    MEMORY_BASIC_INFORMATION info{};
    const bool writable = VirtualQuery(&vtable[slot], &info, sizeof(info)) &&
                          (info.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0;
    DWORD old = 0;
    if (!writable && !VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &old))
        return;
    original = reinterpret_cast<Fn>(now);
    vtable[slot] = hook;
    if (!writable)
        VirtualProtect(&vtable[slot], sizeof(void*), old, &old);
    rearms.fetch_add(1, std::memory_order_relaxed);
}
void STDMETHODCALLTYPE draw_indexed_hook(ID3D11DeviceContext* ctx, UINT count, UINT start, INT base);
void STDMETHODCALLTYPE dispatch_hook(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z);
void rearm(ID3D11DeviceContext* ctx) {
    void** vtable = *reinterpret_cast<void***>(ctx);
    Hooked* h = const_cast<Hooked*>(hooked_for_vtable(vtable));
    if (!h)
        return;
    rearm_slot(vtable, kSlotDrawIndexed, reinterpret_cast<void*>(&draw_indexed_hook), h->drawIndexed);
    rearm_slot(vtable, kSlotDispatch, reinterpret_cast<void*>(&dispatch_hook), h->dispatch);
}

std::atomic<bool> shareSsr{true}, shareAo{true}, shareBloom{true};
// view_share_configure's, for view_share_set_off
std::atomic<bool> configuredSsr{true}, configuredAo{true}, configuredBloom{true};
std::atomic<bool> active{false};
std::atomic<ID3D11DeviceContext*> immediate{nullptr};

// The render thread's (the only caller of ACC's immediate context), and view_share_stop's: under `mutex`.
std::mutex mutex;
simqvfr::D3D11ViewResample resampler;
ComPtr<ID3D11Texture2D> eyeSsr[2];
simqvfr::ViewRegion eyeSsrRegion[2];
bool eyeSsrFresh[2] = {};
// The texture each eye last drew its AO into this frame (compared, never dereferenced): a focus view's draw is
// refilled only from the same texture's eye region. Under DLSS several single-channel textures share the scene
// textures' size (2026-11-04), so a focus view's draw into one must not take an eye's draw into another.
ID3D11Resource* eyeAo[2] = {};
// A focus view's refill, waiting for ACC to leave the AO texture: on track each view draws its AO several times a
// frame into the same texture (2026-11-04: 3-4 draws per eye), so a refill after a focus view's first draw was drawn
// over by its next ones. Done when the render target moves off that texture (or at the frame's end), from its eye's
// finished region.
struct AoPending {
    ComPtr<ID3D11Texture2D> texture;
    simqvfr::ViewRegion eye, focus;
    bool set = false;
};
AoPending aoPending[2];  // under `mutex`

// One frame's AO-candidate draws now and then (the first few reports), to see which textures each view draws into.
struct AoTrace {
    bool recording = false;
    int reports = 0;
    struct Entry {
        int view;
        const void* texture;
        unsigned width, height;
        char action;  // e: an eye's; p: a focus view's, refill pending; r: refilled; o: into another texture than its
                      // eye's; n: no eye yet
    };
    Entry entries[64];
    int count = 0, dropped = 0, trackReports = 0;
};
AoTrace aoTrace;  // under `mutex`
// Render thread only: the texture the last dispatch wrote, if it looked like the SSR denoiser's output; the bound
// render target 0, if it looks like the AO texture. Compared, never dereferenced.
ID3D11Resource* armed = nullptr;
ID3D11Resource* aoTarget = nullptr;

struct Counts {
    std::atomic<std::uint64_t> shared[2], eyes{0}, noEye{0}, failed{0}, unplaced{0}, otherTexture{0};
    std::atomic<bool> unplacedLogged{false}, firstLogged{false};
};
Counts ssrCounts, aoCounts, bloomCounts;

// Bloom (under `mutex`): each eye's bloom region, copied aside at its tonemapper draw (every view's bloom is drawn
// into the same texture); each focus view's dirt mask, resampled from the game's through its box at its draw.
ComPtr<ID3D11Texture2D> eyeBloom[2];
simqvfr::ViewRegion eyeBloomRegion[2];
bool eyeBloomFresh[2] = {};
ComPtr<ID3D11Texture2D> focusDirt[2];
ComPtr<ID3D11ShaderResourceView> focusDirtView[2];
std::atomic<std::uint64_t> dirtShared{0}, dirtFailed{0};
// Three-index draws seen, and those turned down: not into the views' target, no R11G11B10 render target in t1.
std::atomic<std::uint64_t> tonemapCandidates{0}, notViewsTarget{0}, noBloomTexture{0};
bool bloomLogged = false, bloomTooSmallLogged = false;
std::atomic<bool> bloomRule{true};  // acc_bloom_rule (view_share_set_bloom_rule)
std::atomic<std::uint64_t> bloomRuleHeld{0}, bloomRuleMissed{0};
bool bloomRuleLogged = false, bloomRuleMissLogged = false;
std::uint64_t frames = 0;

// Whether the hooks run at all, for the report: calls of each, and how many came on the session's context. The
// share worked only under RenderDoc (its own context wrapper) and saw nothing without it (2026-11-04).
struct HookCalls {
    std::atomic<std::uint64_t> draws{0}, drawsMine{0}, dispatches{0}, dispatchesMine{0}, targets{0}, targetsMine{0};
};
HookCalls hookCalls;
bool observedHooks = true;  // acc_view_share_observed (view_share_start's comment)
bool passProbeOn = false;   // acc_view_pass_probe (pass_probe_note's comment)
void** sessionVtable = nullptr;  // the session's context's vtable (view_share_start), under `mutex`
ComPtr<ID3D11DeviceContext> sessionContext;  // under `mutex`

bool scene_texture(ID3D11Resource* r, DXGI_FORMAT a, DXGI_FORMAT b) {
    D3D11_RESOURCE_DIMENSION dim;
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return false;
    D3D11_TEXTURE2D_DESC d;
    static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    if (d.Format != a && d.Format != b)
        return false;
    int target[2];
    views_target(target);
    // The scene textures span the views, rounded up to 4 (docs/recon-acc.md). The views can reach past the target: with
    // an odd eye width (1614) UE starts the right eye at an even x (1616), so its views end at 3230 and its
    // scene textures are 3232 wide against a 3228 target (2026-11-04: none matched, nothing was shared). Under
    // DLSS (or any screen percentage) the views render smaller than the target and the scene textures with them
    // (2026-11-04, Quality: views reach 1941x892, scene textures 1944x892 in a 2904x1336 target): so the views'
    // final rects alone size them, the target only before the renderer first reported them.
    int extent[2] = {0, 0};
    for (int v = 0; v < 4; ++v) {
        int rect[4];
        if (views_view_rect(v, rect)) {
            extent[0] = std::max(extent[0], rect[0] + rect[2]);
            extent[1] = std::max(extent[1], rect[1] + rect[3]);
        }
    }
    if (extent[0] <= 0 || extent[1] <= 0) {
        extent[0] = target[0];
        extent[1] = target[1];
    }
    // At least the views on both axes, but no bound above: UE keeps its scene textures at the largest size any
    // render asked for (on track a 2048x2048 one: 2904x2048 with DLSS off, 2048x2048 under DLSS, whose views reach
    // only 1941 across; 2026-11-04). The passes that use them are told apart by more than size: AO by its draws at
    // the views' viewports, the reflections by the composite that reads them with a cube array bound.
    const int w = static_cast<int>(d.Width), h = static_cast<int>(d.Height);
    const bool match = w >= extent[0] - 2 && h >= extent[1] - 2;
    if (!match) {  // each kind turned down once (format and size): what the scene textures really are
        static std::mutex loggedMutex;
        static std::vector<std::uint64_t> logged;
        const std::uint64_t key = (static_cast<std::uint64_t>(d.Format) << 40) | (static_cast<std::uint64_t>(w) << 20) |
                                  static_cast<std::uint64_t>(h);
        std::lock_guard guard(loggedMutex);
        if (logged.size() < 32 && std::find(logged.begin(), logged.end(), key) == logged.end()) {
            logged.push_back(key);
            simqvfr::logf("acc view share: format %d texture %dx%d (mips %u, array %u, bind 0x%x) is not a scene texture "
                        "(views reach %dx%d, target %dx%d)",
                        static_cast<int>(d.Format), w, h, d.MipLevels, d.ArraySize, d.BindFlags, extent[0], extent[1],
                        target[0], target[1]);
        }
    }
    return match;
}

bool on_immediate(ID3D11DeviceContext* ctx) {
    return ctx == immediate.load(std::memory_order_relaxed) && active.load(std::memory_order_relaxed);
}

// The view the bound viewport is (-1: none, logged once per effect), its rect in `region`. `output`: matched against
// the views' output rects (post-processing after an upscaler), else their rendered ones.
int bound_view(ID3D11DeviceContext* ctx, Counts& counts, const char* what, simqvfr::ViewRegion& region,
               bool output = false) {
    D3D11_VIEWPORT vp{};
    UINT n = 1;
    ctx->RSGetViewports(&n, &vp);
    int rects[4][4] = {};
    bool have[4] = {};
    for (int v = 0; v < 4; ++v)
        have[v] = output ? views_output_rect(v, rects[v]) : views_view_rect(v, rects[v]);
    const int view = n ? view_at(rects, have, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height) : -1;
    if (view < 0) {
        counts.unplaced.fetch_add(1, std::memory_order_relaxed);
        if (!counts.unplacedLogged.exchange(true))
            simqvfr::logf("acc view share: %s at viewport %.0f,%.0f %.0fx%.0f, none of the views' (%d,%d %dx%d / %d,%d "
                        "%dx%d / %d,%d %dx%d / %d,%d %dx%d): left as it is",
                        what, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, rects[0][0], rects[0][1], rects[0][2],
                        rects[0][3], rects[1][0], rects[1][1], rects[1][2], rects[1][3], rects[2][0], rects[2][1],
                        rects[2][2], rects[2][3], rects[3][0], rects[3][1], rects[3][2], rects[3][3]);
        return -1;
    }
    region = {rects[view][0], rects[view][1], rects[view][2], rects[view][3]};
    return view;
}

// Focus view e's mapping into its eye from this frame's record (what its views were rendered with).
bool focus_mapping(int e, simqvfr::ViewMapping& m) {
    simqvfr::Views4Frame frame{};
    if (!views_latest_frame(frame) || frame.focusTan[e][1] <= frame.focusTan[e][0] ||
        frame.outerTan[e][1] <= frame.outerTan[e][0])
        return false;
    for (int i = 0; i < 4; ++i) {
        m.focusTan[i] = frame.focusTan[e][i];
        m.eyeTan[i] = frame.outerTan[e][i];
    }
    simqvfr::to_matrix(frame.turn[e], m.rotation);  // the focus camera is the eye's turned by turn[e]
    return true;
}

void note_shared(Counts& counts, const char* what, int view, const simqvfr::ViewRegion& from, const simqvfr::ViewRegion& to) {
    counts.shared[view - 2].fetch_add(1, std::memory_order_relaxed);
    if (!counts.firstLogged.exchange(true))
        simqvfr::logf("acc view share: focus view %d's %s from its eye's (eye %d,%d %dx%d -> focus %d,%d %dx%d)", view, what,
                    from.x, from.y, from.width, from.height, to.x, to.y, to.width, to.height);
}

// ---- SSR ----

void dispatch_after_work(ID3D11DeviceContext* ctx);
void STDMETHODCALLTYPE dispatch_hook(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z) {
    originals(ctx).dispatch(ctx, x, y, z);
    dispatch_after_work(ctx);
}
// After a Dispatch (the vtable hook, or the core's observed one): an SSR denoiser's output armed for the next draw
void dispatch_after_work(ID3D11DeviceContext* ctx) {
    hookCalls.dispatches.fetch_add(1, std::memory_order_relaxed);
    if (!on_immediate(ctx))
        return;
    hookCalls.dispatchesMine.fetch_add(1, std::memory_order_relaxed);
    armed = nullptr;
    if (!shareSsr.load(std::memory_order_relaxed))
        return;
    ID3D11UnorderedAccessView* uav = nullptr;
    ctx->CSGetUnorderedAccessViews(0, 1, &uav);
    if (!uav)
        return;
    ID3D11Resource* r = nullptr;
    uav->GetResource(&r);
    uav->Release();
    if (r && scene_texture(r, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_TYPELESS))
        armed = r;
    if (r)
        r->Release();
}

// The draw right after an armed dispatch: if it reads that texture with a cube array bound, a view's reflection
// composite.
void on_composite(ID3D11DeviceContext* ctx, ID3D11Resource* written) {
    ID3D11ShaderResourceView* srvs[32] = {};
    ctx->PSGetShaderResources(0, 32, srvs);
    bool cubeArray = false;
    ComPtr<ID3D11Texture2D> ssr;
    for (ID3D11ShaderResourceView* srv : srvs) {
        if (!srv)
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC d;
        srv->GetDesc(&d);
        cubeArray = cubeArray || d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
        ComPtr<ID3D11Resource> r;
        srv->GetResource(&r);
        if (r.Get() == written)
            r.As(&ssr);
        srv->Release();
    }
    if (!cubeArray || !ssr)
        return;
    simqvfr::ViewRegion region;
    const int view = bound_view(ctx, ssrCounts, "a reflection composite", region);
    if (view < 0)
        return;
    if (view < 2) {
        eyeSsr[view] = ssr;
        eyeSsrRegion[view] = region;
        eyeSsrFresh[view] = true;
        ssrCounts.eyes.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const int e = view - 2;
    if (!eyeSsrFresh[e] || !eyeSsr[e]) {
        ssrCounts.noEye.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    eyeSsrFresh[e] = false;
    simqvfr::ViewMapping m{};
    if (!focus_mapping(e, m) || !resampler.resample(eyeSsr[e].Get(), eyeSsrRegion[e], ssr.Get(), region, m)) {
        ssrCounts.failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    note_shared(ssrCounts, "reflections", view, eyeSsrRegion[e], region);
}

// ---- AO ----

void flush_ao();

void follow_target(ID3D11DeviceContext* ctx, UINT count, ID3D11RenderTargetView* const* rtvs) {
    hookCalls.targets.fetch_add(1, std::memory_order_relaxed);
    if (!on_immediate(ctx))
        return;
    hookCalls.targetsMine.fetch_add(1, std::memory_order_relaxed);
    rearm(ctx);
    if (aoTarget && (aoPending[0].set || aoPending[1].set)) {  // ACC leaves the AO texture: its views are drawn
        std::lock_guard guard(mutex);
        if (active.load(std::memory_order_relaxed))
            flush_ao();
    }
    aoTarget = nullptr;
    if (!shareAo.load(std::memory_order_relaxed) || count == 0 || !rtvs || !rtvs[0])
        return;
    ID3D11Resource* r = nullptr;
    rtvs[0]->GetResource(&r);
    if (r && scene_texture(r, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_TYPELESS))
        aoTarget = r;
    if (r)
        r->Release();
}

void STDMETHODCALLTYPE set_targets_hook(ID3D11DeviceContext* ctx, UINT count, ID3D11RenderTargetView* const* rtvs,
                                        ID3D11DepthStencilView* dsv) {
    originals(ctx).setTargets(ctx, count, rtvs, dsv);
    follow_target(ctx, count, rtvs);
    if (on_immediate(ctx))
        fixation_targets(count, dsv);  // the base pass's depth: the scene depth (fixation.h)
}

void STDMETHODCALLTYPE set_targets_and_uavs_hook(ID3D11DeviceContext* ctx, UINT count, ID3D11RenderTargetView* const* rtvs,
                                                 ID3D11DepthStencilView* dsv, UINT uavStart, UINT uavCount,
                                                 ID3D11UnorderedAccessView* const* uavs, const UINT* initialCounts) {
    originals(ctx).setTargetsAndUavs(ctx, count, rtvs, dsv, uavStart, uavCount, uavs, initialCounts);
    if (count != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
        follow_target(ctx, count, rtvs);
        if (on_immediate(ctx))
            fixation_targets(count, dsv);
    }
}

// A draw into the AO texture (the view's AO, just drawn): after a focus view's, its region from its eye's once ACC
// leaves the texture (flush_ao).
void on_ao_drawn(ID3D11DeviceContext* ctx, ID3D11Resource* written) {
    simqvfr::ViewRegion region;
    const int view = bound_view(ctx, aoCounts, "a draw into the AO texture", region);
    if (view < 0)
        return;
    const auto trace = [&](char action) {
        if (!aoTrace.recording)
            return;
        if (aoTrace.count == static_cast<int>(std::size(aoTrace.entries))) {
            ++aoTrace.dropped;
            return;
        }
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(written)->GetDesc(&d);
        aoTrace.entries[aoTrace.count++] = {view, written, d.Width, d.Height, action};
    };
    if (view < 2) {
        eyeAo[view] = written;
        aoCounts.eyes.fetch_add(1, std::memory_order_relaxed);
        trace('e');
        return;
    }
    const int e = view - 2;
    int eyeRect[4];
    if (!eyeAo[e] || !views_view_rect(e, eyeRect)) {
        aoCounts.noEye.fetch_add(1, std::memory_order_relaxed);
        trace('n');
        return;
    }
    if (eyeAo[e] != written) {
        aoCounts.otherTexture.fetch_add(1, std::memory_order_relaxed);
        trace('o');
        return;
    }
    AoPending& pending = aoPending[e];
    pending.texture = static_cast<ID3D11Texture2D*>(written);  // scene_texture: a Texture2D
    pending.eye = {eyeRect[0], eyeRect[1], eyeRect[2], eyeRect[3]};
    pending.focus = region;
    pending.set = true;
    trace('p');
}

// The focus views' pending refills (under `mutex`), now that ACC has finished drawing into the AO texture.
void flush_ao() {
    for (int e = 0; e < 2; ++e) {
        AoPending& pending = aoPending[e];
        if (!pending.set)
            continue;
        pending.set = false;
        ComPtr<ID3D11Texture2D> ao = std::move(pending.texture);
        simqvfr::ViewMapping m{};
        if (!focus_mapping(e, m) || !resampler.resample_target(ao.Get(), pending.eye, ao.Get(), pending.focus, m)) {
            aoCounts.failed.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (aoTrace.recording && aoTrace.count < static_cast<int>(std::size(aoTrace.entries))) {
            D3D11_TEXTURE2D_DESC d{};
            ao->GetDesc(&d);
            aoTrace.entries[aoTrace.count++] = {e + 2, ao.Get(), d.Width, d.Height, 'r'};
        }
        note_shared(aoCounts, "ambient occlusion", e + 2, pending.eye, pending.focus);
    }
}

void on_tonemap(ID3D11DeviceContext* ctx, ComPtr<ID3D11ShaderResourceView>& gameDirt);

// The same work for the core's observed hooks (acc_view_share_observed): before and after a DrawIndexed, `gameDirt`
// the game's dirt mask to put back after it
void draw_indexed_before(ID3D11DeviceContext* ctx, UINT count, ComPtr<ID3D11ShaderResourceView>& gameDirt) {
    const bool mine = ctx == immediate.load(std::memory_order_relaxed);
    hookCalls.draws.fetch_add(1, std::memory_order_relaxed);
    if (mine)
        hookCalls.drawsMine.fetch_add(1, std::memory_order_relaxed);
    if (mine && armed) {
        ID3D11Resource* written = armed;
        armed = nullptr;
        std::lock_guard guard(mutex);
        if (active.load(std::memory_order_relaxed) && views_focused())
            on_composite(ctx, written);
    }
    if (mine && count == 3 && shareBloom.load(std::memory_order_relaxed)) {
        tonemapCandidates.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard guard(mutex);
        if (active.load(std::memory_order_relaxed) && views_focused())
            on_tonemap(ctx, gameDirt);
    }
}
void draw_indexed_after(ID3D11DeviceContext* ctx, ComPtr<ID3D11ShaderResourceView>& gameDirt) {
    const bool mine = ctx == immediate.load(std::memory_order_relaxed);
    if (gameDirt) {  // the game's dirt mask back where its state cache has it
        ID3D11ShaderResourceView* game = gameDirt.Get();
        ctx->PSSetShaderResources(2, 1, &game);
        gameDirt.Reset();
    }
    if (mine && aoTarget) {
        std::lock_guard guard(mutex);
        if (active.load(std::memory_order_relaxed) && views_focused())
            on_ao_drawn(ctx, aoTarget);
    }
}

void STDMETHODCALLTYPE draw_indexed_hook(ID3D11DeviceContext* ctx, UINT count, UINT start, INT base) {
    // Deferred contexts share the vtable: only the immediate one (the render thread's) touches `armed`, `aoTarget`.
    const bool mine = ctx == immediate.load(std::memory_order_relaxed);
    hookCalls.draws.fetch_add(1, std::memory_order_relaxed);
    if (mine)
        hookCalls.drawsMine.fetch_add(1, std::memory_order_relaxed);
    if (mine && armed) {
        ID3D11Resource* written = armed;
        armed = nullptr;
        std::lock_guard guard(mutex);
        if (active.load(std::memory_order_relaxed) && views_focused())
            on_composite(ctx, written);
    }
    ComPtr<ID3D11ShaderResourceView> gameDirt;
    if (mine && count == 3 && shareBloom.load(std::memory_order_relaxed)) {
        tonemapCandidates.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard guard(mutex);
        if (active.load(std::memory_order_relaxed) && views_focused())
            on_tonemap(ctx, gameDirt);
    }
    originals(ctx).drawIndexed(ctx, count, start, base);
    if (gameDirt) {  // the game's dirt mask back where its state cache has it
        ID3D11ShaderResourceView* game = gameDirt.Get();
        ctx->PSSetShaderResources(2, 1, &game);
    }
    if (mine && aoTarget) {
        std::lock_guard guard(mutex);
        if (active.load(std::memory_order_relaxed) && views_focused())
            on_ao_drawn(ctx, aoTarget);
    }
}

// ---- Bloom ----

// The focus view's dirt mask for this draw: the game's (`game`, in t2) resampled through the box into the focus view's
// own texture, bound in its place; `restore` gets the game's view to put back after the draw.
void share_dirt(ID3D11DeviceContext* ctx, int e, const ComPtr<ID3D11ShaderResourceView>& game,
                const simqvfr::ViewMapping& m, ComPtr<ID3D11ShaderResourceView>& restore) {
    ComPtr<ID3D11Resource> r;
    game->GetResource(&r);
    ComPtr<ID3D11Texture2D> texture;
    if (!r || FAILED(r.As(&texture)))
        return;
    D3D11_TEXTURE2D_DESC d;
    texture->GetDesc(&d);
    if (d.Width < 8 || d.Height < 8)  // UE's 1x1 dummy: no dirt mask to place
        return;
    D3D11_TEXTURE2D_DESC have{};
    if (focusDirt[e])
        focusDirt[e]->GetDesc(&have);
    if (!focusDirt[e] || have.Width != d.Width || have.Height != d.Height) {
        focusDirt[e].Reset();
        focusDirtView[e].Reset();
        resampler.forget_views();
        ComPtr<ID3D11Device> device;
        ctx->GetDevice(&device);
        // sRGB: what the game's view returns (linear) is written and read back as it was, finest in the darks.
        const D3D11_TEXTURE2D_DESC c{d.Width, d.Height, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {1, 0}, D3D11_USAGE_DEFAULT,
                                     D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET};
        if (FAILED(device->CreateTexture2D(&c, nullptr, &focusDirt[e])) ||
            FAILED(device->CreateShaderResourceView(focusDirt[e].Get(), nullptr, &focusDirtView[e]))) {
            focusDirt[e].Reset();
            focusDirtView[e].Reset();
            dirtFailed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    const simqvfr::ViewRegion whole{0, 0, static_cast<int>(d.Width), static_cast<int>(d.Height)};
    if (!resampler.resample_target(game.Get(), d.Width, d.Height, whole, focusDirt[e].Get(), whole, m)) {
        dirtFailed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ID3D11ShaderResourceView* mine = focusDirtView[e].Get();
    ctx->PSSetShaderResources(2, 1, &mine);
    restore = game;
    dirtShared.fetch_add(1, std::memory_order_relaxed);
}

// A three-index draw (UE's screen triangle: DrawIndexed(3, 6, 0) from its rectangle's index buffer): the tonemapper
// if it draws into the views' target at a view's output rect with an R11G11B10
// render target texture in t1 (the bloom). An eye's: its bloom region copied aside. A focus view's: its bloom region
// refilled from its eye's copy, and its dirt mask swapped (`gameDirt`: the game's, to put back after the draw).
void on_tonemap(ID3D11DeviceContext* ctx, ComPtr<ID3D11ShaderResourceView>& gameDirt) {
    ComPtr<ID3D11RenderTargetView> rtv;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv)
        return;
    ComPtr<ID3D11Resource> rt;
    rtv->GetResource(&rt);
    ComPtr<ID3D11Texture2D> output;
    if (!rt || FAILED(rt.As(&output)))
        return;
    D3D11_TEXTURE2D_DESC od;
    output->GetDesc(&od);
    int target[2];
    views_target(target);
    if (static_cast<int>(od.Width) != target[0] || static_cast<int>(od.Height) != target[1]) {
        notViewsTarget.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ID3D11ShaderResourceView* srvs[2] = {};
    ctx->PSGetShaderResources(1, 2, srvs);
    ComPtr<ID3D11ShaderResourceView> bloomView, dirtView;
    bloomView.Attach(srvs[0]);
    dirtView.Attach(srvs[1]);
    ComPtr<ID3D11Resource> br;
    if (bloomView)
        bloomView->GetResource(&br);
    ComPtr<ID3D11Texture2D> bloom;
    D3D11_TEXTURE2D_DESC bd{};
    if (br && SUCCEEDED(br.As(&bloom)))
        bloom->GetDesc(&bd);
    if (!bloom || bd.Format != DXGI_FORMAT_R11G11B10_FLOAT || !(bd.BindFlags & D3D11_BIND_RENDER_TARGET) ||
        bd.SampleDesc.Count != 1) {
        noBloomTexture.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    simqvfr::ViewRegion rect;
    const int view = bound_view(ctx, bloomCounts, "a tonemap", rect, true);
    if (view < 0)
        return;
    int bw = 0, bh = 0;
    bloom_size(rect.width, rect.height, bw, bh);
    // The bloom rule: the view's bloom at its rendered rect over 4 in a texture of the family's rendered union over 4
    // (bloom_region_rule), checked against this texture every draw; UE's union first (what it sized its targets for),
    // then the one the views render (the focus render's rewrite)
    simqvfr::ViewRegion region{0, 0, bw, bh};
    bool ruled = false;
    if (bloomRule.load(std::memory_order_relaxed)) {
        int rendered[4] = {}, ueUnion[2] = {}, drawnUnion[2] = {}, r[4] = {};
        const bool have = views_view_rect(view, rendered) && views_family_union(ueUnion, true) &&
                          views_family_union(drawnUnion, false);
        const bool byUe = have && bloom_region_rule(bd.Width, bd.Height, ueUnion[0], ueUnion[1], rendered, r);
        const bool byDrawn = have && !byUe && bloom_region_rule(bd.Width, bd.Height, drawnUnion[0], drawnUnion[1], rendered, r);
        ruled = byUe || byDrawn;
        if (ruled) {
            region = {r[0], r[1], r[2], r[3]};
            bloomRuleHeld.fetch_add(1, std::memory_order_relaxed);
            if (!bloomRuleLogged) {
                bloomRuleLogged = true;
                simqvfr::logf("acc view share: bloom rule holds: the bloom texture %ux%u is the family's rendered union %dx%d "
                              "over 4 (%s); view %d's bloom at %d,%d %dx%d (its rendered rect %d,%d %dx%d over 4)",
                              bd.Width, bd.Height, byUe ? ueUnion[0] : drawnUnion[0], byUe ? ueUnion[1] : drawnUnion[1],
                              byUe ? "as UE set the rects" : "as the views render", view, r[0], r[1], r[2], r[3],
                              rendered[0], rendered[1], rendered[2], rendered[3]);
            }
        } else {
            bloomRuleMissed.fetch_add(1, std::memory_order_relaxed);
            if (!bloomRuleMissLogged) {
                bloomRuleMissLogged = true;
                simqvfr::logf("acc view share: bloom rule does NOT hold for view %d: the bloom texture %ux%u, the family's "
                              "rendered union %dx%d as UE set it and %dx%d as drawn (over 4: %dx%d / %dx%d), its rendered "
                              "rect %d,%d %dx%d%s: the bloom left as it is (logged once, counted every 900 frames)",
                              view, bd.Width, bd.Height, ueUnion[0], ueUnion[1], drawnUnion[0], drawnUnion[1],
                              (ueUnion[0] + 3) / 4, (ueUnion[1] + 3) / 4, (drawnUnion[0] + 3) / 4, (drawnUnion[1] + 3) / 4,
                              rendered[0], rendered[1], rendered[2], rendered[3], have ? "" : " (a rect not known yet)");
            }
            bloomCounts.failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    if (!ruled && (bw > static_cast<int>(bd.Width) || bh > static_cast<int>(bd.Height))) {
        bloomCounts.failed.fetch_add(1, std::memory_order_relaxed);
        // Once per view (run 2, 2026-12-04: every view failed here, 3600 a window): its output rect (what the bloom size
        // is taken from) beside its rendered one (before ACC's DLSS upscales it) and the texture, so the rule UE sizes
        // the bloom by can be read off the next log
        static unsigned loggedViews = 0;
        if (!(loggedViews & (1u << view))) {
            loggedViews |= 1u << view;
            int rendered[4] = {};
            const bool haveRendered = views_view_rect(view, rendered);
            simqvfr::logf("acc view share: view %d's bloom (%dx%d, half its output rect %dx%d at %d,%d) is larger than the "
                          "tonemap's bloom texture %ux%u (%s): left as it is; its rendered rect %s%dx%d at %d,%d (half: %dx%d)",
                          view, bw, bh, rect.width, rect.height, rect.x, rect.y, bd.Width, bd.Height,
                          bd.Width < static_cast<UINT>(bw) ? (bd.Height < static_cast<UINT>(bh) ? "too narrow and too short" : "too narrow")
                                                           : "too short",
                          haveRendered ? "" : "(unknown) ", rendered[2], rendered[3], rendered[0], rendered[1],
                          (rendered[2] + 1) / 2, (rendered[3] + 1) / 2);
        }
        return;
    }
    if (view < 2) {
        D3D11_TEXTURE2D_DESC have{};
        if (eyeBloom[view])
            eyeBloom[view]->GetDesc(&have);
        if (!eyeBloom[view] || have.Width != bd.Width || have.Height != bd.Height) {
            eyeBloom[view].Reset();
            resampler.forget_views();
            ComPtr<ID3D11Device> device;
            ctx->GetDevice(&device);
            const D3D11_TEXTURE2D_DESC c{bd.Width, bd.Height, 1, 1, bd.Format, {1, 0}, D3D11_USAGE_DEFAULT,
                                         D3D11_BIND_SHADER_RESOURCE};
            if (FAILED(device->CreateTexture2D(&c, nullptr, &eyeBloom[view]))) {
                eyeBloom[view].Reset();
                bloomCounts.failed.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        const D3D11_BOX box{static_cast<UINT>(region.x), static_cast<UINT>(region.y), 0,
                            static_cast<UINT>(region.x + region.width), static_cast<UINT>(region.y + region.height), 1};
        ctx->CopySubresourceRegion(eyeBloom[view].Get(), 0, 0, 0, 0, bloom.Get(), 0, &box);  // (to 0,0 of its copy)
        eyeBloomRegion[view] = {0, 0, region.width, region.height};
        eyeBloomFresh[view] = true;
        bloomCounts.eyes.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const int e = view - 2;
    if (!eyeBloomFresh[e] || !eyeBloom[e]) {
        bloomCounts.noEye.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    eyeBloomFresh[e] = false;
    simqvfr::ViewMapping m{};
    if (!focus_mapping(e, m) || !resampler.resample_target(eyeBloom[e].Get(), eyeBloomRegion[e], bloom.Get(), region, m)) {
        bloomCounts.failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    note_shared(bloomCounts, "bloom", view, eyeBloomRegion[e], region);
    if (dirtView)
        share_dirt(ctx, e, dirtView, m, gameDirt);
    if (!bloomLogged) {
        bloomLogged = true;
        D3D11_TEXTURE2D_DESC dd{};
        if (dirtView) {
            ComPtr<ID3D11Resource> dr;
            dirtView->GetResource(&dr);
            ComPtr<ID3D11Texture2D> dt;
            if (dr && SUCCEEDED(dr.As(&dt)))
                dt->GetDesc(&dd);
        }
        simqvfr::logf("acc view share: bloom texture %ux%u, the tonemap at %d,%d %dx%d (view %d), its bloom %dx%d; dirt "
                      "mask %ux%u format %d %s",
                      bd.Width, bd.Height, rect.x, rect.y, rect.width, rect.height, view, region.width, region.height, dd.Width, dd.Height,
                      static_cast<int>(dd.Format), gameDirt ? "resampled for the focus views" : "left as it is");
    }
}

constexpr std::size_t kHookSpan = (kSlotDispatch - kSlotDrawIndexed + 1) * sizeof(void*);

// The hooked slots of `vtable` (the entry is published before the slots point at the hooks). A known vtable counts
// as hooked only while its target-set slots (which D3D11 leaves alone) still hold ours: one put back at
// view_share_stop, or a new context's vtable at a freed one's address, is hooked again.
bool hook_vtable(void** vtable) {
    Hooked* h = const_cast<Hooked*>(hooked_for_vtable(vtable));
    if (h && vtable[kSlotOMSetRenderTargets] == reinterpret_cast<void*>(&set_targets_hook) &&
        vtable[kSlotOMSetRenderTargetsAndUavs] == reinterpret_cast<void*>(&set_targets_and_uavs_hook))
        return true;
    const int n = hookedCount.load();
    if (!h && n >= kMaxHooked)
        return false;
    // A slot already holding our hook keeps the original known for it (never our own hook as the original).
    const Hooked* known = h ? h : fallback_entry();
    const auto pick = [&](std::size_t slot, void* hook, auto knownOriginal) {
        using Fn = decltype(knownOriginal);
        return vtable[slot] == hook ? knownOriginal : reinterpret_cast<Fn>(vtable[slot]);
    };
    const Hooked entry{vtable,
                       pick(kSlotDrawIndexed, reinterpret_cast<void*>(&draw_indexed_hook),
                            known ? known->drawIndexed : DrawIndexedFn{}),
                       pick(kSlotDispatch, reinterpret_cast<void*>(&dispatch_hook), known ? known->dispatch : DispatchFn{}),
                       pick(kSlotOMSetRenderTargets, reinterpret_cast<void*>(&set_targets_hook),
                            known ? known->setTargets : SetTargetsFn{}),
                       pick(kSlotOMSetRenderTargetsAndUavs, reinterpret_cast<void*>(&set_targets_and_uavs_hook),
                            known ? known->setTargetsAndUavs : SetTargetsAndUavsFn{})};
    if (!entry.drawIndexed || !entry.dispatch || !entry.setTargets || !entry.setTargetsAndUavs)
        return false;
    DWORD old = 0;
    if (!VirtualProtect(&vtable[kSlotDrawIndexed], kHookSpan, PAGE_READWRITE, &old))
        return false;
    if (h) {
        *h = entry;
    } else {
        hooked[n] = entry;
        hookedCount.store(n + 1, std::memory_order_release);
    }
    vtable[kSlotDrawIndexed] = reinterpret_cast<void*>(&draw_indexed_hook);
    vtable[kSlotDispatch] = reinterpret_cast<void*>(&dispatch_hook);
    vtable[kSlotOMSetRenderTargets] = reinterpret_cast<void*>(&set_targets_hook);
    vtable[kSlotOMSetRenderTargetsAndUavs] = reinterpret_cast<void*>(&set_targets_and_uavs_hook);
    VirtualProtect(&vtable[kSlotDrawIndexed], kHookSpan, old, &old);
    return true;
}

// Our slots of `vtable` back to their originals; a slot something else rewrote since (D3D11's draw/dispatch, another
// hook on top) is left as it is. The entry stays, for any copy or wrapper that still calls our hooks.
void unhook_vtable(void** vtable) {
    const Hooked* h = hooked_for_vtable(vtable);
    if (!h)
        return;
    DWORD old = 0;
    if (!VirtualProtect(&vtable[kSlotDrawIndexed], kHookSpan, PAGE_READWRITE, &old))
        return;
    const auto put_back = [&](std::size_t slot, void* hook, void* original) {
        InterlockedCompareExchangePointer(&vtable[slot], original, hook);
    };
    put_back(kSlotDrawIndexed, reinterpret_cast<void*>(&draw_indexed_hook), reinterpret_cast<void*>(h->drawIndexed));
    put_back(kSlotDispatch, reinterpret_cast<void*>(&dispatch_hook), reinterpret_cast<void*>(h->dispatch));
    put_back(kSlotOMSetRenderTargets, reinterpret_cast<void*>(&set_targets_hook), reinterpret_cast<void*>(h->setTargets));
    put_back(kSlotOMSetRenderTargetsAndUavs, reinterpret_cast<void*>(&set_targets_and_uavs_hook),
             reinterpret_cast<void*>(h->setTargetsAndUavs));
    VirtualProtect(&vtable[kSlotDrawIndexed], kHookSpan, old, &old);
}

void report(Counts& c, const char* what) {
    simqvfr::logf("acc view share: %s over the last 900 frames: focus views given their eye's left %llu right %llu; eye "
                "passes %llu, focus passes without an eye's %llu, into another texture than their eye's %llu, failed %llu, "
                "at no view's viewport %llu",
                what, static_cast<unsigned long long>(c.shared[0].exchange(0)),
                static_cast<unsigned long long>(c.shared[1].exchange(0)), static_cast<unsigned long long>(c.eyes.exchange(0)),
                static_cast<unsigned long long>(c.noEye.exchange(0)), static_cast<unsigned long long>(c.otherTexture.exchange(0)),
                static_cast<unsigned long long>(c.failed.exchange(0)), static_cast<unsigned long long>(c.unplaced.exchange(0)));
}

}  // namespace

void view_share_set_observed(bool observed) { observedHooks = observed; }
void view_pass_probe_set(bool on) { passProbeOn = on; }

void view_share_set_bloom_rule(bool on) {
    bloomRule.store(on);
    simqvfr::logf("acc view share: bloom rule %s", on ? "on (acc_bloom_rule=1): each view's bloom at its rendered rect over 4, "
                                                       "checked against the texture"
                                                     : "off (acc_bloom_rule=0): the half-the-output rule");
}

void view_share_configure(bool ssr, bool ao, bool bloom) {
    shareSsr.store(ssr);
    shareAo.store(ao);
    shareBloom.store(bloom);
    configuredSsr.store(ssr);
    configuredAo.store(ao);
    configuredBloom.store(bloom);
    if (!ssr)
        simqvfr::log_line("acc view share: reflections not shared (acc_ssr_share=0): each focus view traces its own");
    if (!ao)
        simqvfr::log_line("acc view share: ambient occlusion not shared (acc_ao_share=0): each focus view computes its own");
    if (!bloom)
        simqvfr::log_line("acc view share: bloom not shared (acc_bloom_share=0): each focus view blurs its own");
}

void view_share_set_off(bool off, bool bloomOff) {
    shareSsr.store(!off && configuredSsr.load());
    shareAo.store(!off && configuredAo.load());
    shareBloom.store(!off && !bloomOff && configuredBloom.load());
}

// [experiment] acc_view_share_observed (default 1; 0: its own vtable patch, as 1.2.4): the core's observed context
// hooks (MinHook detours on d3d11's own functions, context_hooks.h) instead of patching the context's vtable, which
// another layer or overlay can patch again after us (accprof4, 2026-12-04: "whose slots are NO LONGER the hooks
// (replaced)", nothing shared all session).
thread_local ComPtr<ID3D11ShaderResourceView> observedDirt;  // the game's dirt mask, between a draw's before and after
namespace hooks = simqvfr::context_hooks;
void observed_targets(ID3D11DeviceContext* ctx, UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    follow_target(ctx, count, rtvs);
    if (on_immediate(ctx))
        fixation_targets(count, dsv);  // the base pass's depth: the scene depth (fixation.h)
}
// [experiment] acc_view_pass_probe (default 0, log only; run 2's step B): the render thread's time per view and pass
// class at the D3D11 level. Every draw and dispatch on ACC's context is placed in its view by its viewport and in a
// class by what it binds; the time since the previous one (UE's own CPU making it, d3d11's and the driver's) goes to it.
// No engine anchors: the cost is attributed between calls, so it ranks the views' passes rather than naming functions.
enum PassClass { kPcDepth, kPcGeometry, kPcLightingOrTranslucency, kPcAo, kPcFullScreen, kPcCompute, kPcOther, kPcCount };
constexpr const char* kPcNames[kPcCount] = {"depth only", "geometry (3+ targets)", "lighting/translucency (1 target, depth)",
                                             "AO (R8 target)", "full-screen (post, composites)", "compute", "other"};
struct PassProbe {
    std::int64_t last = 0, freq = 0;
    std::int64_t ticks[5][kPcCount] = {};  // [0] no view (shadow maps, captures), [1..4] views 0-3
    std::uint64_t calls[5][kPcCount] = {};
    std::uint64_t frames = 0;
} passProbe;
std::int64_t qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
void pass_probe_note(ID3D11DeviceContext* ctx, bool dispatch, hooks::Entry entry, UINT count) {
    if (!passProbeOn || ctx != immediate.load(std::memory_order_relaxed))
        return;
    const std::int64_t t = qpc_now();
    const std::int64_t spent = passProbe.last ? t - passProbe.last : 0;
    passProbe.last = t;
    int view = -1;
    {
        D3D11_VIEWPORT vp{};
        UINT n = 1;
        ctx->RSGetViewports(&n, &vp);
        int rects[4][4] = {};
        bool have[4] = {};
        for (int v = 0; v < 4; ++v)
            have[v] = views_view_rect(v, rects[v]);
        if (n)
            view = view_at(rects, have, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height);
    }
    int cls = kPcCompute;
    if (!dispatch) {
        ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        int rtCount = 0;
        DXGI_FORMAT rt0 = DXGI_FORMAT_UNKNOWN;
        for (ID3D11RenderTargetView* v : rtvs)
            if (v) {
                if (!rtCount) {
                    D3D11_RENDER_TARGET_VIEW_DESC d{};
                    v->GetDesc(&d);
                    rt0 = d.Format;
                }
                ++rtCount;
                v->Release();
            }
        const bool depth = dsv != nullptr;
        if (dsv)
            dsv->Release();
        const bool screenTriangle = count == 3 && (entry == hooks::kDrawIndexed || entry == hooks::kDraw);
        cls = depth && rtCount == 0          ? kPcDepth
              : depth && rtCount >= 3        ? kPcGeometry
              : rt0 == DXGI_FORMAT_R8_UNORM  ? kPcAo
              : depth && rtCount == 1        ? kPcLightingOrTranslucency
              : !depth && screenTriangle     ? kPcFullScreen
                                             : kPcOther;
    }
    passProbe.ticks[view + 1][cls] += spent;
    ++passProbe.calls[view + 1][cls];
}
void pass_probe_report() {
    if (!passProbeOn || ++passProbe.frames < 900)
        return;
    if (!passProbe.freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        passProbe.freq = f.QuadPart;
    }
    const double n = static_cast<double>(passProbe.frames);
    const char* viewNames[5] = {"no view (shadow maps, captures)", "view 0 (left eye)", "view 1 (right eye)",
                                "view 2 (left focus)", "view 3 (right focus)"};
    for (int v = 0; v < 5; ++v) {
        std::string line = std::string("acc view passes: ") + viewNames[v] + ", ms a frame (calls):";
        double all = 0;
        for (int c = 0; c < kPcCount; ++c) {
            const double ms = 1000.0 * static_cast<double>(passProbe.ticks[v][c]) / static_cast<double>(passProbe.freq) / n;
            all += ms;
            if (!passProbe.calls[v][c])
                continue;
            char b[128];
            std::snprintf(b, sizeof(b), " %s %.3f (%.0f);", kPcNames[c], ms, static_cast<double>(passProbe.calls[v][c]) / n);
            line += b;
        }
        char b[64];
        std::snprintf(b, sizeof(b), " in all %.3f", all);
        simqvfr::log_line((line + b).c_str());
    }
    const std::int64_t keep = passProbe.last, freq = passProbe.freq;
    passProbe = PassProbe{};
    passProbe.last = keep;
    passProbe.freq = freq;
}

void observed_draw(ID3D11DeviceContext* ctx, hooks::Entry entry, UINT count, UINT) {
    pass_probe_note(ctx, false, entry, count);
    if (entry == hooks::kDrawIndexed)
        draw_indexed_before(ctx, count, observedDirt);
}
void observed_dispatch(ID3D11DeviceContext* ctx, UINT, UINT, UINT) { pass_probe_note(ctx, true, hooks::kDispatch, 0); }
void observed_draw_after(ID3D11DeviceContext* ctx, hooks::Entry entry, UINT, UINT, UINT) {
    if (entry == hooks::kDrawIndexed)
        draw_indexed_after(ctx, observedDirt);
}
void observed_dispatch_after(ID3D11DeviceContext* ctx) { dispatch_after_work(ctx); }

void view_share_start(ID3D11Device* device) {
    if ((!shareSsr.load() && !shareAo.load() && !shareBloom.load()) || !device)
        return;
    std::lock_guard guard(mutex);
    ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    void** vtable = *reinterpret_cast<void***>(context.Get());
    if (!resampler.initialize(device)) {
        simqvfr::log_line("acc view share: resampler unavailable; each focus view computes its own effects");
        return;
    }
    if (observedHooks) {
        hooks::Observers o;
        o.targets = &observed_targets;
        o.draw = &observed_draw;
        o.draw_after = &observed_draw_after;
        o.dispatch_after = &observed_dispatch_after;
        uint32_t wanted = 0;
        for (const hooks::Entry e : {hooks::kOMSetRenderTargets, hooks::kOMSetRenderTargetsAndUavs, hooks::kDrawIndexed,
                                     hooks::kDispatch})
            wanted |= 1u << e;
        if (passProbeOn) {  // acc_view_pass_probe: every draw and dispatch kind, before it
            o.dispatch = &observed_dispatch;
            for (const hooks::Entry e : {hooks::kDraw, hooks::kDrawIndexedInstanced, hooks::kDrawInstanced,
                                         hooks::kDrawIndexedInstancedIndirect, hooks::kDrawInstancedIndirect,
                                         hooks::kDispatchIndirect})
                wanted |= 1u << e;
            simqvfr::log_line("acc view passes: the per-view pass probe on (acc_view_pass_probe=1, log only): the render "
                              "thread's time per view and pass class at the D3D11 level, every 900 frames");
        }
        if (!hooks::install(context.Get(), wanted, o)) {
            simqvfr::log_line("acc view share: the core's context hooks couldn't be installed; each focus view computes "
                              "its own effects");
            resampler.shutdown();
            return;
        }
        immediate.store(context.Get());
        sessionContext = context;
        active.store(true);
        simqvfr::logf("acc view share: on, through the core's observed context hooks (d3d11's own functions, not the "
                      "context's vtable: nothing can patch them away) (the focus views take their eyes'%s%s%s)",
                      shareSsr.load() ? " reflections" : "", shareAo.load() ? " ambient-occlusion" : "",
                      shareBloom.load() ? " bloom" : "");
        return;
    }
    const int before = hookedCount.load();
    if (!hook_vtable(vtable)) {
        simqvfr::log_line("acc view share: hooking the immediate context failed; each focus view computes its own effects");
        resampler.shutdown();
        return;
    }
    if (hookedCount.load() != before && before > 0)
        simqvfr::logf("acc view share: this session's context has another vtable (%p): hooked too", static_cast<void*>(vtable));
    immediate.store(context.Get());
    sessionVtable = vtable;
    for (int i = 0; i < hookedCount.load(); ++i)
        if (hooked[i].vtable == vtable)
            sessionEntry.store(i, std::memory_order_release);
    sessionContext = context;  // held so its vtable is still there for view_share_stop to put back
    simqvfr::logf("acc view share: the session's immediate context %p, vtable %p (in %s)",
                static_cast<void*>(context.Get()), static_cast<void*>(vtable),
                [&] {
                    HMODULE owner = nullptr;
                    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(vtable), &owner);
                    wchar_t name[MAX_PATH] = {};
                    GetModuleFileNameW(owner, name, MAX_PATH);
                    static char narrow[MAX_PATH];
                    WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, MAX_PATH, nullptr, nullptr);
                    return narrow;
                }());
    active.store(true);
    simqvfr::logf("acc view share: on (the focus views take their eyes'%s%s%s)", shareSsr.load() ? " reflections" : "",
                  shareAo.load() ? " ambient-occlusion" : "", shareBloom.load() ? " bloom" : "");
}

void view_share_stop() {
    active.store(false);
    std::lock_guard guard(mutex);
    immediate.store(nullptr);
    if (sessionContext) {
        if (observedHooks)
            hooks::uninstall();
        else
            unhook_vtable(*reinterpret_cast<void***>(sessionContext.Get()));
        sessionContext.Reset();
    }
    sessionVtable = nullptr;
    for (int e = 0; e < 2; ++e) {
        eyeSsr[e].Reset();
        eyeSsrFresh[e] = false;
        eyeAo[e] = nullptr;
        aoPending[e] = AoPending{};
        eyeBloom[e].Reset();
        eyeBloomFresh[e] = false;
        focusDirt[e].Reset();
        focusDirtView[e].Reset();
    }
    resampler.shutdown();
}

void view_share_frame_end() {
    if (!active.load(std::memory_order_relaxed))
        return;
    pass_probe_report();
    {
        std::lock_guard guard(mutex);
        flush_ao();  // any refill still pending (ACC never left the AO texture this frame)
        if (aoTrace.recording) {  // the frame just ended
            aoTrace.recording = false;
            char line[2048];
            int n = std::snprintf(line, sizeof(line), "acc view share: one frame's AO-candidate draws (view:texture "
                                                      "size action; e eye, p refill pending, r refilled, o other "
                                                      "texture, n no eye):");
            for (int i = 0; i < aoTrace.count && n < static_cast<int>(sizeof(line)) - 64; ++i) {
                const AoTrace::Entry& t = aoTrace.entries[i];
                n += std::snprintf(line + n, sizeof(line) - n, " %d:%p %ux%u %c", t.view, t.texture, t.width, t.height,
                                   t.action);
            }
            if (aoTrace.dropped)
                std::snprintf(line + n, sizeof(line) - n, " (+%d more)", aoTrace.dropped);
            simqvfr::log_line(line);
        }
        for (int e = 0; e < 2; ++e)
            eyeAo[e] = nullptr;  // an eye's AO is this frame's only
    }
    if (++frames % 900 != 0)
        return;
    {
        // The next frame, traced: at the first three reports, and at three where the views drew their AO more than once
        // a frame (on track).
        const bool many = aoCounts.eyes.load(std::memory_order_relaxed) > 2 * 900 + 200;
        std::lock_guard guard(mutex);
        if (aoTrace.reports < 3 || (many && aoTrace.trackReports < 3)) {
            ++(aoTrace.reports < 3 ? aoTrace.reports : aoTrace.trackReports);
            aoTrace.recording = true;
            aoTrace.count = aoTrace.dropped = 0;
        }
    }
    if (observedHooks) {  // the core's observed hooks: their calls, and a loud line when none came at all
        const uint64_t draws = hookCalls.drawsMine.exchange(0), dispatches = hookCalls.dispatchesMine.exchange(0),
                       targets = hookCalls.targetsMine.exchange(0);
        hookCalls.draws.store(0);
        hookCalls.dispatches.store(0);
        hookCalls.targets.store(0);
        simqvfr::logf("acc view share: the core's observed hooks over the last 900 frames: draws %llu, dispatches %llu, "
                      "target sets %llu on the session's context%s",
                      static_cast<unsigned long long>(draws), static_cast<unsigned long long>(dispatches),
                      static_cast<unsigned long long>(targets),
                      draws == 0 || targets == 0
                          ? " -- !! NONE SEEN: the hooks aren't reaching ACC's draws, nothing is shared (each focus view "
                            "keeps its own reflections, AO and bloom)"
                          : "");
    } else {
        std::lock_guard guard(mutex);
        void** vtable = nullptr;
        if (ID3D11DeviceContext* ctx = immediate.load(std::memory_order_relaxed))
            vtable = *reinterpret_cast<void***>(ctx);
        const bool ours = sessionVtable && sessionVtable[kSlotDrawIndexed] == reinterpret_cast<void*>(&draw_indexed_hook) &&
                          sessionVtable[kSlotDispatch] == reinterpret_cast<void*>(&dispatch_hook) &&
                          sessionVtable[kSlotOMSetRenderTargets] == reinterpret_cast<void*>(&set_targets_hook);
        simqvfr::logf("acc view share: hooks over the last 900 frames: draws %llu (on the session's context %llu), "
                    "dispatches %llu (%llu), target sets %llu (%llu), draw/dispatch slots put back %llu times; the "
                    "context's vtable %p %s the hooked one %p, whose slots are %s",
                    static_cast<unsigned long long>(hookCalls.draws.exchange(0)),
                    static_cast<unsigned long long>(hookCalls.drawsMine.exchange(0)),
                    static_cast<unsigned long long>(hookCalls.dispatches.exchange(0)),
                    static_cast<unsigned long long>(hookCalls.dispatchesMine.exchange(0)),
                    static_cast<unsigned long long>(hookCalls.targets.exchange(0)),
                    static_cast<unsigned long long>(hookCalls.targetsMine.exchange(0)),
                    static_cast<unsigned long long>(rearms.exchange(0)), static_cast<void*>(vtable),
                    vtable == sessionVtable ? "is" : "is NOT", static_cast<void*>(sessionVtable),
                    ours ? "still the hooks" : "NO LONGER the hooks (replaced)");
    }
    if (shareSsr.load(std::memory_order_relaxed))
        report(ssrCounts, "reflections");
    if (shareAo.load(std::memory_order_relaxed))
        report(aoCounts, "ambient occlusion");
    if (shareBloom.load(std::memory_order_relaxed)) {
        report(bloomCounts, "bloom");
        if (bloomRule.load())
            simqvfr::logf("acc view share: bloom rule over the last 900 frames: held %llu, missed %llu",
                          static_cast<unsigned long long>(bloomRuleHeld.exchange(0)),
                          static_cast<unsigned long long>(bloomRuleMissed.exchange(0)));
        simqvfr::logf("acc view share: dirt mask over the last 900 frames: resampled for a focus view %llu, failed %llu; "
                      "three-index draws %llu, of them not into the views' target %llu, without a bloom texture in t1 %llu",
                      static_cast<unsigned long long>(dirtShared.exchange(0)),
                      static_cast<unsigned long long>(dirtFailed.exchange(0)),
                      static_cast<unsigned long long>(tonemapCandidates.exchange(0)),
                      static_cast<unsigned long long>(notViewsTarget.exchange(0)),
                      static_cast<unsigned long long>(noBloomTexture.exchange(0)));
    }
}

}  // namespace acc
