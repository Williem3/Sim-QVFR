// Dash digits (mvr_pass.h mvr_dash_digits): which car parts show a texture the game draws into as it runs (the dash
// screen's speed, re-rendered into its texture every frame), so the engine can watch it for changes
// (engine/screen_changes.h). Pure rules, tested offline: a texture the part's pixel shader reads is such a screen when it
// is a plain 2D colour render target (not a cube, an array or a depth format; not the scene's size: the pass's own
// targets; multisampled ones are refused with their own reason), was bound as a render target in several of the last
// frames (a livery baked into a target once, a reflection updated now and then, are not) and never with a depth target
// (a mirror or a camera: a 3D image redrawn every frame; dropping the history over it would show its raw samples).
#pragma once

#include <d3d11.h>

#include <cstdint>

namespace lmu {

inline constexpr unsigned kLiveWindowFrames = 8;     // the frames looked back over
inline constexpr unsigned kLiveMinFrames = 3;        // ... of which it was a render target in at least this many
inline constexpr uint64_t kLiveRecheckFrames = 300;  // a part's answer looked at again after this many frames
inline constexpr unsigned kLiveTextureSlots = 32;    // the pixel shader inputs looked at (t0-t31: the twin's reach)
inline constexpr unsigned kLiveLoggedTextures = 64;  // the textures whose verdict is logged (one line each, per class)
// A watched screen that was drawn into in kLiveKeepEarnFrames frames without a depth target (a live screen, not a livery
// or decal baked over a few frames) stays watched while not drawn into (a paused replay doesn't redraw the dash) for
// kLiveKeepUndrawnFrames (a minute at 90 Hz), costing no compare, only its copy and mask (about 5 MB for a 1024x1024
// screen); past it, they go back and the screen is picked up again within a few frames of being drawn into. One that
// hasn't earned that stays watched for kLiveKeepNewFrames after its last bind (two windows: a dash whose redraws become
// rare isn't let go between them), then is let go and gives its entry back. To be picked up at all a screen needs
// kLiveMinFrames binds in kLiveWindowFrames: one always redrawn less often than about every third frame never is.
inline constexpr uint64_t kLiveKeepUndrawnFrames = 5400;
inline constexpr uint32_t kLiveKeepEarnFrames = 60;
inline constexpr uint64_t kLiveKeepNewFrames = 16;
// The car parts a texture's note names (live_relook_wanted asks each); a texture more parts look at: the others are
// looked at again at their recheck only.
inline constexpr unsigned kLiveNoteParts = 4;

// A depth-capable format family (a shadow map read as colour) or none.
inline bool depth_family(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_UNKNOWN:
            return true;
        default:
            return false;
    }
}

// The texture could be a screen: a single 2D colour render target, not the scene's size (multisampled ones too: their
// verdict says so).
inline bool live_texture_candidate(const D3D11_TEXTURE2D_DESC& d, unsigned sceneW, unsigned sceneH) {
    return (d.BindFlags & D3D11_BIND_RENDER_TARGET) && d.ArraySize == 1 &&
           !(d.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) && !depth_family(d.Format) &&
           !(d.Width == sceneW && d.Height == sceneH) && d.Width >= 8 && d.Height >= 8;
}

// A texture's render target binds lately (kept on the texture itself, as its private data: as many textures as the
// game has, each looked up in O(1), and gone with the texture, so a new one at a freed address starts clean): in
// which of the last 64 frames it was bound as a render target, and in which of them with a depth target beside it
// (a 3D image: a mirror's or a camera's, not a screen's); how often a car part's look found it, whether its verdict was
// logged, and the frame of its last watch for changes.
struct RenderTargetNote {
    uint64_t frame = 0;      // the frame bit 0 stands for (its last bind)
    uint64_t bits = 0;       // bit k: bound in frame `frame` - k
    uint64_t depthBits = 0;  // ... with a depth target
    uint32_t looks = 0;
    uint32_t logged = 0;
    uint64_t watched = 0;  // the frame it was last watched in (0: never)
    // The car part slots + 1 whose looks could watch it (watched, refused for its depth target, not yet or too rarely
    // drawn into), from [0], 0 after the last (none, or another refusal), and whether the last look watched it: its
    // binds ask those parts to look again (live_relook_wanted).
    uint32_t lookedBy[kLiveNoteParts] = {};
    bool screen = false;
    uint64_t since = 0;    // the first bind of its current run (none in the kLiveWindowFrames before it)
    uint64_t undrawn = 0;  // the frames without a bind before that run (0: its first run)
    uint32_t drawnFrames = 0;  // frames drawn into without a depth target (up to kLiveKeepEarnFrames; a depth bind: 0)
};

// Part `slot` looked at it (named once; with kLiveNoteParts named, not: its recheck looks again).
inline void note_looked_by(RenderTargetNote& n, int slot) {
    const uint32_t id = static_cast<uint32_t>(slot) + 1;
    for (uint32_t& p : n.lookedBy) {
        if (p == id) return;
        if (!p) {
            p = id;
            return;
        }
    }
}

// Drawn into as a live screen long enough to be kept through a gap (kLiveKeepEarnFrames).
inline bool live_keep_earned(const RenderTargetNote& n) {
    return n.drawnFrames >= kLiveKeepEarnFrames;
}

// Bound now (frame `frame`), with or without a depth target. True: the note changed (false for a later bind in the
// same frame with the same depth state: nothing to store).
inline bool note_bound(RenderTargetNote& n, uint64_t frame, bool depth) {
    const RenderTargetNote was = n;
    const bool frameFirst = !n.bits || frame > n.frame;  // its first bind in this frame
    if (frame > n.frame) {
        const uint64_t by = frame - n.frame;
        if (!n.bits || by > kLiveWindowFrames) {  // a new run of binds
            n.since = frame;
            n.undrawn = n.bits ? by - 1 : 0;
        }
        n.bits = by >= 64 ? 0 : n.bits << by;
        n.depthBits = by >= 64 ? 0 : n.depthBits << by;
        n.frame = frame;
    }
    if (frame == n.frame) {
        n.bits |= 1;
        n.depthBits |= depth ? 1 : 0;
        if (depth)
            n.drawnFrames = 0;
        else if (frameFirst && n.drawnFrames < kLiveKeepEarnFrames)
            ++n.drawnFrames;
    }
    return n.frame != was.frame || n.bits != was.bits || n.depthBits != was.depthBits ||
           n.drawnFrames != was.drawnFrames;
}

// Of the last `window` frames as of `frame` (this one included), how many had it bound (`depth`: with a depth target).
inline unsigned frames_bound(const RenderTargetNote& n, uint64_t frame, bool depth = false,
                             unsigned window = kLiveWindowFrames) {
    if (frame < n.frame || frame - n.frame >= 64) return 0;
    const uint64_t bits = (depth ? n.depthBits : n.bits) << (frame - n.frame);
    const uint64_t mask = window >= 64 ? ~0ull : (1ull << window) - 1;
    unsigned count = 0;
    for (uint64_t b = bits & mask; b; b &= b - 1) ++count;
    return count;
}

// Drawn into since its last watch (frames counted whole: a bind in the watch's own frame, before or after it, counts),
// so its content may have changed; its last bind says so however long ago the watch was. Never watched: true.
inline bool redrawn_since_watch(const RenderTargetNote& n, uint64_t frame) {
    if (!n.watched || frame < n.watched) return true;
    return n.bits && n.frame >= n.watched;
}

// A car part's verdict on one texture it samples (logged once per texture).
enum class LiveVerdict { marked, notTarget, notPlain, multisampled, withDepth, notYet, rarely };
inline LiveVerdict live_verdict(const D3D11_TEXTURE2D_DESC& d, unsigned sceneW, unsigned sceneH,
                                const RenderTargetNote& n, uint64_t frame) {
    if (!(d.BindFlags & D3D11_BIND_RENDER_TARGET)) return LiveVerdict::notTarget;
    if (!live_texture_candidate(d, sceneW, sceneH)) return LiveVerdict::notPlain;
    if (frames_bound(n, frame, true)) return LiveVerdict::withDepth;
    const unsigned bound = frames_bound(n, frame);
    if (bound >= kLiveMinFrames) return d.SampleDesc.Count > 1 ? LiveVerdict::multisampled : LiveVerdict::marked;
    // Watched at its last look and drawn into within kLiveKeepUndrawnFrames (a live screen for a while: a paused
    // replay) or kLiveKeepNewFrames (not yet: a dash redrawn every few frames): still a screen, only not redrawn lately.
    if (n.screen && n.bits && frame >= n.frame &&
        frame - n.frame < (live_keep_earned(n) ? kLiveKeepUndrawnFrames : kLiveKeepNewFrames))
        return d.SampleDesc.Count > 1 ? LiveVerdict::multisampled : LiveVerdict::marked;
    return bound && n.looks < 2 ? LiveVerdict::notYet : LiveVerdict::rarely;
}

// Whether a look counts for a re-look at the texture's binds (lookedBy): the verdicts a later bind can change.
inline bool live_verdict_watchable(LiveVerdict v) {
    return v == LiveVerdict::marked || v == LiveVerdict::withDepth || v == LiveVerdict::notYet ||
           v == LiveVerdict::rarely;
}

// At a bind of the texture (`depth`: with a depth target, already noted), whether the parts that looked at it should
// look again now rather than at their recheck: a texture they didn't watch, now drawn into as a screen is
// (kLiveMinFrames of the last kLiveWindowFrames, none with a depth target: a once-baked target or a mirror never asks),
// or a screen they watched, now drawn with a depth target. A texture no part looked at: one test.
inline bool live_relook_wanted(const RenderTargetNote& n, uint64_t frame, bool depth) {
    if (!n.lookedBy[0]) return false;
    if (n.screen) return depth;
    return !depth && frames_bound(n, frame) >= kLiveMinFrames && !frames_bound(n, frame, true);
}

inline const char* live_verdict_text(LiveVerdict v) {
    switch (v) {
        case LiveVerdict::marked:
            return "watched (a 2D screen)";
        case LiveVerdict::notTarget:
            return "not watched: no render target";
        case LiveVerdict::notPlain:
            return "not watched: a cube, array, depth-format or scene-sized texture";
        case LiveVerdict::multisampled:
            return "not watched: multisampled (its compare would need a resolve)";
        case LiveVerdict::withDepth:
            return "not watched: drawn into with a depth target (a 3D image: a mirror or a camera)";
        case LiveVerdict::notYet:
            return "not yet: looked at again soon";
        default:
            return "not watched: drawn into in fewer than 3 of the last 8 frames";
    }
}

}  // namespace lmu
