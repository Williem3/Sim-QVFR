// Assetto Corsa's mod, 0.9.22: DLSS / FSR and frame generation as the player's features, the pure parts
// (tests/ac_player_test.cpp runs them alone). Built with the SDK alone.
//
// The player's switches drive both: the upscaler path runs when the launch's [dlss] on is 1 (the launcher's DLSS or
// FSR card, the headset menu's DLSS page; per game), frame generation's inputs when the core wants vectors
// ([experiment] framegen, the launcher's Frame generation card). [mod_ac] ac_upscale and ac_framegen are developer
// overrides: unset follows the player, 0 never, 1 as the developer path before 0.9.22 (the upscaler started whatever
// [dlss] on says, so its page is there to turn it on live). An empty [mod_ac] is the shipped behaviour.
//
// Where a feature can't run it is refused for the session with one log line and the headset's notice (the core's
// notice card, host extension sqvfr.notice: Sim-QVFR's own mods), never a broken picture; refusal_* below.
//
// 0.9.23: the player's switches count only in settings the launcher has reset once ([launcher] switches_reset_ac=1 in
// the launch's copy of the ini): a copy from before 0.9.22 may hold another game's DLSS and frame generation choice.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "mod_probe_logic.h"

// The notices' English is the key the core translates (layer/overlay.cpp notice_game_poll: lang::tr), so
// tools/lang_extract.py collects it from these markers; the mod itself is built without the core's lang.h.
#ifndef I18N
#define I18N(text) text
#endif

namespace acmod {

// A developer key over a player's switch: -1 unset (the player's), 0 never, 1 on (the developer path).
inline bool player_feature_on(int key, bool player) {
    return key == 1 || (key < 0 && player);
}
// 0.9.23: a player's switch as the mod counts it: only once the launcher has reset this game's switches (`reset`: the
// launch's [launcher] switches_reset_ac is 1), so a switch another game left in an older copy turns nothing on.
inline bool player_switch_counted(bool player, bool reset) {
    return player && reset;
}
// The line saying a switch the player's settings hold was not counted (empty: nothing held back).
inline std::string player_uncounted_line(unsigned session, bool dlss, bool framegen) {
    if (!dlss && !framegen) return std::string();
    return printf_string(
        "ac player: session %u: the player's %s not counted: the launch's settings lack [launcher] switches_reset_ac=1 "
        "(settings from before this update: Sim-QVFR's launcher, opened once, turns Assetto Corsa's DLSS and frame "
        "generation off there and counts the player's own choice from then on); left off, the headset's notice says so",
        session,
        dlss && framegen ? "[dlss] on=1 and frame generation"
        : dlss           ? "[dlss] on=1"
                         : "frame generation");
}
inline const char* player_feature_why(int key, bool player, const char* keyName, const char* playerOn,
                                      const char* playerOff, std::string& out) {
    if (key == 1)
        out = std::string(keyName) + "=1 (a developer key)";
    else if (key == 0)
        out = std::string(keyName) + "=0 (a developer key: never)";
    else
        out = player ? playerOn : playerOff;
    return out.c_str();
}

// Scene frames after which a feature that started but never worked is refused, and the surface gate is said: about 7 to
// 8 s at the headset's rate (the core's sizes settle in 500 ms, one feature made a frame).
inline constexpr uint64_t kPlayerVerdictFrames = 600;

// ---- Refusals ----
// NotWidened: QVFR gave up for the session (its own "Sim-QVFR is off" notice says so); NoService: an older core.
enum class UpRefusal { None, Msaa, Resolve, Colour, Inputs, Service, Failing, NoService, NotWidened };
enum class FgRefusal { None, Msaa, Camera, NoHelper };

// The gate's token (refused:<id>).
inline const char* up_refusal_id(UpRefusal r) {
    switch (r) {
        case UpRefusal::Msaa:
            return "msaa";
        case UpRefusal::Resolve:
            return "resolve";
        case UpRefusal::Colour:
            return "colour";
        case UpRefusal::Inputs:
            return "inputs";
        case UpRefusal::Service:
            return "service";
        case UpRefusal::Failing:
            return "failing";
        case UpRefusal::NoService:
            return "no-service";
        case UpRefusal::NotWidened:
            return "qvfr-off";
        default:
            return "none";
    }
}
inline const char* fg_refusal_id(FgRefusal r) {
    switch (r) {
        case FgRefusal::Msaa:
            return "msaa";
        case FgRefusal::Camera:
            return "camera";
        case FgRefusal::NoHelper:
            return "no-helper";
        default:
            return "none";
    }
}

// The headset's notice for a refusal: its title and line (English, translated by the core); null title: log only (a
// core without the service shows no DLSS card or page, so the player never asked for it there).
struct PlayerNotice {
    const wchar_t* title = nullptr;
    const wchar_t* line = nullptr;
};
inline constexpr const wchar_t* kNoticeUpTitle = I18N(L"DLSS and FSR are off for this race");
inline constexpr const wchar_t* kNoticeFgTitle = I18N(L"Frame generation is off for this race");
inline constexpr const wchar_t* kNoticeMsaa =
    I18N(L"Turn on anti-aliasing (MSAA 2x, 4x or 8x) in the game’s video settings.");
inline constexpr const wchar_t* kNoticeResolve = I18N(
    L"Assetto Corsa doesn’t draw its picture the way Sim-QVFR expects. Turn on post-processing in the game’s "
    L"video settings.");
inline constexpr const wchar_t* kNoticeColour =
    I18N(L"Assetto Corsa draws its picture in a format Sim-QVFR can’t upscale. The race runs without it.");
inline constexpr const wchar_t* kNoticeInputs =
    I18N(L"Sim-QVFR couldn’t read the game’s camera or depth. The race runs without it.");
inline constexpr const wchar_t* kNoticeService =
    I18N(L"NVIDIA DLSS and AMD FSR couldn’t run on this PC. Sim-QVFR’s log says why.");

inline PlayerNotice up_refusal_notice(UpRefusal r) {
    switch (r) {
        case UpRefusal::Msaa:
            return {kNoticeUpTitle, kNoticeMsaa};
        case UpRefusal::Resolve:
            return {kNoticeUpTitle, kNoticeResolve};
        case UpRefusal::Colour:
            return {kNoticeUpTitle, kNoticeColour};
        case UpRefusal::Inputs:
            return {kNoticeUpTitle, kNoticeInputs};
        case UpRefusal::Service:
        case UpRefusal::Failing:
            return {kNoticeUpTitle, kNoticeService};
        default:
            return {};
    }
}
inline PlayerNotice fg_refusal_notice(FgRefusal r) {
    switch (r) {
        case FgRefusal::Msaa:
            return {kNoticeFgTitle, kNoticeMsaa};
        case FgRefusal::Camera:
            return {kNoticeFgTitle, kNoticeInputs};
        default:
            return {};
    }
}

// 0.9.23: the card shows only the latest notice, so it lists every feature refused this session (0.9.24: whatever time
// passed between them).
inline constexpr const wchar_t* kNoticeBothTitle = I18N(L"DLSS, FSR and frame generation are off for this race");
// 0.9.24: a switch the player turned on, not counted (settings the launcher hasn't reset: mod_main.cpp switches_reset).
inline constexpr const wchar_t* kNoticeUncounted =
    I18N(L"Open Sim-QVFR’s launcher once, then turn on what you want for Assetto Corsa.");
struct PlayerCard {
    std::wstring title;  // empty: nothing to show
    std::wstring lines;  // split at '\n' by the core, each translated alone
};
// The card for the refusals this session: `up` the upscaler's, `fg` frame generation's (null title: none).
inline PlayerCard player_card(const PlayerNotice& up, const PlayerNotice& fg) {
    PlayerCard c;
    if (up.title && fg.title) {
        c.title = kNoticeBothTitle;
        c.lines = up.line ? up.line : L"";
        if (fg.line && (!up.line || std::wstring(fg.line) != up.line))
            c.lines += (c.lines.empty() ? L"" : L"\n") + std::wstring(fg.line);
    } else if (up.title || fg.title) {
        const PlayerNotice& n = up.title ? up : fg;
        c.title = n.title;
        c.lines = n.line ? n.line : L"";
    }
    return c;
}
// 0.9.24: the card for switches on but not counted: the title of what they turn on, the launcher's step.
inline PlayerCard player_uncounted_card(bool dlss, bool framegen) {
    PlayerCard c;
    if (!dlss && !framegen) return c;
    c.title = dlss && framegen ? kNoticeBothTitle : dlss ? kNoticeUpTitle : kNoticeFgTitle;
    c.lines = kNoticeUncounted;
    return c;
}

// The scene's sample count: the upscaler and frame generation read every sample through GetDimensions (the depth copy
// sample 0, the box resolve and the depth variants over all of them) and the resolve fix replays the game's own draw
// at its own count, so 2x, 4x and 8x work by construction (4x is the count measured in the headset). 1x: no
// multisampled scene, refused.
inline bool msaa_supported(uint32_t samples) {
    return samples == 2 || samples == 4 || samples == 8;
}

// ---- The upscaler's watch until its first evaluation ----
// Counted per eye scene while the service says the eye's view is on; judged once at kPlayerVerdictFrames.
struct UpWatchdog {
    uint64_t eyeScenes = 0;      // eye scenes with the eye's view on
    uint64_t resolves = 0;       // of those, the eye's resolve recognised (a draw, or ResolveSubresource)
    uint64_t colourBad = 0;      // its colour not a single-sample eye-size typed linear target usable in place
    uint64_t inputsMissing = 0;  // the depth copy or the vectors not made for it
    uint64_t serviceZero = 0;    // handed over, the service answered 0
    uint64_t evals = 0;          // evaluated
    // With ac_upscale_eyes 0 the eyes are left out on purpose, so the focus views' evaluations are the
    // sign that the upscaler runs (jittered: of those, with a jitter that isn't 0, 0).
    bool eyesLeftOut = false;
    uint64_t focusEvals = 0, focusJittered = 0;
    std::string colourWhy;  // the last colour's description
    bool running() const { return evals || (eyesLeftOut && focusEvals); }
};
// The refusal at the verdict (None: running, or never asked).
inline UpRefusal up_watchdog_verdict(const UpWatchdog& w) {
    if (!w.eyeScenes || w.running()) return UpRefusal::None;
    if (!w.resolves) return UpRefusal::Resolve;
    if (w.colourBad >= w.resolves) return UpRefusal::Colour;
    if (w.inputsMissing >= w.resolves - w.colourBad) return UpRefusal::Inputs;
    return UpRefusal::Failing;
}
inline std::string up_watchdog_text(const UpWatchdog& w) {
    return printf_string(
        "%llu eye scenes with the view on: the resolve recognised in %llu, the colour not usable in "
        "place %llu%s, depth or vectors missing %llu, the service answering 0 %llu, evaluated %llu%s",
        static_cast<unsigned long long>(w.eyeScenes), static_cast<unsigned long long>(w.resolves),
        static_cast<unsigned long long>(w.colourBad), w.colourWhy.empty() ? "" : (" (" + w.colourWhy + ")").c_str(),
        static_cast<unsigned long long>(w.inputsMissing), static_cast<unsigned long long>(w.serviceZero),
        static_cast<unsigned long long>(w.evals),
        w.eyesLeftOut ? printf_string("; the eyes left out (ac_upscale_eyes 0), the focus views evaluated %llu, "
                                      "jittered %llu",
                                      static_cast<unsigned long long>(w.focusEvals),
                                      static_cast<unsigned long long>(w.focusJittered))
                            .c_str()
                      : "");
}

// ---- The surface gate: a run on the shipped defaults, proven from its log ----
// It judges the developer keys alone: PASS says no developer key steered the run, not that the picture is right (it
// passes with upscaler=refused:... too); the features' own lines say whether they ran.
struct SurfaceGate {
    std::vector<std::string> devKeys;  // "key=value" of every developer key [mod_ac] sets
    int settings = 0;                  // the player's own settings (settings.json) [mod_ac] sets
    std::string upscaler = "off";      // on | off | refused:<id>
    std::string framegen = "off";
};
inline std::string surface_gate_line(const SurfaceGate& g, bool& pass) {
    pass = g.devKeys.empty();
    std::string keys;
    for (const std::string& k : g.devKeys) keys += (keys.empty() ? "" : ", ") + k;
    return printf_string("ac gate surface: defaults=%d dev_keys=%zu settings=%d upscaler=%s framegen=%s -> %s",
                         pass ? 1 : 0, g.devKeys.size(), g.settings, g.upscaler.c_str(), g.framegen.c_str(),
                         pass ? "PASS: no developer key set (the features' own lines say whether they run)"
                              : ("CHECK (developer keys set: " + keys + ")").c_str());
}
// Its control: the same judged with a developer key named must fail.
inline std::string surface_gate_control(SurfaceGate g, bool& failed) {
    g.devKeys.push_back("ac_upscale=1");
    bool pass = true;
    surface_gate_line(g, pass);
    failed = !pass;
    return printf_string("ac gate surface control: the same judged with ac_upscale=1 named: defaults=%d dev_keys=%zu "
                         "-> %s",
                         pass ? 1 : 0, g.devKeys.size(),
                         failed ? "FAIL as it must" : "CHECK, the judge passed a developer key");
}

}  // namespace acmod
