// The focus constants' bindless index remap (kPatchShader's from/to pairs, replay_shaders.h), on the CPU for
// tests/ace_screen_shadow_test.cpp. ACE writes -1 (0xffffffff) for a map it has off; an unused pair's `from` is the same
// value, so the rule skips such pairs, or ACE's -1 became bindless 0 in the focus copy (recon:
// ace/focus-screen-space-shadow).
#pragma once

#include <cstdint>

namespace simqvfr::replay_detail {

constexpr uint32_t kNoIndexPair = 0xffffffffu;

// ACE's index `v` as the focus copy carries it: the first used pair whose `from` is `v` gives its `to`.
inline uint32_t remap_index(uint32_t v, const uint32_t (&from)[8], const uint32_t (&to)[8]) {
    for (int k = 0; k < 8; ++k)
        if (from[k] != kNoIndexPair && v == from[k]) v = to[k];
    return v;
}

}  // namespace simqvfr::replay_detail
