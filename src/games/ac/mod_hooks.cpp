// Assetto Corsa's mod: the observers (mod_hooks.h).
#include "mod_hooks.h"

#include <d3d11.h>

#include <atomic>

#include "mod_probe.h"
#include "mod_w0.h"

namespace acmod {

namespace {

std::atomic<W0*> g_w0{nullptr};
std::atomic<Probe*> g_probe{nullptr};
std::atomic<bool> g_installed{false};
std::atomic<bool> g_w4{false};  // W4 (ac_w4 with ac_w2) or W5 (ac_w5 with ac_w1): W0 takes draw_call_after too
std::atomic<bool> g_fg{false};  // 0.9.5: the frame generation probe (ac_fg_probe): W0 takes update and unmap too
std::atomic<bool> g_cars{false};  // 0.9.14: other cars' volumes (ac_cars): W0 takes draw_call_after for them
std::atomic<bool> g_watch{false};  // 0.9.18: the resolve watch (ac_resolve_watch): W0 takes map and update too

template <class F> void to_w0(const char* where, F&& f) {
    W0* w = g_w0.load(std::memory_order_acquire);
    if (!w)
        return;
    try {
        f(*w);
    } catch (...) {
        g_w0.store(nullptr);
        w->fault(where);
    }
}
template <class F> void to_probe(const char* where, F&& f) {
    Probe* p = g_probe.load(std::memory_order_acquire);
    if (!p)
        return;
    try {
        f(*p);
    } catch (...) {
        g_probe.store(nullptr);
        p->fault(where);
    }
}

void t_targets(void* c, uint32_t n, void* const* rtvs, void* dsv) {
    to_w0("targets", [&](W0& x) { x.on_targets(c, n, rtvs, dsv); });
    to_probe("targets", [&](Probe& p) { p.on_targets(c, n, rtvs, dsv); });
}
void t_draw(void* c, int32_t entry, uint32_t count, uint32_t instances) {
    to_w0("draw", [&](W0& x) { x.on_draw(c, entry, count, instances); });
}
int32_t t_copy(void* c, const SqvfrCopyCall* call) {
    bool replaced = false;
    to_w0("copy", [&](W0& x) { replaced = x.on_copy(c, call); });
    return replaced ? 1 : 0;
}
int32_t t_resolve_replace(void* c, void* dst, uint32_t dstSub, void* src, uint32_t srcSub, uint32_t format) {
    bool replaced = false;
    to_w0("resolve_replace", [&](W0& x) { replaced = x.on_resolve_replace(c, dst, dstSub, src, srcSub, format); });
    return replaced ? 1 : 0;
}
// W1 (ac_w1): instancing's doubled draw in the game's place; NVIDIA's two views off before a command list runs.
int32_t t_draw_replace(void* c, int32_t entry, const SqvfrDrawCall* call) {
    bool replaced = false;
    to_w0("draw_replace", [&](W0& x) { replaced = x.on_draw_replace(c, entry, call); });
    return replaced ? 1 : 0;
}
void t_execute(void* c, void*) {
    to_w0("execute", [&](W0& x) { x.on_execute(c); });
}
void t_draw_after(void* c, int32_t entry, uint32_t count, uint32_t, uint32_t start) {
    to_w0("draw_after", [&](W0& x) { x.on_draw_after(c, entry, count, start); });
}
void t_draw_call_after(void* c, const SqvfrDrawCall* call) {
    to_probe("draw", [&](Probe& p) { p.on_draw(c, call); });
    if (g_w4.load(std::memory_order_acquire))
        to_w0("draw_call_after", [&](W0& x) { x.on_draw_call_after(c, call); });
    if (g_cars.load(std::memory_order_acquire))  // (0.9.14: other cars' representative draws, ac_cars)
        to_w0("cars", [&](W0& x) { x.on_cars_draw(c, call); });
}
// The probe reads W0's tracker (its pass notes, its frame's eyes): W0's frame moves on first, at any call.
void w0_first(void* c) {
    if (g_probe.load(std::memory_order_acquire))
        to_w0("sync", [&](W0& x) { x.sync(c); });
}
int32_t t_viewports(void* c, uint32_t count, const void* in, void*) {
    to_w0("viewports", [&](W0& x) { x.on_viewports(c, count, in); });
    return 0;  // the game's own, always
}
void t_unmap(void* c, void* resource, uint32_t) {
    w0_first(c);
    to_probe("unmap", [&](Probe& p) { p.on_unmap(c, resource); });
    if (g_fg.load(std::memory_order_acquire))
        to_w0("unmap", [&](W0& x) { x.on_unmap(resource); });
}
void t_update(void* c, void* resource, uint32_t, const void* box, const void* data, uint32_t, uint32_t) {
    w0_first(c);
    to_probe("update", [&](Probe& p) { p.on_update(c, resource); });
    if (g_fg.load(std::memory_order_acquire))
        to_w0("update", [&](W0& x) { x.on_update(resource, box, data); });
    if (g_watch.load(std::memory_order_acquire)) to_w0("update", [&](W0& x) { x.on_update_call(c, resource); });
}
// 0.9.18: the resolve watch's Map calls (before they go on).
void t_map_before(void* c, void* resource, uint32_t, uint32_t type) {
    to_w0("map", [&](W0& x) { x.on_map(c, resource, type); });
}
void t_resolve(void* c, void* dst, uint32_t, void* src, uint32_t, uint32_t) {
    to_w0("resolve", [&](W0& x) { x.on_resolve(c, dst, src); });
    to_probe("resolve", [&](Probe& p) { p.on_resolve(c, src); });
}
void t_bind(void* c, int32_t entry, uint32_t start, uint32_t count, void* const* items, const uint32_t*, const uint32_t*) {
    if (entry == SQVFR_D3D11_CLEAR_STATE)
        to_w0("bind", [&](W0& x) { x.on_clear_state(c); });
    else
        w0_first(c);
    to_probe("bind", [&](Probe& p) { p.on_bind(c, entry, start, count, items); });
}
void t_clear_target(void* c, void* rtv, const float*) {
    if (g_w0.load(std::memory_order_acquire))
        to_w0("clear_target", [&](W0& x) { x.on_clear_target(c, rtv); });  // (W0's frame moves on there too)
    to_probe("clear_target", [&](Probe& p) { p.on_clear(c, rtv, false); });
}
// 0.9.13, the look probe (ac_look_probe): a compute dispatch reading or writing a widened texture.
void t_dispatch(void* c, uint32_t, uint32_t, uint32_t) {
    to_w0("dispatch", [&](W0& x) { x.on_dispatch(c); });
}
void t_clear_depth(void* c, void* dsv, uint32_t flags, float, uint32_t) {
    to_w0("clear_depth", [&](W0& x) { x.on_clear_depth(c, dsv, flags); });
    if (flags & D3D11_CLEAR_DEPTH)
        to_probe("clear_depth", [&](Probe& p) { p.on_clear(c, dsv, true); });
}

constexpr uint32_t bit(int entry) { return 1u << entry; }

}  // namespace

uint32_t hooks_wanted(bool w0, bool probe, bool w1, bool fg, bool look, bool watch) {
    uint32_t w = 0;
    if (w0 && (look || watch)) w |= bit(SQVFR_D3D11_DISPATCH) | bit(SQVFR_D3D11_DISPATCH_INDIRECT);
    if (w0 && watch) w |= bit(SQVFR_D3D11_MAP) | bit(SQVFR_D3D11_UPDATE_SUBRESOURCE);
    if (w0 && fg)
        w |= bit(SQVFR_D3D11_UNMAP) | bit(SQVFR_D3D11_UPDATE_SUBRESOURCE);
    if (w0 && w1)
        w |= bit(SQVFR_D3D11_EXECUTE_COMMAND_LIST);
    if (w0)
        w |= bit(SQVFR_D3D11_OM_SET_RENDER_TARGETS) | bit(SQVFR_D3D11_OM_SET_RENDER_TARGETS_AND_UAVS) |
             bit(SQVFR_D3D11_DRAW_INDEXED) | bit(SQVFR_D3D11_DRAW) | bit(SQVFR_D3D11_DRAW_INDEXED_INSTANCED) |
             bit(SQVFR_D3D11_DRAW_INSTANCED) | bit(SQVFR_D3D11_DRAW_INDEXED_INSTANCED_INDIRECT) |
             bit(SQVFR_D3D11_DRAW_INSTANCED_INDIRECT) | bit(SQVFR_D3D11_DRAW_AUTO) | bit(SQVFR_D3D11_RS_SET_VIEWPORTS) |
             bit(SQVFR_D3D11_CLEAR_DEPTH_STENCIL_VIEW) | bit(SQVFR_D3D11_CLEAR_STATE) |
             bit(SQVFR_D3D11_RESOLVE_SUBRESOURCE) |
             bit(SQVFR_D3D11_CLEAR_RENDER_TARGET_VIEW) |  // a clear of an asked-size copy's source makes it stale
             // The game's copies (W0 replaces one between a widened texture and one of the asked size).
             bit(SQVFR_D3D11_COPY_RESOURCE) | bit(SQVFR_D3D11_COPY_SUBRESOURCE_REGION) |
             bit(SQVFR_D3D11_COPY_SUBRESOURCE_REGION1);
    if (probe)
        w |= bit(SQVFR_D3D11_OM_SET_RENDER_TARGETS) | bit(SQVFR_D3D11_OM_SET_RENDER_TARGETS_AND_UAVS) |
             bit(SQVFR_D3D11_DRAW_INDEXED) | bit(SQVFR_D3D11_DRAW) | bit(SQVFR_D3D11_DRAW_INDEXED_INSTANCED) |
             bit(SQVFR_D3D11_DRAW_INSTANCED) | bit(SQVFR_D3D11_DRAW_INDEXED_INSTANCED_INDIRECT) |
             bit(SQVFR_D3D11_DRAW_INSTANCED_INDIRECT) | bit(SQVFR_D3D11_DRAW_AUTO) | bit(SQVFR_D3D11_UNMAP) |
             bit(SQVFR_D3D11_UPDATE_SUBRESOURCE) | bit(SQVFR_D3D11_RESOLVE_SUBRESOURCE) |
             bit(SQVFR_D3D11_VS_SET_CONSTANT_BUFFERS) | bit(SQVFR_D3D11_VS_SET_CONSTANT_BUFFERS1) |
             bit(SQVFR_D3D11_CLEAR_STATE) | bit(SQVFR_D3D11_CLEAR_RENDER_TARGET_VIEW) |
             bit(SQVFR_D3D11_CLEAR_DEPTH_STENCIL_VIEW);
    return w;
}

bool hooks_install(const SqvfrHost* host, ID3D11DeviceContext* context, W0* w0, Probe* probe) {
    if (!host || !context || (!w0 && !probe) || g_installed.load() ||
        host->size < offsetof(SqvfrHost, d3d11_hooks_bypass) + sizeof(host->d3d11_hooks_bypass) ||
        !host->d3d11_hooks_install || !host->d3d11_hooks_uninstall)
        return false;
    g_w0.store(w0, std::memory_order_release);
    g_probe.store(probe, std::memory_order_release);
    SqvfrD3D11Observers o = {};
    o.size = sizeof(o);
    o.targets = t_targets;
    o.draw = w0 ? t_draw : nullptr;
    o.draw_after = w0 ? t_draw_after : nullptr;
    o.viewports = w0 ? t_viewports : nullptr;
    // W4 (ac_w4 with ac_w2): after each draw with all its arguments (its replay redraws the game's tone pass and final
    // once into a 2x2 probe). Off: as before.
    // W5 (ac_w5 with ac_w1): the redraw of a scene draw the backend can't double, right after the game's own.
    // 0.9.5, the frame generation probe (ac_fg_probe): its draws after they went on, the game's buffer writes seen.
    const bool fg = w0 && w0->fg_on();
    g_fg.store(fg, std::memory_order_release);
    // 0.9.9: the UI mask's redraw of the HUD's draw (ac_framegen with ac_fg_ui_mask).
    const bool w4 =
        w0 && ((w0->w4_settings().on && w0->w2_settings().on) || (w0->w5_settings().on && w0->w1_settings().on) || fg ||
               w0->jitter_on() || w0->fgen_ui_wanted() || w0->upscale_wanted());  // (0.9.11: the eye's resolve)
    g_w4.store(w4, std::memory_order_release);
    const bool cars = w0 && w0->cars_wanted();
    g_cars.store(cars, std::memory_order_release);
    o.draw_call_after = probe || w4 || cars ? t_draw_call_after : nullptr;
    // 0.9.18, the resolve watch (ac_resolve_watch, ini only): Map, UpdateSubresource and Dispatch seen too.
    const bool watch = w0 && w0->resolve_watch_on();
    g_watch.store(watch, std::memory_order_release);
    o.unmap = probe || fg ? t_unmap : nullptr;
    o.update = probe || fg || watch ? t_update : nullptr;
    o.map_before = watch ? t_map_before : nullptr;
    o.resolve = t_resolve;
    o.bind = t_bind;
    o.clear_target = t_clear_target;
    o.clear_depth = t_clear_depth;
    o.copy = w0 ? t_copy : nullptr;
    o.resolve_replace = w0 ? t_resolve_replace : nullptr;
    // W1 only (ac_w1 1): with it off the observer set is W0's as before.
    const bool w1 = w0 && w0->w1_settings().on;
    o.draw_replace = w1 ? t_draw_replace : nullptr;
    o.execute = w1 ? t_execute : nullptr;
    const bool look = w0 && w0->look_on();  // (0.9.13: the dispatches only with the look probe)
    o.dispatch = look || watch ? t_dispatch : nullptr;
    if (host->d3d11_hooks_install(context, hooks_wanted(w0 != nullptr, probe != nullptr, w1, fg, look, watch), &o) !=
        1) {
        g_w0.store(nullptr);
        g_probe.store(nullptr);
        g_w4.store(false);
        g_fg.store(false);
        g_cars.store(false);
        g_watch.store(false);
        return false;
    }
    g_installed.store(true);
    return true;
}

void hooks_uninstall(const SqvfrHost* host) {
    if (!g_installed.exchange(false))
        return;
    host->d3d11_hooks_uninstall();  // the observers waited out: the parts may be let go after this
    g_w4.store(false);
    g_fg.store(false);
    g_cars.store(false);
    g_watch.store(false);
    g_w0.store(nullptr);
    g_probe.store(nullptr);
}

bool hooks_installed() { return g_installed.load(); }

}  // namespace acmod
