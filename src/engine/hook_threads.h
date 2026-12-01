// The D3D11 context hooks' thread gate. The hooks (engine/context_hooks.cpp, LMU's mvr_pass_hook_install.h) keep
// state of their own about the game's immediate context (the bound blend state, targets, shaders, the depth of calls in
// flight), not thread-safe: written by the game's render thread only. Adaptive fill's presenter (layer/framegen_presenter.h)
// calls the runtime's xrBeginFrame and xrEndFrame from a thread of the layer's, and the runtime (and the API layers
// below ours: OBSMirror) use the game's immediate context there. Its calls reached the hooks as the game's: two threads
// swapping the same held blend state released it twice, the game's own blend state freed under it (the framegen20 crash,
// LMU's menu, 2026-12-01).
//
// While a gate is set (`open(gameThread)`, the presenter running), a hooked call from any thread other than the game's
// goes straight to d3d11, untracked, and is counted per method (the presenter's thread apart from others, for the log).
// Without a gate (every other mode: no presenter) nothing changes: one relaxed load per hooked call.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>

namespace simqvfr::hook_threads {

// Counter slots: the engine's context hooks at their Entry, LMU's multi-view hooks at kLmu + their hook index.
inline constexpr int kLmu = 64;
inline constexpr int kSlots = 128;

struct State {
    std::atomic<uint32_t> game{0};       // the game's render thread while gated; 0: no gate
    std::atomic<uint32_t> presenter{0};  // the presenter's thread (its calls counted apart)
    std::atomic<uint64_t> presenterCalls[kSlots] = {};
    std::atomic<uint64_t> otherCalls[kSlots] = {};
    std::atomic<uint32_t> firstOther{0};  // the first thread neither the game's nor the presenter's
    const char* names[kSlots] = {};
};
inline State state;
// The layer's own calls on a gated thread (the presenter's state guard): passed through, not counted as the runtime's.
inline thread_local bool ours = false;
struct Ours {
    bool was = ours;
    Ours() { ours = true; }
    ~Ours() { ours = was; }
};

// The gate on: `gameThread`'s calls tracked as before, every other thread's passed through. (Called again when the
// game's frame thread is seen to change.)
inline void open(uint32_t gameThread) { state.game.store(gameThread); }
inline void close() { state.game.store(0); }
inline void set_presenter(uint32_t thread) { state.presenter.store(thread); }
inline bool gated() { return state.game.load(std::memory_order_relaxed) != 0; }

// A method's name for the log (set once at install; a literal).
inline void name(int slot, const char* n) {
    if (slot >= 0 && slot < kSlots && !state.names[slot])
        state.names[slot] = n;
}

// True: this call is from a thread other than the game's while gated: the caller passes it straight to d3d11.
inline bool pass_through(int slot) {
    const uint32_t game = state.game.load(std::memory_order_relaxed);
    if (game == 0)
        return false;
    const uint32_t me = GetCurrentThreadId();
    if (me == game)
        return false;
    if (slot >= 0 && slot < kSlots && !ours) {
        if (me == state.presenter.load(std::memory_order_relaxed)) {
            state.presenterCalls[slot].fetch_add(1, std::memory_order_relaxed);
        } else {
            state.otherCalls[slot].fetch_add(1, std::memory_order_relaxed);
            uint32_t none = 0;
            state.firstOther.compare_exchange_strong(none, me, std::memory_order_relaxed);
        }
    }
    return true;
}

// The counts since the last take, cleared; `out` gets "name presenter/other, ..." of the methods with any (empty: none).
template <class String>
void take(String& out, uint64_t& presenterTotal, uint64_t& otherTotal) {
    presenterTotal = otherTotal = 0;
    out.clear();
    for (int i = 0; i < kSlots; ++i) {
        const uint64_t p = state.presenterCalls[i].exchange(0, std::memory_order_relaxed);
        const uint64_t o = state.otherCalls[i].exchange(0, std::memory_order_relaxed);
        if (!p && !o)
            continue;
        presenterTotal += p;
        otherTotal += o;
        if (!out.empty())
            out += ", ";
        out += state.names[i] ? state.names[i] : (i >= kLmu ? "lmu hook" : "engine hook");
        out += ' ';
        out += std::to_string(p);
        out += '/';
        out += std::to_string(o);
    }
}

}  // namespace simqvfr::hook_threads
