// The mirror of ACE's shader-visible heap (replay_mirror.cpp; replay_internal.h has the file map). ACE hands out the
// slots of its 131,072-descriptor bindless range as a ring: a 2.0 diag run saw its highest slot climb with every race
// load (87281, 96145, 109715, 117985, 131058) and start again at 14, so any slot of ours inside the range is written
// over sooner or later (focus tiles off after the third load). Past the range its shaders read descriptor 0 (their
// own rule: index < range ? index : 0; the room fix's focus views came out black).
//
// So our focus lists run on a heap of our own: a copy of ACE's, made with it at instance creation, that gets every
// descriptor ACE writes at the same index (through a CPU staging heap: a shader-visible heap can't be a copy source).
// Our own slots keep their place at the top of ACE's ranges, but only in the mirror: ACE's writes there still go into
// its own heap (its rendering is untouched) and are left out of the mirror's reserved blocks, so they can never reach
// ours. The cost: an ACE descriptor that sits at one of our indices reads ours in the focus views only (counted).
#pragma once

#include <algorithm>
#include <cstdint>

struct ID3D12DescriptorHeap;

namespace simqvfr {

// What needs no device (tests/ace_mirror_test.cpp).
namespace mirror_math {

struct Block {
    uint32_t first = 0, count = 0;  // count 0: none
};

// [first, first + count) less the reserved blocks: fn(from, n) for each part outside them, in order; returns how many
// of the count fall inside one.
template <class Fn> uint32_t outside(uint32_t first, uint32_t count, const Block* reserved, int blocks, Fn fn) {
    uint32_t inside = 0, at = first;
    const uint32_t end = first + count;
    while (at < end) {
        uint32_t next = end, stop = 0;
        for (int b = 0; b < blocks; ++b) {
            const Block& r = reserved[b];
            if (!r.count)
                continue;
            if (at >= r.first && at < r.first + r.count)
                stop = std::max(stop, r.first + r.count);  // `at` is in this block
            else if (r.first > at && r.first < next)
                next = r.first;
        }
        if (stop) {
            stop = std::min(stop, end);
            inside += stop - at;
            at = stop;
            continue;
        }
        fn(at, next - at);
        at = next;
    }
    return inside;
}

// CopyDescriptors' ranges walked side by side: fn(dest, src, n) for each run contiguous in both (sizes null: one
// descriptor a range, as D3D12 takes them). H is a handle type with a `ptr` member.
template <class H, class Fn>
void copy_runs(uint32_t destRanges, const H* dest, const uint32_t* destSizes, uint32_t srcRanges, const H* src,
               const uint32_t* srcSizes, uint64_t step, Fn fn) {
    uint32_t di = 0, si = 0, dAt = 0, sAt = 0;
    while (di < destRanges && si < srcRanges) {
        const uint32_t dn = destSizes ? destSizes[di] : 1, sn = srcSizes ? srcSizes[si] : 1;
        if (dAt >= dn) {
            ++di;
            dAt = 0;
            continue;
        }
        if (sAt >= sn) {
            ++si;
            sAt = 0;
            continue;
        }
        const uint32_t n = std::min(dn - dAt, sn - sAt);
        fn(dest[di].ptr + dAt * step, src[si].ptr + sAt * step, n);
        dAt += n;
        sAt += n;
    }
}

}  // namespace mirror_math

// At instance creation (before ACE makes its device): the descriptor heap and descriptor write hooks. ACE's
// shader-visible CBV/SRV/UAV heap (at least two bindless ranges) gets its staging copy and mirror as it is made.
void replay_mirror_early_hooks();

// The mirror of ACE's heap `ace`, null when it has none (no early hooks, or a heap the device refused).
ID3D12DescriptorHeap* replay_mirror_of(ID3D12DescriptorHeap* ace);

// Our block `which` (0 the bindless block, 1 the UAV block) in the mirror of `ace`: ACE's writes there stay out of it.
// A block that moves gets ACE's descriptors back where it was (from the staging copy).
void replay_mirror_reserve(ID3D12DescriptorHeap* ace, int which, uint32_t first, uint32_t count);

// The right eye's own haze (fix B): our descriptors at [first, first + count) (at most 64) of ACE's OWN heap. Once
// ACE writes one of them itself, replay_mirror_watch_hits has its bit (k = index - first) and ours there are gone.
// replay_mirror_our_write(true) around our own writes there (this thread), so they aren't taken for ACE's.
void replay_mirror_watch(uint32_t first, uint32_t count);
uint64_t replay_mirror_watch_hits();
void replay_mirror_our_write(bool on);

// Since the last call: descriptors ACE wrote that were mirrored, its writes into our reserved blocks, and the CPU time
// the mirroring took (ms).
struct MirrorWindow {
    uint64_t mirrored = 0, reservedHits = 0;
    double ms = 0;
};
MirrorWindow replay_mirror_window();

}  // namespace simqvfr
