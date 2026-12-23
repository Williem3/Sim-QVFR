// Offline check of the game FSR watch (probe/game_fsr_watch.h, probe/game_fsr.cpp): fake ffx-api description chains
// read (unknown types tolerated, a looped chain cut), which dispatches are logged (the first ones, each change once,
// capped per second and per context), the told jitter line, ours told by return address, and the detours on stub
// exports of this program passing every argument and result through untouched. With AMD's SDK configured, the
// mirrored layouts are checked against AMD's headers.
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

#include "probe/game_fsr.h"
#include "probe/game_fsr_live.h"
#include "probe/game_fsr_watch.h"
#include "test_util.h"

#ifdef SIM_QVFR_FFX
#include <ffx_api.h>
#include <ffx_upscale.h>
#include <dx12/ffx_api_dx12.h>
namespace mirror = simqvfr::game_fsr;
static_assert(sizeof(mirror::Header) == sizeof(ffxApiHeader));
static_assert(sizeof(mirror::CreateUpscale) == sizeof(ffxCreateContextDescUpscale));
static_assert(offsetof(mirror::CreateUpscale, flags) == offsetof(ffxCreateContextDescUpscale, flags));
static_assert(offsetof(mirror::CreateUpscale, maxRenderSize) == offsetof(ffxCreateContextDescUpscale, maxRenderSize));
static_assert(offsetof(mirror::CreateUpscale, maxUpscaleSize) == offsetof(ffxCreateContextDescUpscale, maxUpscaleSize));
static_assert(offsetof(mirror::CreateUpscale, fpMessage) == offsetof(ffxCreateContextDescUpscale, fpMessage));
static_assert(sizeof(mirror::CreateUpscaleVersion) == sizeof(ffxCreateContextDescUpscaleVersion));
static_assert(sizeof(mirror::CreateBackendDx12) == sizeof(ffxCreateBackendDX12Desc));
static_assert(sizeof(mirror::OverrideVersion) == sizeof(ffxOverrideVersion));
static_assert(sizeof(mirror::QueryProviderVersion) == sizeof(ffxQueryGetProviderVersion));
static_assert(offsetof(mirror::QueryProviderVersion, versionName) == offsetof(ffxQueryGetProviderVersion, versionName));
static_assert(sizeof(mirror::Resource) == sizeof(FfxApiResource));
static_assert(offsetof(mirror::Resource, state) == offsetof(FfxApiResource, state));
static_assert(sizeof(mirror::DispatchUpscale) == sizeof(ffxDispatchDescUpscale));
#define SAME_OFFSET(field) \
    static_assert(offsetof(mirror::DispatchUpscale, field) == offsetof(ffxDispatchDescUpscale, field))
SAME_OFFSET(commandList);
SAME_OFFSET(color);
SAME_OFFSET(output);
SAME_OFFSET(jitterOffset);
SAME_OFFSET(motionVectorScale);
SAME_OFFSET(renderSize);
SAME_OFFSET(upscaleSize);
SAME_OFFSET(enableSharpening);
SAME_OFFSET(sharpness);
SAME_OFFSET(frameTimeDelta);
SAME_OFFSET(preExposure);
SAME_OFFSET(reset);
SAME_OFFSET(cameraNear);
SAME_OFFSET(cameraFar);
SAME_OFFSET(cameraFovAngleVertical);
SAME_OFFSET(viewSpaceToMetersFactor);
SAME_OFFSET(flags);
#undef SAME_OFFSET
static_assert(mirror::kTypeCreateUpscale == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE);
static_assert(mirror::kTypeDispatchUpscale == FFX_API_DISPATCH_DESC_TYPE_UPSCALE);
static_assert(mirror::kTypeDispatchReactiveMask == FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK);
static_assert(mirror::kTypeCreateUpscaleVersion == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION);
static_assert(mirror::kTypeBackendDx12 == FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12);
static_assert(mirror::kTypeBackendDx12Allocation == FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12_ALLOCATION_CALLBACKS);
static_assert(mirror::kTypeOverrideVersion == FFX_API_DESC_TYPE_OVERRIDE_VERSION);
static_assert(mirror::kTypeQueryProviderVersion == FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION);
#endif

using namespace simqvfr::game_fsr;

// ---- stub exports: this program stands in for AMD's loader (the detour test), exported under AMD's names (the stubs
// have names of their own: AMD's declarations of those names are in scope with the SDK configured) ----
#pragma comment(linker, "/EXPORT:ffxCreateContext=stub_ffx_create")
#pragma comment(linker, "/EXPORT:ffxDestroyContext=stub_ffx_destroy")
#pragma comment(linker, "/EXPORT:ffxDispatch=stub_ffx_dispatch")
#pragma comment(linker, "/EXPORT:ffxQuery=stub_ffx_query")

struct StubCall {
    void** context = nullptr;
    const void* desc = nullptr;
    const void* memCb = nullptr;
    int calls = 0;
};
StubCall stubCreate, stubDestroy, stubDispatch;
int stubQueries = 0;
void* stubMade = reinterpret_cast<void*>(0x5150);

extern "C" uint32_t stub_ffx_create(void** context, const Header* desc, const void* memCb) {
    stubCreate.context = context, stubCreate.desc = desc, stubCreate.memCb = memCb, ++stubCreate.calls;
    if (context) *context = stubMade;
    return 0;
}
extern "C" uint32_t stub_ffx_destroy(void** context, const void* memCb) {
    stubDestroy.context = context, stubDestroy.memCb = memCb, ++stubDestroy.calls;
    return 7u;  // (a result the detour must hand back as is)
}
DispatchUpscale stubDesc{};  // (what the stub was handed, read at its call: the game's or the editor's copy)
int scopeDepth = 0, stubScopeDepth = -1;                   // (the editor's scope open at the stub's call)
bool flipAfterDecide = false;                              // (edits(): the key changes right after the editor decided)
uint32_t (*forwardOnce)(void**, const Header*) = nullptr;  // (edits(): the stub forwards into the hooked export once)
int stubForwarded = 0;
extern "C" uint32_t stub_ffx_dispatch(void** context, const Header* desc) {
    if (const auto f = forwardOnce) {  // (a loader forwarding into another hooked loader)
        forwardOnce = nullptr;
        ++stubForwarded;
        return f(context, desc);
    }
    stubDispatch.context = context, stubDispatch.desc = desc, ++stubDispatch.calls;
    if (desc && desc->type == kTypeDispatchUpscale) stubDesc = *reinterpret_cast<const DispatchUpscale*>(desc);
    stubScopeDepth = scopeDepth;
    return 1000u + static_cast<uint32_t>(stubDispatch.calls);
}
extern "C" uint32_t stub_ffx_query(void** context, Header* desc) {
    ++stubQueries;
    if (!context || !desc || desc->type != kTypeQueryProviderVersion) return 2u;
    auto* q = reinterpret_cast<QueryProviderVersion*>(desc);
    q->versionId = 0x1234, q->versionName = "stub FSR 4.1.2";
    return 0;
}

namespace {

DispatchSnap plain_dispatch() {
    DispatchSnap d;
    d.chain.count = 1, d.chain.types[0] = kTypeDispatchUpscale;
    d.upscale = true;
    d.render = {1280, 1440}, d.upscaleSize = {2560, 2880};
    d.mvScale = {1, 1};
    d.resources[0].pointer = reinterpret_cast<void*>(0x100), d.resources[0].width = 1280, d.resources[0].height = 1440;
    d.resources[6].pointer = reinterpret_cast<void*>(0x200), d.resources[6].width = 2560, d.resources[6].height = 2880;
    d.fov = 1.6f;
    return d;
}

void pure_chains() {
    CreateUpscale up{};
    CreateBackendDx12 backend{};
    Header unknown{};
    CreateUpscaleVersion version{};
    up.header.type = kTypeCreateUpscale;
    up.flags = (1u << 3) | (1u << 6) | (1u << 20);
    up.maxRenderSize = {1856, 2112}, up.maxUpscaleSize = {3712, 4224};
    unknown.type = 0x00020042u;  // (a frame generation sub-type these mirrors don't name)
    backend.header.type = kTypeBackendDx12, backend.device = reinterpret_cast<void*>(0xd3d);
    version.header.type = kTypeCreateUpscaleVersion, version.version = (4u << 22) | (1u << 12) | 2u;
    up.header.next = &unknown, unknown.next = &version.header, version.header.next = &backend.header;
    CreateSnap s;
    snapshot_create(&up.header, s);
    check(s.chain.count == 4 && !s.chain.cut, "a create chain of four is walked whole, an unknown type in it");
    check(s.upscale && s.maxRender.width == 1856 && s.maxUpscale.height == 4224 && s.backend &&
              s.device == reinterpret_cast<void*>(0xd3d) && s.versioned,
          "the upscale, version and backend descs are read past the unknown one");
    const std::string flags = create_flags_text(up.flags);
    check(flags == "DEPTH_INVERTED|DYNAMIC_RESOLUTION|0x100000", "create flags named, an unknown bit by its value");
    const std::string line = create_line(s, 0, reinterpret_cast<void*>(0xc0), 42, 1);
    check(line.rfind("game fsr: ffxCreateContext by the game:", 0) == 0 &&
              line.find("unknown 0x20042") != std::string::npos &&
              line.find("maxRenderSize 1856x2112") != std::string::npos &&
              line.find("upscaler API 4.1.2") != std::string::npos &&
              line.find("game contexts live 1") != std::string::npos,
          "the create line names every desc, the unknown by id, the sizes and the API version");

    Header a{}, b{};
    a.type = 1, b.type = 2, a.next = &b, b.next = &a;  // (a broken chain looping back)
    Chain c;
    walk(&a, c);
    check(c.count == kMaxChain && c.cut, "a looping chain is cut at its limit");
    walk(nullptr, c);
    check(c.count == 0 && chain_text(c) == "(none)", "no chain: none");

    DispatchUpscale d{};
    d.header.type = kTypeDispatchUpscale;
    d.renderSize = {1000, 900}, d.jitterOffset = {0.25f, -0.5f}, d.reset = true, d.output.resource = &d;
    d.output.description.width = 2000;
    Header tail{};
    tail.type = 0x99;
    d.header.next = &tail;
    DispatchSnap ds;
    snapshot_dispatch(&d.header, ds);
    check(ds.upscale && ds.render.width == 1000 && ds.jitter.y == -0.5f && ds.reset && ds.resources[6].pointer == &d &&
              ds.resources[6].width == 2000 && !ds.resources[0].pointer && ds.chain.count == 2,
          "a dispatch desc is read, its null resources null");
    const std::string dl = dispatch_line(ds, &d, 1, "first 1 of 3", 7);
    check(dl.find("color null") != std::string::npos && dl.find("output ") != std::string::npos &&
              dl.find("unknown 0x99") != std::string::npos && dl.find("command list") != std::string::npos,
          "the dispatch line lists each resource, given or null, and the list");
}

void pure_changes() {
    ContextWatch w;
    w.context = reinterpret_cast<void*>(0xc1);
    DispatchSnap d = plain_dispatch();
    int logged = 0;
    for (int i = 0; i < 3; ++i) logged += on_dispatch(w, d).log ? 1 : 0;
    check(logged == 3, "a context's first three dispatches are logged");
    // What moves every frame changes nothing for the log: jitter, frame time, exposure, reset, resource pointers.
    DispatchSnap moving = d;
    moving.jitter = {0.3f, 0.1f}, moving.frameTimeDelta = 11.1f, moving.preExposure = 2, moving.reset = true;
    moving.resources[0].pointer = reinterpret_cast<void*>(0x300);
    check(!on_dispatch(w, moving).log, "jitter, frame time, exposure, reset and pointers alone log nothing");
    DispatchSnap bigger = moving;
    bigger.render = {1100, 1240};
    const Decision changed = on_dispatch(w, bigger);
    check(changed.log && changed.why == "changed: renderSize", "a render size change is logged, named");
    check(!on_dispatch(w, bigger).log, "the same again: not logged twice");
    DispatchSnap resized = bigger;
    resized.resources[6].width = 2200;
    const Decision r = on_dispatch(w, resized);
    check(r.log && r.why == "changed: output", "an output size change is logged, named");

    // A field flapping every dispatch: capped per second, counted, and capped for the context.
    ContextWatch f;
    f.context = reinterpret_cast<void*>(0xc2);
    uint64_t lines = 0;
    Second s;
    for (int second = 0; second < 50; ++second) {
        for (int i = 0; i < 90; ++i) {
            DispatchSnap e = plain_dispatch();
            e.fov = i % 2 ? 1.6f : 1.7f;  // (two eyes on one context)
            lines += on_dispatch(f, e).log ? 1 : 0;
        }
        if (second == 0)
            check(lines == kFirstDispatchesLogged + kChangeLinesPerSecond && f.changesUnlogged > 0,
                  "flapping: the first second logs its first three and two changes, the rest counted");
        next_second(s, &f, 1);
    }
    check(lines == kFirstDispatchesLogged + kChangeLinesPerContext,
          "flapping for 50 s: lines stop at the context's cap");
}

void pure_jitter_and_ours() {
    ContextWatch w;
    w.context = reinterpret_cast<void*>(0xc3);
    bool said = false;
    for (int i = 0; i < 40; ++i) {
        DispatchSnap d = plain_dispatch();
        d.jitter = {static_cast<float>(i % 8) * 0.1f, -static_cast<float>(i % 8) * 0.05f};
        const Decision dec = on_dispatch(w, d);
        if (dec.jitterLine) {
            check(!said && w.dispatches == kJitterSamples + 1, "the jitter line comes once, at dispatch 17");
            said = true;
        }
    }
    check(said && jitter_period(w.jitter, w.jitterCount) == 8, "an 8-phase jitter is found to repeat every 8");
    check(jitter_line(w).find("repeats every 8 dispatches") != std::string::npos &&
              jitter_line(w).rfind("game fsr: ctx", 0) == 0,
          "the jitter line lists the sequence and its period");
    Coords none[4] = {{0, 0}, {1, 0}, {2, 0}, {3, 0}};
    check(jitter_period(none, 4) == 0, "no repeat: period 0");

    const Range ranges[2] = {{0x1000, 0x2000}, {0x8000, 0x9000}};
    check(is_ours(0x1000, ranges, 2) && is_ours(0x8fff, ranges, 2), "a return address in our modules is ours");
    check(!is_ours(0x2000, ranges, 2) && !is_ours(0x500, ranges, 2) && !is_ours(0x1500, ranges, 0),
          "an address outside them (or no ranges) is the game's");

    Second s;
    s.creates = 1, s.oursDispatches = 90, s.resets = 2;
    ContextWatch c[1];
    c[0].context = reinterpret_cast<void*>(0xc4), c[0].dispatchesSecond = 90;
    const std::string line = summary_line(s, c, 1);
    check(line.rfind("game fsr: per second: game creates 1", 0) == 0 && line.find(": 90]") != std::string::npos &&
              line.find("ours skipped 90 (create 0, dispatch 90, destroy 0)") != std::string::npos &&
              line.find("resets 2") != std::string::npos,
          "the per-second line counts the game's per context and ours skipped");
}

// The observer's record: what it was told, and that each call came after the stub (AMD's function) had run.
int seenCreates = 0, seenDispatches = 0, seenDispatchKnown = 0, seenDestroys = 0;
unsigned seenMaxRender = 0, seenRender = 0;
bool seenCreateKnown = false, seenAfterReturn = true;
void observed(const Seen& seen) {
    if (seen.kind == Seen::kCreate) {
        ++seenCreates;
        seenCreateKnown = seen.createKnown, seenMaxRender = seen.maxRender.width;
        seenAfterReturn = seenAfterReturn && stubCreate.calls == 1;
    } else if (seen.kind == Seen::kDispatch) {
        ++seenDispatches;
        seenDispatchKnown += seen.createKnown && seen.maxUpscale.width == 128 ? 1 : 0;
        seenRender = seen.dispatch ? seen.dispatch->render.width : 0;
        seenAfterReturn = seenAfterReturn && stubDispatch.calls == seenDispatches;
    } else {
        ++seenDestroys;
        seenAfterReturn = seenAfterReturn && stubDestroy.calls == 1;
    }
}

void detours() {
    using Create = uint32_t (*)(void**, const Header*, const void*);
    using Destroy = uint32_t (*)(void**, const void*);
    using Dispatch = uint32_t (*)(void**, const Header*);
    const HMODULE self = GetModuleHandleW(nullptr);
    const auto create = reinterpret_cast<Create>(GetProcAddress(self, "ffxCreateContext"));
    const auto destroy = reinterpret_cast<Destroy>(GetProcAddress(self, "ffxDestroyContext"));
    const auto dispatch = reinterpret_cast<Dispatch>(GetProcAddress(self, "ffxDispatch"));
    check(create && destroy && dispatch, "this program exports the three stub entries");
    if (!create || !destroy || !dispatch) return;
    set_our_ranges(nullptr, 0);  // (this program's calls stand for the game's)
    check(watch_module(self, "the test's own exports"), "the stub exports are hooked");
    const Totals before = totals();
    set_observer(&observed);  // (the after-dispatch observer: told each call after AMD's function returned)

    CreateUpscale up{};
    up.header.type = kTypeCreateUpscale, up.maxRenderSize = {64, 64}, up.maxUpscaleSize = {128, 128};
    CreateUpscale upCopy = up;
    void* context = nullptr;
    const int cb = 0;
    check(create(&context, &up.header, &cb) == 0 && stubCreate.calls == 1 && stubCreate.context == &context &&
              stubCreate.desc == &up.header && stubCreate.memCb == &cb && context == stubMade,
          "create: the stub got the game's pointers as given, the context it made reached the game");
    check(std::memcmp(&up, &upCopy, sizeof(up)) == 0, "create: the game's desc left byte for byte as it was");
    check(stubQueries == 1, "create: the provider asked once through the module's own ffxQuery");

    DispatchUpscale d{};
    d.header.type = kTypeDispatchUpscale, d.renderSize = {64, 64};
    char fake[64] = {};  // (no vtable: the resource and list reads fault and are caught)
    d.color.resource = fake, d.commandList = fake;
    const DispatchUpscale dCopy = d;
    uint32_t results = 0;
    for (int i = 1; i <= 5; ++i)
        results += dispatch(&context, &d.header) == 1000u + static_cast<uint32_t>(stubDispatch.calls) ? 1 : 0;
    check(results == 5 && stubDispatch.calls == 5 && stubDispatch.context == &context && stubDispatch.desc == &d.header,
          "dispatch: every result handed back as the stub returned it, its arguments as given");
    check(std::memcmp(&d, &dCopy, sizeof(d)) == 0, "dispatch: the game's desc left as it was");
    check(destroy(&context, &cb) == 7u && stubDestroy.context == &context && stubDestroy.memCb == &cb,
          "destroy: the stub's own result and the game's arguments passed through");

    set_observer(nullptr);
    const bool observedOk = seenCreates == 1 && seenCreateKnown && seenMaxRender == 64 && seenDispatches == 5 &&
                            seenDispatchKnown == 5 && seenRender == 64 && seenDestroys == 1 && seenAfterReturn;
    std::printf(
        "ace gate fsr-observer: creates %d (made for %u, known %d), dispatches %d (%d with the creation known, "
        "renderSize %u), destroys %d, each after the original returned=%d -> %s\n",
        seenCreates, seenMaxRender, seenCreateKnown ? 1 : 0, seenDispatches, seenDispatchKnown, seenRender,
        seenDestroys, seenAfterReturn ? 1 : 0, observedOk ? "PASS" : "CHECK");
    check(observedOk, "observer: every game call told after the original returned, with its context's creation");
    const Totals game = totals();
    check(game.gameUpscales - before.gameUpscales == 5, "the game's upscale dispatches counted (its FSR running)");
    check(game.gameCreates - before.gameCreates == 1 && game.gameDispatches - before.gameDispatches == 5 &&
              game.gameDestroys - before.gameDestroys == 1 && game.ours == before.ours,
          "the game's calls counted as the game's");
    // create + provider, three dispatches, destroy: no line for dispatches 4 and 5 (nothing changed).
    check(game.lines - before.lines <= 7, "bounded: no line for an unchanged dispatch");

    // The same calls from "our" module: passed through, counted as ours, not as the game's.
    const auto base = reinterpret_cast<uintptr_t>(self);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const char*>(self) + reinterpret_cast<const IMAGE_DOS_HEADER*>(self)->e_lfanew);
    const Range mine = {base, base + nt->OptionalHeader.SizeOfImage};
    set_our_ranges(&mine, 1);
    check(dispatch(&context, &d.header) == 1006u && stubDispatch.calls == 6, "ours: passed through to the stub");
    const Totals after = totals();
    check(after.ours == game.ours + 1 && after.gameDispatches == game.gameDispatches,
          "ours: counted as skipped, never as the game's");
    check(watch_module(self, "the test's own exports again"), "a module seen twice is hooked once");
}

// The before-dispatch editor (live periphery, game_fsr_live.h): the region the test's list is drawn with, each
// context's last one, the scope's calls, and the jitter the observer read (the game's, for the focus handover).
simqvfr::live_dlss::Region editRegion;
struct EditSeen {
    const void* context;
    simqvfr::live_dlss::EyeSeen seen;
};
EditSeen editSeen[2] = {{reinterpret_cast<void*>(0x5150), {}}, {reinterpret_cast<void*>(0x5151), {}}};
int scopeOpens = 0, scopeCloses = 0, beforeCalls = 0, plansMade = 0;
bool lastHeads = true, keyNow = true;
float observedJitter = 0;
bool before_live(void* context, const DispatchSnap& d, bool heads, DispatchDecision& out) {
    ++beforeCalls;
    lastHeads = heads;
    if (!heads) return false;  // (as the mod's book: a chain it doesn't head decides nothing, its state untouched)
    simqvfr::live_dlss::EyeSeen& seen = editSeen[context == editSeen[1].context ? 1 : 0].seen;
    ++plansMade;
    const simqvfr::live_dlss::Fix f = live_fsr_plan(editRegion, d, seen);
    out.scope = keyNow;
    out.edit = live_fsr_edits(f);
    if (out.edit) out.values = live_fsr_edit(f, d);
    keyNow = !flipAfterDecide && keyNow;  // (a key change right after the decision: the close must still come)
    return out.scope || out.edit;
}
bool scope_live(void*, bool open) {
    scopeDepth += open ? 1 : -1;
    (open ? scopeOpens : scopeCloses) += 1;
    return true;
}
void observed_jitter(const Seen& seen) {
    if (seen.kind == Seen::kDispatch && seen.dispatch) observedJitter = seen.dispatch->jitter.x;
}

// ACE's FSR at Native AA (1816x1458, jitter in pixels, uv vectors x 1816,1458): at the launch size AMD gets the game's
// description byte for byte inside the scope; at a live 512x416 a copy with the jitter x the share, the vectors' scale
// the region's, a reset on the change (once), the rest as the game gave it and the game's own description untouched.
// Back at the launch size one copy with reset 1 and the told values, then the game's pointer byte for byte; a context
// never live gets its own pointer from its first dispatch; both eyes each get their single reset. A chain the upscale
// description doesn't head: no copy and the editor told so. A key change after the decision: the scope still closes
// once. A loader forwarding into another hooked one: decided once. Controls: no editor (AMD told the launch-size
// jitter while live), and the rule before (no reset on the way back).
void edits() {
    using Dispatch = uint32_t (*)(void**, const Header*);
    const auto dispatch = reinterpret_cast<Dispatch>(GetProcAddress(GetModuleHandleW(nullptr), "ffxDispatch"));
    if (!dispatch) return;
    set_our_ranges(nullptr, 0);  // (this program's calls stand for the game's again)
    set_observer(&observed_jitter);
    set_editor({&before_live, &scope_live});
    DispatchUpscale d{};
    d.header.type = kTypeDispatchUpscale;
    d.renderSize = {1816, 1458};
    d.jitterOffset = {-0.25f, 0.3889f}, d.motionVectorScale = {1816.0f, 1458.0f};
    d.cameraNear = 15000.0f, d.cameraFar = 0.1f, d.frameTimeDelta = 11.1f, d.preExposure = 1.0f;
    char fake[64] = {};
    d.commandList = fake, d.color.resource = fake, d.output.resource = fake;
    const DispatchUpscale game = d;
    void* left = const_cast<void*>(editSeen[0].context);
    void* right = const_cast<void*>(editSeen[1].context);
    editRegion = {1816, 1458, 0, 0};
    dispatch(&left, &d.header);
    const bool launchSame = stubDispatch.desc == &d.header && std::memcmp(&stubDesc, &game, sizeof(game)) == 0 &&
                            stubScopeDepth == 1 && scopeDepth == 0;
    editRegion = {1816, 1458, 512, 416};
    dispatch(&left, &d.header);
    const float fx = 512.0f / 1816.0f, fy = 416.0f / 1458.0f;
    DispatchUpscale want = game;
    want.jitterOffset = {static_cast<float>(-0.25 * (512.0 / 1816.0)), static_cast<float>(0.3889f * (416.0 / 1458.0))};
    want.motionVectorScale = {static_cast<float>(1816.0f * (512.0 / 1816.0)),
                              static_cast<float>(1458.0f * (416.0 / 1458.0))};
    want.reset = true;
    const bool liveCopy = stubDispatch.desc != &d.header && std::memcmp(&stubDesc, &want, sizeof(want)) == 0 &&
                          std::memcmp(&d, &game, sizeof(d)) == 0 && observedJitter == -0.25f && stubScopeDepth == 1;
    dispatch(&left, &d.header);
    const bool once = !stubDesc.reset && std::fabs(stubDesc.jitterOffset.x - (-0.25f * fx)) < 1e-6f &&
                      std::fabs(stubDesc.motionVectorScale.y - 1458.0f * fy) < 1e-3f;
    dispatch(&right, &d.header);  // (the other eye live too)
    // Back at the launch size: each eye's first dispatch one copy with reset 1 and the told values, then the pointer.
    editRegion = {1816, 1458, 0, 0};
    DispatchUpscale backWant = game;
    backWant.reset = true;
    dispatch(&left, &d.header);
    const bool leftReset = stubDispatch.desc != &d.header && std::memcmp(&stubDesc, &backWant, sizeof(backWant)) == 0;
    dispatch(&left, &d.header);
    const bool leftSame = stubDispatch.desc == &d.header && std::memcmp(&stubDesc, &game, sizeof(game)) == 0;
    dispatch(&right, &d.header);
    const bool rightReset = stubDispatch.desc != &d.header && std::memcmp(&stubDesc, &backWant, sizeof(backWant)) == 0;
    dispatch(&right, &d.header);
    const bool rightSame = stubDispatch.desc == &d.header;
    void* never = reinterpret_cast<void*>(0x5152);  // (a context never live: shares slot 0's book here, so reset it)
    editSeen[0].seen = {};
    dispatch(&never, &d.header);
    const bool neverSame = stubDispatch.desc == &d.header && std::memcmp(&stubDesc, &game, sizeof(game)) == 0;
    // (the upscale desc behind an unknown one: no copy, the editor told it doesn't head the chain)
    Header head{};
    head.type = 0x00020042u, head.next = &d.header;
    editRegion = {1816, 1458, 512, 416};
    const int plansBefore = plansMade;
    dispatch(&left, &head);
    const bool chainSame =
        stubDispatch.desc == &head && std::memcmp(&d, &game, sizeof(d)) == 0 && !lastHeads && plansMade == plansBefore;
    // A key change right after the decision: the open taken is closed, once.
    flipAfterDecide = true;
    const int opensBefore = scopeOpens, closesBefore = scopeCloses;
    dispatch(&left, &d.header);
    const bool paired = scopeOpens - opensBefore == 1 && scopeCloses - closesBefore == 1 && scopeDepth == 0;
    flipAfterDecide = false, keyNow = true;
    // A loader forwarding into another hooked loader (the stub calls the hooked export again): decided once.
    const int callsBefore = beforeCalls, opensNest = scopeOpens;
    forwardOnce = dispatch;
    dispatch(&left, &d.header);
    const bool nested =
        beforeCalls - callsBefore == 1 && scopeOpens - opensNest == 1 && forwardOnce == nullptr && stubForwarded == 1;
    const bool ok = launchSame && liveCopy && once && leftReset && leftSame && rightReset && rightSame && neverSame &&
                    chainSame && paired && nested && scopeOpens == scopeCloses;
    std::printf(
        "ace gate fsr-live-edit: launch size byte-identical=%d; live 512x416: a copy (jitter x share, scale the "
        "region's, reset once, game's desc untouched, observer read the game's)=%d, then no reset=%d; back at the "
        "launch size: reset once each eye=%d,%d then the game's pointer=%d,%d; never live: its pointer=%d; a chain it "
        "doesn't head: no copy, editor told, no plan=%d; key change after the decision: scope paired=%d; nested "
        "loader: decided once=%d; scopes %d/%d -> %s\n",
        launchSame ? 1 : 0, liveCopy ? 1 : 0, once ? 1 : 0, leftReset ? 1 : 0, rightReset ? 1 : 0, leftSame ? 1 : 0,
        rightSame ? 1 : 0, neverSame ? 1 : 0, chainSame ? 1 : 0, paired ? 1 : 0, nested ? 1 : 0, scopeOpens,
        scopeCloses, ok ? "PASS" : "CHECK");
    check(ok, "fsr live edit: the launch size untouched but one reset back, a live region on a copy, scopes paired");
    // Control: the editor removed (the watch-only hook as before): AMD is told the launch-size jitter while live.
    set_editor({});
    dispatch(&left, &d.header);
    const bool told = stubDispatch.desc == &d.header && stubDesc.jitterOffset.x == -0.25f;
    std::printf("ace gate fsr-live-edit control: no editor, live 512x416, AMD told jitter %.4f (launch-size) -> %s\n",
                stubDesc.jitterOffset.x, told ? "FAIL as it must" : "CHECK");
    check(told, "fsr live edit: the control: without the editor the launch-size values reach AMD");
    // Control: the rule before (no reset at the launch size): the way back carries no reset.
    simqvfr::live_dlss::EyeSeen old;
    DispatchSnap snap;
    snap.jitter = d.jitterOffset, snap.mvScale = d.motionVectorScale;
    live_fsr_plan({1816, 1458, 512, 416}, snap, old);
    simqvfr::live_dlss::Fix back = live_fsr_plan({1816, 1458, 0, 0}, snap, old);
    if (!back.region) back.setReset = false;  // (the rule before)
    std::printf("ace gate fsr-live-edit control: the rule before on the way back, reset=%d -> %s\n",
                back.setReset ? 1 : 0, !back.setReset ? "FAIL as it must" : "CHECK");
    check(!back.setReset, "fsr live edit: the control: the rule before sent no reset on the way back");
    set_observer(nullptr);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    pure_chains();
    pure_changes();
    pure_jitter_and_ours();
    detours();
    edits();
    // The control: the byte compare the pass-through checks rest on, on a desc changed by one field, must differ.
    DispatchUpscale a{}, b{};
    b.renderSize.width = 1;
    const bool controlDiffers = std::memcmp(&a, &b, sizeof(a)) != 0;
    std::printf(
        "ace gate fsr-watch-offline control: a desc changed in renderSize compared to its copy: same=%d -> %s\n",
        controlDiffers ? 0 : 1, controlDiffers ? "FAIL as it must" : "PASS (the compare is blind: CHECK)");
    check(controlDiffers, "control: a changed desc is told apart from its copy");
    std::printf("ace gate fsr-watch-offline: failures=%d -> %s\n", failures,
                failures ? "CHECK (a check above failed)" : "PASS");
    return test_result();
}
