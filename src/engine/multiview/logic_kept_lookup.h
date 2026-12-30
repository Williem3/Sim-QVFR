// A thread's last few answers of a locked map lookup, kept while the map's generation is unchanged: a hook that asks
// the same key several times a call (a command signature's layout) takes the map's lock once. The writer bumps the
// generation under its lock after every change; the answer read under the reader's lock is kept with the generation
// read there, so a kept answer is the map's as long as no write came after it. Checked offline
// (tests/multiview/logic_pure.cpp).
#pragma once

#include <cstdint>

namespace simqvfr::mv12 {

template <class Key, class Value, int N = 4>
struct KeptLookup {
    struct Entry {
        Key key{};
        uint64_t gen = UINT64_MAX;  // (no generation reaches it: empty)
        bool found = false;
        Value value{};
    };
    Entry kept[N];
    int next = 0;
    uint64_t asked = 0;  // map reads (the misses), for the tests

    // `gen` the map's generation now; `read(key, value, genAtRead)` the locked lookup (true: found), giving the
    // generation it read under the lock.
    template <class Read>
    bool get(const Key& key, uint64_t gen, Value& out, Read&& read) {
        for (const Entry& e : kept)
            if (e.gen == gen && e.key == key) {
                if (e.found) out = e.value;
                return e.found;
            }
        Entry& e = kept[next];
        next = (next + 1) % N;
        ++asked;
        uint64_t at = UINT64_MAX;
        e.found = read(key, e.value, at);
        e.key = key, e.gen = at;
        if (e.found) out = e.value;
        return e.found;
    }
};

}  // namespace simqvfr::mv12
