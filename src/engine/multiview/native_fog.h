#pragma once
#include <cstdint>
#include <cmath>
namespace simqvfr::mv12::fog_native {
// Only the SPS readers seen in the Fuji trace have been checked against the current pass layout.
// Matched ZG SPS draw hashes with one unmodified 3D tap, b1[90].w, b1[98] UV and b0[95] depth.
// Per-eye pipelines never request this rewrite. Original table and exact source index still required.
inline unsigned surface(uint64_t hash) {
    switch (hash) {
        case 0x0c0873a07d1af8b2ull:
            return 1;
        case 0x1026f025aca8cc40ull:
            return 2;
        case 0x144144b747943a21ull:
            return 3;
        case 0x1c3cc64da8763b36ull:
            return 4;
        case 0x1e6d8d6046b56984ull:
            return 5;
        case 0x239f01a043cfcd67ull:
            return 6;
        case 0x3587c0f2d5908affull:
            return 7;
        case 0x5beae50f97095f54ull:
            return 8;
        case 0x6b3e7a48c71f8c39ull:
            return 9;
        case 0x75d351842795eb55ull:
            return 10;
        case 0xb3f549bd2e82618cull:
            return 11;
        case 0xb7e7e8cf02d0798eull:
            return 12;
        case 0xba611956f8a03139ull:
            return 13;
        case 0xe6bba09969258ea0ull:
            return 14;
        case 0xe91bc744c33fc74eull:
            return 15;
        case 0xfe2ac43a229e0493ull:
            return 16;
        default:
            return 0;
    }
}
inline unsigned taps(uint64_t hash) {
    if (surface(hash)) return 1;
    switch (hash) {
        case 0x25e607c0c2c8c8c3ull:
        case 0xcc7e889f92e82b40ull:
        case 0xa9883bb1de539357ull:
        case 0xf0362325c6f136fbull:
        case 0xd2074a1413bd7892ull:
        case 0xe8c01d6105aa04cbull:
        case 0x592a425c67bada67ull:
            return 1;
        case 0xcf5ed7caabed752cull:
            return 3;
        default:
            return 0;
    }
}
// These per-eye pipelines supply observations only. Never route them through the stereo transform.
inline bool observeEye(uint64_t hash) {
    switch (hash) {
        case 0xba611956f8a03139ull:
        case 0x513b4eba5b19acd9ull:
        case 0x22a5273b66ab9224ull:
        case 0x144144b747943a21ull:
        case 0x769fb877f2503fcdull:
        case 0x430f1387e2b49d9cull:
        case 0xe91bc744c33fc74eull:
        case 0x460dd983707f74a8ull:
            return true;
        default:
            return taps(hash) != 0;
    }
}
struct Producer {
    uintptr_t injected = 0, integrated = 0, output = 0;
    float center = 0;
};
struct Candidate {
    uintptr_t resource = 0;
    uint32_t index = 0, born = 0, written = 0;
};
inline bool fresh(const Candidate& c, uint32_t sampled) {
    return c.resource && c.index > 1 && c.index < 131072 && c.born && c.written > c.born && c.written < sampled;
}
inline bool match(const Producer (&p)[2], const Candidate& l, const Candidate& r, uint32_t sampled) {
    if (!fresh(l, sampled) || !fresh(r, sampled) || l.resource == r.resource || l.index == r.index) return false;
    if (!p[0].injected || !p[1].injected || p[0].injected == p[1].injected) return false;
    for (const auto& a : p)
        if (!std::isfinite(a.center) || a.injected != a.integrated || a.output == p[0].injected ||
            a.output == p[1].injected)
            return false;
    if (std::abs(p[0].center + p[1].center) > 0.001f || std::abs(p[0].center) > 1.0f) return false;
    const int left = p[0].center < 0 ? 0 : 1;
    return p[left].center < -0.0001f && p[1 - left].center > 0.0001f && p[left].output == l.resource &&
           p[1 - left].output == r.resource;
}
inline bool same(const Candidate& old, const Candidate& now) {
    return old.resource == now.resource && old.index == now.index && old.born == now.born && old.written == now.written;
}
}  // namespace simqvfr::mv12::fog_native
