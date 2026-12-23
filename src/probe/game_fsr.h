// The game FSR watch ([experiment] ace_fsr_watch=1, off by default; a diagnostic): the game's own calls into AMD's
// ffx-api (ffxCreateContext, ffxDestroyContext, ffxDispatch of its loader DLL, found by export name) detoured and
// logged as "game fsr:" lines, each call passed to AMD's function with its arguments untouched (unless a mod's
// editor hands AMD an edited copy: set_editor) and its result returned untouched. Calls from Sim-QVFR's own FSR (the
// core's, this mod's) are told by their return address and only counted. Game-agnostic: a game's mod starts it; the
// pure parts are game_fsr_watch.h.
#pragma once

#include <cstdint>
#include <string>

#include "game_fsr_watch.h"

namespace simqvfr::game_fsr {

// Starts the watch once per process: hooks every loaded copy of AMD's loader, and any loaded later (a DLL load
// notification). `game` names who asked; `refusal` non-null: nothing installed, one line saying why. `verbose` false
// (an observer's hook without the watch's diagnostics): the hook, provider, create and destroy lines only, no dispatch
// or per-second lines.
void start(const char* game, const char* refusal, bool verbose = true);

// The after-dispatch observer: each of the game's own calls as read, after AMD's function returned (nothing of the
// game's call changed). Called on the game's thread outside the watch's lock; `dispatch` only for kDispatch (an
// upscale dispatch: other descs aren't passed), the context's creation as seen (`createKnown` false: made before the
// watch was on). One observer; null removes it.
struct Seen {
    enum Kind { kCreate, kDispatch, kDestroy } kind = kDispatch;
    void* context = nullptr;
    bool createKnown = false;
    Dimensions maxRender{}, maxUpscale{};
    uint32_t createFlags = 0;
    const DispatchSnap* dispatch = nullptr;
};
using Observer = void (*)(const Seen& seen);
void set_observer(Observer observer);

// The before-dispatch editor (a mod's live periphery: the game's upscaler told the region's values): for each of the
// game's upscale dispatches, before AMD's function, on the game's thread, once. `before` gets the dispatch as read and
// whether the game's upscale description heads its chain (only then can a copy be handed); it decides both at once:
// `scope` true asks `scope(list, true)` right before AMD's call and, when that open was taken (true), exactly one
// `scope(list, false)` right after it; `edit` true hands AMD a copy of the game's upscale description with `values`
// (the game's own description untouched, the rest of its chain kept; ignored when it doesn't head the chain). Nothing
// decided: the game's description as it is, byte for byte. A call made from inside another of these detours on the same
// thread (a loader forwarding into another hooked loader) is passed through untouched. One editor; a default Editor
// removes it.
struct DispatchEdit {
    Coords jitter{}, mvScale{};
    bool reset = false;
};
struct DispatchDecision {
    bool scope = false, edit = false;
    DispatchEdit values;
};
struct Editor {
    bool (*before)(void* context, const DispatchSnap& snap, bool heads, DispatchDecision& out) = nullptr;
    bool (*scope)(void* commandList, bool open) = nullptr;
};
void set_editor(const Editor& editor);

// A texture's debug name (WKPDID_D3DDebugObjectNameW, as UTF-8; empty when none), read under a fault guard.
std::string name_of(void* resource);

// Hooks one module's three exports (start's work for each copy; the tests hand their own). `how` says how it was found.
bool watch_module(void* module, const char* how);

// The ranges whose calls are ours (start sets the core's and this module's; the tests their own). At most four.
void set_our_ranges(const Range* ranges, int count);

// What the watch saw in all (the tests' check that calls went through and lines stay bounded).
struct Totals {
    uint64_t gameCreates = 0, gameDispatches = 0, gameDestroys = 0, ours = 0, lines = 0;
    uint64_t gameUpscales = 0;  // the game's dispatches with an upscale desc (its FSR running)
};
Totals totals();

}  // namespace simqvfr::game_fsr
