// Live eyes ([experiment] ace_multiview_live_eyes): the game's eyes drawn into a smaller region of its launch-size
// targets, the periphery changed live downward from the launch size with no relaxing of the game's textures. Pure
// logic (no D3D12 calls): the region's size and rounding, the viewports and scissors of passes into room textures, the
// pixels outside the region cleared once after a change, the settle of a new size, the reasons the launch size holds.
// The focus views keep the launch size's constants: their image is the same at any live eye size.
// (recon: ace/four-views-live-periphery)
#pragma once

#include <d3d12.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace simqvfr::mv12 {

// The region: each eye at (e x w, 0), w x h, packed from the targets' top left (the compositor's eye_region layout:
// eye e's source starts at e x the live width). launchW/H: one eye of the targets as the game made them.
struct LiveEyes {
    uint32_t launchW = 0, launchH = 0;
    uint32_t w = 0, h = 0;  // 0, 0: the launch size (off)
    bool on() const { return launchW && launchH && w && h && (w < launchW || h < launchH); }
    double fx() const { return on() ? static_cast<double>(w) / launchW : 1.0; }
    double fy() const { return on() ? static_cast<double>(h) / launchH : 1.0; }
    bool operator==(const LiveEyes& o) const {
        return launchW == o.launchW && launchH == o.launchH && w == o.w && h == o.h;
    }
    bool operator!=(const LiveEyes& o) const { return !(*this == o); }
};

// The rounding: whole 16-pixel blocks, rounded down (ACE's by-pixel passes work in 16 x 16 groups with no bounds test:
// a part block would run past the region), at least a quarter of the launch size and one block. A share at or above
// 0.995, or one that rounds to the launch size, is the launch size (0, 0).
inline constexpr uint32_t kLiveEyeBlock = 16;
inline constexpr uint32_t kLiveEyeMin = kLiveEyeBlock;
inline constexpr double kLiveEyeMinShare = 0.25;
inline constexpr double kLiveEyeFullShare = 0.995;
// [experiment] ace_multiview_live_block: a larger block (32, 64; anything else 16) so a pass's tiles or a small mip
// past the region's edge don't straddle it; at least one block, never above the launch size.
inline uint32_t live_block_of(uint32_t block) {
    return block == 32 || block == 64 ? block : kLiveEyeBlock;
}
inline LiveEyes live_eye_size(uint32_t launchW, uint32_t launchH, double shareX, double shareY,
                              uint32_t block = kLiveEyeBlock) {
    block = live_block_of(block);
    LiveEyes le;
    le.launchW = launchW;
    le.launchH = launchH;
    if (!launchW || !launchH) return le;
    if (!std::isfinite(shareX)) shareX = 1.0;
    if (!std::isfinite(shareY)) shareY = shareX;
    if (shareX >= kLiveEyeFullShare && shareY >= kLiveEyeFullShare) return le;
    auto side = [block](uint32_t launch, double share) {
        share = std::clamp(share, kLiveEyeMinShare, 1.0);
        const uint32_t least =
            std::max<uint32_t>(block, static_cast<uint32_t>(std::ceil(launch * kLiveEyeMinShare / block)) * block);
        uint32_t v = static_cast<uint32_t>(launch * share / block) * block;
        v = std::max(v, least);
        // (never above the launch size: its largest whole block, or the launch size where not one block fits)
        const uint32_t most = launch / block * block;
        return v <= launch ? v : most ? most : launch;
    };
    le.w = side(launchW, shareX);
    le.h = side(launchH, shareY);
    if (le.w >= launchW && le.h >= launchH) le.w = le.h = 0;
    return le;
}

// A viewport of a pass into room textures, from the game's (launch-size coordinates) to the region's: x and y scaled
// by the region's share each way (an eye at e x launchW lands at e x w). Depth kept.
inline D3D12_VIEWPORT live_viewport(const LiveEyes& le, const D3D12_VIEWPORT& v) {
    if (!le.on()) return v;
    const double fx = le.fx(), fy = le.fy();
    return {static_cast<float>(v.TopLeftX * fx),
            static_cast<float>(v.TopLeftY * fy),
            static_cast<float>(v.Width * fx),
            static_cast<float>(v.Height * fy),
            v.MinDepth,
            v.MaxDepth};
}
inline D3D12_RECT live_rect(const LiveEyes& le, const D3D12_RECT& r) {
    if (!le.on()) return r;
    auto x = [&](LONG v) { return static_cast<LONG>(std::llround(static_cast<double>(v) * le.w / le.launchW)); };
    auto y = [&](LONG v) { return static_cast<LONG>(std::llround(static_cast<double>(v) * le.h / le.launchH)); };
    return {x(r.left), y(r.top), x(r.right), y(r.bottom)};
}
// n viewports (or rects) into `out` (at most 16): `out` when scaled, `v` itself when not.
inline const D3D12_VIEWPORT* live_viewports(
    const LiveEyes& le, uint32_t n, const D3D12_VIEWPORT* v,
    D3D12_VIEWPORT (&out)[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]) {
    if (!le.on() || !v || !n || n > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) return v;
    for (uint32_t i = 0; i < n; ++i) out[i] = live_viewport(le, v[i]);
    return out;
}
inline const D3D12_RECT* live_rects(const LiveEyes& le, uint32_t n, const D3D12_RECT* r,
                                    D3D12_RECT (&out)[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]) {
    if (!le.on() || !r || !n || n > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) return r;
    for (uint32_t i = 0; i < n; ++i) out[i] = live_rect(le, r[i]);
    return out;
}

// What lies outside the region in a launch-size target (2 x launchW by launchH): the strip right of both eyes and the
// one below them. Cleared once after a change (colour 0, depth 0), so a pass's edge taps past the region never read
// what an earlier, larger region left there. The count of non-empty rects.
inline uint32_t live_outside(const LiveEyes& le, D3D12_RECT (&out)[2]) {
    if (!le.on()) return 0;
    uint32_t n = 0;
    const LONG W = static_cast<LONG>(2 * le.launchW), H = static_cast<LONG>(le.launchH);
    const LONG w = static_cast<LONG>(2 * le.w), h = static_cast<LONG>(le.h);
    if (w < W) out[n++] = {w, 0, W, H};
    if (h < H) out[n++] = {0, h, w, H};
    return n;
}

// What lies outside the region in one room texture (`width` x `height` as made: two eyes side by side, at any size, a
// half or quarter resolution one too) at `mip`, in that mip's own pixels: the strip right of both eyes' live width and
// the one below the live height (the region's place in the room as live_move_x/y put it). The count of non-empty rects.
inline uint32_t live_outside_room(const LiveEyes& le, uint32_t width, uint32_t height, uint32_t mip,
                                  D3D12_RECT (&out)[2]);

// The settle: a new share is taken once it has stood for `frames` frames (a slider moved step by step is one change).
struct LiveSettle {
    uint32_t frames = 30;
    double askedX = 1, askedY = 1;  // the last share seen
    uint32_t left = 0;              // frames until it is taken
    double takenX = 1, takenY = 1;  // what is in effect
    // True on the frame the share in effect changes.
    bool step(double x, double y) {
        if (x != askedX || y != askedY) {
            askedX = x;
            askedY = y;
            left = frames;
        }
        if (left && --left) return false;
        if (takenX == askedX && takenY == askedY) return false;
        takenX = askedX;
        takenY = askedY;
        return true;
    }
};

// Why the launch size holds (the log names it once per change).
enum class LiveHold : uint8_t {
    kNone,
    kKeyOff,     // [experiment] ace_multiview_live_eyes=0
    kNotOpted,   // the mod didn't opt in (SqvfrD3D12MultiViewStart::liveEyes 0, or a mod built before it)
    kNoEyeSize,  // no launch eye size yet
    kFramegen,   // frame generation's inputs are made at the launch size
    kNoSlots,  // focus textures off: a list reads the latest geometry, not its frame's (drawn and composed may differ)
    kMod,      // the mod held it (its own reason, logged by the mod: MSAA, its upscaler, ...)
    kPass,     // a pass the region can't serve ran (named once in the log): until the periphery is asked again
    kConstRoom,  // our patched copies of the game's constants ran out of room (our ring: the GPU behind)
    // The focus fits slice 1 (eyes and focus views one call, one constant buffer): the focus textures are made for the
    // live region; until they are in use (kWaitSet), or for good while they are refused (kNoSet, the line above says
    // why).
    kWaitSet,
    kNoSet,
    // The eye atlas's rooms are multisampled and ace_multiview_live_slice1_msaa=0: the launch size on every route (no
    // focus textures for the region either). (recon: ace/multiview-msaa)
    kMsaaOff,
};
inline const char* live_hold_name(LiveHold h) {
    switch (h) {
        case LiveHold::kNone:
            return "none";
        case LiveHold::kKeyOff:
            return "the key is off (ace_multiview_live_eyes=0)";
        case LiveHold::kNotOpted:
            return "the mod didn't opt in (SqvfrD3D12MultiViewStart::liveEyes)";
        case LiveHold::kNoEyeSize:
            return "no launch eye size yet";
        case LiveHold::kFramegen:
            return "frame generation's inputs are made at the launch size";
        case LiveHold::kNoSlots:
            return "focus textures are off (ace_multiview_focus_textures=0): a list may read another frame's region "
                   "than the one composed";
        case LiveHold::kMod:
            return "the mod holds it";
        case LiveHold::kPass:
            return "a pass the region can't serve ran (named on this line)";
        case LiveHold::kConstRoom:
            return "our patched copies of the game's constants ran out of room (our ring: the GPU behind)";
        case LiveHold::kWaitSet:
            return "the focus fits slice 1: its focus textures are being made for the live region (the eyes need a "
                   "call of their own)";
        case LiveHold::kNoSet:
            return "the focus fits slice 1 and the focus textures the live region needs aren't made (the line above "
                   "says why)";
        case LiveHold::kMsaaOff:
            return "the game's MSAA: ace_multiview_live_slice1_msaa=0 (multisampled rooms keep the launch size)";
    }
    return "?";
}
// The MSAA off switch on top of live_hold's: multisampled rooms with ace_multiview_live_slice1_msaa=0 hold the launch
// size whatever route (slice 1 or the focus textures for the region) would serve the region.
inline LiveHold live_msaa_hold(LiveHold h, bool msaaRooms, bool msaaOn) {
    return h == LiveHold::kNone && msaaRooms && !msaaOn ? LiveHold::kMsaaOff : h;
}
// The hold, first reason first: the key, the opt-in, an eye size, per-frame geometry slots, frame generation.
inline LiveHold live_hold(bool key, bool opted, uint32_t launchW, uint32_t launchH, bool framegen, bool slots = true) {
    if (!key) return LiveHold::kKeyOff;
    if (!opted) return LiveHold::kNotOpted;
    if (!launchW || !launchH) return LiveHold::kNoEyeSize;
    if (!slots) return LiveHold::kNoSlots;
    if (framegen) return LiveHold::kFramegen;
    return LiveHold::kNone;
}

// A room's clear outside the region: due once per region and per room as made (`generation`: a room re-created at
// the same address is another room and is cleared again) and per `epoch` (it rises each time the frames go back to
// the launch size: those frames draw the outside again, so the same region asked after them is cleared again).
// `kept`: what was last cleared at that address.
struct LiveCleared {
    uint64_t generation = 0, region = 0, epoch = 0;
    bool any = false;
};
inline bool live_clear_due(LiveCleared& kept, uint64_t generation, uint64_t region, uint64_t epoch = 0) {
    const bool due = !kept.any || kept.generation != generation || kept.region != region || kept.epoch != epoch;
    kept = {generation, region, epoch, true};
    return due;
}

}  // namespace simqvfr::mv12

namespace simqvfr::mv12 {
// The focus textures for a live region: wanted while a share below the launch size is asked and nothing but the set
// holds it; then in use (the eyes drawn live), still coming (kWaitSet) or refused (kNoSet).
inline bool live_wants_set(bool asked, LiveHold hold) {
    return asked && (hold == LiveHold::kNone || hold == LiveHold::kWaitSet || hold == LiveHold::kNoSet);
}
inline LiveHold live_set_hold(bool wants, bool setInUse, const char* refused) {
    if (!wants || setInUse) return LiveHold::kNone;
    return refused ? LiveHold::kNoSet : LiveHold::kWaitSet;
}

// Whether the focus views stay in slice 1 (at their size, the launch size's constants) while the eyes are live, the
// eyes drawn by a call of their own with the live constants ([experiment] ace_multiview_live_slice1, on unless 0): null
// if they can, else why not (the focus textures for the live region then, as before). Every stereo draw must be split
// (doubled draws only through focus culling's split: one instanced call can't give the eyes their own constants),
// multisampled rooms refuse it only with their off switch (`msaa`: live_slice1_msaa_counts), and no stereo draw met
// as one call since what it depends on last changed (`oneCallSeen`: live_shared's fallback, kept until the rooms, the
// post path or the rules change: no flip back and forth).
inline const char* live_slice1_refused(bool key, bool doubling, bool split, bool msaa, bool oneCallSeen) {
    if (!key) return "the key is off (ace_multiview_live_slice1=0)";
    if (doubling && !split) return "stereo draws are doubled in one call (focus culling's split off)";
    if (msaa) return "multisampled rooms";
    if (oneCallSeen) return "a stereo draw was drawn as one call for the eyes and the focus views";
    return nullptr;
}

// An output shaped like an eye's image: one eye or both side by side, at `eyeW` x `eyeH` (the launch eye or the live
// region) or a whole fraction of it (1/2 .. 1/64: half-resolution targets, tile grids), rounded either way.
inline bool live_eye_shaped(uint64_t w, uint64_t h, uint32_t eyeW, uint32_t eyeH) {
    if (!eyeW || !eyeH || !w || !h) return false;
    for (uint64_t n = 1; n <= 2; ++n)
        for (uint64_t k = 1; k <= 64; k *= 2) {
            const uint64_t fw = eyeW * n / k, cw = (eyeW * n + k - 1) / k, fh = eyeH / k, ch = (eyeH + k - 1) / k;
            if ((w == fw || w == cw) && (h == fh || h == ch)) return true;
        }
    return false;
}
// A buffer of one element (1-64 bytes) per pixel or tile of such an image.
inline bool live_eye_shaped_buffer(uint64_t bytes, uint32_t eyeW, uint32_t eyeH) {
    if (!eyeW || !eyeH || !bytes) return false;
    constexpr uint32_t kStrides[] = {1, 2, 4, 8, 12, 16, 24, 32, 48, 64};
    for (uint64_t n = 1; n <= 2; ++n)
        for (uint64_t k = 1; k <= 64; k *= 2) {
            const uint64_t ws[2] = {eyeW * n / k, (eyeW * n + k - 1) / k}, hs[2] = {eyeH / k, (eyeH + k - 1) / k};
            for (const uint64_t w : ws)
                for (const uint64_t h : hs)
                    for (const uint32_t st : kStrides)
                        if (w && h && bytes == w * h * st) return true;
        }
    return false;
}
// A dispatch with no rule, as the post stage recorded it ([experiment] ace_multiview_live_compute_pass, live, on unless
// 0): let through (null) only when everything is known from its recorded tables: it writes no room, all its writes are
// seen, it reads no room, no table of it is unbounded or bindless (heap indexed), and none of its outputs is
// eye-shaped (live_eye_shaped at the launch eye or the live region; a buffer of an element a pixel or tile of either).
// Else why it holds; `shaped` the output that was eye-shaped (-1: none). With the key off: held (the rule before).
struct LiveDispatchFacts {
    bool key = true;
    bool writesRoom = false, writesKnown = false, readsRoom = false, readsKnown = false;
    struct Out {
        bool buffer = false;
        uint64_t w = 0;  // (a buffer: its bytes)
        uint32_t h = 0;
    };
    Out outs[6];
    uint32_t n = 0;
    uint32_t launchW = 0, launchH = 0, liveW = 0, liveH = 0;
};
inline const char* live_unruled_verdict(const LiveDispatchFacts& f, int& shaped) {
    shaped = -1;
    if (f.writesRoom) return "a dispatch with no rule writes a room texture";
    if (!f.writesKnown) return "a dispatch with no rule may write a room texture (its writes aren't all seen)";
    if (!f.key)
        return "a dispatch with no rule ran in the eyes' frame (ace_multiview_live_compute_pass=0: every one holds)";
    if (f.readsRoom) return "a dispatch with no rule reads a room texture";
    if (!f.readsKnown)
        return "a dispatch with no rule has an unbounded, bindless or unrecorded table (what it reads isn't all seen)";
    for (uint32_t i = 0; i < f.n && i < 6; ++i) {
        const LiveDispatchFacts::Out& o = f.outs[i];
        const bool eye =
            o.buffer
                ? live_eye_shaped_buffer(o.w, f.launchW, f.launchH) || live_eye_shaped_buffer(o.w, f.liveW, f.liveH)
                : live_eye_shaped(o.w, o.h, f.launchW, f.launchH) || live_eye_shaped(o.w, o.h, f.liveW, f.liveH);
        if (eye) {
            shaped = static_cast<int>(i);
            return o.buffer ? "a dispatch with no rule writes a buffer of an element a pixel or tile of an eye"
                            : "a dispatch with no rule writes an eye-shaped texture";
        }
    }
    return nullptr;
}

// What a held pass depends on: the eye atlas's rooms (which ones, as made), the game's AA or post path, the mod's rules.
// A hold known to hold still (a shader with no rule) is tried again only once one of them changed.
inline uint64_t live_context(uint64_t atlasRooms, uint64_t postPaths, uint64_t rulesGen) {
    uint64_t x = atlasRooms * 0x9E3779B97F4A7C15ull ^ (postPaths + 0x632BE59BD9B4E019ull) * 0xBF58476D1CE4E5B9ull ^
                 (rulesGen + 0x85EBCA77C2B2AE63ull) * 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x | 1;  // (0 kept for "not a still hold")
}
// Each frame, with a pass's hold in place: kKeep (a new share asked is held still: no try, no focus textures made for
// it), kTry (the hold dropped: tried again), kNone (nothing to do). `stillAt`: the context when a hold that holds still
// was set (0: another hold, tried again at a new share as before).
enum class LiveRetry : uint8_t { kNone, kKeep, kTry };
inline LiveRetry live_retry(bool held, uint64_t stillAt, uint64_t contextNow, bool newShare) {
    if (!held) return LiveRetry::kNone;
    if (!stillAt) return newShare ? LiveRetry::kTry : LiveRetry::kNone;
    if (stillAt != contextNow) return LiveRetry::kTry;  // (what it depends on changed: it may serve now)
    return newShare ? LiveRetry::kKeep : LiveRetry::kNone;
}
}  // namespace simqvfr::mv12

namespace simqvfr::mv12 {
// A copy's place in a room moved into the region (a room `width` wide holds two eyes side by side, `height` high): x by
// its eye (e x the room's live eye width + its x in the eye x fx), y x fy, each to the nearest pixel. The atlas's rooms
// map exactly (the region's own sizes); a room of another size by its own eye width x the share.
inline uint32_t live_move_x(const LiveEyes& le, uint64_t x, uint32_t width) {
    const uint64_t eye = width / 2;
    if (!le.on() || !eye) return static_cast<uint32_t>(x);
    const uint64_t live = std::min<uint64_t>(eye, static_cast<uint64_t>(std::llround(eye * le.fx())));
    const uint64_t e = x >= eye ? 1 : 0;
    const uint64_t in = std::min<uint64_t>(x - e * eye, eye);
    return static_cast<uint32_t>(e * live + static_cast<uint64_t>(std::llround(static_cast<double>(in) * live / eye)));
}
inline uint32_t live_move_y(const LiveEyes& le, uint64_t y, uint32_t height) {
    if (!le.on() || !height) return static_cast<uint32_t>(y);
    const uint64_t live = std::min<uint64_t>(height, static_cast<uint64_t>(std::llround(height * le.fy())));
    return static_cast<uint32_t>(std::llround(static_cast<double>(std::min<uint64_t>(y, height)) * live / height));
}
inline uint32_t live_outside_room(const LiveEyes& le, uint32_t width, uint32_t height, uint32_t mip,
                                  D3D12_RECT (&out)[2]) {
    if (!le.on() || !width || !height || mip > 15) return 0;
    const uint32_t wm = std::max(1u, width >> mip), hm = std::max(1u, height >> mip), up = (1u << mip) - 1;
    const uint32_t rw = std::min(wm, (live_move_x(le, width, width) + up) >> mip);
    const uint32_t rh = std::min(hm, (live_move_y(le, height, height) + up) >> mip);
    uint32_t n = 0;
    if (rw < wm) out[n++] = {static_cast<LONG>(rw), 0, static_cast<LONG>(wm), static_cast<LONG>(hm)};
    if (rh < hm && rw) out[n++] = {0, static_cast<LONG>(rh), static_cast<LONG>(rw), static_cast<LONG>(hm)};
    return n;
}

// Work of ours recorded into a game's list for live eyes: a patch (barriers, a dispatch, compute root arguments), a
// render target or depth clear, a compute room's clear (barriers, copies). Why it can't be recorded there (null: it
// can): never inside a render pass, in a bundle or on a copy list; target clears on a direct list only. A compute list
// takes patches and copies (ACE's async compute).
enum class LiveRecord : uint8_t { kPatch, kTargetClear, kUavClear };
inline const char* live_record_refused(bool renderPass, D3D12_COMMAND_LIST_TYPE type, LiveRecord what) {
    if (renderPass) return "inside a render pass (no barrier, dispatch, clear or copy of ours there)";
    if (type == D3D12_COMMAND_LIST_TYPE_BUNDLE) return "in a bundle (no barrier, clear or copy there)";
    if (type == D3D12_COMMAND_LIST_TYPE_DIRECT) return nullptr;
    if (type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return "on a list that is neither direct nor compute";
    return what == LiveRecord::kTargetClear ? "on a compute list (target clears are a direct list's)" : nullptr;
}

// A copy between two rooms (sizes as the game made them): the source box (null: the whole source) and the destination
// point moved into the region. False with `why`: it can't be moved to whole pixels (the box's moved size differs from
// its moved place in the destination). `empty`: nothing of it lies in the region (skipped).
inline bool live_move_copy(const LiveEyes& le, uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH, UINT x,
                           UINT y, const D3D12_BOX* box, UINT& ox, UINT& oy, D3D12_BOX& ob, bool& empty,
                           const char*& why) {
    why = nullptr;
    empty = false;
    const D3D12_BOX b = box ? *box : D3D12_BOX{0, 0, 0, srcW, srcH, 1};
    ob = {live_move_x(le, b.left, srcW),  live_move_y(le, b.top, srcH),    b.front,
          live_move_x(le, b.right, srcW), live_move_y(le, b.bottom, srcH), b.back};
    ox = live_move_x(le, x, dstW);
    oy = live_move_y(le, y, dstH);
    const uint32_t ex = live_move_x(le, uint64_t{x} + (b.right - b.left), dstW);
    const uint32_t ey = live_move_y(le, uint64_t{y} + (b.bottom - b.top), dstH);
    if (ob.right <= ob.left || ob.bottom <= ob.top) {
        empty = true;
        return true;
    }
    if (ex - ox != ob.right - ob.left || ey - oy != ob.bottom - ob.top) {
        why = "its box doesn't move to whole pixels at this share (its size and its place in the destination differ)";
        return false;
    }
    return true;
}
}  // namespace simqvfr::mv12

namespace simqvfr::mv12 {
// A part copied out of an eye-atlas texture that isn't a room (2 x launchW x launchH) holds the launch size only when it
// goes into a texture of one eye's size: an eye's input (an upscaler's, the region can't be moved into it). Into
// anything else (the submitted output's mirror, the desktop window, a readback buffer, a room the guard left out) it is
// left as it is. `oldRule`: the tests' control, every such part copy held.
// A whole copy of a room recorded at frame `at` still names the texture's contents at frame `now` (that frame's or the
// last's: a game copies it whole and then by part in one frame; a list recorded across the frame's edge may see the
// next).
inline bool live_carried_fresh(uint64_t at, uint64_t now) {
    return at && now >= at && now - at <= 1;
}
inline bool live_atlas_copy_holds(uint64_t srcW, uint32_t srcH, bool dstTexture, uint64_t dstW, uint32_t dstH,
                                  uint32_t launchW, uint32_t launchH, bool oldRule = false) {
    if (srcW != 2ull * launchW || srcH != launchH) return false;
    return oldRule || (dstTexture && dstW == launchW && dstH == launchH);
}
// A part copied between a room and a texture of one of its eyes (texW x texH = the room's eye: half its width, all its
// height; the game's upscaler inputs and output, ACE's dlss_*_viewN): the room's side moved into the region by its eye
// (live_move_x/y), the eye texture's side to its own top left at the region's size (its one eye at the share). False
// with `why`: the texture isn't one eye of the room, the box spans both eyes, or it doesn't move to whole pixels.
inline bool live_move_eye_copy(const LiveEyes& le, bool fromRoom, uint32_t roomW, uint32_t roomH, uint32_t texW,
                               uint32_t texH, UINT x, UINT y, const D3D12_BOX* box, UINT& ox, UINT& oy, D3D12_BOX& ob,
                               bool& empty, const char*& why) {
    why = nullptr;
    empty = false;
    if (!texW || 2ull * texW != roomW || texH != roomH) {
        why = "a part of a room copied to or from a texture that is neither a room nor one eye of it";
        return false;
    }
    // (the eye texture read as a room of two such eyes: its one eye is eye 0, moved the same way)
    const uint32_t srcW = fromRoom ? roomW : 2 * texW, dstW = fromRoom ? 2 * texW : roomW;
    const D3D12_BOX b = box ? *box : D3D12_BOX{0, 0, 0, fromRoom ? roomW : texW, roomH, 1};
    const uint32_t eye = roomW / 2;
    if (fromRoom ? (b.left < eye && b.right > eye) : (x < eye && x + (b.right - b.left) > eye)) {
        why = "a part of a room copied to or from an eye texture spans both eyes";
        return false;
    }
    return live_move_copy(le, srcW, roomH, dstW, roomH, x, y, &b, ox, oy, ob, empty, why);
}
// What lies outside the region in a texture of one eye (texW x texH, the region at its top left: live_move_eye_copy):
// the strip right of the region and the one below it. The count of non-empty rects.
inline uint32_t live_outside_eye(const LiveEyes& le, uint32_t texW, uint32_t texH, D3D12_RECT (&out)[2]) {
    if (!le.on() || !texW || !texH) return 0;
    const uint32_t rw = std::min(texW, live_move_x(le, texW, 2 * texW)),
                   rh = std::min(texH, live_move_y(le, texH, texH));
    uint32_t n = 0;
    if (rw < texW) out[n++] = {static_cast<LONG>(rw), 0, static_cast<LONG>(texW), static_cast<LONG>(texH)};
    if (rh < texH && rw) out[n++] = {0, static_cast<LONG>(rh), static_cast<LONG>(rw), static_cast<LONG>(texH)};
    return n;
}
}  // namespace simqvfr::mv12
