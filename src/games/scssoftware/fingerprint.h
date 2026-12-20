// Whether the SCS games' QVFR runs on a build of the game Sim-QVFR wasn't tested on (sdk/AGENTS.md "Fingerprints"):
// the corner works from D3D11 binds and constant-buffer patterns, nothing at the exe's addresses, so an update is judged
// by what the corner itself sees over its first window of frames with the eyes in it (its own counters: corner.h
// CornerStats and the headset images'). A frame without the eyes in the corner (a loading screen, a transition) is
// passed through as the game drew it, so how many there are is no fingerprint. Pure: no D3D11, no Windows (tests/scs_fingerprint_test.cpp). The glue: fingerprint.cpp.
//
//   eye_pass    the eyes' passes are found and put into the corner at all (the G-buffer bind at the eye's size): it
//               fails only when the window's cornered frames never come while the game keeps drawing;
//   rules       the full-screen passes' constant ranges match the rewrite rules (corner_rules.h);
//   eye_images  each headset image is scaled back from its corner at its release (corner_present.cpp).
#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>

namespace scs::fp {

enum class Fingerprint { none, eyePass, rules, eyeImages };

// The counters a window is judged on: totals since the process started (they run on over session restarts).
struct Counts {
    uint64_t frames = 0, cornerFrames = 0;     // frames seen, with the eyes in the corner
    uint64_t rewritten = 0, notRewritten = 0;  // full-screen draws rewritten, nothing to rewrite
    uint64_t scaledBack = 0, cutInstead = 0;   // eye images scaled back at their release, cut at xrEndFrame instead
    uint64_t fullSize = 0;                     // eye images drawn at full size in a cornered frame
};

// The window: 900 frames with the eyes in the corner (~10 s of driving at 90 Hz).
inline constexpr uint64_t kWindowFrames = 900;
// eye_pass: frames seen (~5 min at 90 Hz) without the window's cornered frames before it gives up. A tested build
// corners from 60% (loading after the world appears) to 100% of its frames, so this only fires when the eye passes
// are almost never recognised.
inline constexpr uint64_t kEyePassGiveUpFrames = 27000;
// rules: 96% of the full-screen draws are rewritten on a tested build; a changed constant layout drops far below.
inline constexpr double kRulesMin = 0.85;
// eye_images: two images (one per eye) scaled back every cornered frame on a tested build.
inline constexpr double kScaledBackPerFrameMin = 1.8;
// eye_images: images cut or sent at full size instead, as a share of those scaled back (0 on a tested build).
inline constexpr double kMissShareMax = 0.02;

// end - start, field by field (a window takes deltas). A counter that went backwards (it never should) counts 0.
inline Counts delta(const Counts& end, const Counts& start) {
    const auto d = [](uint64_t a, uint64_t b) { return a > b ? a - b : 0; };
    return {d(end.frames, start.frames),         d(end.cornerFrames, start.cornerFrames),
            d(end.rewritten, start.rewritten),   d(end.notRewritten, start.notRewritten),
            d(end.scaledBack, start.scaledBack), d(end.cutInstead, start.cutInstead),
            d(end.fullSize, start.fullSize)};
}

// "eye_pass", "rules", "eye_images" ("none" for none).
inline const char* name(Fingerprint f) {
    switch (f) {
        case Fingerprint::eyePass:
            return "eye_pass";
        case Fingerprint::rules:
            return "rules";
        case Fingerprint::eyeImages:
            return "eye_images";
        default:
            return "none";
    }
}

// A fingerprint by its name (case-insensitive); none for anything else.
inline Fingerprint parse(const char* text) {
    if (!text) return Fingerprint::none;
    std::string s(text);
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const Fingerprint f : {Fingerprint::eyePass, Fingerprint::rules, Fingerprint::eyeImages})
        if (s == name(f)) return f;
    return Fingerprint::none;
}

// The window's shares (each 0 when its denominator is).
inline double eye_pass_share(const Counts& w) {
    return w.frames ? double(w.cornerFrames) / double(w.frames) : 0;
}
inline double rules_share(const Counts& w) {
    const uint64_t all = w.rewritten + w.notRewritten;
    return all ? double(w.rewritten) / double(all) : 0;
}
inline double images_per_frame(const Counts& w) {
    return w.cornerFrames ? double(w.scaledBack) / double(w.cornerFrames) : 0;
}
inline double miss_share(const Counts& w) {
    const uint64_t miss = w.cutInstead + w.fullSize;
    return w.scaledBack ? double(miss) / double(w.scaledBack) : (miss ? 1.0 : 0.0);
}

struct Verdict {
    Fingerprint failed = Fingerprint::none;
    std::string detail;  // the measured numbers ("eyes in the corner 900/900, rules 96.0%, eye images 2.00/frame")
};

// The window is over: its cornered frames reached, or the corner gave up waiting for them.
inline bool window_done(const Counts& w) {
    return w.cornerFrames >= kWindowFrames || w.frames >= kEyePassGiveUpFrames;
}

// A finished window's verdict from its deltas: the first fingerprint that fails (eye_pass, rules, eye_images), or none.
// `forced`: that fingerprint fails whatever the numbers ([experiment] scs_fingerprint_fail, a test).
inline Verdict judge(const Counts& w, Fingerprint forced = Fingerprint::none) {
    char summary[160];
    std::snprintf(summary, sizeof summary, "eyes in the corner %llu/%llu, rules %.1f%%, eye images %.2f/frame",
                  static_cast<unsigned long long>(w.cornerFrames), static_cast<unsigned long long>(w.frames),
                  rules_share(w) * 100, images_per_frame(w));
    Verdict v;
    char why[200] = "";
    if (forced == Fingerprint::eyePass ||
        (w.cornerFrames < kWindowFrames && w.frames >= kEyePassGiveUpFrames)) {  // gave up waiting for the eyes
        v.failed = Fingerprint::eyePass;
        std::snprintf(why, sizeof why, "eyes in the corner on %llu of %llu frames (%.1f%%; the window needs %llu)",
                      static_cast<unsigned long long>(w.cornerFrames), static_cast<unsigned long long>(w.frames),
                      eye_pass_share(w) * 100, static_cast<unsigned long long>(kWindowFrames));
    } else if (forced == Fingerprint::rules || w.rewritten == 0 || rules_share(w) < kRulesMin) {
        v.failed = Fingerprint::rules;
        std::snprintf(why, sizeof why,
                      "full-screen draws rewritten %llu, nothing to rewrite %llu: %.1f%% (at least %.0f%%)",
                      static_cast<unsigned long long>(w.rewritten), static_cast<unsigned long long>(w.notRewritten),
                      rules_share(w) * 100, kRulesMin * 100);
    } else if (forced == Fingerprint::eyeImages || images_per_frame(w) < kScaledBackPerFrameMin ||
               miss_share(w) > kMissShareMax) {
        v.failed = Fingerprint::eyeImages;
        std::snprintf(
            why, sizeof why,
            "eye images scaled back %llu (%.2f per cornered frame, at least %.1f), cut instead %llu, drawn at "
            "full size %llu (at most %.0f%% of those scaled back)",
            static_cast<unsigned long long>(w.scaledBack), images_per_frame(w), kScaledBackPerFrameMin,
            static_cast<unsigned long long>(w.cutInstead), static_cast<unsigned long long>(w.fullSize),
            kMissShareMax * 100);
    }
    v.detail = v.failed == Fingerprint::none ? std::string(summary) : std::string(why) + "; " + summary;
    if (v.failed != Fingerprint::none && v.failed == forced) v.detail += " [forced: scs_fingerprint_fail]";
    return v;
}

}  // namespace scs::fp

namespace simqvfr::games {
struct GameInfo;
}

// The glue (fingerprint.cpp; the layer and the mod DLL, not the pure tests).
namespace scs {

// Instance creation (the adapter): the launch's test switches read ([experiment] scs_fingerprint_unverified=1,
// scs_fingerprint_fail=<name>), and the exe hashed on a thread of its own, once per process ("scs build:" line).
void fingerprint_start(const simqvfr::games::GameInfo* game, const wchar_t* ini);
// False once the process's one window was judged (the corner then stops gathering its counts).
bool fingerprint_judging();
// The corner's frame end (its render thread): the counters now; `eligible` false while QVFR is off for its own reason
// (Stock, the game's Scaling): the window starts again after. True once, when a fingerprint failed on an untested build
// (logged and reported through qvfr_off): the caller turns the corner to Stock for the rest of the process.
bool fingerprint_frame(const fp::Counts& now, bool eligible);

}  // namespace scs
