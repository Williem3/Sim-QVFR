// Assetto Corsa's mod: what W2's parts (mod_w2.cpp, mod_w2_atlas.cpp, mod_w2_results.cpp) share.
#pragma once

#include <windows.h>

#include <cstdint>

namespace acmod {

namespace w2_impl {

template <class T> void drop(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

double w2_ms_since(const LARGE_INTEGER& from);

constexpr const char* kFocusTag[2] = {"ac W2 focus picture vs the eye's final, view 0",
                                      "ac W2 focus picture vs the eye's final, view 1"};
constexpr const char* kSceneTag[2] = {"ac W2 room vs the eye's scene colour, eye 0",
                                      "ac W2 room vs the eye's scene colour, eye 1"};

struct W2K {
    int32_t src[4];
    int32_t region[4];
    float grid[4];
    float misc[4];
};
static_assert(sizeof(W2K) == 64, "four rows");

}  // namespace w2_impl

}  // namespace acmod
