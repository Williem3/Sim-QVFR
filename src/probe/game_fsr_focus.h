// The game's own FSR handed to the core's focus AA (probe/game_fsr.h's after-dispatch observer): which eye a game
// context serves, from its textures' own names; what the game tells FSR (its jitter, its vector scale) made what the
// core's focus_aa_after_upscaler takes; whether the game's FSR renders below its output. Game-agnostic and pure (no
// Windows): a game's mod decides with these and hands the dispatch over. Tested offline (tests/game_fsr_focus_test.cpp).
#pragma once

#include <cmath>
#include <cstdint>
#include <string>

#include "game_fsr_watch.h"

namespace simqvfr::game_fsr {

// ---- which eye a context serves ----

// The eye a texture's debug name says: "_view0" / "_view1" (a game's per-view textures, as ACE 0.10 names its
// upscaler's inputs), else -1. Both in one name: -1 (it says nothing).
inline int eye_of_name(const std::string& name) {
    const bool left = name.find("_view0") != std::string::npos, right = name.find("_view1") != std::string::npos;
    return left == right ? -1 : right ? 1 : 0;
}

// The textures a dispatch names its eye by: colour, depth, motion vectors, output.
constexpr int kNamedResources = 4;
struct EyeEvidence {
    int eye = -1;          // -1: can't tell
    const char* why = "";  // how it was told, or why not
};
// Every name that names a view must name the same one, and at least one must.
inline EyeEvidence eye_from_names(const std::string (&names)[kNamedResources]) {
    int eye = -1, said = 0;
    for (const std::string& n : names) {
        const int e = eye_of_name(n);
        if (e < 0) continue;
        if (eye >= 0 && e != eye) return {-1, "its textures' names name both eyes"};
        eye = e, ++said;
    }
    if (eye < 0) return {-1, "none of its textures' names names a view (_view0 / _view1)"};
    return {eye, said == kNamedResources ? "all four of its textures' names" : "its textures' names that name a view"};
}

// Each game context's eye, established from its textures' names and kept while its textures stay the same ones; a
// context whose eye another live context already serves can't be told either (the evidence contradicts itself).
struct EyeBook {
    struct Entry {
        const void* context = nullptr;
        const void* textures[kNamedResources] = {};
        int eye = -1;
        const char* why = "";
        bool said = false;  // its decision logged (once per decision)
    };
    Entry entries[kMaxContexts];
    int count = 0;

    Entry* find(const void* context) {
        for (int i = 0; i < count; ++i)
            if (entries[i].context == context) return &entries[i];
        return nullptr;
    }
    void forget(const void* context) {
        for (int i = 0; i < count; ++i)
            if (entries[i].context == context) {
                entries[i] = entries[--count];
                return;
            }
    }
    // The context's entry for these textures: decided again only when they changed (`names` then read: a callable
    // giving texture i's name). Null when the book is full. `fresh` true when it was decided now.
    template <class NameOf>
    Entry* decide(const void* context, const void* const (&textures)[kNamedResources], NameOf&& name_of, bool& fresh) {
        fresh = false;
        Entry* e = find(context);
        if (e) {
            bool same = true;
            for (int i = 0; i < kNamedResources; ++i) same = same && e->textures[i] == textures[i];
            if (same) return e;
        } else if (count == kMaxContexts) {
            return nullptr;
        } else {
            e = &entries[count++];
            *e = {};
            e->context = context;
        }
        fresh = true;
        e->said = false;
        std::string names[kNamedResources];
        for (int i = 0; i < kNamedResources; ++i) {
            e->textures[i] = textures[i];
            names[i] = textures[i] ? name_of(i) : std::string();
        }
        const EyeEvidence ev = eye_from_names(names);
        e->eye = ev.eye, e->why = ev.why;
        for (int i = 0; e->eye >= 0 && i < count; ++i)
            if (&entries[i] != e && entries[i].eye == e->eye) {
                e->eye = -1;
                e->why = "another live context of the game's already serves that eye";
            }
        return e;
    }
};

// ---- what the game tells FSR, made the core's ----

// FSR's jitter (render pixels) as the core's focus AA takes it (eye render pixels, the convention it measures from the
// drawn projections, as NGX's): `sign` -1 when the game tells FSR the opposite sign of what it draws (ACE tells FSR
// the negation of what it tells NGX: the same Halton set, each phase negated), `drawnX` the share of the x jitter the
// game really draws (ACE's single-pass stereo: half). The vectors' scale as told: FSR's own (render pixels = texel x
// scale, towards the frame before), which is the core's. False: a value not finite, or a zero scale (not used).
struct CoreTold {
    float jitter[2] = {};
    float motionScale[2] = {1, 1};
};
inline bool to_core(Coords jitter, Coords mvScale, float sign, float drawnX, CoreTold& out) {
    const float v[4] = {jitter.x, jitter.y, mvScale.x, mvScale.y};
    for (float x : v)
        if (!std::isfinite(x)) return false;
    if (mvScale.x == 0 || mvScale.y == 0) return false;
    out.jitter[0] = sign * jitter.x * drawnX;
    out.jitter[1] = sign * jitter.y;
    out.motionScale[0] = mvScale.x, out.motionScale[1] = mvScale.y;
    return true;
}

// ---- the game's FSR below its output ----

// Below Native AA: at its creation (when seen) the context was made to render smaller than it upscales to, or at this
// dispatch it renders smaller than its upscale size (0 x 0: the output texture's told size). Sizes not known: not below.
inline bool below_native(bool createKnown, Dimensions maxRender, Dimensions maxUpscale, Dimensions render,
                         Dimensions upscale, Dimensions output) {
    if (createKnown && maxRender.width && maxRender.height && maxUpscale.width && maxUpscale.height &&
        (maxRender.width < maxUpscale.width || maxRender.height < maxUpscale.height))
        return true;
    const Dimensions out = upscale.width && upscale.height ? upscale : output;
    return render.width && render.height && out.width && out.height &&
           (render.width < out.width || render.height < out.height);
}

}  // namespace simqvfr::game_fsr
