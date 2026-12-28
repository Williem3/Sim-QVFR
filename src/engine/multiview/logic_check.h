// The service's pure parts: slice 1's freshness, and the check of the focus image against the eye. A part of
// d3d12_multiview_logic.h (include that one).
#pragma once

#include "logic_focus_aa.h"

namespace simqvfr::mv12 {

// ---- slice 1's freshness: decided by D3D12 semantics (the writes the API shows), never by a game's pass order ----
// Each room texture's slice 0 and slice 1 last writes, as a sequence of write events: a draw with it bound as a target,
// a UAV in a dispatch's tables, a copy, resolve or clear into it, or a write state entered and left with no write seen
// in between while work whose writes we can't enumerate ran (an unseen writer: a library's own, e.g. NGX, which sees one
// layer; a state round trip with no such work is no write). A pass that reads slice 1 while it is behind slice 0 reads
// stale focus content.
inline bool write_state(D3D12_RESOURCE_STATES s) {
    return (s & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                 D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST |
                 D3D12_RESOURCE_STATE_RESOLVE_DEST)) != 0;
}
constexpr char kUnseenWriter[] =
    "the UAV state entered and left with no write seen while work we can't read ran (a library's own, e.g. NGX's)";
struct SliceWrites {
    uint64_t slice0 = 0, slice1 = 0;  // the sequence of each slice's last write
    const void* writer = nullptr;     // slice 0's last writer that slice 1 didn't follow (a pipeline; null: none seen)
    const char* why = nullptr;        // ... why it stayed single
    bool open = false;                // a write state entered, no write seen since
    const void* from = nullptr;       // lineage: the room texture slice 0's last single write came from
    uint32_t fromSamples = 0;         // ... its samples (a multisampled source is resolved)
    const void* openFrom = nullptr;   // the input made readable when the write window opened
    uint32_t openFromSamples = 0;
    uint64_t openUnknown = 0;  // the count of work with writes not enumerated, when it opened
};
inline bool slice1_stale(const SliceWrites& w) {
    return w.slice0 > w.slice1;
}
inline void slice_written(SliceWrites& w, uint64_t seq, bool both, const void* writer = nullptr,
                          const char* why = nullptr, const void* from = nullptr, uint32_t fromSamples = 0) {
    w.slice0 = seq;
    w.open = false;
    if (both) {
        w.slice1 = seq;
        w.writer = nullptr;
        w.why = nullptr;
        w.from = nullptr;
        w.fromSamples = 0;
    } else {
        w.writer = writer;
        w.why = why;
        w.from = from;
        w.fromSamples = fromSamples;
    }
}
// A transition of slice 0: into the UAV state opens a window (only a UAV can be written by work we don't see: a render
// target needs a bind, a copy a call, both seen); out of it with no write seen in it, while work whose writes we can't
// enumerate ran (`unknown`: a running count of it), is an unseen writer's write of slice 0 (true). `from`: a room
// texture made readable in the same barrier call (its input; the one made readable as the window opened is preferred).
inline bool slice_transition(SliceWrites& w, uint64_t seq, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
                             uint64_t unknown, const void* from = nullptr, uint32_t fromSamples = 0) {
    constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!(before & kUav) && (after & kUav)) {
        w.open = true;
        w.openFrom = from;
        w.openFromSamples = fromSamples;
        w.openUnknown = unknown;
        return false;
    }
    if ((before & kUav) && !(after & kUav) && w.open && unknown == w.openUnknown) {
        w.open = false;  // (a round trip: nothing ran that could have written it unseen)
        return false;
    }
    if ((before & kUav) && !(after & kUav) && w.open) {
        const bool atOpen = w.openFrom != nullptr;
        slice_written(w, seq, false, nullptr, kUnseenWriter, atOpen ? w.openFrom : from,
                      atOpen ? w.openFromSamples : fromSamples);
        return true;
    }
    return false;
}
// ---- the check ([experiment] ace_multiview_check): readbacks of the focus image and the eye, judged on the CPU ----
// A texel's colour as its bytes hold it (display-encoded bytes stay encoded: the focus and the eye compared as stored)
// and its size; 0: a format the check doesn't read.
inline float half_float(uint16_t h) {
    const uint32_t e = (h >> 10) & 31, m = h & 1023;
    const float v = e == 0    ? std::ldexp(static_cast<float>(m), -24)
                    : e == 31 ? 65504.0f
                              : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return h & 0x8000 ? -v : v;
}
inline float small_float(uint32_t bits, uint32_t mantissa) {  // R11G11B10's unsigned 6- and 5-bit mantissas
    const uint32_t e = bits >> mantissa, m = bits & ((1u << mantissa) - 1);
    if (e == 31) return 65000.0f;
    return e == 0 ? std::ldexp(static_cast<float>(m), -14 - static_cast<int>(mantissa))
                  : std::ldexp(static_cast<float>(m | (1u << mantissa)),
                               static_cast<int>(e) - 15 - static_cast<int>(mantissa));
}
inline uint32_t texel_rgb(DXGI_FORMAT f, const uint8_t* p, float (&rgb)[3]) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            for (int c = 0; c < 3; ++c) rgb[c] = p[c] / 255.0f;
            return 4;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            for (int c = 0; c < 3; ++c) rgb[c] = p[2 - c] / 255.0f;
            return 4;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: {
            uint32_t v;
            std::memcpy(&v, p, 4);
            for (int c = 0; c < 3; ++c) rgb[c] = ((v >> (10 * c)) & 1023) / 1023.0f;
            return 4;
        }
        case DXGI_FORMAT_R11G11B10_FLOAT: {
            uint32_t v;
            std::memcpy(&v, p, 4);
            rgb[0] = small_float(v & 2047, 6);
            rgb[1] = small_float((v >> 11) & 2047, 6);
            rgb[2] = small_float(v >> 22, 5);
            return 4;
        }
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: {
            uint16_t h[3];
            std::memcpy(h, p, 6);
            for (int c = 0; c < 3; ++c) rgb[c] = half_float(h[c]);
            return 8;
        }
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            std::memcpy(rgb, p, 12);
            return 16;
        default:
            return 0;
    }
}
inline float luma(const float (&rgb)[3]) {
    return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
}
// The check's verdict on the focus against the eye at the box edge: their mean luma's ratio within 0.9-1.1, or within
// kCheckFloor of each other (a ratio alone over-reads a dim scene: 0.030 against 0.036 is 0.83); both near black,
// under 0.02: no verdict, in range. `bad` counts checks out of range in a row; past `most` the focus image is held.
constexpr double kCheckFloor = 0.02;
inline bool check_ratio(double focus, double eye, double& ratio, uint32_t& bad, uint32_t most) {
    ratio = eye > 1e-6 ? focus / eye : (focus > 1e-6 ? 99.0 : 1.0);
    const bool dark = focus < 0.02 && eye < 0.02;
    const bool close = std::fabs(focus - eye) <= kCheckFloor;
    bad = dark || close || (ratio >= 0.9 && ratio <= 1.1) ? 0 : bad + 1;
    return bad >= most;
}

// How a stale slice 1 is filled from its lineage's slice 1 just before a pass reads it: a multisampled source resolved
// into a single-sample room, a source of the same samples copied; formats that resolve or copy into each other only.
enum class SliceFill { kNone, kResolve, kCopy };
inline SliceFill slice_fill(uint32_t fromSamples, DXGI_FORMAT from, uint32_t toSamples, DXGI_FORMAT to) {
    if (!fromSamples || !toSamples || !copy_compatible(from, to)) return SliceFill::kNone;
    if (fromSamples > 1 && toSamples == 1) return SliceFill::kResolve;
    if (fromSamples == toSamples) return SliceFill::kCopy;
    return SliceFill::kNone;
}
inline const char* slice_fill_name(SliceFill f) {
    return f == SliceFill::kResolve ? "resolve" : f == SliceFill::kCopy ? "copy" : "none";
}

// The nearest fresh ancestor a stale slice 1 is filled from: up the room texture's lineage (slice 0's last single
// writer's input, or the room made readable as an unseen writer's window opened) past ancestors whose slice 1 is stale
// too, to the first fresh one. Each step must be of a format that copies into the target (a step of another format is
// other content); a cycle or kFillHops steps stop it. `lookup(resource, node)`: a room texture's state, false if none.
struct FillNode {
    SliceWrites w;
    uint32_t samples = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};
constexpr uint32_t kFillHops = 6;
template <class Lookup>
inline const void* fill_walk(const void* target, const void* from, uint32_t toSamples, DXGI_FORMAT toFormat,
                             Lookup&& lookup, const void* (&path)[kFillHops], uint32_t& hops, const char*& why) {
    hops = 0;
    for (const void* at = from; hops < kFillHops;) {
        if (!at) {
            why = hops ? "no fresh ancestor (the last stale one has no lineage)"
                       : "no lineage (slice 0's writer read no room texture that copies or resolves into it)";
            return nullptr;
        }
        if (at == target || std::find(path, path + hops, at) != path + hops) {
            why = "its lineage runs in a cycle with no fresh room in it";
            return nullptr;
        }
        FillNode n;
        if (!lookup(at, n)) {
            why = "an ancestor that is no room texture now";
            return nullptr;
        }
        path[hops++] = at;
        if (!copy_compatible(n.format, toFormat)) {
            why = "its nearest ancestor is of a format that doesn't copy into it (other content)";
            return nullptr;
        }
        if (!slice1_stale(n.w)) {
            if (slice_fill(n.samples, n.format, toSamples, toFormat) == SliceFill::kNone) {
                why = "its nearest fresh ancestor's samples don't resolve or copy into it";
                return nullptr;
            }
            return at;
        }
        at = n.w.from;
    }
    why = "no fresh ancestor within the steps followed";
    return nullptr;
}

// The frame's pass graph: what each pass wrote from what it read (textures by identity, room or not), so a stale read
// holds the focus image only when it feeds the image the final pass makes (the root, kFinalRoot's inputs), by this
// frame's and last frame's edges (lists recorded across a frame boundary keep their edges).
inline const void* final_root() {
    static const int root = 0;
    return &root;
}
struct PassGraph {
    struct Edge {
        const void* out;
        const void* in;
    };
    struct Stale {
        const void* reader = nullptr;  // (the pass: its pipeline)
        const void* room = nullptr;    // the room texture read stale
        const void* outs[6] = {};      // what the pass wrote (final_root() for the final pass)
        uint32_t nOuts = 0;
    };
    static constexpr size_t kMostEdges = 4096, kMostStale = 256;
    struct EdgeHash {
        size_t operator()(const std::pair<const void*, const void*>& e) const {
            return std::hash<const void*>()(e.first) * 1099511628211ull ^ std::hash<const void*>()(e.second);
        }
    };
    std::vector<Edge> now, last;
    std::unordered_set<std::pair<const void*, const void*>, EdgeHash> nowKeys;  // (now's, each pass adds its own again)
    std::vector<Stale> stale;
    bool full = false, lastFull = false;  // (an edge dropped: no read judged off the path while it counts)
    void wrote(const void* out, const void* in) {
        if (!out || !in || out == in) return;
        if (now.size() >= kMostEdges) {
            full = true;
            return;
        }
        if (!nowKeys.insert({out, in}).second) return;
        now.push_back({out, in});
    }
    void read_stale(const Stale& s) {
        if (stale.size() < kMostStale) stale.push_back(s);
    }
    bool rooted() const {
        if (full || lastFull) return false;
        auto has = [](const std::vector<Edge>& v) {
            return std::any_of(v.begin(), v.end(), [](const Edge& e) { return e.out == final_root(); });
        };
        return has(now) || has(last);
    }
    // Whether `s`'s pass feeds the root; `path`: the root, the textures between, the pass's output, the room read.
    bool feeds(const Stale& s, std::vector<const void*>& path) const {
        path.clear();
        std::vector<const void*> seen{final_root()}, parent{nullptr};
        for (size_t i = 0; i < seen.size(); ++i) {
            const void* at = seen[i];
            if (std::find(s.outs, s.outs + s.nOuts, at) != s.outs + s.nOuts) {
                for (size_t k = i; k != SIZE_MAX;) {
                    path.insert(path.begin(), seen[k]);
                    const void* p = parent[k];
                    k = p ? static_cast<size_t>(std::find(seen.begin(), seen.end(), p) - seen.begin()) : SIZE_MAX;
                }
                path.push_back(s.room);
                return true;
            }
            for (const std::vector<Edge>* v : {&now, &last})
                for (const Edge& e : *v)
                    if (e.out == at && std::find(seen.begin(), seen.end(), e.in) == seen.end()) {
                        seen.push_back(e.in);
                        parent.push_back(at);
                    }
        }
        return false;
    }
    // The nearest texture at or above `from` (what it was written from, and so on, breadth first over this frame's and
    // last frame's edges) that `pred` takes; null if none in `most` nodes. `path`: `from` first, the one found last.
    template <class Pred>
    const void* ancestor(const void* from, Pred&& pred, std::vector<const void*>* path = nullptr,
                         size_t most = 256) const {
        if (path) path->clear();
        if (!from) return nullptr;
        std::vector<const void*> seen{from};
        std::vector<size_t> parent{SIZE_MAX};
        for (size_t i = 0; i < seen.size() && i < most; ++i) {
            if (pred(seen[i])) {
                if (path)
                    for (size_t k = i; k != SIZE_MAX; k = parent[k]) path->insert(path->begin(), seen[k]);
                return seen[i];
            }
            for (const std::vector<Edge>* v : {&now, &last})
                for (const Edge& e : *v)
                    if (e.out == seen[i] && std::find(seen.begin(), seen.end(), e.in) == seen.end()) {
                        seen.push_back(e.in);
                        parent.push_back(i);
                    }
        }
        return nullptr;
    }
    void next_frame() {
        last = std::move(now);
        now.clear();
        nowKeys.clear();
        stale.clear();
        lastFull = full;
        full = false;
    }
};

// A value logged once (the last N kept): values that come back in turn (a swap chain's images, two textures an index
// names in turn) aren't logged every frame.
template <class T, size_t N>
struct SeenOnce {
    std::array<T, N> items{};
    size_t next = 0, n = 0;
    bool first(const T& x) {
        for (size_t i = 0; i < n; ++i)
            if (items[i] == x) return false;
        items[next++ % N] = x;
        n = std::min(n + 1, N);
        return true;
    }
};

// The chain off: a final pass whose input is display-referred (an LDR pass after the tonemap, such as FXAA) can't be fed
// the HDR scene copy. Its display tail: the display-referred rooms on its input's lineage (`rooms`, the input first),
// each made again on slice 1, and the HDR textures the first of them reads (`heads`: the tonemap's input, fed from the
// scene copy). `why` (a full refusal text) when the lineage can't be followed.
// What a display-referred texture on the final pass's lineage is to its display tail: a room (its slice 1 drawn), an
// atlas-size texture outside the room (a texture of ours holds its focus views), a side input of another size (a
// colour LUT, a noise or vignette texture: the same for both eyes, read as it is and not followed), the eyes at another
// scale of the atlas (refused: read in the eye layout at focus coordinates), or one ours can't stand in for (an array,
// multisampled, depth: refused).
enum class TailNode { kRoom, kOurs, kSide, kScaled, kNo };
inline const char* tail_node_name(TailNode k) {
    switch (k) {
        case TailNode::kRoom:
            return "a room";
        case TailNode::kOurs:
            return "atlas-size, not a room: a texture of ours holds its focus views";
        case TailNode::kSide:
            return "a side input of another size (read as it is)";
        case TailNode::kScaled:
            return "the eyes at another scale of the atlas";
        default:
            return "atlas-size but no texture of ours can stand in (an array, multisampled or depth)";
    }
}
struct DisplayTail {
    std::vector<const void*> rooms;  // the nodes followed (rooms and ours), the input first
    std::vector<TailNode> kinds;     // each one's kind (kRoom or kOurs)
    std::vector<const void*> sides;  // side inputs skipped
    std::vector<const void*> heads;
    const void* blocker = nullptr;  // the node that refused it (`why`), if one did
    const char* why = nullptr;
};
inline bool scene_feed_mismatch(DXGI_FORMAT input, DXGI_FORMAT scene) {
    return display_referred(input) && colour_rank(scene) > 0 && !display_referred(scene);
}
// `kindOf(x)`: the TailNode of a display-referred texture x (the caller's sizes and rooms).
template <class KindOf, class FormatOf>
DisplayTail display_tail(const PassGraph& g, const void* input, KindOf&& kindOf, FormatOf&& formatOf, size_t most = 8) {
    DisplayTail t;
    std::vector<const void*> todo{input};
    for (size_t i = 0; i < todo.size(); ++i) {
        const void* x = todo[i];
        const TailNode k = kindOf(x);
        if (k == TailNode::kSide && i) {  // (a side input of a tail pass: not the image's lineage)
            t.sides.push_back(x);
            continue;
        }
        if (k != TailNode::kRoom && k != TailNode::kOurs) {
            t.blocker = x;
            t.why =
                k == TailNode::kScaled
                    ? "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and a "
                      "display-referred texture on its lineage holds the eyes at another scale of the atlas"
                : k == TailNode::kSide
                    ? "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and isn't "
                      "the atlas's size"
                    : "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and an "
                      "atlas-size display-referred texture on its lineage can't be stood in for (an array, "
                      "multisampled or depth)";
            return t;
        }
        t.rooms.push_back(x);
        t.kinds.push_back(k);
        if (t.rooms.size() > most) {
            t.blocker = x;
            t.why =
                "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and more than 8 "
                "display-referred passes stand between it and the HDR image";
            return t;
        }
        bool written = false;
        for (const std::vector<PassGraph::Edge>* v : {&g.now, &g.last})
            for (const PassGraph::Edge& e : *v) {
                if (e.out != x || e.in == final_root()) continue;
                written = true;
                const DXGI_FORMAT f = formatOf(e.in);
                if (display_referred(f)) {
                    if (std::find(todo.begin(), todo.end(), e.in) == todo.end()) todo.push_back(e.in);
                } else if (colour_rank(f) > 0 && std::find(t.heads.begin(), t.heads.end(), e.in) == t.heads.end()) {
                    t.heads.push_back(e.in);
                }
            }
        if (!written) {
            t.blocker = x;
            t.why =
                "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and a pass on "
                "its lineage wasn't seen (no draw or dispatch into it this frame or last)";
            return t;
        }
    }
    if (t.heads.empty())
        t.why =
            "its input is display-referred (a pass after the tonemap) while the scene copy is HDR, and no HDR image is "
            "read on its lineage (the tonemap not seen)";
    return t;
}

// The focus views' jitter for their upscaler. An eye's jitter (as the game tells its upscaler, in eye pixels; `drawnX`
// the share of x the game really draws: ACE's single-pass stereo draws half) reaches the focus views scaled by the
// density, since the remap scales the geometry. Mode 0 (scaled): the focus pass draws as it is, the upscaler is told
// the eye's jitter x density (exact, but past half a focus pixel at a density over 1). Mode 1 (swap): the focus pass
// is shifted by our own sub-pixel sequence less the eye's predicted jitter x density (`sign`: how a jitter moves the
// geometry, x right / y down, +1 or -1), and the upscaler told ours plus what the prediction missed.
inline float halton(uint32_t i, uint32_t base) {
    float f = 1, r = 0;
    for (; i; i /= base) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
    }
    return r;
}
inline void own_jitter(uint64_t frame, float (&out)[2]) {  // 8 phases of Halton(2, 3), in [-0.5, 0.5)
    const uint32_t i = static_cast<uint32_t>(frame % 8) + 1;
    out[0] = halton(i, 2) - 0.5f;
    out[1] = halton(i, 3) - 0.5f;
}
// The eye's next jitter from its history: the shortest period (1-64) the last two periods repeat; false: none found.
struct JitterHistory {
    std::vector<float> v;  // x, y pairs, the oldest first (at most 256 pairs)
    void add(float x, float y) {
        if (v.size() >= 512) v.erase(v.begin(), v.begin() + 2);
        v.push_back(x);
        v.push_back(y);
    }
    bool predict(float (&out)[2]) const {
        const size_t n = v.size() / 2;
        for (size_t p = 1; p <= 64 && 2 * p <= n; ++p) {
            bool same = true;
            for (size_t i = n - p; i < n && same; ++i)
                same = std::fabs(v[2 * i] - v[2 * (i - p)]) < 1e-5f &&
                       std::fabs(v[2 * i + 1] - v[2 * (i - p) + 1]) < 1e-5f;
            if (same) {
                out[0] = v[2 * (n - p)];
                out[1] = v[2 * (n - p) + 1];
                return true;
            }
        }
        return false;
    }
};
// The shift the focus pass draws (mode 1), from our jitter and the eye's predicted one (as told, eye pixels).
inline void focus_shift(const float (&own)[2], const float (&predicted)[2], float drawnX, const float (&density)[2],
                        const float (&sign)[2], float (&shift)[2]) {
    shift[0] = sign[0] * (own[0] - density[0] * drawnX * predicted[0]);
    shift[1] = sign[1] * (own[1] - density[1] * predicted[1]);
}
// The jitter the focus upscaler is told (NGX's convention, focus pixels): mode 0 the eye's scaled; mode 1 ours plus
// the eye's jitter the prediction missed, scaled.
inline void focus_told_jitter(int mode, const float (&eye)[2], const float (&own)[2], const float (&predicted)[2],
                              float drawnX, const float (&density)[2], float (&told)[2]) {
    const float dx = drawnX * (eye[0] - (mode ? predicted[0] : 0.0f)), dy = eye[1] - (mode ? predicted[1] : 0.0f);
    told[0] = (mode ? own[0] : 0.0f) + density[0] * dx;
    told[1] = (mode ? own[1] : 0.0f) + density[1] * dy;
}

// Focus quality (ace_multiview_focus_jitter): our own jitter for focus views drawn below their output size, in
// `phases` phases of Halton(2, 3) (dlss::jitter_phases: 18, 24, 32 at 67, 58, 50%), in [-0.5, 0.5).
inline void focus_own_jitter(uint64_t frame, uint32_t phases, float (&out)[2]) {
    const uint32_t i = static_cast<uint32_t>(frame % (phases ? phases : 8u)) + 1;
    out[0] = halton(i, 2) - 0.5f;
    out[1] = halton(i, 3) - 0.5f;
}
// The focus pass's shift (focus pixels, x right, y down: how far its geometry moves, the core's jitter convention):
// ours less the eye's predicted jitter (eye pixels as drawn) scaled into the focus view, so the two add up to ours.
inline void focus_core_shift(const float (&own)[2], const float (&predicted)[2], const float (&density)[2],
                             float (&shift)[2]) {
    for (int c = 0; c < 2; ++c) shift[c] = own[c] - density[c] * predicted[c];
}
// The jitter the focus upscaler is told: the eye's (as drawn) x density plus the shift the image's slot drew.
inline void focus_told_shifted(const float (&eye)[2], const float (&density)[2], const float (&shift)[2],
                               float (&told)[2]) {
    for (int c = 0; c < 2; ++c) told[c] = density[c] * eye[c] + shift[c];
}
// Rows 2-5 (remap_rows' pixel maps) moved with the shift: a focus pixel shows the eye's point `shift` focus pixels
// back (eyeOrigin -= shift x inv), so a screen-mask read lands on the eye pixel the geometry there came from.
inline void shift_pixel_rows(const Geometry& g, float (&rows)[kRows * 4]) {
    if (!g.coreShift) return;
    for (int e = 0; e < 2; ++e) {
        float* map = rows + 8 + 8 * e;
        map[2] -= g.shift[e][0] * map[4];
        map[3] -= g.shift[e][1] * map[5];
    }
}
// The same for a per-eye twin's rows (per_eye_rows: rows 2-3 hold `eye`'s map).
inline void shift_per_eye_rows(const Geometry& g, int eye, float (&rows)[kRows * 4]) {
    if (!g.coreShift || eye < 0 || eye > 1) return;
    rows[10] -= g.shift[eye][0] * rows[12];
    rows[11] -= g.shift[eye][1] * rows[13];
}
// Which slot drew the focus image an upscaler call takes: the slots of the focus draws submitted since the last call
// (bits, `latest` the last one; ShiftSlotsSubmitted), one image drawn with two slots that carry different shifts
// counted as mixed; past kMixedLimit of them the core's jitter is off for the session (ACE's kept). (list_slot gives
// the slot now: a game that records across our frame call can draw one image with two.)
struct FocusShiftWatch {
    static constexpr uint64_t kMixedLimit = 8;
    uint32_t drawn = UINT32_MAX;  // the slot the last image was drawn with
    uint64_t mixed = 0;
    bool fallback = false;
    // `differ`: whether two of the `used` slots' shifts differ. Returns the slot to tell (UINT32_MAX: none yet).
    uint32_t take(uint32_t used, uint32_t latest, bool differ, bool& mixedNow) {
        mixedNow = (used & (used - 1)) != 0 && differ;
        if (mixedNow && ++mixed > kMixedLimit) fallback = true;
        if (used) drawn = latest;
        return drawn;
    }
};
// The slots an upscaler trigger's image was drawn with, in submission order: each list keeps its focus draws' slots,
// added here as it is submitted; the trigger's own submission takes them with its list's slots before the trigger.
// A list recorded early for the next frame counts only once submitted, so it never mixes into this frame's image.
struct ShiftSlotsSubmitted {
    uint32_t pending = 0, last = UINT32_MAX;
    void add(uint32_t slots, uint32_t lastSlot) {
        if (!slots) return;
        pending |= slots;
        last = lastSlot;
    }
    void take(uint32_t listSlots, uint32_t listLast, uint32_t& used, uint32_t& latest) {
        add(listSlots, listLast);
        used = pending;
        latest = last;
        pending = 0;
    }
};

// The jitter check (focus quality below DLAA): how far the slot's clip rows move focus view `eye`'s geometry (focus
// pixels, x right, y down), read back from remap_rows against the same geometry unshifted.
inline void focus_row_displacement(const Geometry& g, int eye, float (&d)[2]) {
    d[0] = d[1] = 0.0f;
    if (eye < 0 || eye > 1 || !g.focusW || !g.focusH) return;
    Geometry plain = g;
    plain.shift[0][0] = plain.shift[0][1] = plain.shift[1][0] = plain.shift[1][1] = 0.0f;
    float a[kRows * 4], b[kRows * 4];
    remap_rows(g, true, a);
    remap_rows(plain, true, b);
    d[0] = (a[4 * eye + 2] - b[4 * eye + 2]) * 0.5f * static_cast<float>(g.focusW);
    d[1] = -(a[4 * eye + 3] - b[4 * eye + 3]) * 0.5f * static_cast<float>(g.focusH);
}
// The image's real displacement (the slot's rows plus the eye's measured jitter, scaled into the focus view) against the
// jitter told: the larger axis's gap in focus pixels.
inline float focus_jitter_gap(const float (&rowDisp)[2], const float (&measured)[2], const float (&density)[2],
                              const float (&told)[2], float (&displacement)[2]) {
    float gap = 0.0f;
    for (int c = 0; c < 2; ++c) {
        displacement[c] = rowDisp[c] + density[c] * measured[c];
        gap = std::max(gap, std::fabs(told[c] - displacement[c]));
    }
    return gap;
}
// The jitter check's watch: a few lines per eye and per mode (a render scale), each disagreement counted; past
// kDisagreeLimit the core's jitter is off for the session (the game's kept).
struct FocusJitterWatch {
    static constexpr uint32_t kLinesPerMode = 3;
    static constexpr uint64_t kDisagreeLimit = 3;
    static constexpr float kTolerance = 0.05f;  // focus px
    float mode = -1.0f;
    uint32_t lines[2] = {};
    uint64_t checked = 0, disagreed = 0;
    bool fallback = false;
    // Returns whether to log this check; `fellBack` true on the check that turned the core's jitter off.
    bool note(int eye, float renderScale, bool agree, bool& fellBack) {
        fellBack = false;
        if (renderScale != mode) mode = renderScale, lines[0] = lines[1] = 0;
        ++checked;
        if (!agree && ++disagreed >= kDisagreeLimit && !fallback) fallback = fellBack = true;
        const bool say = lines[eye & 1] < kLinesPerMode || (!agree && disagreed <= kDisagreeLimit);
        if (say) ++lines[eye & 1];
        return say;
    }
};

// Objects a list recorded before may still use (a texture or feature replaced on a size change): kept until a count
// the caller advances as the GPU moves on (evaluations, frames) has passed their due, then handed back to be released.
template <typename T>
struct RetireQueue {
    std::vector<std::pair<uint64_t, T>> held;
    void retire(T t, uint64_t due) { held.emplace_back(due, std::move(t)); }
    std::vector<T> due(uint64_t now) {
        std::vector<T> out;
        for (size_t i = 0; i < held.size();)
            if (held[i].first <= now) {
                out.push_back(std::move(held[i].second));
                held[i] = std::move(held.back());
                held.pop_back();
            } else {
                ++i;
            }
        return out;
    }
};

}  // namespace simqvfr::mv12
