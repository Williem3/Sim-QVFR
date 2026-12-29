#include "host_services.h"

#include <windows.h>

#include <MinHook.h>

#include <d3d11.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <vector>

#include "../dev_build.h"
#include "../engine/code_patch.h"
#include "../engine/context_hooks.h"
#include "../engine/framegen_wanted.h"
#include "../engine/nvapi_stereo.h"
#include "../engine/multi_view_shaders.h"
#include "../engine/d3d12_multiview.h"
#include "../engine/d3d12_multiview_live_gpu_time.h"
#include "../engine/d3d12_multiview_probe.h"
#include "../engine/texture_widen.h"
#include "../engine/upscale_service.h"
#include "../engine/vectors_service.h"
#include "../games/game.h"
#include "../games/game_notice.h"
#include "../games/qvfr_off.h"
#include "../log.h"
#include "../module_path.h"
#include "../probe/aftermath.h"
#include "../probe/d3d11_capture.h"
#include "../probe/frame_parts.h"
#include "../probe/gpu_load.h"
#include "../probe/hang_watch.h"
#include "../probe/pass_census.h"
#include "../probe/probe.h"
#include "../probe/run_exit.h"
#include "../quad/car_lighting.h"
#include "../quad/d3d11_fixation.h"
#include "../quad/eye_off.h"
#include "../quad/focus_mask.h"
#include "../quad/showcase.h"
#include "compare_regions.h"
#include "mod.hpp"
#include "mod_ext.h"
#include "mod_guard.h"

namespace simqvfr::mod_api {

namespace {

int32_t b(bool v) { return v ? 1 : 0; }

void host_log(int32_t level, const char* message) {
    if (!message)
        return;
    if (level == SQVFR_LOG_DEBUG) {
        if (log_debug())
            log_line(message);
        return;
    }
    log_line(message);
}

// The launch's ini: the launcher's run copy (SIM_QVFR_INI), read once.
const wchar_t* host_ini_path() {
    static const std::wstring ini = [] {
        wchar_t path[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_INI", path, MAX_PATH);
        return n > 0 && n < MAX_PATH ? std::wstring(path) : std::wstring();
    }();
    return ini.c_str();
}

const wchar_t* host_captures_dir() {
    static const std::wstring dir = captures_directory();
    return dir.c_str();
}

// ---- sqvfr.game_code (mod_ext.h): first-party mods only ----

int32_t host_hook(void* target, void* detour, void** original) { return b(hook_function(target, detour, original)); }

int32_t host_unhook(void* target) { return b(unhook_function(target)); }

uintptr_t host_module_base() { return module_base(); }

int32_t host_code_matches(uintptr_t rva, const uint8_t* anchor, size_t size) {
    return b(anchor && code_matches(rva, anchor, size));
}

int32_t host_code_write(uintptr_t rva, const void* bytes, size_t size) { return b(bytes && code_write(rva, bytes, size)); }

int32_t host_code_redirect(uintptr_t rva, const uint8_t* anchor, size_t size, const uint8_t* stub, size_t stubSize) {
    return b(anchor && stub && code_redirect(rva, anchor, size, stub, stubSize));
}

uintptr_t host_vtable_slot(uintptr_t slotRva) { return vtable_slot(slotRva); }

int32_t host_vtable_slot_replace(uintptr_t slotRva, uintptr_t expectedRva, const void* replacement) {
    return b(replacement && vtable_slot_replace(slotRva, expectedRva, replacement));
}

int32_t host_readable(const void* address, size_t size) { return b(address && readable(address, size)); }

int32_t host_hook_create(void* target, void* detour, void** original) { return hook_create(target, detour, original); }
int32_t host_hook_enable(void* target) { return hook_enable(target); }
int32_t host_hook_disable(void* target) { return hook_disable(target); }
int32_t host_hook_remove(void* target) { return hook_remove(target); }
int32_t host_hook_queue_enable(void* target) { return hook_queue_enable(target); }
int32_t host_hook_apply_queued() { return hook_apply_queued(); }
const char* host_hook_status_name(int32_t status) { return hook_status_name(status); }

const SqvfrExtGameCode& game_code_table() {
    static const SqvfrExtGameCode t = [] {
        SqvfrExtGameCode c = sqvfr::sized<SqvfrExtGameCode>();
        c.hook = host_hook;
        c.unhook = host_unhook;
        c.hook_create = host_hook_create;
        c.hook_enable = host_hook_enable;
        c.hook_disable = host_hook_disable;
        c.hook_remove = host_hook_remove;
        c.hook_queue_enable = host_hook_queue_enable;
        c.hook_apply_queued = host_hook_apply_queued;
        c.hook_status_name = host_hook_status_name;
        c.module_base = host_module_base;
        c.code_matches = host_code_matches;
        c.code_write = host_code_write;
        c.code_redirect = host_code_redirect;
        c.vtable_slot = host_vtable_slot;
        c.vtable_slot_replace = host_vtable_slot_replace;
        c.readable = host_readable;
        return c;
    }();
    return t;
}

int32_t host_request_game_exit(const char* why) { return request_game_exit(why ? why : "a mod asked"); }

int32_t host_log_debug_on() { return b(log_debug()); }

const wchar_t* host_log_dir() {
    static const std::wstring dir = log_directory();
    return dir.c_str();
}

// ---- The D3D11 context hooks: the mod's C observers behind the core's (one install at a time, context_hooks.h) ----

namespace ch = context_hooks;

static_assert(int{SQVFR_D3D11_UNMAP} == int{ch::kUnmap} &&
                  int{SQVFR_D3D11_RESOLVE_SUBRESOURCE} == int{ch::kResolveSubresource} &&
                  int{SQVFR_D3D11_DRAW_INSTANCED} == int{ch::kDrawInstanced} &&
                  int{SQVFR_D3D11_PS_SET_CONSTANT_BUFFERS1} == int{ch::kPSSetConstantBuffers1} &&
                  int{SQVFR_D3D11_CLEAR_STATE} == int{ch::kClearState} &&
                  int{SQVFR_D3D11_COPY_RESOURCE} == int{ch::kCopyResource} &&
                  int{SQVFR_D3D11_COPY_SUBRESOURCE_REGION} == int{ch::kCopySubresourceRegion} &&
                  int{SQVFR_D3D11_COPY_SUBRESOURCE_REGION1} == int{ch::kCopySubresourceRegion1},
              "mod_api.h's D3D11 entries follow context_hooks.h's");

SqvfrD3D11Observers modObservers = {};

// A call into the mod's code, guarded (mod_guard.h): skipped once a fault turned the mod off.
template <class R, class... P, class... A> R mod_call(const char* name, R (*fn)(P...), A... args) {
    ModGuard* g = current_guard();
    return g ? guarded(*g, name, fn, args...) : fn(args...);
}

void t_targets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    mod_call("d3d11.targets", modObservers.targets, static_cast<void*>(c), static_cast<uint32_t>(n),
             reinterpret_cast<void* const*>(rtvs), static_cast<void*>(dsv));
}
void t_draw(ID3D11DeviceContext* c, ch::Entry e, UINT count, UINT instances) {
    mod_call("d3d11.draw", modObservers.draw, static_cast<void*>(c), static_cast<int32_t>(e), static_cast<uint32_t>(count),
             static_cast<uint32_t>(instances));
}
void t_execute(ID3D11DeviceContext* c, ID3D11CommandList* list) {
    mod_call("d3d11.execute", modObservers.execute, static_cast<void*>(c), static_cast<void*>(list));
}
bool t_draw_replace(ID3D11DeviceContext* c, ch::Entry e, const ch::DrawCall& call) {
    const SqvfrDrawCall d = {sizeof(SqvfrDrawCall), call.count, call.instances, call.start, call.startInstance,
                             call.baseVertex};
    return mod_call("d3d11.draw_replace", modObservers.draw_replace, static_cast<void*>(c), static_cast<int32_t>(e),
                    &d) != 0;
}
void t_draw_after(ID3D11DeviceContext* c, ch::Entry e, UINT count, UINT instances, UINT start) {
    mod_call("d3d11.draw_after", modObservers.draw_after, static_cast<void*>(c), static_cast<int32_t>(e),
             static_cast<uint32_t>(count), static_cast<uint32_t>(instances), static_cast<uint32_t>(start));
}
bool t_viewports(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* in, D3D11_VIEWPORT* out) {
    return mod_call("d3d11.viewports", modObservers.viewports, static_cast<void*>(c), static_cast<uint32_t>(n),
                    static_cast<const void*>(in), static_cast<void*>(out)) != 0;
}
bool t_scissors(ID3D11DeviceContext* c, UINT n, const D3D11_RECT* in, D3D11_RECT* out) {
    return mod_call("d3d11.scissors", modObservers.scissors, static_cast<void*>(c), static_cast<uint32_t>(n),
                    static_cast<const void*>(in), static_cast<void*>(out)) != 0;
}
bool t_constant_buffers(ID3D11DeviceContext* c, bool pixel, UINT start, UINT n, ID3D11Buffer* const* in,
                        ID3D11Buffer** out) {
    return mod_call("d3d11.constant_buffers", modObservers.constant_buffers, static_cast<void*>(c), b(pixel),
                    static_cast<uint32_t>(start), static_cast<uint32_t>(n), reinterpret_cast<void* const*>(in),
                    reinterpret_cast<void**>(out)) != 0;
}
void t_resolve(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub, DXGI_FORMAT f) {
    mod_call("d3d11.resolve", modObservers.resolve, static_cast<void*>(c), static_cast<void*>(dst), static_cast<uint32_t>(dstSub),
             static_cast<void*>(src), static_cast<uint32_t>(srcSub), static_cast<uint32_t>(f));
}
void t_resolved(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub, DXGI_FORMAT f) {
    mod_call("d3d11.resolved", modObservers.resolved, static_cast<void*>(c), static_cast<void*>(dst), static_cast<uint32_t>(dstSub),
             static_cast<void*>(src), static_cast<uint32_t>(srcSub), static_cast<uint32_t>(f));
}
void t_other_targets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    mod_call("d3d11.other_targets", modObservers.other_targets, static_cast<void*>(c), static_cast<uint32_t>(n),
             reinterpret_cast<void* const*>(rtvs), static_cast<void*>(dsv));
}
void t_unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    mod_call("d3d11.unmap", modObservers.unmap, static_cast<void*>(c), static_cast<void*>(r), static_cast<uint32_t>(sub));
}
SqvfrDrawCall c_call(const ch::DrawCall& call) {
    return {sizeof(SqvfrDrawCall), call.count, call.instances, call.start, call.startInstance, call.baseVertex,
            static_cast<int32_t>(call.entry), static_cast<void*>(call.indirect), call.indirectOffset};
}
void t_map_before(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type) {
    mod_call("d3d11.map_before", modObservers.map_before, static_cast<void*>(c), static_cast<void*>(r),
             static_cast<uint32_t>(sub), static_cast<uint32_t>(type));
}
void t_map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE& m) {
    mod_call("d3d11.map", modObservers.map, static_cast<void*>(c), static_cast<void*>(r), static_cast<uint32_t>(sub),
             static_cast<uint32_t>(type), static_cast<const void*>(&m));
}
void t_update(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* data, UINT row,
              UINT depth) {
    mod_call("d3d11.update", modObservers.update, static_cast<void*>(c), static_cast<void*>(r), static_cast<uint32_t>(sub),
             static_cast<const void*>(box), data, static_cast<uint32_t>(row), static_cast<uint32_t>(depth));
}
void t_dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) {
    mod_call("d3d11.dispatch", modObservers.dispatch, static_cast<void*>(c), static_cast<uint32_t>(x),
             static_cast<uint32_t>(y), static_cast<uint32_t>(z));
}
bool t_dispatch_replace(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) {
    return mod_call("d3d11.dispatch_replace", modObservers.dispatch_replace, static_cast<void*>(c),
                    static_cast<uint32_t>(x), static_cast<uint32_t>(y), static_cast<uint32_t>(z)) != 0;
}
void t_dispatch_after(ID3D11DeviceContext* c) {
    mod_call("d3d11.dispatch_after", modObservers.dispatch_after, static_cast<void*>(c));
}
void t_draw_call_after(ID3D11DeviceContext* c, const ch::DrawCall& call) {
    const SqvfrDrawCall d = c_call(call);
    mod_call("d3d11.draw_call_after", modObservers.draw_call_after, static_cast<void*>(c), &d);
}
void t_clear_target(ID3D11DeviceContext* c, ID3D11RenderTargetView* rtv, const FLOAT* color) {
    mod_call("d3d11.clear_target", modObservers.clear_target, static_cast<void*>(c), static_cast<void*>(rtv), color);
}
void t_clear_depth(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil) {
    mod_call("d3d11.clear_depth", modObservers.clear_depth, static_cast<void*>(c), static_cast<void*>(dsv),
             static_cast<uint32_t>(flags), static_cast<float>(depth), static_cast<uint32_t>(stencil));
}
void t_bind(ID3D11DeviceContext* c, ch::Entry e, UINT start, UINT count, void* const* items, const UINT* first,
            const UINT* num) {
    mod_call("d3d11.bind", modObservers.bind, static_cast<void*>(c), static_cast<int32_t>(e), static_cast<uint32_t>(start),
             static_cast<uint32_t>(count), items, reinterpret_cast<const uint32_t*>(first),
             reinterpret_cast<const uint32_t*>(num));
}

SqvfrCopyCall c_copy_call(const ch::CopyCall& call) {
    return {sizeof(SqvfrCopyCall), static_cast<int32_t>(call.entry), static_cast<void*>(call.dst), call.dstSub,
            call.dstX, call.dstY, call.dstZ, static_cast<void*>(call.src), call.srcSub,
            static_cast<const void*>(call.box), call.flags};
}
bool t_copy(ID3D11DeviceContext* c, const ch::CopyCall& call) {
    const SqvfrCopyCall cc = c_copy_call(call);
    return mod_call("d3d11.copy", modObservers.copy, static_cast<void*>(c), &cc) != 0;
}
void t_copy_after(ID3D11DeviceContext* c, const ch::CopyCall& call, bool replaced) {
    const SqvfrCopyCall cc = c_copy_call(call);
    mod_call("d3d11.copy_after", modObservers.copy_after, static_cast<void*>(c), &cc, b(replaced));
}
bool t_resolve_replace(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub,
                       DXGI_FORMAT f) {
    return mod_call("d3d11.resolve_replace", modObservers.resolve_replace, static_cast<void*>(c), static_cast<void*>(dst),
                    static_cast<uint32_t>(dstSub), static_cast<void*>(src), static_cast<uint32_t>(srcSub),
                    static_cast<uint32_t>(f)) != 0;
}

int32_t host_d3d11_hooks_install(void* context, uint32_t wanted, const SqvfrD3D11Observers* observers) {
    // A refusal says why (once each: a mod may ask every session): one observer set per process, so a second install
    // waits for d3d11_hooks_uninstall.
    const char* refused = !context     ? "no context given"
                          : !observers ? "no observers given"
                          : ch::installed()
                              ? "the hooks are already installed (one observer set per process: d3d11_hooks_uninstall "
                                "first, at session_destroyed)"
                              : nullptr;
    if (refused) {
        static std::atomic<unsigned> said{0};
        const unsigned bit = !context ? 1u : !observers ? 2u : 4u;
        if (!(said.fetch_or(bit) & bit))
            logf("mod: d3d11_hooks_install refused: %s", refused);
        return 0;
    }
    // Read up to the mod's own size of them (an older mod's is shorter: the observers it doesn't have stay null).
    modObservers = sqvfr::read_sized(observers);
    ch::Observers o;
    o.targets = modObservers.targets ? t_targets : nullptr;
    o.draw = modObservers.draw ? t_draw : nullptr;
    o.execute = modObservers.execute ? t_execute : nullptr;
    o.draw_replace = modObservers.draw_replace ? t_draw_replace : nullptr;
    o.draw_after = modObservers.draw_after ? t_draw_after : nullptr;
    o.viewports = modObservers.viewports ? t_viewports : nullptr;
    o.scissors = modObservers.scissors ? t_scissors : nullptr;
    o.constant_buffers = modObservers.constant_buffers ? t_constant_buffers : nullptr;
    o.unmap = modObservers.unmap ? t_unmap : nullptr;
    o.resolve = modObservers.resolve ? t_resolve : nullptr;
    o.resolved = modObservers.resolved ? t_resolved : nullptr;
    o.other_targets = modObservers.other_targets ? t_other_targets : nullptr;
    o.map_before = modObservers.map_before ? t_map_before : nullptr;
    o.map = modObservers.map ? t_map : nullptr;
    o.update = modObservers.update ? t_update : nullptr;
    o.dispatch = modObservers.dispatch ? t_dispatch : nullptr;
    o.dispatch_replace = modObservers.dispatch_replace ? t_dispatch_replace : nullptr;
    o.dispatch_after = modObservers.dispatch_after ? t_dispatch_after : nullptr;
    o.draw_call_after = modObservers.draw_call_after ? t_draw_call_after : nullptr;
    o.clear_target = modObservers.clear_target ? t_clear_target : nullptr;
    o.clear_depth = modObservers.clear_depth ? t_clear_depth : nullptr;
    o.bind = modObservers.bind ? t_bind : nullptr;
    o.copy = modObservers.copy ? t_copy : nullptr;
    o.copy_after = modObservers.copy_after ? t_copy_after : nullptr;
    o.resolve_replace = modObservers.resolve_replace ? t_resolve_replace : nullptr;
    const bool hooked = ch::install(static_cast<ID3D11DeviceContext*>(context), wanted, o);
    if (!hooked)
        log_line("mod: d3d11_hooks_install refused: the hooking library couldn't start (the log line above says why)");
    return b(hooked);
}
int32_t host_d3d11_hooks_retarget(void* context) {
    return b(context && ch::retarget(static_cast<ID3D11DeviceContext*>(context)));
}
int32_t host_gpu_load_latest(SqvfrGpuLoad* out) {
    if (!out)
        return 0;
    const GpuLoad g = gpu_load_latest();
    sqvfr::write_sized(out, SqvfrGpuLoad{sizeof(SqvfrGpuLoad), b(g.valid), g.busy, g.game});
    return b(g.valid);
}
void host_d3d11_hooks_rescan() { ch::rescan(); }
void host_d3d11_hooks_uninstall() {
    ch::uninstall();
    compare_regions_release();  // (nothing to let go for a mod that never compared)
}
int32_t host_d3d11_hooks_installed() { return b(ch::installed()); }
void host_d3d11_hooks_bypass(int32_t enter) {
    // A Bypass is a depth count on this thread (context_hooks.cpp): entering constructs one, leaving destroys one.
    alignas(ch::Bypass) static thread_local unsigned char slot[sizeof(ch::Bypass)];
    if (enter)
        new (slot) ch::Bypass;
    else
        std::launder(reinterpret_cast<ch::Bypass*>(slot))->~Bypass();
}

// ---- The multi-view shader service, NVAPI, Aftermath, the hang watch, the shared switches ----

int32_t host_mvs_install(const wchar_t* ini, int32_t attachTwins, int32_t nameShaders) {
    return b(simqvfr::mvs::mvr_probe_install(ini, attachTwins != 0, nameShaders != 0));
}
void host_mvs_device(void* device) { simqvfr::mvs::mvr_probe_device(static_cast<ID3D11Device*>(device)); }
void host_mvs_option(int32_t option, int32_t on) {
    switch (option) {
        case SQVFR_MVS_POSITION_TWINS: simqvfr::mvs::mvr_probe_position_twins(on != 0); break;
        case SQVFR_MVS_OWN_PIXEL_LOADS: simqvfr::mvs::mvr_probe_own_pixel_loads(on != 0); break;
        case SQVFR_MVS_TINT_ROWS: simqvfr::mvs::mvr_probe_tint_rows(on != 0); break;
        case SQVFR_MVS_CB_ROWS: simqvfr::mvs::mvr_probe_cb_rows(on != 0); break;
        case SQVFR_MVS_PIXEL_POSITION_TWINS: simqvfr::mvs::mvr_probe_pixel_position_twins(on != 0); break;
        case SQVFR_MVS_KEEP_DEVICE_HOOKS: simqvfr::mvs::mvr_probe_keep_device_hooks(on != 0); break;
        case SQVFR_MVS_MS_DIMS_TWINS: simqvfr::mvs::mvr_probe_ms_dims_twins(on != 0); break;
        case SQVFR_MVS_ADOPT_EXISTING_DEVICE: simqvfr::mvs::mvr_probe_adopt_existing(on != 0); break;
        case SQVFR_MVS_MARK_SEEN: simqvfr::mvs::mvr_probe_mark_seen(on != 0); break;
        case SQVFR_MVS_DUMP_SHADERS: simqvfr::mvs::mvr_probe_dump_shaders(on != 0); break;
        case SQVFR_MVS_SAMPLE_SCALE_TWINS: simqvfr::mvs::mvr_probe_sample_scale_twins(on != 0); break;
        case SQVFR_MVS_SHADER_RESOURCES: simqvfr::mvs::mvr_probe_shader_resources(on != 0); break;
        case SQVFR_MVS_INPUT_ECHO: simqvfr::mvs::mvr_probe_input_echo(on != 0); break;
        default: break;
    }
}
void host_mvs_frame_end() { simqvfr::mvs::mvr_probe_frame_end(); }
int32_t host_mvs_slots(uint32_t vertexSlot, uint32_t pixelSlot) {
    std::string why;
    if (simqvfr::mvs::mvr_probe_remap_slots(vertexSlot, pixelSlot, &why)) {
        logf("mod: multi-view twins read their remap from vertex constant buffer %u, pixel %u", vertexSlot, pixelSlot);
        return 1;
    }
    logf("mod: multi_view_shaders_slots(%u, %u) refused: %s; the twins keep vertex slot %u, pixel %u", vertexSlot,
         pixelSlot, why.c_str(), simqvfr::mvs::mvr_probe_vertex_remap_slot(), simqvfr::mvs::mvr_probe_pixel_remap_slot());
    return 0;
}
int32_t host_mvs_backend() {
    switch (simqvfr::mvs::mvr_probe_backend()) {
        case simqvfr::mvs::MvrBackend::nvapi: return SQVFR_MVS_BACKEND_NVAPI;
        case simqvfr::mvs::MvrBackend::instanced: return SQVFR_MVS_BACKEND_INSTANCED;
        default: return SQVFR_MVS_BACKEND_NONE;
    }
}

uint64_t host_mvs_count(int32_t what) {
    namespace mvs = simqvfr::mvs;
    switch (what) {
        case SQVFR_MVS_COUNT_USABLE: return mvs::mvr_probe_usable() ? 1 : 0;
        case SQVFR_MVS_COUNT_INSTANCED: return mvs::mvr_probe_instanced() ? 1 : 0;
        case SQVFR_MVS_COUNT_INSTANCED_LAYOUTS: return mvs::mvr_probe_instanced_layouts();
        case SQVFR_MVS_COUNT_LAYOUTS_TO_CHECK: return mvs::mvr_probe_layouts_to_check() ? 1 : 0;
        case SQVFR_MVS_COUNT_LAYOUT_GENERATION: return mvs::mvr_probe_layout_generation();
        case SQVFR_MVS_COUNT_SHADER_GENERATION: return mvs::mvr_shader_generation();
        case SQVFR_MVS_COUNT_PIXEL_SHADER_GENERATION: return mvs::mvr_pixel_shader_generation();
        case SQVFR_MVS_COUNT_PIXEL_POSITION_TWINS: return mvs::mvr_probe_stats().pixelPositionTwins;
        case SQVFR_MVS_COUNT_TEXTURES_WIDENED: return simqvfr::widen::textures_widened();
        case SQVFR_MVS_COUNT_WIDENED_EXTRA_BYTES: return simqvfr::widen::extra_bytes();
        case SQVFR_MVS_COUNT_MS_DIMS_TWINS: return mvs::mvr_probe_stats().msDimsTwins;
        case SQVFR_MVS_COUNT_MS_DIMS_SHADERS: return mvs::mvr_probe_stats().msDimsShaders;
        case SQVFR_MVS_COUNT_SESSION_DEVICE: return static_cast<uint64_t>(mvs::mvr_probe_session_device().kind);
        case SQVFR_MVS_COUNT_SESSION_DEVICE_QPC: return static_cast<uint64_t>(mvs::mvr_probe_session_device().hookedQpc);
        case SQVFR_MVS_COUNT_SESSION_VERTEX_SHADERS: return mvs::mvr_probe_session_device().vertexShaders;
        case SQVFR_MVS_COUNT_SESSION_PIXEL_SHADERS: return mvs::mvr_probe_session_device().pixelShaders;
        case SQVFR_MVS_COUNT_SESSION_INPUT_LAYOUTS: return mvs::mvr_probe_session_device().inputLayouts;
        case SQVFR_MVS_COUNT_SESSION_TEXTURES: return mvs::mvr_probe_session_device().textures;
        case SQVFR_MVS_COUNT_FIRST_WIDEN_MATCH_QPC: return static_cast<uint64_t>(simqvfr::widen::first_match_qpc());
        case SQVFR_MVS_COUNT_ADOPTION: return static_cast<uint64_t>(mvs::mvr_probe_adoption_state());
        case SQVFR_MVS_COUNT_ADOPTION_PATCHED_ENTRIES: return static_cast<uint64_t>(mvs::mvr_probe_adoption_patched_entries());
        case SQVFR_MVS_COUNT_SHADERS_MARKED_SEEN: return mvs::mvr_probe_seen_marked();
        case SQVFR_MVS_COUNT_GETDESC_FUNCTION_HOOK: return static_cast<uint64_t>(simqvfr::widen::getdesc_hook_state());
        case SQVFR_MVS_COUNT_GETDESC_THROUGH_VTABLE: return simqvfr::widen::getdesc_through_vtable();
        case SQVFR_MVS_COUNT_GETDESC_PAST_VTABLE: return simqvfr::widen::getdesc_past_vtable();
        case SQVFR_MVS_COUNT_SHADERS_DUMPED: return mvs::mvr_probe_shaders_dumped();
        case SQVFR_MVS_COUNT_SAMPLE_SCALE_TWINS: return mvs::mvr_probe_stats().sampleScaleTwins;
        case SQVFR_MVS_COUNT_SAMPLE_SCALE_SHADERS: return mvs::mvr_probe_stats().sampleScaleShaders;
        case SQVFR_MVS_COUNT_SHADER_RESOURCES: return mvs::mvr_probe_shader_resources_given();
        case SQVFR_MVS_COUNT_INPUT_ECHOES: return mvs::mvr_probe_input_echoes();
        default: return 0;
    }
}

uint64_t host_mvc_count(int32_t what) {
    namespace mvs = simqvfr::mvs;
    switch (what) {
        case SQVFR_MVC_YEBIS_COPIES: return mvs::mvr_probe_yebis_copies();
        case SQVFR_MVC_YEBIS_COMPOSITES: return mvs::mvr_probe_stats().yebisComposites;
        case SQVFR_MVC_FINAL_BLITS: return mvs::mvr_probe_final_blits();
        default: return 0;
    }
}

void host_frame_part_add(int32_t part, uint64_t ticks) {
    if (part >= 0 && part < static_cast<int32_t>(simqvfr::FramePart::count))
        simqvfr::frame_part_add(static_cast<simqvfr::FramePart>(part), ticks);
}
uint64_t host_d3d11_capture_armed() { return simqvfr::d3d11_capture_armed(); }
const wchar_t* host_core_dir() {
    static const std::wstring dir = simqvfr::core_directory();
    return dir.c_str();
}

void host_nvapi_query(void* device, SqvfrNvapiSupport* out) {
    if (!out)
        return;
    const nvapi::Support s = nvapi::query(static_cast<ID3D11Device*>(device));
    sqvfr::write_sized(out, SqvfrNvapiSupport{sizeof(SqvfrNvapiSupport), b(s.loaded), b(s.singlePassStereo), b(s.xyzw),
                                              b(s.multiView), s.status});
}
int32_t host_nvapi_set_two_views(void* context, int32_t on, int32_t independentMasks, uint32_t targetOffset) {
    return nvapi::set_two_views(static_cast<ID3D11DeviceContext*>(context), on != 0, independentMasks != 0, targetOffset);
}
const char* host_nvapi_status_name(int32_t status) { return nvapi::status_name(status); }

int32_t host_aftermath_built() { return b(aftermath::built()); }
int32_t host_aftermath_enable_dumps() { return b(aftermath::enable_dumps()); }
int32_t host_aftermath_attach(void* device, void* context, int32_t shaderErrors) {
    return b(aftermath::attach(static_cast<ID3D11Device*>(device), static_cast<ID3D11DeviceContext*>(context),
                               shaderErrors != 0));
}
void host_aftermath_mark(uint64_t code) { aftermath::mark(code); }
int32_t host_aftermath_marking() { return b(aftermath::marking()); }
// The mod's marker names and hang callback, guarded like its table (mod_guard.h).
void (*modMarkerName)(uint64_t, char*, unsigned) = nullptr;
void t_marker_name(uint64_t code, char* out, unsigned size) { mod_call("aftermath_marker_name", modMarkerName, code, out, size); }
void host_aftermath_set_marker_names(void (*name)(uint64_t, char*, unsigned)) {
    modMarkerName = name;
    aftermath::set_marker_names(name ? t_marker_name : nullptr);
}
void host_aftermath_after_removal(unsigned waitMs) { aftermath::after_removal(waitMs); }
void host_aftermath_detach() { aftermath::detach(); }

void (*modHangFire)(void) = nullptr;
void t_hang_fire() { mod_call("hang_watch_on_fire", modHangFire); }
void host_hang_watch_on_fire(void (*fn)(void)) {
    modHangFire = fn;
    hang_watch_on_fire(fn ? t_hang_fire : nullptr);
}

int32_t host_stock_wanted() { return b(stock_wanted()); }
void host_set_stock_active(int32_t on) { set_stock_active(on != 0); }
void host_note_scene_frame() { note_scene_frame(); }
int32_t host_eye_off() { return eye_off(); }

// "Sim-QVFR is off" (games/qvfr_off.h), the mod's detail after its id in the log.
int32_t host_qvfr_off(const SqvfrHost* h, int32_t reason, const char* detail) {
    std::string d = h && h->modId && *h->modId ? std::string(h->modId) + ": " : std::string();
    d += detail && *detail ? detail : "no detail";
    if (d.size() > 400)
        d.resize(400);
    return b(games::qvfr_off(games::qvfr_off_reason_from(reason), d.c_str()));
}

// [experiment] qvfr_off_test from the launch's ini, read at the first ask (a mod's early start, X-Plane's, comes before
// the layer's load_experiment; reading it again there changes nothing).
int32_t host_qvfr_off_test(int32_t when) {
    static std::once_flag loaded;
    std::call_once(loaded, [] {
        const wchar_t* ini = host_ini_path();
        games::qvfr_off_test_load(ini && *ini ? ini : mods_ini().c_str());
    });
    if (when == SQVFR_QVFR_OFF_TEST_VALUE)
        return games::qvfr_off_test_value();
    return b(when == SQVFR_QVFR_OFF_TEST_START ? games::qvfr_off_test_start() : games::qvfr_off_test_due());
}

uint64_t host_car_lighting_bits() { return car_lighting_current_bits(); }

// A mod or setting name: a-z, 0-9, _ (and - in a mod id), up to 32 (launcher/mod_catalog.h valid_mod_name).
bool setting_name(const char* s, bool dash) {
    if (!s || !*s)
        return false;
    size_t n = 0;
    for (; s[n]; ++n)
        if (n >= 32 || !((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= '0' && s[n] <= '9') || s[n] == '_' || (dash && s[n] == '-')))
            return false;
    return true;
}

int32_t host_mod_setting(const SqvfrHost* host, const char* key, char* out, uint32_t size) {
    if (!host || !out || size == 0)
        return -1;
    out[0] = '\0';
    if (!setting_name(host->modId, true) || !setting_name(key, false))
        return -1;
    const std::wstring section = L"mod_" + std::wstring(host->modId, host->modId + strlen(host->modId));
    const std::wstring name(key, key + strlen(key));
    wchar_t value[128] = {};
    const DWORD n = GetPrivateProfileStringW(section.c_str(), name.c_str(), L"", value, 128, mods_ini().c_str());
    if (n == 0 || n + 1 > size)
        return -1;
    for (DWORD i = 0; i < n; ++i)
        out[i] = value[i] < 0x80 ? static_cast<char>(value[i]) : '?';
    out[n] = '\0';
    return static_cast<int32_t>(n);
}


int32_t host_pass_census_installed() { return b(pass_census_installed()); }
void host_pass_census_barrier() { pass_census_barrier_after_next_dispatch(); }
void host_pass_census_set_view_columns(const int32_t left[4], const int32_t width[4]) {
    if (!left || !width)
        return;
    const int l[4] = {left[0], left[1], left[2], left[3]}, w[4] = {width[0], width[1], width[2], width[3]};
    pass_census_set_view_columns(l, w);
}
// The engine probes on ACE's functions went with ACE's addresses (deprecate/ace-abi-addresses): no target to observe.
int32_t host_probe_set_observer(const char*, void (*)(void*)) { return 0; }

// ---- QVFR: where the views sit (SqvfrHost::view_rect) ----

std::mutex viewLayoutMutex;
Views4Layout viewLayout;
bool viewLayoutKnown = false, viewEyeColumns = false;

int32_t host_view_rect(const SqvfrHost*, int32_t view, uint32_t targetWidth, uint32_t targetHeight, SqvfrRect* out) {
    if (!out || view < 0 || view > 3 || targetWidth == 0 || targetHeight == 0)
        return 0;
    Views4Layout layout;
    bool columns = false;
    {
        std::lock_guard<std::mutex> lock(viewLayoutMutex);
        if (!viewLayoutKnown)
            return 0;
        layout = viewLayout;
        columns = viewEyeColumns;
    }
    const int w = static_cast<int>(targetWidth), h = static_cast<int>(targetHeight);
    const ViewRect r = columns ? views4_rect_eye_columns(layout, view, w, h) : views4_rect(layout, view, w, h);
    sqvfr::write_sized(out, SqvfrRect{sizeof(SqvfrRect), r.left, r.top, r.width, r.height});
    return 1;
}

// Separate views with room beside each eye (SqvfrHost::view_rect_in_image): each view's rect in its own eye's image.
int32_t host_view_rect_in_image(const SqvfrHost*, int32_t view, uint32_t imageWidth, uint32_t imageHeight,
                                SqvfrRect* out) {
    if (!out || imageWidth == 0 || imageHeight == 0 || imageWidth > 1u << 16 || imageHeight > 1u << 16)
        return 0;
    Views4Layout layout;
    {
        std::lock_guard<std::mutex> lock(viewLayoutMutex);
        if (!viewLayoutKnown || viewEyeColumns)
            return 0;
        layout = viewLayout;
    }
    ViewRect r;
    if (!views4_rect_beside(layout, view, static_cast<int>(imageWidth), static_cast<int>(imageHeight), r))
        return 0;
    sqvfr::write_sized(out, SqvfrRect{sizeof(SqvfrRect), r.left, r.top, r.width, r.height});
    return 1;
}

// ---- Extensions by name (mod_ext.h) ----

const SqvfrExtAftermath& aftermath_table() {
    static const SqvfrExtAftermath t = [] {
        SqvfrExtAftermath c = sqvfr::sized<SqvfrExtAftermath>();
        c.built = host_aftermath_built;
        c.enable_dumps = host_aftermath_enable_dumps;
        c.attach = host_aftermath_attach;
        c.mark = host_aftermath_mark;
        c.marking = host_aftermath_marking;
        c.set_marker_names = host_aftermath_set_marker_names;
        c.after_removal = host_aftermath_after_removal;
        c.detach = host_aftermath_detach;
        return c;
    }();
    return t;
}

const SqvfrExtPassCensus& pass_census_table() {
    static const SqvfrExtPassCensus t = [] {
        SqvfrExtPassCensus c = sqvfr::sized<SqvfrExtPassCensus>();
        c.installed = host_pass_census_installed;
        c.barrier_after_next_dispatch = host_pass_census_barrier;
        c.set_view_columns = host_pass_census_set_view_columns;
        return c;
    }();
    return t;
}

const SqvfrExtDiagnostics& diagnostics_table() {
    static const SqvfrExtDiagnostics t = [] {
        SqvfrExtDiagnostics c = sqvfr::sized<SqvfrExtDiagnostics>();
        c.probe_set_observer = host_probe_set_observer;
        c.frame_part_add = host_frame_part_add;
        c.d3d11_capture_armed = host_d3d11_capture_armed;
        c.request_game_exit = host_request_game_exit;
        return c;
    }();
    return t;
}

const SqvfrExtSwitches& switches_table() {
    static const SqvfrExtSwitches t = [] {
        SqvfrExtSwitches c = sqvfr::sized<SqvfrExtSwitches>();
        c.stock_wanted = host_stock_wanted;
        c.set_stock_active = host_set_stock_active;
        c.note_scene_frame = host_note_scene_frame;
        c.car_lighting_bits = host_car_lighting_bits;
        return c;
    }();
    return t;
}

int32_t host_nvapi_create_second_view_shader(void* device, const void* bytecode, size_t size, uint32_t rightRegister,
                                              int32_t hasMask, uint32_t maskRegister, void** shader) {
    if (!device || !bytecode || !size || !shader)
        return -1;
    dxbc::SecondView v;
    v.bytecode.assign(static_cast<const uint8_t*>(bytecode), static_cast<const uint8_t*>(bytecode) + size);
    v.rightRegister = rightRegister;
    v.hasMask = hasMask != 0;
    v.maskRegister = maskRegister;
    return nvapi::create_second_view_shader(static_cast<ID3D11Device*>(device), v,
                                            reinterpret_cast<ID3D11VertexShader**>(shader));
}
const SqvfrExtNvapiShaders& nvapi_shaders_table() {
    static const SqvfrExtNvapiShaders t = [] {
        SqvfrExtNvapiShaders c = sqvfr::sized<SqvfrExtNvapiShaders>();
        c.create_second_view_shader = host_nvapi_create_second_view_shader;
        return c;
    }();
    return t;
}

const SqvfrExtNotice& notice_table() {
    static const SqvfrExtNotice t = [] {
        SqvfrExtNotice c = sqvfr::sized<SqvfrExtNotice>();
        c.show = [](const char* title, const char* lines, uint32_t ms) { simqvfr::games::game_notice(title, lines, ms); };
        return c;
    }();
    return t;
}

const SqvfrExtScreenMarks& screen_marks_table() {
    static const SqvfrExtScreenMarks t = [] {
        SqvfrExtScreenMarks c = sqvfr::sized<SqvfrExtScreenMarks>();
        c.want_twins = [](int32_t on) { simqvfr::mvs::mvr_probe_screen_mark_twins(on != 0); };
        return c;
    }();
    return t;
}

const SqvfrExtMultiViewCounters& multi_view_counters_table() {
    static const SqvfrExtMultiViewCounters t = [] {
        SqvfrExtMultiViewCounters c = sqvfr::sized<SqvfrExtMultiViewCounters>();
        c.count = host_mvc_count;
        return c;
    }();
    return t;
}

// The first-party mods' host tables (one mod per process; a few for the tests).
std::atomic<const SqvfrHost*> firstPartyHosts[8] = {};

struct Extension {
    const char* name;
    uint32_t version;
    bool firstPartyOnly;
    const void* (*table)();
};
const Extension kExtensions[] = {
    {SQVFR_EXT_GAME_CODE, SQVFR_EXT_GAME_CODE_VERSION, true, [] { return static_cast<const void*>(&game_code_table()); }},
    {SQVFR_EXT_AFTERMATH, SQVFR_EXT_AFTERMATH_VERSION, true, [] { return static_cast<const void*>(&aftermath_table()); }},
    {SQVFR_EXT_PASS_CENSUS, SQVFR_EXT_PASS_CENSUS_VERSION, true,
     [] { return static_cast<const void*>(&pass_census_table()); }},
    {SQVFR_EXT_DIAGNOSTICS, SQVFR_EXT_DIAGNOSTICS_VERSION, true,
     [] { return static_cast<const void*>(&diagnostics_table()); }},
    {SQVFR_EXT_SWITCHES, SQVFR_EXT_SWITCHES_VERSION, true, [] { return static_cast<const void*>(&switches_table()); }},
    {SQVFR_EXT_MULTI_VIEW_COUNTERS, SQVFR_EXT_MULTI_VIEW_COUNTERS_VERSION, true,
     [] { return static_cast<const void*>(&multi_view_counters_table()); }},
    {SQVFR_EXT_NVAPI_SHADERS, SQVFR_EXT_NVAPI_SHADERS_VERSION, true,
     [] { return static_cast<const void*>(&nvapi_shaders_table()); }},
    {SQVFR_EXT_NOTICE, SQVFR_EXT_NOTICE_VERSION, true, [] { return static_cast<const void*>(&notice_table()); }},
    {SQVFR_EXT_SCREEN_MARKS, SQVFR_EXT_SCREEN_MARKS_VERSION, true,
     [] { return static_cast<const void*>(&screen_marks_table()); }},
};

// Once per mod and name, so a mod asking every frame doesn't fill the log.
void log_once(const SqvfrHost* host, const std::string& name, const char* what) {
    static std::mutex m;
    static std::set<std::string> said;
    const std::string mod = host && host->modId && *host->modId ? host->modId
                            : host && host->gameId && *host->gameId ? host->gameId
                                                                     : "?";
    {
        std::lock_guard<std::mutex> lock(m);
        if (!said.insert(mod + "/" + name).second)
            return;
    }
    logf("mod: %s asked for %s: %s", mod.c_str(), name.c_str(), what);
}

const void* host_extension(const SqvfrHost* host, const char* name, uint32_t version) {
    if (!name)
        return nullptr;
    for (const Extension& e : kExtensions) {
        if (std::strcmp(name, e.name) != 0)
            continue;
        if (version != e.version) {
            log_once(host, std::string(name) + " v" + std::to_string(version),
                     ("this Sim-QVFR has it at version " + std::to_string(e.version) + " only: none").c_str());
            return nullptr;
        }
        if (e.firstPartyOnly && !first_party_host(host)) {
            log_once(host, name,
                     std::strcmp(name, SQVFR_EXT_GAME_CODE) == 0
                         ? "refused: sqvfr.game_code is Sim-QVFR's own mods' alone (a community mod patches game code "
                           "with its own code and declares patchesGameCode in its mod.json)"
                         : "refused: only Sim-QVFR's own mods have it (an internal of Sim-QVFR's, no promise to "
                           "community mods)");
            return nullptr;
        }
        return e.table();
    }
    log_once(host, std::string(name) + " v" + std::to_string(version), "this Sim-QVFR has no such service: none");
    return nullptr;
}

}  // namespace

void note_view_layout(const Views4Layout& layout, bool eyeColumns) {
    std::lock_guard<std::mutex> lock(viewLayoutMutex);
    viewLayout = layout;
    viewLayoutKnown = true;
    viewEyeColumns = eyeColumns;
}

void mark_first_party(const SqvfrHost* host) {
    if (!host || first_party_host(host))
        return;
    for (auto& slot : firstPartyHosts) {
        const SqvfrHost* none = nullptr;
        if (slot.compare_exchange_strong(none, host))
            return;
    }
}

bool first_party_host(const SqvfrHost* host) {
    if (!host)
        return false;
    for (const auto& slot : firstPartyHosts)
        if (slot.load() == host)
            return true;
    return false;
}

std::wstring mods_ini() {
    wchar_t env[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_INI", env, MAX_PATH);
    if (n > 0 && n < MAX_PATH && std::filesystem::path(env).is_absolute())
        return env;
    return (std::filesystem::path(module_folder(reinterpret_cast<const void*>(&mods_ini))) / L"sim-qvfr.ini").wstring();
}

// Convergence's depth reader (quad/d3d11_fixation.h) for a mod: one per call to create.
void* host_fixation_create(void* device, const char* tag) {
    if (!device)
        return nullptr;
    auto* f = new (std::nothrow) simqvfr::D3D11Fixation();
    if (!f)
        return nullptr;
    static std::mutex tagsMutex;
    static std::set<std::string> tags;  // the tracker keeps the pointer: the names live for the process
    const char* name = "mod fixation";
    if (tag && *tag) {
        std::lock_guard guard(tagsMutex);
        name = tags.insert(tag).first->c_str();
    }
    if (!f->start(static_cast<ID3D11Device*>(device), name)) {
        delete f;
        return nullptr;
    }
    return f;
}
void host_fixation_destroy(void* f) {
    if (auto* t = static_cast<simqvfr::D3D11Fixation*>(f)) {
        t->stop();
        delete t;
    }
}
int32_t host_fixation_request(void* f, void* depth, const int32_t rect[4], int32_t px, int32_t py, int32_t step, double tx,
                              double ty, double a, double b) {
    auto* t = static_cast<simqvfr::D3D11Fixation*>(f);
    if (!t || !depth || !rect)
        return 0;
    const int r[4] = {rect[0], rect[1], rect[2], rect[3]};
    return t->request(static_cast<ID3D11Texture2D*>(depth), r, px, py, step, tx, ty, a, b) ? 1 : 0;
}
void host_fixation_frame_end(void* f) {
    if (auto* t = static_cast<simqvfr::D3D11Fixation*>(f))
        t->frame_end();
}
double host_fixation_metres(void* f) {
    const auto* t = static_cast<const simqvfr::D3D11Fixation*>(f);
    return t ? t->metres() : 0.0;
}

// Frame generation wants a mod's motion vectors this launch: the launch's ini (engine/framegen_wanted.h), else the
// mods' ini. The same answer for the whole launch once the game's adapter is known (whether it asks for the D3D12 paced
// engine); a call before that answers as an older core, unkept.
static int32_t host_framegen_wanted() {
    static std::atomic<int> kept{-1};
    if (const int k = kept.load(); k >= 0) return k;
    const int asked = simqvfr::framegenPacedD3d12Asked.load();
    const wchar_t* ini = host_ini_path();
    const int wanted = simqvfr::framegen_wanted_ini(ini && *ini ? ini : mods_ini().c_str(), asked > 0) ? 1 : 0;
    if (asked >= 0) {
        int none = -1;
        if (!kept.compare_exchange_strong(none, wanted)) return kept.load();
    }
    return wanted;
}

// Texture widening (engine/texture_widen.h); nothing thrown crosses the table.
int32_t host_texture_widen(const SqvfrTextureWidenRule* rule) {
    try {
        if (!rule)
            return b(simqvfr::widen::set_rule(nullptr));
        const SqvfrTextureWidenRule r = sqvfr::read_sized(rule);
        simqvfr::widen::Rule w;
        w.minSamples = r.minSamples;
        w.width = r.width;
        w.height = r.height;
        w.bindAny = r.bindAny;
        w.extraWidth = r.extraWidth;
        w.extraHeight = r.extraHeight;
        w.reportAskedDesc = r.reportAskedDesc != 0;
        return b(simqvfr::widen::set_rule(&w));
    } catch (...) {
        return 0;
    }
}

// The D3D12 multi-view service's sized structs as far as their `size`: a field beyond it takes its default (the eye
// size offered, no debug image; a density of 1, the box's height as its width).
mv12::Options mv12_start_options(const SqvfrD3D12MultiViewStart* start, const wchar_t* iniOverride) {
    const SqvfrD3D12MultiViewStart st = sqvfr::read_sized(start);
    mv12::Options o;
    o.eyeW = st.eyeWidth;
    o.eyeH = st.eyeHeight;
    o.debugImage = st.debugImage != 0;
    o.secondDraw = st.noSecondDraw == 0;
    o.bind = st.noBind == 0;
    o.census = st.census != 0;
    o.rooms = st.noRooms == 0;
    o.root = st.noRoot == 0;
    o.twinsEarly = st.twinsAfterFirstFrame == 0;
    o.twinThreads = st.twinThreads ? std::min<uint32_t>(st.twinThreads, 8) : 3;
    o.stages = st.stages & (SQVFR_MV12_STAGE_POST | SQVFR_MV12_STAGE_PER_EYE | SQVFR_MV12_STAGE_DLSS);
    o.widenQuarterStereo = st.widenQuarterStereo != 0;  // (0 from a mod built before it: taken as it is)
    o.framegen = st.framegen != 0;  // (0 from a mod built before it: no frame generation inputs from the core)
    o.focusAaFlags = st.focusAa & (SQVFR_FOCUS_AA_AUTO | SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_DEPTH_INVERTED |
                                   SQVFR_FOCUS_AA_MOD_UPSCALER);
    for (int c = 0; c < 2; ++c)
        o.focusAaMotionScale[c] =
            std::isfinite(st.focusAaMotionScale[c]) && st.focusAaMotionScale[c] != 0 ? st.focusAaMotionScale[c] : 1.0f;
    // Core switches, not the mod's (no ABI field): safe validation on unless 0, the fence-free ring on request.
    if (const wchar_t* ini = iniOverride ? iniOverride : host_ini_path(); *ini) {
        o.validate = GetPrivateProfileIntW(L"experiment", L"ace_multiview_validate", 1, ini) != 0;
        o.ringByFrames = GetPrivateProfileIntW(L"experiment", L"ace_multiview_ring_by_frames", 0, ini) != 0;
        o.heapTail = GetPrivateProfileIntW(L"experiment", L"ace_multiview_heap_tail", 1, ini) != 0;
        o.heapGetDesc = GetPrivateProfileIntW(L"experiment", L"ace_multiview_heap_getdesc", 1, ini) != 0;
        o.executeHook = GetPrivateProfileIntW(L"experiment", L"ace_multiview_execute_hook", 1, ini) != 0;
        o.roomsExtra = GetPrivateProfileIntW(L"experiment", L"ace_multiview_rooms_extra", 0, ini) != 0;
        o.sliceCopies = GetPrivateProfileIntW(L"experiment", L"ace_multiview_slice_copies", 1, ini) != 0;
        o.check = GetPrivateProfileIntW(L"experiment", L"ace_multiview_check", 0, ini) != 0;
        o.postChain = GetPrivateProfileIntW(L"experiment", L"ace_multiview_post_chain", 0, ini) != 0;
        o.msaaFocus = std::clamp(
            static_cast<int>(GetPrivateProfileIntW(L"experiment", L"ace_multiview_msaa_focus", 2, ini)), 0, 2);
        o.vramGuardPercent =
            std::min<uint32_t>(GetPrivateProfileIntW(L"experiment", L"ace_multiview_vram_guard_percent", 85, ini), 100);
        o.vramGuardRooms = GetPrivateProfileIntW(L"experiment", L"ace_multiview_vram_guard_rooms", 0, ini) != 0;
        // Focus textures (0 unless 1): the focus views at the asked size in textures of their own past what the eye
        // holds; only for a mod that opted in (focus_source's fields then name a focus texture: SDK section on them).
        const bool ftKey = GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_textures", 0, ini) != 0;
        o.focusTextures = ftKey && st.focusTextures != 0;
        if (ftKey && !o.focusTextures)
            log_line(
                "d3d12 multiview: focus textures asked for by the key (ace_multiview_focus_textures=1) but the mod "
                "hasn't opted in (SqvfrD3D12MultiViewStart::focusTextures 0, or a mod built before it): ignored, the "
                "focus views stay in slice 1 as before");
        // The focus views' temporal AA (focus_aa): on unless 0; on, the upscaler inputs' tracing (stage 3's) runs.
        o.focusAa = GetPrivateProfileIntW(L"experiment", L"focus_aa", 1, ini) != 0;
        o.focusAaJumpPercent =
            std::clamp<uint32_t>(GetPrivateProfileIntW(L"experiment", L"focus_aa_jump_percent", 25, ini), 1, 100);
        o.focusAaJitterLog = GetPrivateProfileIntW(L"experiment", L"focus_aa_jitter_log", 0, ini) != 0;
        o.framegenVectorCheck = GetPrivateProfileIntW(L"experiment", L"mv12_framegen_vector_check", 0, ini) != 0;
        // (only for a mod that asked the core to trigger it: no other mod sees any change)
        if (o.focusAa && (o.focusAaFlags & SQVFR_FOCUS_AA_AUTO)) o.stages |= SQVFR_MV12_STAGE_DLSS;
        // Focus screen masks: the mod's opt-in and the player's key (on unless 0).
        o.screenMasks = st.screenMasks != 0 && GetPrivateProfileIntW(L"experiment", L"focus_screen_masks", 1, ini) != 0;
        // The GPU profile (a diagnostic, off unless 1): its A/B phases' timing and pipeline statistics on request.
        o.aaTrace =
            GetPrivateProfileIntW(L"experiment", L"mv12_aa_trace", 0, ini) != 0;  // (a diagnostic, off unless 1)
        o.gpuProfile = GetPrivateProfileIntW(L"experiment", L"mv12_gpu_profile", 0, ini) != 0;
        o.gpuProfileStats = GetPrivateProfileIntW(L"experiment", L"mv12_gpu_profile_stats", 0, ini) != 0;
        o.gpuProfileSplitPhases = GetPrivateProfileIntW(L"experiment", L"mv12_gpu_profile_split_phases", 0, ini) != 0;
        o.gpuProfileMaskPhase = GetPrivateProfileIntW(L"experiment", L"mv12_gpu_profile_mask_phase", 0, ini) != 0;
        o.gpuProfileSettleS = GetPrivateProfileIntW(L"experiment", L"mv12_gpu_profile_settle_s", 3, ini);
        o.gpuProfileStartS = GetPrivateProfileIntW(L"experiment", L"mv12_gpu_profile_start_s", 60, ini);
        o.gpuProfilePhaseS = GetPrivateProfileIntW(L"experiment", L"mv12_gpu_profile_phase_s", 20, ini);
        o.gpuProfileCycles = GetPrivateProfileIntW(L"experiment", L"mv12_gpu_profile_cycles", 2, ini);
        o.eiBatch = GetPrivateProfileIntW(L"experiment", L"ace_multiview_ei_batch", 1, ini) != 0;
        // Focus culling (1 unless 0 or 2) and its proofs (off unless 1 or 2: diagnostics).
        o.focusCull = std::min<uint32_t>(GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_cull", 1, ini), 2);
        o.focusCullProof =
            std::min<uint32_t>(GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_cull_proof", 0, ini), 2);
        o.focusCullMarginPercent = std::clamp<uint32_t>(
            GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_cull_margin_percent", 115, ini), 100, 200);
        o.focusCullTrace = GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_cull_trace", 0, ini);
        o.maskWriters = GetPrivateProfileIntW(L"experiment", L"ace_multiview_mask_writers", 0, ini) != 0;
        // Lower periphery texture detail: the mod's opt-in, unless the core's bisect switch takes it out (on unless 0).
        o.peripheryMip =
            st.peripheryMip != 0 && GetPrivateProfileIntW(L"experiment", L"ace_multiview_periphery_mip", 1, ini) != 0;
        // Live eyes: the mod's opt-in and the player's key (experimental: on by default only with focus textures on).
        const bool liveKey =
            GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_eyes", o.focusTextures ? 1 : 0, ini) != 0;
        o.liveEyes = liveKey && st.liveEyes != 0;
        if (liveKey && !o.liveEyes)
            log_line(
                "d3d12 multiview: live eyes: asked for by the key (ace_multiview_live_eyes=1) but the mod hasn't opted "
                "in (SqvfrD3D12MultiViewStart::liveEyes 0, or a mod built before it): the eyes stay at the launch "
                "size");
        else
            logf("d3d12 multiview: live eyes: %s (ace_multiview_live_eyes=%d, the mod %s)", o.liveEyes ? "on" : "off",
                 liveKey ? 1 : 0, st.liveEyes ? "opted in" : "didn't opt in");
        // The mirror fix: the mod's opt-in only (0 from a mod built before it); the key turns it off live.
        o.liveMirror = o.liveEyes && st.liveMirror != 0;
        logf("d3d12 multiview: live mirror fix: %s (the mod %s SqvfrD3D12MultiViewStart::liveMirror%s)",
             o.liveMirror ? "offered" : "not offered", st.liveMirror ? "set" : "didn't set",
             st.liveMirror && !o.liveEyes ? "; live eyes off" : "");
        // The focus corner mask: the mod's opt-in (0 from a mod built before it) and the player's key (0 by default).
        const bool maskKey = GetPrivateProfileIntW(L"experiment", L"multiview_focus_mask", 0, ini) != 0;
        o.focusMask = maskKey && st.focusMask != 0;
        logf(
            "d3d12 multiview: focus corners: %s (multiview_focus_mask=%d, the mod %s "
            "SqvfrD3D12MultiViewStart::focusMask)",
            o.focusMask ? "asked" : "off", maskKey ? 1 : 0, st.focusMask ? "set" : "didn't set");
    } else {
        o.screenMasks = st.screenMasks != 0;  // (no ini: the mod's own choice, from its player's key)
        o.peripheryMip = st.peripheryMip != 0;
    }
    return o;
}
bool mv12_frame_args(const SqvfrD3D12MultiViewFrame* frame, mv12::Geometry& g, double& scale, double& scaleY,
                     bool& offAxis) {
    if (!frame) return false;
    const SqvfrD3D12MultiViewFrame f = sqvfr::read_sized(frame);
    g = {};
    g.box = f.box;
    g.boxY = f.boxY;
    std::memcpy(g.centre, f.centre, sizeof(g.centre));
    scale = std::isfinite(f.scale) && f.scale > 0 ? f.scale : 1.0;
    scaleY = std::isfinite(f.scaleY) && f.scaleY > 0 ? f.scaleY : 0.0;
    offAxis = f.centreOffAxis != 0;  // (0 from a mod built before it: the centre in the eye's NDC)
    for (int e = 0; e < 2; ++e)      // (0 from a mod built before it: no shift)
        for (int c = 0; c < 2; ++c)
            g.shift[e][c] = std::isfinite(f.focusShift[e][c]) ? std::clamp(f.focusShift[e][c], -4.0f, 4.0f) : 0.0f;
    g.renderScale = mv12::render_scale(f.renderScale);  // (0 from a mod built before it: 1, DLAA)
    return true;
}

// The D3D12 multi-view service (engine/d3d12_multiview.h).
int32_t mv12_early(const SqvfrD3D12MultiViewStart* start) {
    if (!start) return 0;
    const mv12::Options o = mv12_start_options(start);
    {  // ([experiment] ace_multiview_live_gpu_time, a diagnostic off unless 1: the live eyes' GPU time, a line a second)
        const wchar_t* ini = host_ini_path();
        mv12::set_live_gpu_time(*ini && GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_gpu_time", 0, ini) != 0);
    }
    // Stage 1 (post) on every GPU by default since 2.0.6, not NVIDIA's only: with it off, a player elsewhere got the
    // four views' cost and the eye's blurry image in the focus area. Still guarded by the slice probe (a slice-0 write
    // turns it off for the session). A player falls back to the classic replay with ace_multiview=0 (the launcher's
    // Render path card); [experiment] ace_multiview_post_any_gpu=0 brings back the NVIDIA-only lock (a test switch).
    if (o.stages & mv12::kStagePost) {
        const wchar_t* ini = host_ini_path();
        mv12::post_any_adapter(!*ini ||
                               GetPrivateProfileIntW(L"experiment", L"ace_multiview_post_any_gpu", 1, ini) != 0);
    }
    try {
        return mv12::early(o) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}
int32_t mv12_session(void* device, void* queue) {
    try {
        return mv12::session(static_cast<ID3D12Device*>(device), static_cast<ID3D12CommandQueue*>(queue)) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}
void mv12_frame(const SqvfrD3D12MultiViewFrame* frame) {
    mv12::Geometry g;
    double scale = 1, scaleY = 0;
    bool offAxis = false;
    if (!mv12_frame_args(frame, g, scale, scaleY, offAxis)) return;
    try {
        mv12::frame_from(g, scale, scaleY, offAxis);
    } catch (...) {
    }
}
int32_t mv12_debug_image(void** image, int32_t* state) {
    if (!image || !state) return 0;
    ID3D12Resource* r = nullptr;
    D3D12_RESOURCE_STATES s{};
    try {
        if (!mv12::debug_image(r, s)) return 0;
    } catch (...) {
        return 0;
    }
    *image = r;
    *state = static_cast<int32_t>(s);
    return 1;
}
int32_t mv12_debug_frame(SqvfrD3D12MultiViewFrame* out) {
    mv12::Geometry g;
    if (!out || !mv12::debug_geometry(g)) return 0;
    SqvfrD3D12MultiViewFrame f{};
    f.size = sizeof(f);
    f.box = g.box;
    f.boxY = g.boxY;
    std::memcpy(f.centre, g.given, sizeof(f.centre));
    f.scale = g.eyeW && g.box > 0 ? g.focusW / (g.eyeW * g.box) : 0.0;
    const double boxY = g.boxY > 0 ? g.boxY : g.box;
    f.scaleY = g.eyeH && boxY > 0 ? g.focusH / (g.eyeH * boxY) : 0.0;
    f.centreOffAxis = g.offAxis ? 1 : 0;
    sqvfr::write_sized(out, f);
    return 1;
}
uint64_t mv12_debug_serial() {
    return mv12::debug_serial();
}
int32_t mv12_focus_source(void* list, void* resource, SqvfrD3D12MultiViewSource* out) {
    if (!out) return 0;
    mv12::FocusSource f;
    try {
        if (!mv12::focus_source(static_cast<ID3D12GraphicsCommandList*>(list), static_cast<ID3D12Resource*>(resource),
                                f))
            return 0;
    } catch (...) {
        return 0;
    }
    SqvfrD3D12MultiViewSource o{};
    o.size = sizeof(o);
    o.room = f.room;
    o.subresource = f.subresource;
    o.state = static_cast<int32_t>(f.state);
    o.how = f.how;
    std::memcpy(o.rect, f.rect, sizeof(o.rect));
    std::memcpy(o.density, f.density, sizeof(o.density));
    o.format = static_cast<int32_t>(f.format);
    o.stateFrom = f.stateFrom == 3 ? 2 : f.stateFrom;  // (the ABI keeps 0, 1, 2: an exact carried state is carried)
    sqvfr::write_sized(out, o);
    return 1;
}
int32_t mv12_focus_copy(void* list, const SqvfrD3D12MultiViewSource* source, int32_t eye, void* ours,
                        int32_t oursState) {
    if (!source) return 0;
    const SqvfrD3D12MultiViewSource in = sqvfr::read_sized(source);  // (a mod's struct cut short: stateFrom 0)
    mv12::FocusSource f;
    f.room = static_cast<ID3D12Resource*>(in.room);
    f.subresource = in.subresource;
    f.state = static_cast<D3D12_RESOURCE_STATES>(in.state);
    f.how = in.how;
    std::memcpy(f.rect, in.rect, sizeof(f.rect));
    std::memcpy(f.density, in.density, sizeof(f.density));
    f.format = static_cast<DXGI_FORMAT>(in.format);
    f.stateFrom = in.stateFrom;
    try {
        return mv12::focus_copy(static_cast<ID3D12GraphicsCommandList*>(list), f, eye,
                                static_cast<ID3D12Resource*>(ours), static_cast<D3D12_RESOURCE_STATES>(oursState));
    } catch (...) {
        return 0;
    }
}
int32_t mv12_focus_hand_back(void* list, void* gameOutput, int32_t eye, void* ours, int32_t oursState) {
    try {
        return mv12::focus_hand_back(static_cast<ID3D12GraphicsCommandList*>(list),
                                     static_cast<ID3D12Resource*>(gameOutput), eye, static_cast<ID3D12Resource*>(ours),
                                     static_cast<D3D12_RESOURCE_STATES>(oursState));
    } catch (...) {
        return 0;
    }
}
// The focus views' temporal AA: a mod's struct read as far as its size (a field beyond it: its default).
mv12::FocusAaInputs mv12_focus_aa_args(const SqvfrFocusAaInputs* in) {
    const SqvfrFocusAaInputs a = sqvfr::read_sized(in);
    mv12::FocusAaInputs f;
    f.list = static_cast<ID3D12GraphicsCommandList*>(a.list);
    f.eye = a.eye;
    f.colour = static_cast<ID3D12Resource*>(a.colour);
    f.depth = static_cast<ID3D12Resource*>(a.depth);
    f.motion = static_cast<ID3D12Resource*>(a.motion);
    f.gameOutput = static_cast<ID3D12Resource*>(a.gameOutput);
    for (int c = 0; c < 2; ++c) {
        f.jitter[c] = std::isfinite(a.jitter[c]) ? a.jitter[c] : 0.0f;
        f.motionScale[c] = std::isfinite(a.motionScale[c]) ? a.motionScale[c] : 0.0f;
    }
    f.flags = a.flags & (SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_DEPTH_INVERTED | SQVFR_FOCUS_AA_RESET |
                         SQVFR_FOCUS_AA_GAME_FSR);  // (_GAME_FSR appended 2026-12-22: never set by an older mod)
    auto pos = [](float v) { return std::isfinite(v) && v > 0 ? v : 0.0f; };
    f.frameMs = pos(a.frameMs);
    f.cameraNear = pos(a.cameraNear);
    f.cameraFar = pos(a.cameraFar);
    f.fovY = pos(a.fovY);
    f.exposure = static_cast<ID3D12Resource*>(a.exposure);  // (null for a mod whose struct ends before it)
    // Frame generation's (appended 2026-12-20): a mod's struct ending before them gives no mask and the default bases.
    f.reactive = static_cast<ID3D12Resource*>(a.reactive);
    f.reactiveBits = a.reactiveBits;
    f.basesGiven = in && in->size >= offsetof(SqvfrFocusAaInputs, inputBase) + sizeof(a.inputBase);
    if (f.basesGiven) std::memcpy(f.inputBase, a.inputBase, sizeof(f.inputBase));
    f.sizeGiven = in && in->size >= offsetof(SqvfrFocusAaInputs, inputSize) + sizeof(a.inputSize) && a.inputSize[0] &&
                  a.inputSize[1];
    if (f.sizeGiven) std::memcpy(f.inputSize, a.inputSize, sizeof(f.inputSize));
    return f;
}
mv12::FocusAaInputs mv12_focus_aa_direct_args(const SqvfrFocusAaInputs* in) {
    mv12::FocusAaInputs f = mv12_focus_aa_args(in);
    f.flags &= ~SQVFR_FOCUS_AA_GAME_FSR;  // (a trigger's flag: focus_aa_after_upscaler only)
    return f;
}
int32_t mv12_focus_aa(const SqvfrFocusAaInputs* in) {
    if (!in) return 0;
    try {
        return mv12::focus_aa(mv12_focus_aa_direct_args(in));
    } catch (...) {
        return 0;
    }
}
// The mod's upscaler: the core's FocusUpscale handed over as the ABI's struct.
static std::atomic<SqvfrFocusUpscaleFn> modUpscaler{nullptr};  // (set at start, read on render threads)
bool mv12_upscale(void* context, const mv12::FocusUpscale& u) {
    const SqvfrFocusUpscaleFn fn = modUpscaler.load();
    if (!fn) return false;
    SqvfrFocusUpscale in{sizeof(SqvfrFocusUpscale)};
    in.list = u.list;
    in.eye = u.eye;
    in.colour = u.colour;
    in.depth = u.depth;
    in.motion = u.motion;
    in.output = u.output;
    in.width = u.width;
    in.height = u.height;
    for (int c = 0; c < 2; ++c) {
        in.density[c] = u.density[c];
        in.jitter[c] = u.jitter[c];
    }
    in.reset = u.reset ? 1 : 0;
    in.gameList = const_cast<void*>(u.gameList);
    in.exposure = u.exposure;
    in.exposureWanted = u.exposureWanted ? 1 : 0;
    in.outWidth = u.outWidth ? u.outWidth : u.width;  // (the same as the input's at DLAA)
    in.outHeight = u.outHeight ? u.outHeight : u.height;
    in.shift[0] = u.shift[0], in.shift[1] = u.shift[1];  // (focus quality's shift, in `jitter` already)
    // (the mod's code, under its guard like every other callback: a fault there turns the mod off, FSR goes on)
    return mod_call("d3d12_multiview.focus_upscaler", fn, context, static_cast<const SqvfrFocusUpscale*>(&in)) == 1;
}
static int32_t mv12_set_focus_upscaler(SqvfrFocusUpscaleFn fn, void* context) {
    try {
        modUpscaler.store(fn);
        mv12::set_focus_upscaler(fn ? &mv12_upscale : nullptr, context);
        return 1;
    } catch (...) {
        return 0;
    }
}
static int32_t mv12_focus_aa_after_upscaler(const SqvfrFocusAaInputs* in) {
    if (!in) return 0;
    try {
        return mv12::focus_aa_arm(mv12_focus_aa_args(in));
    } catch (...) {
        return 0;
    }
}
static int32_t mv12_list_state(void* list, void* resource, uint32_t subresource, int32_t* state) {
    if (!list || !resource || !state) return 0;
    try {
        D3D12_RESOURCE_STATES s{};
        if (!mv12::list_state(static_cast<ID3D12GraphicsCommandList*>(list), static_cast<ID3D12Resource*>(resource),
                              subresource, s))
            return 0;
        *state = static_cast<int32_t>(s);
        return 1;
    } catch (...) {
        return 0;
    }
}
static_assert(int{SQVFR_FOCUS_AA_HDR} == int{mv12::kFocusAaHdr} &&
                  int{SQVFR_FOCUS_AA_MOD_UPSCALER} == int{mv12::kFocusAaModUpscaler} &&
                  int{SQVFR_FOCUS_AA_DEPTH_INVERTED} == int{mv12::kFocusAaDepthInverted} &&
                  int{SQVFR_FOCUS_AA_RESET} == int{mv12::kFocusAaReset} &&
                  int{SQVFR_FOCUS_AA_AUTO} == int{mv12::kFocusAaAuto} &&
                  int{SQVFR_FOCUS_AA_GAME_FSR} == int{mv12::kFocusAaGameFsr} &&
                  int{SQVFR_MV12_FOCUS_AA} == int{mv12::kFocusAa} &&
                  int{SQVFR_MV12_FOCUS_AA_RESETS} == int{mv12::kFocusAaResets},
              "the ABI's focus AA flags and counters are mv12's");
static_assert(int{SQVFR_MV12_SLICE_CLEARS} == int{mv12::kSliceClears} &&
                  int{SQVFR_MV12_VIEW_SLOTS_FULL} == int{mv12::kViewSlotsFull} &&
                  int{SQVFR_MV12_TWIN_BINDS} == int{mv12::kTwinBinds} &&
                  int{SQVFR_MV12_FOCUS_FSR_PAST_GUARD} + 1 == int{mv12::kCounts} &&
                  int{SQVFR_MV12_FOCUS_FSR_PAST_GUARD} == int{mv12::kFocusFsrPastGuard} &&
                  int{SQVFR_MV12_PER_EYE_UAV_KEPT} == int{mv12::kPerEyeUavKept} &&
                  int{SQVFR_MV12_POST_HELD} == int{mv12::kPostHeld} &&
                  int{SQVFR_MV12_FOCUS_SOURCES} == int{mv12::kFocusSources} &&
                  int{SQVFR_MV12_PER_EYE_DOUBLED} == int{mv12::kPerEyeDoubled} &&
                  int{SQVFR_MV12_POST_DRAWS} == int{mv12::kPostDraws} &&
                  int{SQVFR_MV12_STAGE_POST} == int{mv12::kStagePost} &&
                  int{SQVFR_MV12_STAGE_PER_EYE} == int{mv12::kStagePerEye} &&
                  int{SQVFR_MV12_STAGE_DLSS} == int{mv12::kStageDlss} &&
                  int{SQVFR_MV12_FRAMES_HELD} == int{mv12::kFramesHeld} &&
                  int{SQVFR_MV12_CACHED_REFUSED} == int{mv12::kCachedRefused} &&
                  int{SQVFR_MV12_LIBRARY_MISSES} == int{mv12::kLibraryMisses} &&
                  int{SQVFR_MV12_FOCUS_AA_RESETS} == int{mv12::kFocusAaResets} &&
                  int{SQVFR_MV12_FOCUS_TEXTURES_MADE} == int{mv12::kFocusTexturesMade} &&
                  int{SQVFR_MV12_FOCUS_TEXTURES_PAST_GUARD} == int{mv12::kFocusTexturesPastGuard} &&
                  int{SQVFR_MV12_FOCUS_TEXTURES_FAILED} == int{mv12::kFocusTexturesFailed} &&
                  int{SQVFR_MV12_FOCUS_UPSCALED} == int{mv12::kFocusUpscaled} &&
                  int{SQVFR_MV12_GAME_MSAA_RESOLVES} == int{mv12::kGameMsaaResolves},
              "the ABI's SQVFR_MV12_* counters are mv12::Count's, in order");
uint64_t mv12_count(uint32_t which) {
    return mv12::count(static_cast<mv12::Count>(which));
}
// Frame generation's inputs from the service (appended 2026-12-20): the mod's struct written as far as its size.
int32_t mv12_framegen_view(int32_t view, SqvfrFramegenView* out) {
    if (!out) return 0;
    mv12::FramegenView v;
    try {
        if (!mv12::framegen_view(view, v)) return 0;
    } catch (...) {
        return 0;
    }
    SqvfrFramegenView o{};
    o.size = sizeof(o);
    o.api = 1;
    o.motion = v.motion;
    o.depth = v.depth;
    o.reactive = v.reactive;
    o.motionState = o.depthState = o.reactiveState =
        static_cast<int32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    o.width = o.viewWidth = v.width;
    o.height = o.viewHeight = v.height;
    o.depthTerms[0] = v.depthTerms[0];
    o.depthTerms[1] = v.depthTerms[1];
    o.fresh = v.fresh ? 1 : 0;
    o.headRemoved = 0;  // (the game's vectors: the head's own motion in them)
    o.jitter[0] = v.jitter[0];
    o.jitter[1] = v.jitter[1];
    o.reactiveBits = v.reactive ? v.reactiveBits : 0;
    o.frameTimeMs = v.frameTimeMs;  // (the game's FSR frame delta for an eye, 2-100 ms; 0: none)
    sqvfr::write_sized(out, o);
    return 1;
}
int32_t mv12_set_eye_region(double shareX, double shareY, int32_t hold) {
    try {
        return mv12::set_eye_region(shareX, shareY, hold != 0) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}
int32_t mv12_drawn_eye_region(float* fx, float* fy) {
    float x = 1, y = 1;
    bool on = false;
    try {
        on = mv12::drawn_eye_region(x, y);
    } catch (...) {
    }
    if (fx) *fx = on ? x : 1.0f;
    if (fy) *fy = on ? y : 1.0f;
    return on ? 1 : 0;
}
// Live eyes' constants: each rule read up to its own size (the first's size is the stride), then the core's check.
int32_t mv12_set_live_constants(const SqvfrLiveConstantRule* rules, uint32_t count) {
    try {
        std::vector<mv12::LiveRule> taken;
        if (rules && count && rules->size >= offsetof(SqvfrLiveConstantRule, type)) {
            taken.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                const SqvfrLiveConstantRule r = sqvfr::read_sized(sqvfr::sized_at(rules, i));
                mv12::LiveRule m;
                m.stage = r.stage;
                m.shader = r.shader;
                m.space = r.space;
                m.reg = r.reg;
                m.rows = r.rows;
                m.row = r.row;
                m.components = r.components;
                m.op = static_cast<uint8_t>(r.op > 255 ? 255 : r.op);
                m.type = static_cast<uint8_t>(r.type > 255 ? 255 : r.type);
                m.srcRow = r.srcRow;
                const bool sourced = sqvfr::sized_at(rules, i)->size >= offsetof(SqvfrLiveConstantRule, coef) + 4;
                m.srcComp = static_cast<uint8_t>(!sourced ? mv12::kLiveSameComp : r.srcComp > 255 ? 255 : r.srcComp);
                m.coef = static_cast<uint8_t>(r.coef > 255 ? 255 : r.coef);
                taken.push_back(m);
            }
        }
        return mv12::set_live_constants(taken);
    } catch (...) {
        return 0;
    }
}
// The region a list's work is drawn with (live eyes): launch then live sizes into out[4].
int32_t mv12_list_eye_region(void* list, uint32_t* out) {
    if (!out) return 0;
    uint32_t v[4] = {};
    bool known = false;
    try {
        known = mv12::list_eye_region(list, v[0], v[1], v[2], v[3]);
    } catch (...) {
    }
    std::memcpy(out, v, sizeof(v));
    return known ? 1 : 0;
}
// The mod's upscaler knowingly waits for an eye's feature (a set's hand-back clock doesn't count it).
int32_t mv12_focus_upscale_wait(int32_t eye, int32_t why) {
    if (eye < 0 || eye > 1 || why < SQVFR_FOCUS_WAIT_SIZE_RESTS || why > SQVFR_FOCUS_WAIT_MAKING) return 0;
    try {
        mv12::focus_upscale_wait(eye, why);
    } catch (...) {
        return 0;
    }
    return 1;
}
static int32_t mv12_focus_aa_restart() {
    try {
        mv12::focus_aa_restart();
    } catch (...) {
        return 0;
    }
    return 1;
}
// The mod's scope around the game's own upscaler call on a list (live eyes judge none of its dispatches by shader).
static int32_t mv12_live_upscaler_scope(void* list, int32_t open) {
    try {
        return mv12::live_upscaler_scope(list, open != 0) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}
// The size the core draws its focus views at once the change in progress settles (focus_size_next).
static int32_t mv12_focus_size_next(uint32_t out[4]) {
    if (!out) return 0;
    try {
        return mv12::focus_size_next(out[0], out[1], out[2], out[3]);
    } catch (...) {
        out[0] = out[1] = out[2] = out[3] = 0;
        return 0;
    }
}
// The mod's dispatch probes: each read up to its own size (the first's size is the stride); the shots handed back in
// the ABI's struct (its size set), the mod's callback guarded.
static int32_t mv12_set_dispatch_probes(const SqvfrDispatchProbe* probes, uint32_t count, SqvfrDispatchProbeFn fn,
                                        void* context) {
    try {
        std::vector<mv12::DispatchProbe> taken;
        if (probes && count && fn && probes->size >= offsetof(SqvfrDispatchProbe, cbvReg)) {
            for (uint32_t i = 0; i < count && i < 64; ++i) {
                const SqvfrDispatchProbe p = sqvfr::read_sized(sqvfr::sized_at(probes, i));
                mv12::DispatchProbe m;
                m.shader = p.shader;
                m.space = p.space;
                m.cbvReg = p.cbvReg;
                m.cbvRows = p.cbvRows;
                const uint32_t size = sqvfr::sized_at(probes, i)->size;
                m.uavBefore = size >= offsetof(SqvfrDispatchProbe, uavAfter) ? p.uavBefore : mv12::kProbeNone;
                for (int t = 0; t < 2; ++t)
                    m.uavAfter[t] =
                        size >= offsetof(SqvfrDispatchProbe, uavAfter) + 4 * (t + 1) ? p.uavAfter[t] : mv12::kProbeNone;
                taken.push_back(m);
            }
        }
        mv12::DispatchProbeFn handed;
        if (!taken.empty())
            handed = [fn, context](const std::vector<mv12::DispatchProbeShot>& shots) {
                std::vector<SqvfrDispatchProbeShot> out(shots.size());
                for (size_t i = 0; i < shots.size(); ++i) {
                    const mv12::DispatchProbeShot& c = shots[i];
                    SqvfrDispatchProbeShot& o = out[i];
                    o.size = sizeof(SqvfrDispatchProbeShot);
                    o.probe = c.probe, o.frame = c.frame;
                    o.launchW = c.launchW, o.launchH = c.launchH, o.liveW = c.liveW, o.liveH = c.liveH;
                    o.finer = c.finer, o.got = c.got;
                    std::memcpy(o.groups, c.groups, sizeof(o.groups));
                    std::memcpy(o.game, c.game, sizeof(o.game));
                    std::memcpy(o.eyes, c.eyes, sizeof(o.eyes));
                    std::memcpy(o.before, c.before, sizeof(o.before));
                    o.after[0] = c.after[0][0], o.after[1] = c.after[1][0];
                }
                try {
                    fn(context, out.data(), static_cast<uint32_t>(out.size()));
                } catch (...) {
                }
            };
        return mv12::set_dispatch_probes(taken, std::move(handed));
    } catch (...) {
        return 0;
    }
}
void mv12_framegen_caps(SqvfrFramegenCaps* out) {
    if (!out) return;
    mv12::FramegenCaps c;
    try {
        c = mv12::framegen_caps();
    } catch (...) {
    }
    SqvfrFramegenCaps o{};
    o.size = sizeof(o);
    o.vectors = c.vectors ? 1 : 0;
    o.depth = c.depth ? 1 : 0;
    o.focusVectors = c.focusVectors ? 1 : 0;
    sqvfr::write_sized(out, o);
}
int32_t mv12_framegen_live_eyes() {
    return mv12::framegen_takes_live_eyes() ? 1 : 0;
}
const SqvfrD3D12MultiView* host_d3d12_multiview() {
    static const SqvfrD3D12MultiView table = {sizeof(SqvfrD3D12MultiView),
                                              mv12_early,
                                              mv12_session,
                                              mv12_frame,
                                              mv12_debug_image,
                                              mv12_count,
                                              mv12_debug_frame,
                                              mv12_debug_serial,
                                              mv12_focus_source,
                                              mv12_focus_hand_back,
                                              mv12_focus_copy,
                                              mv12_focus_aa,
                                              mv12_set_focus_upscaler,
                                              mv12_list_state,
                                              mv12_focus_aa_after_upscaler,
                                              mv12_framegen_view,
                                              mv12_framegen_caps,
                                              mv12_set_eye_region,
                                              mv12_drawn_eye_region,
                                              mv12_set_live_constants,
                                              mv12_list_eye_region,
                                              mv12_focus_upscale_wait,
                                              mv12_focus_aa_restart,
                                              mv12_live_upscaler_scope,
                                              mv12_focus_size_next,
                                              mv12_set_dispatch_probes,
                                              mv12_framegen_live_eyes};
    return &table;
}

int32_t host_texture_widened(void* texture, SqvfrTextureWidened* out) {
    simqvfr::widen::Widened w;
    if (!out || !simqvfr::widen::widened(texture, w))
        return 0;
    sqvfr::write_sized(out, SqvfrTextureWidened{sizeof(SqvfrTextureWidened), w.askedWidth, w.askedHeight, w.width,
                                                w.height, w.format, w.samples});
    return 1;
}

// Two regions of the game's textures compared (compare_regions.h); nothing thrown crosses the table.
int32_t host_compare_regions(void* context, void* textureA, const int32_t rectA[4], void* textureB, const int32_t rectB[4],
                             const char* tag) {
    try {
        return compare_regions(context, textureA, rectA, textureB, rectB, tag);
    } catch (...) {
        return 0;
    }
}

int32_t host_compare_result(void* context, const char* tag, SqvfrCompareResult* out) {
    try {
        return compare_result(context, tag, out);
    } catch (...) {
        return 0;
    }
}
int32_t host_save_region(void* context, void* texture, const int32_t rect[4], const char* tag) {
    try {
        return save_region(context, texture, rect, tag);
    } catch (...) {
        return 0;
    }
}

// The focus mask's mesh (quad/focus_mask.h: the compositor's own shape and margin) for a mod drawing it
// (SqvfrHost::focus_mask_mesh). What the mod hands over is clamped as the core's own path does (focus_area_from: the
// radius 0..1, an outline's radius 0) and a non-finite value is nothing to mask. The last few input sets' meshes are
// kept (a mod's count-then-fill asks build one mesh), their share made only when asked for; a set not among them logs
// one line (kMeshLines a process), formatted and written outside the lock. Nothing thrown crosses the table.
namespace focus_mask_cache {

constexpr size_t kSlots = 8;
constexpr int kMeshLines = 32;
struct Key {
    std::string mod;
    FocusArea area;
    unsigned margin = 0;
    uint32_t width = 0, height = 0;
    bool operator==(const Key& o) const {
        return mod == o.mod && area == o.area && margin == o.margin && width == o.width && height == o.height;
    }
};
struct Slot {
    bool used = false;
    Key key;
    std::shared_ptr<const std::vector<float>> mesh;
    bool shareMade = false;
    double share = 0;
};
std::mutex mutex;
Slot slots[kSlots];
size_t next = 0;
int lines = 0;

// The area as the core would compose it, or false for one with a non-finite value (nothing to mask).
bool sanitize(const SqvfrFocusArea* in, uint32_t width, uint32_t height, FocusArea& a) {
    const SqvfrFocusArea c = sqvfr::read_sized(in);
    const auto finite = [](float v) { return std::isfinite(v); };
    a = FocusArea();
    a.points = std::clamp(c.points, 0, kFocusPointsMax);
    for (int i = 0; i < 2 * a.points; ++i) {
        if (!finite(c.point[i]))
            return false;
        a.point[i] = std::clamp(c.point[i], 0.0f, 1.0f);  // shares of the box
    }
    if (!finite(c.radius))
        return false;
    a.radius = a.outline() ? 0.0f : std::clamp(c.radius, 0.0f, 1.0f);
    a.aspect = static_cast<float>(width) / static_cast<float>(height);  // square texels
    if (in->size >= offsetof(SqvfrFocusArea, visible) + sizeof(c.visible)) {
        for (int i = 0; i < 4; ++i) {
            if (!finite(c.visible[i]))
                return false;
            a.visible[i] = std::clamp(c.visible[i], 0.0f, 1.0f);
        }
        if (!(a.visible[2] > a.visible[0]) || !(a.visible[3] > a.visible[1]))
            return false;  // a box shown nowhere: nothing it could follow
    }  // (an older struct without `visible`: the whole box shown, FocusArea's default)
    return true;
}

}  // namespace focus_mask_cache

static int32_t host_focus_mask_mesh(const SqvfrHost* host, const SqvfrFocusArea* area, int32_t marginTexels,
                                    uint32_t width, uint32_t height, float* out, uint32_t capacity, double* shareSaved) {
    namespace fc = focus_mask_cache;
    try {
        if (shareSaved)
            *shareSaved = 0;
        if (!area || area->size < sizeof(uint32_t) || !width || !height)
            return 0;
        fc::Key key;
        key.mod = host && host->modId ? host->modId : "";
        key.margin = static_cast<unsigned>(std::clamp(marginTexels, 0, 4096));
        key.width = width;
        key.height = height;
        if (!fc::sanitize(area, width, height, key.area))
            return 0;
        std::shared_ptr<const std::vector<float>> mesh;
        double share = 0;
        bool known = false, shareKnown = false;
        {
            std::lock_guard<std::mutex> guard(fc::mutex);
            for (fc::Slot& s : fc::slots)
                if (s.used && s.key == key) {
                    known = true;
                    mesh = s.mesh;
                    shareKnown = s.shareMade;
                    share = s.share;
                    break;
                }
        }
        if (!known)
            mesh = std::make_shared<const std::vector<float>>(
                focus_mask_mesh(key.area, focus_mask_margin(key.margin, width, height)));
        const auto vertices = static_cast<int32_t>(mesh->size() / 2);
        const bool wantShare = shareSaved || !known;  // (the log line of a new set says it too)
        if (wantShare && !shareKnown) {
            share = vertices ? focus_mask_share(key.area, width, height, key.margin) : 0.0;
            shareKnown = true;
        }
        if (shareSaved)
            *shareSaved = share;
        if (out && vertices && capacity >= mesh->size())
            std::memcpy(out, mesh->data(), mesh->size() * sizeof(float));
        int line = 0;
        {
            std::lock_guard<std::mutex> guard(fc::mutex);
            fc::Slot* slot = nullptr;
            for (fc::Slot& s : fc::slots)
                if (s.used && s.key == key)
                    slot = &s;
            if (!slot) {
                slot = &fc::slots[fc::next];
                fc::next = (fc::next + 1) % fc::kSlots;
                slot->used = true;
                slot->key = key;
                slot->mesh = mesh;
                slot->shareMade = false;
                if (fc::lines <= fc::kMeshLines)
                    line = ++fc::lines;
            }
            if (shareKnown) {
                slot->shareMade = true;
                slot->share = share;
            }
        }
        if (line) {  // (formatted and written outside the lock)
            const char* id = key.mod.empty() ? "a mod" : key.mod.c_str();
            if (line > fc::kMeshLines) {
                logf("focus mask mesh (%s): further new asks not logged (%d said)", id, fc::kMeshLines);
            } else {
                const FocusArea& a = key.area;
                char shape[64];
                if (a.outline())
                    std::snprintf(shape, sizeof(shape), "an outline of %d points", a.points);
                else if (a.radius > 0)
                    std::snprintf(shape, sizeof(shape), "a box rounded %.0f%%", a.radius * 100);
                else
                    std::snprintf(shape, sizeof(shape), "the plain box");
                logf("focus mask mesh (%s): asked for %s%s, margin %u texels, a %ux%u focus view: %d vertices (%d "
                     "triangles), %.1f%% of its texels saved%s",
                     id, shape, a.clipped() ? " shown only in part (the runtime's focus region)" : "", key.margin, width,
                     height, vertices, vertices / 3, 100.0 * share, vertices ? "" : " (nothing to mask)");
            }
        }
        return vertices;
    } catch (...) {
        return 0;
    }
}

// The vector helper (engine/vectors_service.h, SqvfrHost::vectors_make). [experiment] vectors_service_log=1 (the
// launch's ini, else the mods' ini) adds a line every 90 calls per view and purpose. Nothing thrown crosses the table.
static int32_t host_vectors_make(const SqvfrHost* host, void* context, const SqvfrVectorsView* in,
                                 SqvfrVectorsOut* out) {
    static const bool verbose = [] {
        const wchar_t* ini = host_ini_path();
        const bool on = GetPrivateProfileIntW(L"experiment", L"vectors_service_log", 0,
                                              ini && *ini ? ini : mods_ini().c_str()) != 0;
        simqvfr::vectors::set_verbose(on);
        return on;
    }();
    (void)verbose;
    try {
        return simqvfr::vectors::make(host && host->modId ? host->modId : "", context, in, out);
    } catch (...) {
        return 0;
    }
}

// The upscaler service (engine/upscale_service.h, SqvfrHost::upscale_*). [experiment] upscale_service_log=1 (the
// launch's ini, else the mods' ini) adds a line every 90 evaluations per view. Nothing thrown crosses the table.
static const char* host_mod_id(const SqvfrHost* host) {
    return host && host->modId ? host->modId : "";
}
static int32_t host_upscale_start(const SqvfrHost* host, void* device, const SqvfrUpscaleStart* start) {
    static const bool verbose = [] {
        const wchar_t* ini = host_ini_path();
        const bool on = GetPrivateProfileIntW(L"experiment", L"upscale_service_log", 0,
                                              ini && *ini ? ini : mods_ini().c_str()) != 0;
        simqvfr::upscale::set_verbose(on);
        return on;
    }();
    (void)verbose;
    try {
        // The game's mod.json should declare the service ("features": {"upscaler": true}): only then does the launcher
        // show its DLSS card and start the game's first settings copy with DLSS off. Said once a process.
        static std::atomic<bool> said{false};
        const char* gameId = host && host->gameId ? host->gameId : "";
        const games::GameInfo* game = *gameId ? games::game_by_id(gameId) : nullptr;
        if (game && !game->features.upscalerService && !game->features.sideLoadedDlss && !said.exchange(true))
            logf(
                "upscale: %s: the game %s's mod.json doesn't declare \"features\": {\"upscaler\": true}: the "
                "launcher shows no DLSS card for it and its first settings copy keeps DLSS as another game left it "
                "(declare the key)",
                host_mod_id(host), gameId);
        return simqvfr::upscale::start(host_mod_id(host), host_ini_path(), device, start);
    } catch (...) {
        return 0;
    }
}
static int32_t host_upscale_state(const SqvfrHost*, SqvfrUpscaleState* state) {
    return simqvfr::upscale::state(state);
}
static int32_t host_upscale_jitter(const SqvfrHost*, SqvfrUpscaleJitter* jitter) {
    return simqvfr::upscale::jitter(jitter);
}
static int32_t host_upscale_evaluate(const SqvfrHost* host, void* context, const SqvfrUpscaleView* view) {
    return simqvfr::upscale::evaluate(host_mod_id(host), context, view);
}
static void host_upscale_stop(const SqvfrHost* host, void* context) {
    simqvfr::upscale::stop(host_mod_id(host), context);
}

const SqvfrHost& host_table() {
    static const SqvfrHost host = [] {
        SqvfrHost h = {};
        h.size = sizeof(SqvfrHost);
        h.abi = SQVFR_ABI_VERSION;
        h.flags = kDevBuild ? SQVFR_HOST_DEV_BUILD : 0u;
        h.gameId = "";  // PluginAdapter::load names the game in its own copy
        h.log = host_log;
        h.ini_path = host_ini_path;
        h.captures_dir = host_captures_dir;
        h.log_debug_on = host_log_debug_on;
        h.log_dir = host_log_dir;
        h.d3d11_hooks_install = host_d3d11_hooks_install;
        h.d3d11_hooks_rescan = host_d3d11_hooks_rescan;
        h.d3d11_hooks_uninstall = host_d3d11_hooks_uninstall;
        h.d3d11_hooks_installed = host_d3d11_hooks_installed;
        h.d3d11_hooks_bypass = host_d3d11_hooks_bypass;
        h.multi_view_shaders_install = host_mvs_install;
        h.multi_view_shaders_device = host_mvs_device;
        h.multi_view_shaders_option = host_mvs_option;
        h.multi_view_shaders_frame_end = host_mvs_frame_end;
        h.multi_view_shaders_backend = host_mvs_backend;
        h.nvapi_query = host_nvapi_query;
        h.nvapi_set_two_views = host_nvapi_set_two_views;
        h.nvapi_status_name = host_nvapi_status_name;
        h.hang_watch_on_fire = host_hang_watch_on_fire;
        h.eye_off = host_eye_off;
        h.modId = "";  // PluginAdapter::load names the mod in its own copy
        h.mod_setting = host_mod_setting;
        h.multi_view_shaders_count = host_mvs_count;
        h.core_dir = host_core_dir;
        h.d3d11_hooks_retarget = host_d3d11_hooks_retarget;
        h.gpu_load_latest = host_gpu_load_latest;
        h.view_rect = host_view_rect;
        h.extension = host_extension;
        h.qvfr_off = host_qvfr_off;
        h.fixation_create = host_fixation_create;
        h.fixation_destroy = host_fixation_destroy;
        h.fixation_request = host_fixation_request;
        h.fixation_frame_end = host_fixation_frame_end;
        h.fixation_metres = host_fixation_metres;
        h.qvfr_off_test = host_qvfr_off_test;
        h.framegen_wanted = host_framegen_wanted;
        h.multi_view_shaders_slots = host_mvs_slots;
        h.view_rect_in_image = host_view_rect_in_image;
        h.compare_regions = host_compare_regions;
        h.compare_result = host_compare_result;
        h.save_region = host_save_region;
        h.texture_widen = host_texture_widen;
        h.texture_widened = host_texture_widened;
        h.focus_mask_mesh = host_focus_mask_mesh;
        h.vectors_make = host_vectors_make;
        h.upscale_start = host_upscale_start;
        h.upscale_state = host_upscale_state;
        h.upscale_jitter = host_upscale_jitter;
        h.upscale_evaluate = host_upscale_evaluate;
        h.upscale_stop = host_upscale_stop;
        h.d3d12_multiview = host_d3d12_multiview;
        return h;
    }();
    return host;
}

}  // namespace simqvfr::mod_api
