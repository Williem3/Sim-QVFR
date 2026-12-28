// A game whose adapter renders the focus views itself at the D3D12 level (ACE's replay, games/ace/replay_*): the game
// draws only its own two eyes, the adapter draws the focus views and hands the layer their image, and the layer
// composes the two (layer/views4.cpp replay_compose). The adapter offers it through GameAdapter::focus_images; a game
// mod through its table's focus_images entry (mod_api.h SqvfrFocusImages). One per process.
#pragma once

#include <cstdint>
#include <string>

#include "focus_mask.h"

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Resource;

namespace simqvfr {

// Whether a launch's QVFR runs by the focus-image path (the layer's experiment.apiPath): `qvfr` the launch asks for QVFR
// (not a baseline, a game with QVFR). ACE always does (its adapter's own path, unchanged: `hasImages` isn't asked);
// any other game when its adapter or mod offers focus images (`hasImages`, asked only then).
template <class HasImages> bool focus_images_path(const char* gameId, bool qvfr, HasImages hasImages) {
    if (!qvfr)
        return false;
    if (gameId && gameId[0] == 'a' && gameId[1] == 'c' && gameId[2] == 'e' && gameId[3] == '\0')
        return true;
    return hasImages();
}

// What the layer settles at the session's start ([quad] and [dlss] against the eye the game renders).
struct FocusImagesStart {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;  // the game's queue that presents: the focus views execute on it
    const wchar_t* ini = L"";             // the launch's ini (the adapter reads its own switches there)
    int mode = 3;                         // [experiment] replay_probe: 1/2 cost probes, 3 the focus views
    bool compose = false;                 // the layer composes the focus image with the game's eyes this launch
    bool apiPath = false;                 // the game's QVFR by this path (its own switches default on)
    double boxFraction = 0.2, boxFractionY = 0;  // the focus box: half extent in each eye's NDC (Y 0: as X)
    double pixelScale = 2, pixelScaleY = 0;      // focus pixels per eye pixel (Y 0: as X)
    bool post = false;                    // the focus views' own post (tonemap, bloom, fxaa): needed to compose
    int dlss = 0;                         // the focus views through our DLSS ([experiment] replay_dlss)
    double dlssScale = 1;                 // their render share (1: DLAA)
};

// The focus views' image as the layer composes it.
struct FocusImage {
    ID3D12Resource* image = nullptr;      // both eyes side by side, after the post (the swapchain's format, typeless)
    int state = 0;                        // its D3D12_RESOURCE_STATES
    double box = 0, boxY = 0;             // the focus box's half extent in each eye's NDC
    float offset[2][2] = {};              // each eye's box centre off its forward axis (the gaze this frame used)
    uint64_t serial = 0;                  // changes with each new image (0: not given): an unchanged one isn't composed
    double drawnBox = 0, drawnBoxY = 0;   // the box the image was drawn with when larger than `box` (0: `box` itself);
                                          // only `box`'s part of it composed, around the same centre
};
// The part of a focus image composed when it was drawn for a larger box (FocusImage::drawnBox): the composed box (no
// larger than the drawn one each way) and each way's share of the drawn image it takes, around its centre. False:
// none (the image covers the box, as before).
struct FocusCrop {
    double box = 0, boxY = 0;  // composed (boxY never 0 here)
    double fx = 1, fy = 1;     // its share of the drawn image each way
};
inline bool focus_crop(const FocusImage& f, FocusCrop& out) {
    const double bx = f.box, by = f.boxY > 0 ? f.boxY : f.box;
    const double dx = f.drawnBox > 0 ? f.drawnBox : bx, dy = f.drawnBoxY > 0 ? f.drawnBoxY : f.drawnBox > 0 ? dx : by;
    out = {bx, by, 1, 1};
    if (!(f.drawnBox > 0) || !(bx > 0) || !(by > 0) || (bx >= dx - 1e-6 && by >= dy - 1e-6)) return false;
    out.box = bx < dx ? bx : dx;
    out.boxY = by < dy ? by : dy;
    out.fx = out.box / dx;
    out.fy = out.boxY / dy;
    return true;
}
// Eye e's region of the side-by-side image (u0, v0, du, dv) for a crop's shares, centred in that eye's half.
inline void focus_crop_source(int e, double fx, double fy, float (&uv)[4]) {
    uv[0] = static_cast<float>(0.5 * e + 0.25 * (1.0 - fx));
    uv[1] = static_cast<float>(0.5 * (1.0 - fy));
    uv[2] = static_cast<float>(0.5 * fx);
    uv[3] = static_cast<float>(fy);
}

// The core's rule against a stale focus image: an image whose serial didn't change since the last composed frame is no
// image this frame (the eyes go out alone). Serial 0 (a provider that doesn't give one): always composed, as before.
struct FreshFocus {
    uint64_t last = 0;
    bool stale = false;
    uint64_t staleFrames = 0;
    enum class Step { kCompose, kStale, kWentStale, kFreshAgain };
    Step step(uint64_t serial) {
        if (!serial) return Step::kCompose;
        if (serial == last) {
            ++staleFrames;
            if (stale) return Step::kStale;
            stale = true;
            return Step::kWentStale;
        }
        last = serial;
        if (!stale) return Step::kCompose;
        stale = false;
        return Step::kFreshAgain;
    }
};

// The compositor's rule for a stale focus image, softened: a game that hitches (ACE remaking its DLSS on a settings
// apply) submits few frames, and the runtime shows the last one for a long time, so an eyes-alone frame there reads as
// the focus area vanishing. The last image is composed for `hold` stale frames, then faded out over `fade` frames (the
// eyes alone underneath), and faded back in over `fade` frames once a new one comes. Never a box that vanishes at once.
// hold 0, fade 0: the old rule (FreshFocus: the eyes alone from the first stale frame, the focus back at once).
// Serial 0 (a provider without serials): always composed, opaque.
struct FocusHold {
    int hold = 2, fade = 4;
    enum class Step { kCompose, kHold, kFadeOut, kGone, kFadeIn };
    // What changed this frame (one log line each): a stale run began, its fade began, the focus went, a new image came
    // (the run ended), the fade-in finished.
    enum class Event { kNone, kWentStale, kFadeStarted, kGone, kFreshAgain, kFadedIn };
    struct Out {
        Step step = Step::kCompose;
        Event event = Event::kNone;
        float opacity = 1;  // the focus views' weight this frame (0: not composed)
    };
    uint64_t last = 0;
    uint64_t run = 0;          // the current stale run's frames
    uint64_t lastRun = 0;      // the run that just ended (at kFreshAgain)
    uint64_t staleFrames = 0;  // in all
    uint64_t runs = 0;         // stale runs in all
    int level = -1;            // opacity in steps of 1/steps() (-1: not started, full)

    int steps() const { return fade > 0 ? fade : 1; }
    float opacity() const { return level < 0 ? 1.0f : static_cast<float>(level) / static_cast<float>(steps()); }
    Out step(uint64_t serial) {
        if (level < 0 || level > steps()) level = steps();
        Out o;
        if (!serial) {
            level = steps();
            run = 0;
            return o;
        }
        if (serial == last) {
            ++staleFrames;
            if (++run == 1) {
                ++runs;
                o.event = Event::kWentStale;
            }
            if (run <= static_cast<uint64_t>(hold < 0 ? 0 : hold)) {
                o.step = Step::kHold;
                o.opacity = opacity();
                return o;
            }
            if (level > 0) {
                if (o.event == Event::kNone && run == static_cast<uint64_t>(hold < 0 ? 0 : hold) + 1)
                    o.event = Event::kFadeStarted;
                --level;
                if (level == 0 && o.event == Event::kNone) o.event = Event::kGone;
            }
            o.opacity = opacity();
            o.step = level > 0 ? Step::kFadeOut : Step::kGone;
            return o;
        }
        last = serial;
        const bool ended = run > 0;
        if (ended) lastRun = run;
        run = 0;
        if (level < steps()) {
            ++level;
            if (fade <= 0) level = steps();
            o.event = ended ? Event::kFreshAgain : level == steps() ? Event::kFadedIn : Event::kNone;
            o.step = level == steps() ? Step::kCompose : Step::kFadeIn;
            o.opacity = opacity();
            return o;
        }
        if (ended) o.event = Event::kFreshAgain;
        return o;
    }
};

// What DLSS runs for the eyes and the focus views (the headset menu's note). Not seen until the game made its feature.
struct FocusDlssState {
    bool seen = false, forcedDlaa = false;
    int gameQuality = 0;        // the in-game mode as the game asked (NGX's PerfQuality value)
    unsigned width = 0, height = 0, outWidth = 0, outHeight = 0;  // the eyes' feature as made
    int eyePreset = 0, focusPreset = 0;  // as used (the game's own preset when not overridden)
    bool focusRunning = false;
    float focusRefusedScale = 0;  // a focus mode the mod could not make (0: none): DLAA until another is asked
    int liveHold = 0;  // why the mod holds the eyes at their launch size (SQVFR_LIVE_HOLD_*; 0: none or not said)
    float focusWaitScale = 0;     // a focus mode asked that waits for the mod's budget on its DLSS creations (0: none)
    int focusWaitWhy = 0;         // ... held by: 1 this minute's limit, 2 this session's; +4: the focus size waits;
                                  // +8 (with 4): the size and the mode wait together
    int gameAa = 0;               // the game's anti-aliasing as the mod sees it (SQVFR_GAME_AA_*; 0: not said)
};

class FocusImages {
public:
    virtual ~FocusImages() = default;
    // xrCreateInstance, before the game makes its device, swap chain or renderer: `start` without the device and queue
    // (its mode, compose and apiPath as the session will start with).
    virtual void early(const FocusImagesStart& start) = 0;
    virtual bool start(const FocusImagesStart& start) = 0;
    virtual void frame_end() = 0;
    // Where each eye's focus box sits, off its forward axis in the eye's NDC (x right, y up), for the next frame.
    virtual void set_gaze(const float (&ndc)[2][2]) = 0;
    // Live: the focus views' output size as a share of the eye each way and their render share (0: unchanged).
    virtual void set_size(double k, double kY, double renderScale) = 0;
    virtual void set_box(double box, double boxY) = 0;
    // The live periphery: the game's eyes drawn at `scale` of their launch size (1: off).
    virtual void set_eye_scale(double scale) = 0;
    // The showcase's Stock: no focus views, the game's eyes at their launch size, uncomposed.
    virtual void set_stock(bool on) = 0;
    // Periphery texture match: the eyes' material textures sharper by `share` of the focus views' mip levels.
    virtual void set_eye_texture_match(double share, double mips) = 0;
    // False before the first focus image.
    virtual bool focus_image(FocusImage& out) = 0;
    // The share of each eye's launch-size image in use (true while the live periphery is in effect).
    virtual bool eye_region(float& fx, float& fy) = 0;
    // Whether this frame was composed (the game's eyes may only shrink while the compositor reads the region in use).
    virtual void eye_allow(bool composed) = 0;
    // GPU time by step: the batches this thread executes from now are the compositor's (true) or the game's.
    virtual void gpu_scope(bool compositor) = 0;
    // Development builds: the draw census (the next `frames` frames into the log) and live diagnostic switches.
    virtual bool census(unsigned frames) = 0;
    virtual void set_live_diag(unsigned bits) = 0;
    // DLSS (FocusImagesStart::dlss): the eyes' and the focus views' presets (0: the game's own), at launch before
    // `early` and live from the headset menu; and what runs.
    virtual void set_dlss_presets(int eye, int focus) = 0;
    virtual bool dlss_state(FocusDlssState& out) = 0;
    // At xrCreateInstance, before the eyes' sizes and `early`: whether this path may run on the game build in use (ACE's
    // fingerprints, games/ace/fingerprint.h); false: the layer launches as mode=off, `why` naming what failed.
    virtual bool allowed(const wchar_t* ini, std::string& why) {
        (void)ini;
        (void)why;
        return true;
    }
    // True once after the path turned itself off while running (a fingerprint failed): the layer's notice.
    virtual bool take_off_notice() { return false; }
};

}  // namespace simqvfr
