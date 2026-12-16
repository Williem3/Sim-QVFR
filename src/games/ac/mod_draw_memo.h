// Assetto Corsa's mod, 0.9.7: the last lookup of a per-draw cache kept beside it (ps_info, vs_info: the game draws runs
// of draws with the same shaders, and the profile of the QVFR launch put ps_info at 0.054 ms a frame, vs_info at 0.017).
// Keyed by the object's address, as the caches are; forgotten whenever the cache is cleared (a new object may sit at an
// old address then), so it never answers what the cache itself wouldn't. Pure (tests/ac_draw_path_test.cpp).
#pragma once

namespace acmod {

template <class V> struct LastLookup {
    const void* key = nullptr;
    const V* value = nullptr;
    const V* find(const void* k) const { return k && k == key ? value : nullptr; }
    void remember(const void* k, const V* v) {
        key = k;
        value = v;
    }
    void forget() {
        key = nullptr;
        value = nullptr;
    }
};

}  // namespace acmod
