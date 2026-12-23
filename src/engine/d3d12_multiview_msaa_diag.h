// Diagnostics of the four views under the game's MSAA ([experiment] ace_multiview_resolve_census,
// ace_multiview_msaa_trace) and the slice-1 trial switch (ace_multiview_live_slice1_msaa). Pure logic (no D3D12
// calls): what a resolve's two textures are to the eye atlas, the bounded table of distinct resolves, and whether
// slice-1 mode counts the multisampled rooms. (recon: ace/multiview-msaa)
#pragma once

#include <cstddef>
#include <cstdint>

namespace simqvfr::mv12 {

// What a resolve's source or destination is: a room texture, a texture outside the rooms of one eye's or the whole
// atlas's size (the launch eye), or anything else.
enum class ResolveKind : uint8_t { kRoom, kEyeSize, kAtlasSize, kOther };
inline const char* resolve_kind_name(ResolveKind k) {
    switch (k) {
        case ResolveKind::kRoom:
            return "room";
        case ResolveKind::kEyeSize:
            return "eye-size non-room";
        case ResolveKind::kAtlasSize:
            return "atlas-size non-room";
        case ResolveKind::kOther:
            return "other";
    }
    return "?";
}
inline ResolveKind resolve_kind(bool room, uint64_t w, uint32_t h, uint32_t eyeW, uint32_t eyeH) {
    if (room) return ResolveKind::kRoom;
    if (eyeW && eyeH && h == eyeH) {
        if (w == eyeW) return ResolveKind::kEyeSize;
        if (w == 2ull * eyeW) return ResolveKind::kAtlasSize;
    }
    return ResolveKind::kOther;
}

// One distinct resolve: its two kinds, the source's size and sample count, the format asked, a region or the whole.
struct ResolveKey {
    ResolveKind src = ResolveKind::kOther, dst = ResolveKind::kOther;
    uint64_t w = 0;
    uint32_t h = 0, samples = 0, format = 0;
    bool region = false;
    bool operator==(const ResolveKey& o) const {
        return src == o.src && dst == o.dst && w == o.w && h == o.h && samples == o.samples && format == o.format &&
               region == o.region;
    }
};
// A small fixed table: kNew the first time a key is met (its line written), kSeen after; once full, a new key is
// kFullFirst the first time (the "table full" line, once) and kFull after. Never grows.
enum class ResolveSeen { kNew, kSeen, kFullFirst, kFull };
template <size_t N>
struct ResolveTable {
    ResolveKey keys[N];
    size_t n = 0;
    bool fullSaid = false;
    ResolveSeen add(const ResolveKey& k) {
        for (size_t i = 0; i < n; ++i)
            if (keys[i] == k) return ResolveSeen::kSeen;
        if (n < N) {
            keys[n++] = k;
            return ResolveSeen::kNew;
        }
        if (fullSaid) return ResolveSeen::kFull;
        fullSaid = true;
        return ResolveSeen::kFullFirst;
    }
};
inline constexpr size_t kResolveCensusKeys = 24;

// Slice-1 mode's view of the rooms (live_slice1_refused's `msaa`): multisampled rooms refuse it only with the off switch
// ([experiment] ace_multiview_live_slice1_msaa=0); on (the default) the eyes are drawn into the region in them by their
// own call, the game's per-eye resolves resized by the mod's rules, the focus views in slice 1 as at the launch size.
inline bool live_slice1_msaa_counts(bool msaaRooms, bool on) {
    return msaaRooms && !on;
}

}  // namespace simqvfr::mv12
