// The core's services inside a first-party game mod's own DLL (SIM_QVFR_<GAME>_AS_MOD): the same functions the game's
// code calls when it is built into sim-qvfr.dll, each forwarded to the host table (mod_api.h SqvfrHost) the core
// passed to the mod's entry. So the game's sources stay as they are, and every piece of process-wide state (the log, the
// D3D11 hooks, the multi-view shaders, Aftermath, the hang watch, the layer's switches) stays the core's one copy.
// Compiled into mod DLLs only, never into the core.
#include <windows.h>
#include <d3d11.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#include "../engine/code_patch.h"
#include "../engine/context_hooks.h"
#include "../engine/framegen_wanted.h"
#include "../engine/nvapi_stereo.h"
#include "../games/identity_adapter.h"
#include "../games/game_notice.h"
#include "../games/qvfr_off.h"
#include "../engine/multi_view_shaders.h"
#include "../log.h"
#include "../probe/aftermath.h"
#include "../probe/d3d11_capture.h"
#include "../probe/frame_parts.h"
#include "../probe/gpu_load.h"
#include "../probe/hang_watch.h"
#include "../probe/pass_census.h"
#include "../probe/probe.h"
#include "../quad/car_lighting.h"
#include "../quad/eye_off.h"
#include "../quad/showcase.h"
#include "core_shim.h"
#include "mod_ext.h"

namespace {

const SqvfrHost* host = nullptr;

// The host's entry `field`, or null when the core's table doesn't reach it.
template <class Fn> Fn entry(Fn SqvfrHost::* field) {
    if (!host)
        return nullptr;
    const auto offset =
        static_cast<std::size_t>(reinterpret_cast<const char*>(&(host->*field)) - reinterpret_cast<const char*>(host));
    return offset + sizeof(Fn) <= host->size ? host->*field : nullptr;
}

// A first-party extension of the core's (mod_ext.h), asked for once, when first used; null when the core has none (an
// older core, or this mod taken for a community one): the shim's services then answer as unavailable.
template <class T> const T* find_extension(const char* name, uint32_t version) {
    auto fn = entry(&SqvfrHost::extension);
    const auto* t = fn ? static_cast<const T*>(fn(host, name, version)) : nullptr;
    return t && t->size >= sizeof(T) ? t : nullptr;
}
#define SQVFR_EXTENSION(fn, T, name)                                                \
    const T* fn() {                                                                 \
        static const T* t = find_extension<T>(name, name##_VERSION);                \
        return t;                                                                   \
    }
SQVFR_EXTENSION(game_code, SqvfrExtGameCode, SQVFR_EXT_GAME_CODE)
SQVFR_EXTENSION(aftermath_ext, SqvfrExtAftermath, SQVFR_EXT_AFTERMATH)
SQVFR_EXTENSION(pass_census_ext, SqvfrExtPassCensus, SQVFR_EXT_PASS_CENSUS)
SQVFR_EXTENSION(diagnostics_ext, SqvfrExtDiagnostics, SQVFR_EXT_DIAGNOSTICS)
SQVFR_EXTENSION(switches_ext, SqvfrExtSwitches, SQVFR_EXT_SWITCHES)
SQVFR_EXTENSION(counters_ext, SqvfrExtMultiViewCounters, SQVFR_EXT_MULTI_VIEW_COUNTERS)
SQVFR_EXTENSION(nvapi_shaders_ext, SqvfrExtNvapiShaders, SQVFR_EXT_NVAPI_SHADERS)
SQVFR_EXTENSION(notice_ext, SqvfrExtNotice, SQVFR_EXT_NOTICE)
SQVFR_EXTENSION(screen_marks_ext, SqvfrExtScreenMarks, SQVFR_EXT_SCREEN_MARKS)
#undef SQVFR_EXTENSION
// `table()->field(...)`, or `fallback` without the extension.
#define SQVFR_EXT(table, field, fallback, ...) (table() ? table()->field(__VA_ARGS__) : (fallback))
#define SQVFR_EXT_DO(table, field, ...) \
    do {                                \
        if (table())                    \
            table()->field(__VA_ARGS__); \
    } while (0)
#define SQVFR_CODE(field, fallback, ...) SQVFR_EXT(game_code, field, fallback, __VA_ARGS__)

#define SQVFR_CALL(field, fallback, ...) \
    (entry(&SqvfrHost::field) ? entry(&SqvfrHost::field)(__VA_ARGS__) : (fallback))
#define SQVFR_DO(field, ...)                       \
    do {                                           \
        if (auto fn_ = entry(&SqvfrHost::field))   \
            fn_(__VA_ARGS__);                      \
    } while (0)

}  // namespace

namespace sqvfr_shim {

namespace {

// Whether `h`'s table reaches `field` (the header's own fields are read only so far).
template <class T> bool reaches(const SqvfrHost* h, T SqvfrHost::* field) {
    const auto offset =
        static_cast<std::size_t>(reinterpret_cast<const char*>(&(h->*field)) - reinterpret_cast<const char*>(h));
    return offset + sizeof(T) <= h->size;
}

// The log's name for this mod: its folder id, else its game's.
const char* mod_name(const SqvfrHost* h) {
    if (reaches(h, &SqvfrHost::modId) && h->modId && *h->modId)
        return h->modId;
    if (reaches(h, &SqvfrHost::gameId) && h->gameId && *h->gameId)
        return h->gameId;
    return "game mod";
}

}  // namespace

bool bind(const SqvfrHost* h) {
    if (!h || h->abi != SQVFR_ABI_VERSION)
        return false;
    char line[256];
    if (h->size < kOldestHostSize) {  // a pre-2.0.0 core: older than any first-party mod's minSimQvfr
        if (reaches(h, &SqvfrHost::log) && h->log) {
            std::snprintf(line, sizeof line,
                          "%s: this core's host table is %u bytes, shorter than Sim-QVFR 2.0.0's %u: the mod refuses "
                          "this core",
                          mod_name(h), h->size, static_cast<unsigned>(kOldestHostSize));
            h->log(SQVFR_LOG_INFO, line);
        }
        return false;
    }
    host = h;
    if (h->size < sizeof(SqvfrHost)) {  // an older core than the mod's: entry() answers each newer service's default
        std::snprintf(line, sizeof line,
                      "%s: this core's host table is %u bytes, the mod was built for %u: entries beyond it answer "
                      "their defaults",
                      mod_name(h), h->size, static_cast<unsigned>(sizeof(SqvfrHost)));
        simqvfr::log_line(line);
    }
    return true;
}

const SqvfrHost* bound_host() { return host; }

}  // namespace sqvfr_shim

// ---- engine/framegen_wanted.h: the core's answer for the launch ----

namespace simqvfr {

// Without the entry (every table bind takes reaches it; only a null one): false, as sqvfr::framegen_wanted (mod.hpp).
bool framegen_wanted(const wchar_t*) { return SQVFR_CALL(framegen_wanted, 0) != 0; }

}  // namespace simqvfr

// ---- log.h ----

namespace simqvfr {

void log_line(const char* message) { SQVFR_DO(log, SQVFR_LOG_INFO, message); }

void logf(const char* format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    log_line(text);
}

bool log_debug() { return SQVFR_CALL(log_debug_on, 0) != 0; }

void logd(const char* format, ...) {
    if (!log_debug())
        return;
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    SQVFR_DO(log, SQVFR_LOG_DEBUG, text);
}

}  // namespace simqvfr

// ---- games/qvfr_off.h: "Sim-QVFR is off", the core's one notice ----

namespace simqvfr::games {

bool qvfr_off(QvfrOffReason reason, const char* detail) {
    return SQVFR_CALL(qvfr_off, 0, host, static_cast<int32_t>(reason), detail) != 0;
}

// (The core reads the switch, from the launch's ini, when first asked: a mod's early start comes before the layer's.)
void qvfr_off_test_load(const wchar_t*) {}

bool qvfr_off_test_start() { return SQVFR_CALL(qvfr_off_test, 0, SQVFR_QVFR_OFF_TEST_START) != 0; }

bool qvfr_off_test_due() { return SQVFR_CALL(qvfr_off_test, 0, SQVFR_QVFR_OFF_TEST_RUNNING) != 0; }

int qvfr_off_test_value() { return SQVFR_CALL(qvfr_off_test, 0, SQVFR_QVFR_OFF_TEST_VALUE); }

// (a mod's test label goes as a game notice: the ABI's own, no service of its own)
void test_label_set(const char* title, const char* line) { game_notice(title, line, 4000); }

}  // namespace simqvfr::games

namespace simqvfr {

std::wstring log_directory() {
    const wchar_t* dir = SQVFR_CALL(log_dir, static_cast<const wchar_t*>(nullptr));
    return dir ? dir : L"";
}

std::wstring captures_directory() {
    const wchar_t* dir = SQVFR_CALL(captures_dir, static_cast<const wchar_t*>(nullptr));
    return dir ? dir : L"";
}

std::wstring core_directory() {
    const wchar_t* dir = SQVFR_CALL(core_dir, static_cast<const wchar_t*>(nullptr));
    return dir ? dir : L"";
}

void frame_part_add(FramePart part, uint64_t ticks) {
    SQVFR_EXT_DO(diagnostics_ext, frame_part_add, static_cast<int32_t>(part), ticks);
}

uint64_t d3d11_capture_armed() { return SQVFR_EXT(diagnostics_ext, d3d11_capture_armed, uint64_t{0}); }

// ---- engine/context_hooks.h: the mod's observers behind the host's C ones ----

namespace context_hooks {

namespace {

Observers modObservers;

void c_targets(void* c, uint32_t n, void* const* rtvs, void* dsv) {
    modObservers.targets(static_cast<ID3D11DeviceContext*>(c), n, reinterpret_cast<ID3D11RenderTargetView* const*>(rtvs),
                         static_cast<ID3D11DepthStencilView*>(dsv));
}
void c_draw(void* c, int32_t e, uint32_t count, uint32_t instances) {
    modObservers.draw(static_cast<ID3D11DeviceContext*>(c), static_cast<Entry>(e), count, instances);
}
void c_execute(void* c, void* list) {
    modObservers.execute(static_cast<ID3D11DeviceContext*>(c), static_cast<ID3D11CommandList*>(list));
}
int32_t c_draw_replace(void* c, int32_t e, const SqvfrDrawCall* call) {
    DrawCall d;
    d.count = call->count;
    d.instances = call->instances;
    d.start = call->start;
    d.startInstance = call->startInstance;
    d.baseVertex = call->baseVertex;
    return modObservers.draw_replace(static_cast<ID3D11DeviceContext*>(c), static_cast<Entry>(e), d) ? 1 : 0;
}
void c_draw_after(void* c, int32_t e, uint32_t count, uint32_t instances, uint32_t start) {
    modObservers.draw_after(static_cast<ID3D11DeviceContext*>(c), static_cast<Entry>(e), count, instances, start);
}
int32_t c_viewports(void* c, uint32_t n, const void* in, void* out) {
    return modObservers.viewports(static_cast<ID3D11DeviceContext*>(c), n, static_cast<const D3D11_VIEWPORT*>(in),
                                  static_cast<D3D11_VIEWPORT*>(out))
               ? 1
               : 0;
}
int32_t c_scissors(void* c, uint32_t n, const void* in, void* out) {
    return modObservers.scissors(static_cast<ID3D11DeviceContext*>(c), n, static_cast<const D3D11_RECT*>(in),
                                 static_cast<D3D11_RECT*>(out))
               ? 1
               : 0;
}
int32_t c_constant_buffers(void* c, int32_t pixel, uint32_t start, uint32_t n, void* const* in, void** out) {
    return modObservers.constant_buffers(static_cast<ID3D11DeviceContext*>(c), pixel != 0, start, n,
                                         reinterpret_cast<ID3D11Buffer* const*>(in), reinterpret_cast<ID3D11Buffer**>(out))
               ? 1
               : 0;
}
void c_unmap(void* c, void* r, uint32_t sub) {
    modObservers.unmap(static_cast<ID3D11DeviceContext*>(c), static_cast<ID3D11Resource*>(r), sub);
}
void c_resolve(void* c, void* dst, uint32_t dstSub, void* src, uint32_t srcSub, uint32_t f) {
    modObservers.resolve(static_cast<ID3D11DeviceContext*>(c), static_cast<ID3D11Resource*>(dst), dstSub,
                         static_cast<ID3D11Resource*>(src), srcSub, static_cast<DXGI_FORMAT>(f));
}
void c_resolved(void* c, void* dst, uint32_t dstSub, void* src, uint32_t srcSub, uint32_t f) {
    modObservers.resolved(static_cast<ID3D11DeviceContext*>(c), static_cast<ID3D11Resource*>(dst), dstSub,
                          static_cast<ID3D11Resource*>(src), srcSub, static_cast<DXGI_FORMAT>(f));
}
void c_other_targets(void* c, uint32_t n, void* const* rtvs, void* dsv) {
    modObservers.other_targets(static_cast<ID3D11DeviceContext*>(c), n,
                               reinterpret_cast<ID3D11RenderTargetView* const*>(rtvs),
                               static_cast<ID3D11DepthStencilView*>(dsv));
}
void c_map_before(void* c, void* r, uint32_t sub, uint32_t type) {
    modObservers.map_before(static_cast<ID3D11DeviceContext*>(c), static_cast<ID3D11Resource*>(r), sub,
                            static_cast<D3D11_MAP>(type));
}
void c_map(void* c, void* r, uint32_t sub, uint32_t type, const void* mapped) {
    modObservers.map(static_cast<ID3D11DeviceContext*>(c), static_cast<ID3D11Resource*>(r), sub, static_cast<D3D11_MAP>(type),
                     *static_cast<const D3D11_MAPPED_SUBRESOURCE*>(mapped));
}
void c_update(void* c, void* r, uint32_t sub, const void* box, const void* data, uint32_t row, uint32_t depth) {
    modObservers.update(static_cast<ID3D11DeviceContext*>(c), static_cast<ID3D11Resource*>(r), sub,
                        static_cast<const D3D11_BOX*>(box), data, row, depth);
}
void c_dispatch(void* c, uint32_t x, uint32_t y, uint32_t z) {
    modObservers.dispatch(static_cast<ID3D11DeviceContext*>(c), x, y, z);
}
int32_t c_dispatch_replace(void* c, uint32_t x, uint32_t y, uint32_t z) {
    return modObservers.dispatch_replace(static_cast<ID3D11DeviceContext*>(c), x, y, z) ? 1 : 0;
}
void c_dispatch_after(void* c) { modObservers.dispatch_after(static_cast<ID3D11DeviceContext*>(c)); }
void c_draw_call_after(void* c, const SqvfrDrawCall* call) {
    SqvfrDrawCall s = {};  // (as far as the core's own size reaches: an older core's has no entry or indirect)
    std::memcpy(&s, call, call->size < sizeof s ? call->size : sizeof s);
    DrawCall d;
    d.count = s.count;
    d.instances = s.instances;
    d.start = s.start;
    d.startInstance = s.startInstance;
    d.baseVertex = s.baseVertex;
    d.entry = static_cast<Entry>(s.entry);
    d.indirect = static_cast<ID3D11Buffer*>(s.indirect);
    d.indirectOffset = s.indirectOffset;
    modObservers.draw_call_after(static_cast<ID3D11DeviceContext*>(c), d);
}
void c_clear_target(void* c, void* rtv, const float color[4]) {
    modObservers.clear_target(static_cast<ID3D11DeviceContext*>(c), static_cast<ID3D11RenderTargetView*>(rtv), color);
}
void c_clear_depth(void* c, void* dsv, uint32_t flags, float depth, uint32_t stencil) {
    modObservers.clear_depth(static_cast<ID3D11DeviceContext*>(c), static_cast<ID3D11DepthStencilView*>(dsv), flags, depth,
                             static_cast<UINT8>(stencil));
}
void c_bind(void* c, int32_t e, uint32_t start, uint32_t count, void* const* items, const uint32_t* first,
            const uint32_t* num) {
    modObservers.bind(static_cast<ID3D11DeviceContext*>(c), static_cast<Entry>(e), start, count, items,
                      reinterpret_cast<const UINT*>(first), reinterpret_cast<const UINT*>(num));
}

CopyCall copy_of(const SqvfrCopyCall* call) {
    SqvfrCopyCall s = {};  // (as far as the core's own size reaches)
    std::memcpy(&s, call, call->size < sizeof s ? call->size : sizeof s);
    CopyCall cc;
    cc.entry = static_cast<Entry>(s.entry);
    cc.dst = static_cast<ID3D11Resource*>(s.dst);
    cc.dstSub = s.dstSub;
    cc.dstX = s.dstX;
    cc.dstY = s.dstY;
    cc.dstZ = s.dstZ;
    cc.src = static_cast<ID3D11Resource*>(s.src);
    cc.srcSub = s.srcSub;
    cc.box = static_cast<const D3D11_BOX*>(s.box);
    cc.flags = s.flags;
    return cc;
}
int32_t c_copy(void* c, const SqvfrCopyCall* call) {
    return modObservers.copy(static_cast<ID3D11DeviceContext*>(c), copy_of(call)) ? 1 : 0;
}
void c_copy_after(void* c, const SqvfrCopyCall* call, int32_t replaced) {
    modObservers.copy_after(static_cast<ID3D11DeviceContext*>(c), copy_of(call), replaced != 0);
}
int32_t c_resolve_replace(void* c, void* dst, uint32_t dstSub, void* src, uint32_t srcSub, uint32_t f) {
    return modObservers.resolve_replace(static_cast<ID3D11DeviceContext*>(c), static_cast<ID3D11Resource*>(dst), dstSub,
                                        static_cast<ID3D11Resource*>(src), srcSub, static_cast<DXGI_FORMAT>(f))
               ? 1
               : 0;
}

}  // namespace

bool install(ID3D11DeviceContext* context, uint32_t wanted, const Observers& observers) {
    auto fn = entry(&SqvfrHost::d3d11_hooks_install);
    if (!fn)
        return false;
    modObservers = observers;
    SqvfrD3D11Observers o = {};
    o.size = sizeof o;
    o.targets = observers.targets ? c_targets : nullptr;
    o.draw = observers.draw ? c_draw : nullptr;
    o.execute = observers.execute ? c_execute : nullptr;
    o.draw_replace = observers.draw_replace ? c_draw_replace : nullptr;
    o.draw_after = observers.draw_after ? c_draw_after : nullptr;
    o.viewports = observers.viewports ? c_viewports : nullptr;
    o.scissors = observers.scissors ? c_scissors : nullptr;
    o.constant_buffers = observers.constant_buffers ? c_constant_buffers : nullptr;
    o.unmap = observers.unmap ? c_unmap : nullptr;
    o.resolve = observers.resolve ? c_resolve : nullptr;
    o.resolved = observers.resolved ? c_resolved : nullptr;
    o.other_targets = observers.other_targets ? c_other_targets : nullptr;
    o.map_before = observers.map_before ? c_map_before : nullptr;
    o.map = observers.map ? c_map : nullptr;
    o.update = observers.update ? c_update : nullptr;
    o.dispatch = observers.dispatch ? c_dispatch : nullptr;
    o.dispatch_replace = observers.dispatch_replace ? c_dispatch_replace : nullptr;
    o.dispatch_after = observers.dispatch_after ? c_dispatch_after : nullptr;
    o.draw_call_after = observers.draw_call_after ? c_draw_call_after : nullptr;
    o.clear_target = observers.clear_target ? c_clear_target : nullptr;
    o.clear_depth = observers.clear_depth ? c_clear_depth : nullptr;
    o.bind = observers.bind ? c_bind : nullptr;
    o.copy = observers.copy ? c_copy : nullptr;
    o.copy_after = observers.copy_after ? c_copy_after : nullptr;
    o.resolve_replace = observers.resolve_replace ? c_resolve_replace : nullptr;
    return fn(context, wanted, &o) != 0;
}
bool retarget(ID3D11DeviceContext* context) { return SQVFR_CALL(d3d11_hooks_retarget, 0, context) != 0; }
void rescan() { SQVFR_DO(d3d11_hooks_rescan); }
void uninstall() { SQVFR_DO(d3d11_hooks_uninstall); }
bool installed() { return SQVFR_CALL(d3d11_hooks_installed, 0) != 0; }
Stats stats() { return {}; }  // the core's own counts are in its log
Bypass::Bypass() { SQVFR_DO(d3d11_hooks_bypass, 1); }
Bypass::~Bypass() { SQVFR_DO(d3d11_hooks_bypass, 0); }

}  // namespace context_hooks

// ---- engine/nvapi_stereo.h ----

namespace nvapi {

Support query(ID3D11Device* device) {
    SqvfrNvapiSupport s = {};
    s.size = sizeof s;
    SQVFR_DO(nvapi_query, device, &s);
    Support out;
    out.loaded = s.loaded != 0;
    out.singlePassStereo = s.singlePassStereo != 0;
    out.xyzw = s.xyzw != 0;
    out.multiView = s.multiView != 0;
    out.status = s.status;
    return out;
}
int set_two_views(ID3D11DeviceContext* context, bool on, bool independentMasks, unsigned targetOffset) {
    return SQVFR_CALL(nvapi_set_two_views, -1, context, on ? 1 : 0, independentMasks ? 1 : 0, targetOffset);
}
const char* status_name(int status) { return SQVFR_CALL(nvapi_status_name, "unknown", status); }
int create_second_view_shader(ID3D11Device* device, const dxbc::SecondView& converted, ID3D11VertexShader** shader) {
    return SQVFR_EXT(nvapi_shaders_ext, create_second_view_shader, -1, device, converted.bytecode.data(),
                     converted.bytecode.size(), converted.rightRegister, converted.hasMask ? 1 : 0, converted.maskRegister,
                     reinterpret_cast<void**>(shader));
}

}  // namespace nvapi

// ---- probe/aftermath.h, probe/hang_watch.h ----

namespace aftermath {

bool built() { return SQVFR_EXT(aftermath_ext, built, 0) != 0; }
bool enable_dumps() { return SQVFR_EXT(aftermath_ext, enable_dumps, 0) != 0; }
bool attach(ID3D11Device* device, ID3D11DeviceContext* context, bool shaderErrors) {
    return SQVFR_EXT(aftermath_ext, attach, 0, device, context, shaderErrors ? 1 : 0) != 0;
}
void mark(uint64_t code) { SQVFR_EXT_DO(aftermath_ext, mark, code); }
bool marking() { return SQVFR_EXT(aftermath_ext, marking, 0) != 0; }
void set_marker_names(void (*name)(uint64_t code, char* out, unsigned size)) {
    SQVFR_EXT_DO(aftermath_ext, set_marker_names, name);
}
void after_removal(unsigned waitMs) { SQVFR_EXT_DO(aftermath_ext, after_removal, waitMs); }
void detach() { SQVFR_EXT_DO(aftermath_ext, detach); }

}  // namespace aftermath

void hang_watch_on_fire(void (*fn)()) { SQVFR_DO(hang_watch_on_fire, fn); }

GpuLoad gpu_load_latest() {
    SqvfrGpuLoad c = {};
    c.size = sizeof c;
    GpuLoad g;
    if (SQVFR_CALL(gpu_load_latest, 0, &c) != 0) {
        g.valid = c.valid != 0;
        g.busy = c.busy;
        g.game = c.game;
    }
    return g;
}

// ---- The layer's switches (quad/showcase.h, eye_off.h, car_lighting.h): the core's copy, read through the host ----

bool stock_wanted() { return SQVFR_EXT(switches_ext, stock_wanted, 0) != 0; }
void set_stock_active(bool on) { SQVFR_EXT_DO(switches_ext, set_stock_active, on ? 1 : 0); }
void note_scene_frame() { SQVFR_EXT_DO(switches_ext, note_scene_frame); }
int eye_off() { return SQVFR_CALL(eye_off, kEyeOffNone); }
uint64_t car_lighting_current_bits() {
    return SQVFR_EXT(switches_ext, car_lighting_bits, car_lighting_bits(CarLighting{}));
}

// ---- games/game_notice.h: a game's notice in the headset, the core's card (an older core: none) ----

namespace games {
void game_notice(const char* titleUtf8, const char* linesUtf8, uint32_t ms) {
    SQVFR_EXT_DO(notice_ext, show, titleUtf8, linesUtf8, ms);
}
}  // namespace games

// ---- games/identity_adapter.h: its one out-of-line method (adapters.cpp in the core; no local analysis in a mod) ----

namespace games {
void IdentityAdapter::instance_created(const wchar_t*, const wchar_t*) {}
// games/game.h: the game's known builds (the mod's own GameInfo; the core's list isn't in the mod).
bool supported_build(const GameInfo& game, const std::string& sha256) {
    for (std::size_t i = 0; i < game.buildCount; ++i)
        if (sha256 == game.builds[i])
            return true;
    return false;
}
}  // namespace games

}  // namespace simqvfr

// ---- engine/multi_view_shaders.h: the core's multi-view shader service ----

namespace simqvfr::mvs {

bool mvr_probe_install(const wchar_t* ini, bool attachTwins, bool nameShaders) {
    return SQVFR_CALL(multi_view_shaders_install, 0, ini, attachTwins ? 1 : 0, nameShaders ? 1 : 0) != 0;
}
void mvr_probe_device(ID3D11Device* device) { SQVFR_DO(multi_view_shaders_device, device); }
// The shader observer (the SCS games' DLSS probe: development builds, log only) isn't part of the host's service: a
// game mod's probe goes without the shaders' reflection, and says so.
void mvr_probe_shader_observer(MvrShaderObserver observer) {
    if (observer)
        simqvfr::log_line("multi-view shaders: no shader observer in a game mod (the probe goes without the shaders' reflection)");
}
void mvr_probe_position_twins(bool on) { SQVFR_DO(multi_view_shaders_option, SQVFR_MVS_POSITION_TWINS, on ? 1 : 0); }
void mvr_probe_own_pixel_loads(bool on) { SQVFR_DO(multi_view_shaders_option, SQVFR_MVS_OWN_PIXEL_LOADS, on ? 1 : 0); }
void mvr_probe_tint_rows(bool on) { SQVFR_DO(multi_view_shaders_option, SQVFR_MVS_TINT_ROWS, on ? 1 : 0); }
void mvr_probe_cb_rows(bool on) { SQVFR_DO(multi_view_shaders_option, SQVFR_MVS_CB_ROWS, on ? 1 : 0); }
// LMU's dash digits: the slot twins' screen mark twins. False: the core has no such service (an older one).
void mvr_probe_screen_mark_twins(bool on) { SQVFR_EXT_DO(screen_marks_ext, want_twins, on ? 1 : 0); }
bool mvr_probe_screen_mark_twins_available() { return screen_marks_ext() != nullptr; }
void mvr_probe_frame_end() { SQVFR_DO(multi_view_shaders_frame_end); }
namespace {
uint64_t mvs_count(int32_t what) { return SQVFR_CALL(multi_view_shaders_count, uint64_t{0}, what); }
}  // namespace
bool mvr_probe_usable() { return mvs_count(SQVFR_MVS_COUNT_USABLE) != 0; }
bool mvr_probe_instanced() { return mvs_count(SQVFR_MVS_COUNT_INSTANCED) != 0; }
uint64_t mvr_probe_instanced_layouts() { return mvs_count(SQVFR_MVS_COUNT_INSTANCED_LAYOUTS); }
bool mvr_probe_layouts_to_check() { return mvs_count(SQVFR_MVS_COUNT_LAYOUTS_TO_CHECK) != 0; }
uint64_t mvr_probe_layout_generation() { return mvs_count(SQVFR_MVS_COUNT_LAYOUT_GENERATION); }
uint64_t mvr_shader_generation() { return mvs_count(SQVFR_MVS_COUNT_SHADER_GENERATION); }
uint64_t mvr_pixel_shader_generation() { return mvs_count(SQVFR_MVS_COUNT_PIXEL_SHADER_GENERATION); }
namespace {
uint64_t mvc_count(int32_t what) { return SQVFR_EXT(counters_ext, count, uint64_t{0}, what); }
}  // namespace
uint64_t mvr_probe_yebis_copies() { return mvc_count(SQVFR_MVC_YEBIS_COPIES); }
uint64_t mvr_probe_final_blits() { return mvc_count(SQVFR_MVC_FINAL_BLITS); }
// A mod's copy of the stats: the counters a game mod logs (the rest stay the core's, in its own log lines).
MvrProbeStats mvr_probe_stats() {
    MvrProbeStats s;
    s.yebisCopies = mvc_count(SQVFR_MVC_YEBIS_COPIES);
    s.yebisComposites = mvc_count(SQVFR_MVC_YEBIS_COMPOSITES);
    s.finalBlits = mvc_count(SQVFR_MVC_FINAL_BLITS);
    return s;
}
const char* mvr_backend_name(MvrBackend backend) {
    switch (backend) {
        case MvrBackend::nvapi: return "NVIDIA's multi-view rendering";
        case MvrBackend::instanced: return "instancing (each draw twice, the vertex shader picking the viewport)";
        default: return "none";
    }
}
MvrBackend mvr_probe_backend() {
    switch (SQVFR_CALL(multi_view_shaders_backend, SQVFR_MVS_BACKEND_NONE)) {
        case SQVFR_MVS_BACKEND_NVAPI: return MvrBackend::nvapi;
        case SQVFR_MVS_BACKEND_INSTANCED: return MvrBackend::instanced;
        default: return MvrBackend::none;
    }
}

}  // namespace simqvfr::mvs

// ---- engine/code_patch.h (the core's: one copy of each patch and hook in the process) ----

namespace simqvfr {

std::uintptr_t module_base() { return SQVFR_CODE(module_base, 0); }
bool code_matches(std::uintptr_t rva, const std::uint8_t* anchor, std::size_t size) {
    return SQVFR_CODE(code_matches, 0, rva, anchor, size) != 0;
}
bool code_write(std::uintptr_t rva, const void* bytes, std::size_t size) {
    return SQVFR_CODE(code_write, 0, rva, bytes, size) != 0;
}
bool code_redirect(std::uintptr_t rva, const std::uint8_t* anchor, std::size_t size, const std::uint8_t* stub,
                   std::size_t stubSize) {
    return SQVFR_CODE(code_redirect, 0, rva, anchor, size, stub, stubSize) != 0;
}
std::uintptr_t vtable_slot(std::uintptr_t slotRva) { return SQVFR_CODE(vtable_slot, 0, slotRva); }
bool vtable_slot_replace(std::uintptr_t slotRva, std::uintptr_t expectedRva, const void* replacement) {
    return SQVFR_CODE(vtable_slot_replace, 0, slotRva, expectedRva, replacement) != 0;
}
bool readable(const void* address, std::size_t size) { return SQVFR_CODE(readable, 0, address, size) != 0; }
bool hook_function(void* target, void* detour, void** original) { return SQVFR_CODE(hook, 0, target, detour, original) != 0; }
bool unhook_function(void* target) { return SQVFR_CODE(unhook, 0, target) != 0; }
// MinHook's own "not initialized" when the core can't be reached.
constexpr int kHookUnreached = 2;
bool minhook_ready(const char*, const char*) { return game_code() != nullptr; }
int hook_create(void* target, void* detour, void** original) {
    return SQVFR_CODE(hook_create, kHookUnreached, target, detour, original);
}
int hook_enable(void* target) { return SQVFR_CODE(hook_enable, kHookUnreached, target); }
int hook_disable(void* target) { return SQVFR_CODE(hook_disable, kHookUnreached, target); }
int hook_remove(void* target) { return SQVFR_CODE(hook_remove, kHookUnreached, target); }
int hook_queue_enable(void* target) { return SQVFR_CODE(hook_queue_enable, kHookUnreached, target); }
int hook_apply_queued() { return SQVFR_CODE(hook_apply_queued, kHookUnreached); }
const char* hook_status_name(int status) { return SQVFR_CODE(hook_status_name, "MH_ERROR_NOT_INITIALIZED", status); }

}  // namespace simqvfr

// ---- probe/pass_census.h, probe/probe.h (the core's: one census and one probe table in the process) ----

namespace simqvfr {

bool pass_census_installed() { return SQVFR_EXT(pass_census_ext, installed, 0) != 0; }
void pass_census_barrier_after_next_dispatch() { SQVFR_EXT_DO(pass_census_ext, barrier_after_next_dispatch); }
void pass_census_set_view_columns(const int (&left)[4], const int (&width)[4]) {
    SQVFR_EXT_DO(pass_census_ext, set_view_columns, left, width);
}

}  // namespace simqvfr
