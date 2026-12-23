// The service's pure parts: per-eye draws, focus screen masks, DLSS per focus view and the focus views' temporal AA. A
// part of d3d12_multiview_logic.h (include that one).
#pragma once

#include "logic_post.h"

namespace simqvfr::mv12 {

// ---- F1b stage 2 (per eye): a draw into one eye made a second time into that eye's focus view ----

// The eye a per-eye pass draws: one viewport over exactly one eye of the atlas (the full height). False: another.
inline bool eye_of_viewport(const Geometry& g, const D3D12_VIEWPORT& vp, int& eye) {
    auto about = [](float a, double b) { return std::fabs(a - b) < 1.0; };
    if (!g.eyeW || !about(vp.TopLeftY, 0) || !about(vp.Height, g.eyeH) || !about(vp.Width, g.eyeW)) return false;
    for (int e = 0; e < 2; ++e)
        if (about(vp.TopLeftX, e * static_cast<double>(g.eyeW))) {
            eye = e;
            return true;
        }
    return false;
}

// A per-eye twin's constants (dxil_rewrite kPerEyeToPair and its kPixelFocusToEye at first focus viewport 1): row 0
// the eye's clip remap, rows 2-3 its focus view's pixel map, row 6.x the focus flag (1); rows 1, 4, 5 unused.
inline void per_eye_rows(const Geometry& g, int eye, float (&rows)[kRows * 4]) {
    float all[kRows * 4];
    remap_rows(g, true, all);
    std::memset(rows, 0, sizeof(rows));
    std::memcpy(rows, all + 4 * eye, 4 * sizeof(float));
    std::memcpy(rows + 8, all + 8 + 8 * eye, 8 * sizeof(float));
    rows[24] = 1.0f;
    rows[15] = all[15];  // (the store scale: not an eye's, both kept where its pixel shader reads them)
    rows[23] = all[23];
    rows[27] = all[27];
    rows[28] = all[28];
    rows[29] = all[29];
}

// ---- focus screen masks: a mask the game draws at its own scale of the atlas (a half-resolution one) ----

// The eye a per-eye pass draws into a target that holds both eyes side by side at some scale of the atlas (w x h of
// 2 eyeW x eyeH: a half-resolution mask is 1/2 each way, never assumed): one viewport over exactly one eye of it, to a
// target pixel. `scale` its size over the atlas's (x, y). False: another pass, or a target larger than the atlas.
inline bool eye_of_scaled_viewport(const Geometry& g, const D3D12_VIEWPORT& vp, uint64_t w, uint32_t h, int& eye,
                                   double (&scale)[2]) {
    if (!g.eyeW || !g.eyeH || !w || !h) return false;
    scale[0] = static_cast<double>(w) / (2.0 * g.eyeW);
    scale[1] = static_cast<double>(h) / g.eyeH;
    if (scale[0] > 1.0 + 1e-6 || scale[1] > 1.0 + 1e-6) return false;
    const double ew = g.eyeW * scale[0], eh = g.eyeH * scale[1];
    auto about = [](float a, double b) { return std::fabs(a - b) <= 1.0; };  // (an odd width: half an eye at .5)
    if (!about(vp.TopLeftY, 0) || !about(vp.Height, eh) || !about(vp.Width, ew)) return false;
    for (int e = 0; e < 2; ++e)
        if (about(vp.TopLeftX, e * ew)) {
            eye = e;
            return true;
        }
    return false;
}

// The value a mask slot resolves for when one register names different textures at different draws (a shadow mask at
// the materials', the hi-Z at another pipeline's): among the values read back in the last `fresh` frames, those whose
// texture our producer twin drew a focus version of and that named it twice in a row; the one resolved before while
// it still qualifies, else the one read last (then the lowest). The others keep the eye texture through each read's
// own index check. -1: none.
struct MaskValueSeen {
    uint32_t value = 0;
    uint64_t readOf = 0;  // the frame (+1) it was last read back of (0: never)
    uint32_t stable = 0;  // reads in a row that named the same texture
    bool produced = false;
};
inline int mask_pick_value(const MaskValueSeen* v, size_t n, uint64_t now, uint64_t fresh, int64_t current) {
    int best = -1;
    for (size_t i = 0; i < n; ++i) {
        const MaskValueSeen& s = v[i];
        if (!s.readOf || s.readOf + fresh < now || !s.produced || s.stable < 2) continue;
        if (static_cast<int64_t>(s.value) == current) return static_cast<int>(i);
        if (best < 0 || s.readOf > v[best].readOf || (s.readOf == v[best].readOf && s.value < v[best].value))
            best = static_cast<int>(i);
    }
    return best;
}

// ---- F1b stage 3 (DLSS per focus view): the focus views' places and scale, for a caller's upscaler ----

// Each focus view's rectangle in slice 1 (x, y, w, h) and its density (focus pixels per eye pixel, x and y): the factor
// an eye's jitter and motion vectors (in eye pixels) take in the focus view, which the remap scales with the geometry.
inline void focus_rects(const Geometry& g, uint32_t (&rect)[2][4], float (&density)[2]) {
    for (int e = 0; e < 2; ++e) {
        const D3D12_VIEWPORT v = focus_viewport(g, e);
        rect[e][0] = static_cast<uint32_t>(v.TopLeftX);
        rect[e][1] = 0;
        rect[e][2] = g.focusW;
        rect[e][3] = g.focusH;
    }
    const double by = g.boxY > 0 ? g.boxY : g.box;
    density[0] = g.eyeW && g.box > 0 ? static_cast<float>(g.focusW / (g.eyeW * g.box)) : 0.0f;
    density[1] = g.eyeH && by > 0 ? static_cast<float>(g.focusH / (g.eyeH * by)) : 0.0f;
}

// ---- the focus views' temporal AA (focus_aa: FSR on each focus view) ----

// Where eye `e`'s focus view sits in its eye, in eye pixels (its top-left; x right, y down), its density and size.
struct FocusPlace {
    float origin[2] = {};
    float density[2] = {};
    uint32_t w = 0, h = 0;
};
inline FocusPlace focus_place(const Geometry& g, int e) {
    FocusPlace p;
    uint32_t rect[2][4];
    focus_rects(g, rect, p.density);
    const double by = g.boxY > 0 ? g.boxY : g.box;
    p.origin[0] = static_cast<float>((g.centre[e][0] - g.box + 1.0) * 0.5 * g.eyeW);
    p.origin[1] = static_cast<float>((1.0 - (g.centre[e][1] + by)) * 0.5 * g.eyeH);
    p.w = g.focusW;
    p.h = g.focusH;
    return p;
}

// Submit-time states (focus_aa's spliced work, engine/multiview/ aa_splice): a queue's book of the states its
// submitted lists' explicit barriers left, in submission order. A list's end states (its last barrier per subresource;
// UINT32_MAX: all of them) applied in order give each subresource's state at the start of the next list on that
// queue, exactly: an explicit barrier's state survives ExecuteCommandLists on a texture (rooms are; a promoted state
// decays back to the COMMON it came from, so it leaves the book right).
struct StateBook {
    // By resource: the state an all-subresources barrier left (`hasAll`), then the per-subresource ones after it.
    // Updated in place (no allocation once a resource is known): the game submits hundreds of barriers a frame.
    struct Entry {
        bool hasAll = false;
        uint32_t all = 0;
        std::vector<std::pair<uint32_t, uint32_t>> subs;  // (subresource, state)
    };
    std::unordered_map<const void*, Entry> s;
    // `end`: a list's end states as ListState::states holds them (a map by resource, then subresource, the
    // all-subresources key UINT32_MAX last), already resolved in barrier order: an all-subresources barrier erased the
    // per-subresource entries before it, so it applies first (replacing every entry of that resource) and the
    // per-subresource ones after it.
    template <typename Map>
    void apply(const Map& end) {
        for (auto it = end.begin(); it != end.end();) {
            const void* r = it->first.first;
            auto last = it;
            while (last != end.end() && last->first.first == r) ++last;
            Entry& e = s[r];
            auto back = std::prev(last);
            if (back->first.second == UINT32_MAX) {
                e.hasAll = true;
                e.all = static_cast<uint32_t>(back->second);
                e.subs.clear();
            }
            for (auto k = it; k != last; ++k) {
                if (k->first.second == UINT32_MAX) continue;
                const uint32_t sub = static_cast<uint32_t>(k->first.second), st = static_cast<uint32_t>(k->second);
                auto f = std::find_if(e.subs.begin(), e.subs.end(), [&](const auto& x) { return x.first == sub; });
                if (f != e.subs.end())
                    f->second = st;
                else
                    e.subs.emplace_back(sub, st);
            }
            it = last;
        }
    }
    bool get(const void* r, uint32_t sub, uint32_t& out) const {
        const auto it = s.find(r);
        if (it == s.end()) return false;
        for (const auto& x : it->second.subs)
            if (x.first == sub) return out = x.second, true;
        if (it->second.hasAll) return out = it->second.all, true;
        return false;
    }
    void forget(const void* r) { s.erase(r); }
};

// A state taken from a queue's book is used only when it is still the resource's state where our work runs (focus_aa's
// deferred list, right after the game's whole ExecuteCommandLists: every promotion there has decayed): the core
// follows the barriers (`tracking`: stage post on, every list in the submissions known), an earlier list on this
// queue set it, no list on another queue moved it since, and it doesn't decay (no simultaneous access). COMMON is
// refused: a list after the barrier that set it may have promoted it implicitly (a copy into it: COPY_DEST, a write
// state that doesn't decay), which no barrier shows; a depth texture can't be promoted at all. Null: use it.
inline const char* book_refusal(bool tracking, bool found, uint32_t state, bool simultaneous, bool otherQueueLast) {
    if (!tracking) return "the core doesn't follow every list's barriers on this queue";
    if (!found) return "no list submitted on this queue set its state with a barrier";
    if (otherQueueLast) return "a list on another queue moved it last";
    if (simultaneous) return "a simultaneous-access texture: its state decays to COMMON between submissions";
    if (state == 0) return "COMMON: a later implicit promotion (a copy into it) isn't seen and may not have decayed";
    return nullptr;
}

// A texture the game's own pass reads as a shader resource in the submission our deferred list follows, made read-only
// (no render target, depth, UAV or simultaneous access: only a copy or a barrier can change its state), with no
// barrier on it and nothing written to it in that submission (every list of it followed): the game read it legally in
// the state it has now, which is COMMON (a non-simultaneous texture is promoted implicitly to a shader-resource state
// and decays back at the end of ExecuteCommandLists) or a read state it was made in or moved to before. Our list reads
// it as it is, with no barrier of ours (its exact state isn't known, so it is never transitioned). Null: read as it
// is; else why not.
inline const char* read_as_is_refusal(uint32_t flags, bool allFollowed, bool barrierInSubmission,
                                      bool writtenInSubmission) {
    constexpr uint32_t kWritable = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                                   D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    if (flags & kWritable) return "made writable (render target, depth, UAV or simultaneous access)";
    if (!allFollowed) return "a list of the submission isn't followed";
    if (barrierInSubmission) return "a barrier in the submission moved it";
    if (writtenInSubmission) return "written in the submission";
    return nullptr;
}

// A texture no list the core follows ever moved (on any queue): its state is the one it was made in, when that is
// exact. A non-COMMON state can't be promoted out of and doesn't decay (no simultaneous access); a barrier the core
// can't see could have moved it (an enhanced barrier naming it, or an unfollowed list submitted after it was made).
// Null: its initial state is its state now; else why not.
inline const char* initial_state_refusal(bool creationSeen, uint32_t initialState, bool simultaneous,
                                         bool enhancedBarrier, bool unfollowedSince) {
    if (!creationSeen) return "no list moved it and the core didn't see it made (its state isn't known)";
    if (simultaneous) return "made for simultaneous access: its state decays to COMMON between submissions";
    if (initialState == 0) return "made in COMMON and never moved: an implicit promotion (a copy into it) isn't seen";
    if (enhancedBarrier) return "an enhanced barrier named it (its layout isn't followed)";
    if (unfollowedSince) return "a list the core doesn't follow was submitted after it was made";
    return nullptr;
}

// A room texture's state carried from a list closed before (not moved by the list we record into) is exact only when
// D3D12 keeps it across ExecuteCommandLists and that list runs before ours: it was set by an explicit barrier (a
// promoted state decays to COMMON at the end of its ExecuteCommandLists), the resource is a texture without
// simultaneous access (buffers and simultaneous-access textures decay too), and the list that left it was already
// submitted, on the queue the list we record into runs on (its last submission's; none yet: not known). Null: exact;
// else why not.
struct CarriedRecord {
    bool explicitBarrier = false;  // set by a barrier of that list (not an implicit promotion)
    bool buffer = false;
    bool simultaneous = false;    // D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS
    bool submitted = false;       // the list that left it seen in ExecuteCommandLists after it closed
    const void* queue = nullptr;  // ... on this queue
};
inline const char* carried_state_refusal(const CarriedRecord& r, const void* ourQueue) {
    if (r.buffer) return "a buffer: its state decays to COMMON after its ExecuteCommandLists";
    if (r.simultaneous)
        return "a simultaneous-access texture: its state decays to COMMON after its ExecuteCommandLists";
    if (!r.explicitBarrier) return "its state was promoted, not set by a barrier: it decays to COMMON";
    if (!r.submitted) return "the list that left it isn't submitted yet (it may run after ours)";
    if (!ourQueue) return "the list we record into was never submitted before: its queue isn't known";
    if (r.queue != ourQueue) return "the list that left it was submitted on another queue";
    return nullptr;
}

// focus_aa with the mod's upscaler asked for (exact states only): why a focus view is refused before any work of ours
// (null: go on). stateFrom per input as focus_source answered it (1 this list's barriers, 2 carried, 0 not known).
inline const char* focus_aa_strict_refusal(bool strict, const int (&stateFrom)[3], bool outputIsRoom) {
    for (const int from : stateFrom)
        if (!from) return "a room texture's state not known in this list";
    if (!strict) return nullptr;
    for (const int from : stateFrom)
        if (from != 1 && from != 3)
            return "a room texture's state carried from a closed list that isn't exact (exact states only)";
    if (!outputIsRoom)
        return "the game's output isn't a room texture (its hand-back would wait for a later list: exact states only)";
    return nullptr;
}
// Who anti-aliased a focus view: the mod's upscaler (only asked with the strict flag and one set), else FSR when its
// context is there, else nobody (refused).
enum FocusAaBy : int { kAaByMod = 0, kAaByFsr, kAaByNone };
inline FocusAaBy focus_aa_by(bool strict, bool haveUpscaler, bool upscalerDone, bool fsrDone) {
    if (strict && haveUpscaler && upscalerDone) return kAaByMod;
    return fsrDone ? kAaByFsr : kAaByNone;
}
// A focus view's FSR context, frame by frame (focus_aa). FSR alone (no strict flag): the context made at once, and a
// view without one starts over (its history reset). With the mod's upscaler asked for (`strict`), FSR is only its
// fallback: a view without a context is a normal state there and never starts over for it.
inline bool focus_aa_start_over(bool remade, bool haveContext, bool strict) {
    return remade || (!haveContext && !strict);
}
// FSR runs (its context made first when it has none) for a view the mod's upscaler didn't do, except once that upscaler
// worked there and is still the one asked: no switching between them (it pops).
inline bool focus_fsr_wanted(bool upscaled, bool asked, bool modWorked) {
    return !upscaled && !(asked && modWorked);
}
// The context let go: the mod's upscaler did the view (strict only), so FSR won't run there while it is asked; made
// again only when FSR is really wanted (the upscaler removed, or the strict flag dropped).
inline bool focus_fsr_let_go(bool strict, bool upscaled, bool haveContext) {
    return strict && upscaled && haveContext;
}

// An FSR context's bytes for the memory guard: AMD's own answer when it gave one, else about what a context took when
// measured (178 MB at 1866 x 1498 out: ~64 bytes an output pixel), rounded up.
inline constexpr uint64_t kFsrBytesPerOutputPixel = 68;
inline uint64_t fsr_context_bytes(bool asked, uint64_t queried, uint32_t outW, uint32_t outH) {
    return asked && queried ? queried : kFsrBytesPerOutputPixel * outW * outH;
}
// The vector scale an eye's focus AA uses: the game's FSR trigger's told one (SQVFR_FOCUS_AA_GAME_FSR), else the
// start's (focusAaMotionScale), as before it.
inline void focus_aa_scale(bool gameFsr, const float (&told)[2], const float (&start)[2], float (&out)[2]) {
    for (int c = 0; c < 2; ++c) out[c] = gameFsr ? told[c] : start[c];
}
// What the memory guard really booked for a context: vram_room_for books nothing with the guard off (0%).
inline uint64_t fsr_booked(uint32_t guardPercent, bool made, uint64_t bytes) {
    return guardPercent && made ? bytes : 0;
}
// Bookings of contexts let go, given back once the context is really destroyed (fsr::collect12, kRetireFrames12 frames
// after its release): each with the frame it is due at.
struct FsrBookings {
    struct Due {
        uint64_t frame = 0, bytes = 0;
    };
    Due due[64];
    int count = 0;
    uint64_t lost = 0;  // bookings that found the list full: given back at once (the count stays right, early)
    // False: the list is full (give it back now).
    bool add(uint64_t frame, uint64_t bytes) {
        if (!bytes) return true;
        if (count == 64) return ++lost, false;
        due[count++] = {frame, bytes};
        return true;
    }
    // The bytes due by `frame` (taken out of the list).
    uint64_t take_due(uint64_t frame) {
        uint64_t bytes = 0;
        for (int i = 0; i < count;)
            if (due[i].frame <= frame)
                bytes += due[i].bytes, due[i] = due[--count];
            else
                ++i;
        return bytes;
    }
};

// Why a focus view's history goes (FSR's reset), or kAaKeep. The box's move since the last evaluation, in focus pixels
// (`shift`: what a still point moved, added to every motion vector: (origin now - origin then) x density).
enum FocusAaReset : int { kAaKeep = 0, kAaFirst, kAaSize, kAaDensity, kAaJump, kAaGame, kAaResets };
inline constexpr const char* kAaResetNames[kAaResets] = {
    "kept", "first frame", "size changed", "density changed", "the box jumped", "the game reset its history"};
struct FocusAaHistory {
    bool have = false;
    FocusPlace last;
};
// The game's upscaler changed (the mod's focus_aa_restart): a view's history goes, and the rule of focus_fsr_wanted (no
// FSR once the mod's upscaler worked there) starts over: FSR runs where the mod's declines until it works again.
inline void focus_aa_start_again(bool& modWorked, FocusAaHistory& history) {
    modWorked = false;
    history = {};
}
// `jumpShare`: a box move over this share of the focus view's width (or height) resets instead of reprojecting.
inline int focus_aa_reset(const FocusAaHistory& h, const FocusPlace& now, bool gameReset, double jumpShare,
                          float (&shift)[2]) {
    shift[0] = shift[1] = 0;
    if (!h.have) return kAaFirst;
    if (h.last.w != now.w || h.last.h != now.h) return kAaSize;
    for (int c = 0; c < 2; ++c)
        if (std::fabs(h.last.density[c] - now.density[c]) > 1e-4f * std::max(1.0f, now.density[c])) return kAaDensity;
    for (int c = 0; c < 2; ++c) shift[c] = (now.origin[c] - h.last.origin[c]) * now.density[c];
    if (std::fabs(shift[0]) > jumpShare * now.w || std::fabs(shift[1]) > jumpShare * now.h) return kAaJump;
    if (gameReset) return kAaGame;
    return kAaKeep;
}

// The focus view's motion vectors for FSR: the game's (as copied out of slice 1, in eye pixels x the game's scale)
// times the density, plus the box's move: focus pixels, to where the texel was. Root constants b0: scale.xy, shift.xy,
// size.xy (uint); t0 the copy, u0 ours (RG16F).
inline constexpr char kFocusMvCs[] = R"(
cbuffer c : register(b0) { float2 scale; float2 shift; uint2 size; };
Texture2D<float2> src : register(t0);
RWTexture2D<float2> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= size.x || id.y >= size.y) return;
    dst[id.xy] = src[id.xy] * scale + shift;
}
)";
inline void focus_mv_value(const float (&in)[2], const float (&scale)[2], const float (&shift)[2], float (&out)[2]) {
    for (int c = 0; c < 2; ++c) out[c] = in[c] * scale[c] + shift[c];
}

// The eye's projection jitter from the two projections of its stereo vertex shader (dxil::ProjectionPair): the rows
// SV_Position's x, y and w are made with (`drawn`) and the other output's (`plain`). A jitter adds j x the w row to the
// x (or y) row: j (NDC) = (drawn - plain) / w at w's largest term; `residual` the largest disagreement of the other
// terms (a pure jitter: ~0). In eye pixels, FSR's convention (x right, y down): x j x eyeW / 2, y -j x eyeH / 2.
struct JitterRows {
    float drawn[3][4];  // x, y, w rows
    float plain[3][4];
};
inline bool jitter_of(const JitterRows& r, float eyeW, float eyeH, float (&px)[2], float& residual) {
    px[0] = px[1] = 0;
    residual = 0;
    int k = 0;
    for (int i = 1; i < 4; ++i)
        if (std::fabs(r.drawn[2][i]) > std::fabs(r.drawn[2][k])) k = i;
    const float w = r.drawn[2][k];
    if (!(std::fabs(w) > 1e-6f)) return false;
    float scale = 0;
    for (int i = 0; i < 4; ++i) {
        scale = std::max(scale, std::fabs(r.drawn[2][i]));
        residual = std::max(residual, std::fabs(r.drawn[2][i] - r.plain[2][i]));  // (the w rows the same)
    }
    float j[2];
    for (int c = 0; c < 2; ++c) {
        j[c] = (r.drawn[c][k] - r.plain[c][k]) / w;
        for (int i = 0; i < 4; ++i)
            residual = std::max(residual, std::fabs((r.drawn[c][i] - r.plain[c][i]) - j[c] * r.drawn[2][i]));
    }
    residual /= std::max(scale, 1e-6f);
    if (!std::isfinite(j[0]) || !std::isfinite(j[1])) return false;
    px[0] = j[0] * eyeW * 0.5f;
    px[1] = -j[1] * eyeH * 0.5f;
    return true;
}

// The game's upscaler inputs for an eye, among the copies a list made out of room textures before it copied the
// upscaler's output back: kind 0 colour, 1 depth, 2 vectors (by format); `eyes` a bit per eye the copy holds (both:
// a whole double-wide texture). The upscaler's group: three copies of one size, the latest first, of the output's size
// before any other (an upscaling game's render size is smaller). Decoys (a half-size bloom copy, a depth pyramid's
// level) differ in size or leave a kind missing.
struct AaCopy {
    const void* dst = nullptr;
    int kind = -1;
    uint32_t w = 0, h = 0;
    uint8_t eyes = 0;
};
inline bool aa_pick(const std::vector<AaCopy>& copies, int eye, const void* output, uint32_t outW, uint32_t outH,
                    const void* (&in)[3], std::string& why) {
    in[0] = in[1] = in[2] = nullptr;
    for (int pass = 0; pass < 2; ++pass)  // (the output's size first, then any)
        for (size_t i = copies.size(); i-- > 0;) {
            const AaCopy& c = copies[i];
            if (c.kind != 0 || !(c.eyes >> eye & 1) || c.dst == output || (pass == 0 && (c.w != outW || c.h != outH)))
                continue;
            const void* found[3] = {c.dst, nullptr, nullptr};
            for (size_t j = copies.size(); j-- > 0;) {
                const AaCopy& d = copies[j];
                if (d.kind > 0 && !found[d.kind] && (d.eyes >> eye & 1) && d.w == c.w && d.h == c.h && d.dst != output)
                    found[d.kind] = d.dst;
            }
            if (found[1] && found[2]) {
                std::copy(std::begin(found), std::end(found), std::begin(in));
                return true;
            }
        }
    bool kinds[3] = {};
    for (const AaCopy& c : copies)
        if (c.kind >= 0 && (c.eyes >> eye & 1)) kinds[c.kind] = true;
    why = !kinds[0]   ? "no colour copied out of a room texture for it in this list"
          : !kinds[1] ? "no depth copied out of a room texture for it in this list"
          : !kinds[2] ? "no vectors copied out of a room texture for it in this list"
                      : "its colour, depth and vectors weren't copied at one size";
    return false;
}

// Readback slots in the order their frames were recorded (the ring wraps: slot 0 may hold a later frame than slot 15):
// those written `lag` frames before `now` (frame 0: an empty slot).
template <size_t N>
inline std::vector<uint32_t> slots_in_frame_order(const uint64_t (&slotFrame)[N], uint64_t now, uint64_t lag) {
    std::vector<uint32_t> ready;
    for (uint32_t i = 0; i < N; ++i)
        if (slotFrame[i] && slotFrame[i] + lag <= now) ready.push_back(i);
    std::sort(ready.begin(), ready.end(), [&](uint32_t a, uint32_t b) { return slotFrame[a] < slotFrame[b]; });
    return ready;
}

// A camera cut between two frames' view matrices (4 rows of 4): its 3x3 rotation part (where a translation is in
// neither convention) moved more than `rotation`, or a term outside it (the translation) more than `translation`.
inline bool view_jump(const float (&a)[4][4], const float (&b)[4][4], float rotation = 0.5f,
                      float translation = 20.0f) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            const float d = std::fabs(a[r][c] - b[r][c]);
            if (!std::isfinite(d)) return true;
            if (r < 3 && c < 3 ? d > rotation : d > translation) return true;
        }
    return false;
}

// The eyes' projection jitter from the drawn projections alone (no second projection: a game may jitter both, as ACE
// does). A jitter is the offset term of the x and y rows at the w row's largest column, over that w term (NDC); that
// term also holds each eye's static off-axis asymmetry, removed as follows.
// - x: by the eye pair, j = (left + right) / 2. Headsets' horizontal fields of view mirror between the eyes, so their
//   static parts cancel exactly (ACE f1d2: the result is NGX's x x 0.5 to 1e-4 px). A running mean over the sequence's
//   period would keep the sequence's own mean as a constant error (ACE's 8-phase Halton(2): -0.055 px as told, 0.027
//   eye px drawn, 0.18 focus px at a density of 6.7).
// - y: both eyes share their vertical asymmetry (the pair can't remove it): the mean over the period, the shortest
//   (1-64 frames) the offsets repeat with (ACE's 8-phase Halton(3) is centred: mean 0, NGX's y to 1e-4 px).
// A period of 1 (nothing changes from frame to frame): no jitter, 0. Pixels as jitter_of (FSR's: x right, y down):
// x j x eyeW / 2, y -j x eyeH / 2.
inline bool projection_offsets(const float (&drawn)[3][4], float (&o)[2]) {
    int k = 0;
    for (int i = 1; i < 4; ++i)
        if (std::fabs(drawn[2][i]) > std::fabs(drawn[2][k])) k = i;
    const float w = drawn[2][k];
    if (!(std::fabs(w) > 1e-6f)) return false;
    o[0] = drawn[0][k] / w;
    o[1] = drawn[1][k] / w;
    return std::isfinite(o[0]) && std::isfinite(o[1]);
}
struct OffsetJitter {
    std::deque<std::pair<uint64_t, std::array<float, 3>>> v;  // (frame, left x, right x, y), consecutive frames
    void add(uint64_t frame, float leftX, float rightX, float y) {
        if (!v.empty() && frame != v.back().first + 1) v.clear();  // (a gap: the sequence starts again)
        v.push_back({frame, {leftX, rightX, y}});
        if (v.size() > 256) v.pop_front();
    }
    size_t period() const {
        const size_t n = v.size();
        for (size_t p = 1; p <= 64 && 2 * p <= n; ++p) {
            bool same = true;
            for (size_t i = n - p; i < n && same; ++i)
                for (int c = 0; c < 3 && same; ++c) same = std::fabs(v[i].second[c] - v[i - p].second[c]) < 1e-6f;
            if (same) return p;
        }
        return 0;
    }
    // Frame `frame`'s jitter in NDC (x, y); false: not held, or no period yet. `xMeanGap`: the per-eye running mean's x
    // less the pair's over the period (the sequence's own x mean, or a headset whose fields of view don't mirror).
    bool ndc(uint64_t frame, float (&j)[2], float* xMeanGap = nullptr) const {
        j[0] = j[1] = 0;
        if (v.empty() || frame < v.front().first || frame > v.back().first) return false;
        const size_t p = period();
        if (!p) return false;
        const auto& e = v[static_cast<size_t>(frame - v.front().first)].second;
        if (p == 1) return true;  // (no jitter)
        double meanY = 0, meanL = 0, meanR = 0;
        for (size_t i = v.size() - p; i < v.size(); ++i)
            meanL += v[i].second[0], meanR += v[i].second[1], meanY += v[i].second[2];
        meanL /= double(p), meanR /= double(p), meanY /= double(p);
        j[0] = (e[0] + e[1]) * 0.5f;
        j[1] = static_cast<float>(e[2] - meanY);
        if (xMeanGap) *xMeanGap = static_cast<float>((e[0] - meanL) - j[0]);
        return true;
    }
};
inline void ndc_to_eye_px(const float (&j)[2], float eyeW, float eyeH, float (&px)[2]) {
    px[0] = j[0] * eyeW * 0.5f;
    px[1] = -j[1] * eyeH * 0.5f;
}

// The jitter of a frame not read back yet (the copy is read frames later): the sequence's period (the shortest, 1-64,
// whose last two periods repeat over consecutive frames) carries a known frame's value forward.
struct JitterSequence {
    std::deque<std::pair<uint64_t, std::array<float, 2>>> v;  // (frame, x y), consecutive frames, the oldest first
    void add(uint64_t frame, float x, float y) {
        if (!v.empty() && frame != v.back().first + 1) v.clear();  // (a gap: the sequence starts again)
        v.push_back({frame, {x, y}});
        if (v.size() > 256) v.pop_front();
    }
    size_t period() const {
        const size_t n = v.size();
        for (size_t p = 1; p <= 64 && 2 * p <= n; ++p) {
            bool same = true;
            for (size_t i = n - p; i < n && same; ++i)
                same = std::fabs(v[i].second[0] - v[i - p].second[0]) < 1e-4f &&
                       std::fabs(v[i].second[1] - v[i - p].second[1]) < 1e-4f;
            if (same) return p;
        }
        return 0;
    }
    bool at(uint64_t frame, float (&out)[2]) const {
        if (v.empty()) return false;
        if (frame <= v.back().first && frame >= v.front().first) {
            const auto& e = v[static_cast<size_t>(frame - v.front().first)];
            out[0] = e.second[0], out[1] = e.second[1];
            return true;
        }
        const size_t p = period();
        if (!p || frame < v.back().first) return false;
        const uint64_t back = (frame - v.back().first + p - 1) / p * p;  // whole periods back to a known frame
        const uint64_t known = frame - back;
        if (known < v.front().first) return false;
        const auto& e = v[static_cast<size_t>(known - v.front().first)];
        out[0] = e.second[0], out[1] = e.second[1];
        return true;
    }
};

// Two formats a texture copy may join (the same, or one typeless family).
inline DXGI_FORMAT format_family(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
            return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_TYPELESS:
            return DXGI_FORMAT_R16G16_TYPELESS;
        default:
            return f;
    }
}
inline bool copy_compatible(DXGI_FORMAT a, DXGI_FORMAT b) {
    return a == b || format_family(a) == format_family(b);
}

}  // namespace simqvfr::mv12
