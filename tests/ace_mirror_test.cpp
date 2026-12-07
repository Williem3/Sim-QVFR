// Offline check of the mirror heap's bookkeeping (games/ace/replay_mirror.h): which of ACE's writes reach the mirror
// with our reserved blocks left out, and CopyDescriptors' ranges walked side by side as D3D12 pairs them.
#include <cstdint>
#include <utility>
#include <vector>

#include "games/ace/replay_mirror.h"
#include "test_util.h"

namespace {

using simqvfr::mirror_math::Block;

using Parts = std::vector<std::pair<uint32_t, uint32_t>>;

Parts parts_of(uint32_t first, uint32_t count, const Block (&reserved)[2], uint32_t* inside) {
    Parts out;
    *inside = simqvfr::mirror_math::outside(first, count, reserved, 2, [&](uint32_t from, uint32_t n) { out.emplace_back(from, n); });
    return out;
}

struct H {
    uint64_t ptr;
};
struct Run {
    uint64_t dest, src;
    uint32_t n;
    bool operator==(const Run& o) const { return dest == o.dest && src == o.src && n == o.n; }
};

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    // ACE's numbers from the diag runs: bindless range from 606208, our block its top 160 (737120..737279); the UAV
    // table from 475136, our 40 UAVs its top (566168..566207).
    const Block reserved[2] = {{737120, 160}, {566168, 40}};
    uint32_t inside = 0;

    Parts p = parts_of(14, 1000, reserved, &inside);
    check(p == Parts{{14, 1000}} && inside == 0, "a write below our blocks reaches the mirror whole");

    p = parts_of(737120, 2, reserved, &inside);
    check(p.empty() && inside == 2, "ACE's write into our block (737120..737121, the 3rd-load clash) stays out of the mirror");

    p = parts_of(737100, 200, reserved, &inside);
    check(p == Parts{{737100, 20}, {737280, 20}} && inside == 160,
          "a write across our block: the parts before and after it mirrored, our 160 left out");

    p = parts_of(566160, 737300 - 566160, reserved, &inside);
    check(p == Parts{{566160, 8}, {566208, 737120 - 566208}, {737280, 20}} && inside == 200,
          "a write across both blocks: three parts mirrored, our 200 left out");

    p = parts_of(737279, 1, reserved, &inside);
    check(p.empty() && inside == 1, "our block's last index is ours");
    p = parts_of(737280, 1, reserved, &inside);
    check(p == Parts{{737280, 1}} && inside == 0, "the index past our block is ACE's");

    const Block none[2] = {};
    p = parts_of(737120, 160, none, &inside);
    check(p == Parts{{737120, 160}} && inside == 0, "no block reserved yet: every write mirrored");

    // CopyDescriptors: dest ranges 3 + 2, src ranges 1 + 4 (step 32): runs where both are contiguous.
    const H dest[2] = {{1000}, {5000}}, src[2] = {{9000}, {7000}};
    const uint32_t destSizes[2] = {3, 2}, srcSizes[2] = {1, 4};
    std::vector<Run> runs;
    simqvfr::mirror_math::copy_runs(2u, dest, destSizes, 2u, src, srcSizes, 32, [&](uint64_t d, uint64_t s, uint32_t n) {
        runs.push_back({d, s, n});
    });
    check(runs == std::vector<Run>{{1000, 9000, 1}, {1032, 7000, 2}, {5000, 7064, 2}},
          "CopyDescriptors' ranges paired as D3D12 pairs them (3 + 2 against 1 + 4)");

    runs.clear();
    const H one[3] = {{100}, {200}, {300}};
    simqvfr::mirror_math::copy_runs(3u, one, nullptr, 1u, src, srcSizes + 1, 32, [&](uint64_t d, uint64_t s, uint32_t n) {
        runs.push_back({d, s, n});
    });
    check(runs == std::vector<Run>{{100, 9000, 1}, {200, 9032, 1}, {300, 9064, 1}},
          "no dest sizes: one descriptor a range");

    runs.clear();
    const uint32_t withEmpty[2] = {0, 2};
    simqvfr::mirror_math::copy_runs(2u, dest, withEmpty, 1u, src, srcSizes + 1, 32, [&](uint64_t d, uint64_t s, uint32_t n) {
        runs.push_back({d, s, n});
    });
    check(runs == std::vector<Run>{{5000, 9000, 2}}, "an empty dest range is skipped");
    return test_result();
}
