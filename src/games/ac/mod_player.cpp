// Assetto Corsa's mod, 0.9.22: DLSS / FSR and frame generation as the player's features (mod_player_logic.h): the
// session's decision line, the scene's sample count for frame generation, the verdict at kPlayerVerdictFrames (a
// feature that started but never worked is refused), the refusals with the headset's notice, the surface gate. Built
// with the SDK alone (the notice through the host extension sqvfr.notice, Sim-QVFR's own mods'). 0.9.23: both refusals
// in one card while the first still shows; a refused upscaler leaves the focus views at their full size.
#include "mod_w0.h"

#include <windows.h>

#include <cstddef>
#include <string>

#include "mod.hpp"
#include "mod_ext.h"

namespace acmod {

namespace {

std::string utf8(const wchar_t* w) {
    if (!w || !*w) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 1 ? static_cast<size_t>(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

}  // namespace

void W0::player_session_start() {
    playerSceneSeen_ = playerVerdict_ = surfaceSaid_ = false;
    noticeUp_ = noticeFg_ = PlayerNotice();
    if (stock_.load()) return;
    std::string up, fg;
    if (upLive_)
        up = upSettings_.key == 1 ? "ac_upscale=1, a developer key" : "the player's [dlss] on=1";
    else
        up = up_off_why();
    if (fgenLive_)
        fg = fgenSettings_.key == 1 ? "ac_framegen=1, a developer key" : "the player's frame generation on";
    else
        fg = fgen_off_why();
    std::string keys;
    for (const std::string& k : surface_.devKeys) keys += (keys.empty() ? "" : ", ") + k;
    fgen_log(
        printf_string("ac player: session %u: DLSS/FSR %s (%s); frame generation %s (%s); developer keys set: %s%s",
                      sessions_, upLive_ ? "ON" : "off", up.c_str(), fgenLive_ ? "ON" : "off", fg.c_str(),
                      keys.empty() ? "none (the shipped behaviour)" : keys.c_str(),
                      resetDid_.empty() ? "" : ("; the launcher's one-time reset: " + resetDid_).c_str()));
    const std::string uncounted = player_uncounted_line(sessions_, upSettings_.uncounted, fgenSettings_.uncounted);
    if (uncounted.empty()) return;
    fgen_log(uncounted);
    // 0.9.24: the player switched it on: the headset says why it isn't there (once a launch).
    if (uncountedNoticed_) return;
    uncountedNoticed_ = true;
    const PlayerCard c = player_uncounted_card(upSettings_.uncounted, fgenSettings_.uncounted);
    player_show(c.title, c.lines, "");
}

void W0::player_frame_begin(ID3D11DeviceContext* context) {
    if (stock_.load()) return;
    // Frame generation's inputs read the scene by its own sample count too (the upscaler judges its own in
    // up_frame_begin): a scene that isn't multisampled has no depth for them.
    if (!playerSceneSeen_ && sceneWide_.known && depthWide_.known) {
        playerSceneSeen_ = true;
        if (fgenLive_ && sceneWide_.widened && !msaa_supported(sceneWide_.samples))
            fg_refuse(FgRefusal::Msaa,
                      printf_string("the eye's scene is x%u multisampled: MSAA off in the game's video settings, or a "
                                    "count the mod doesn't take (2x, 4x and 8x)",
                                    sceneWide_.samples));
    }
    if (playerVerdict_ || counts_.sceneFrames < kPlayerVerdictFrames) return;
    playerVerdict_ = true;
    const bool qvfrOff = gaveUp_.load();
    // A feature that started but never worked by now is refused (the developer path, ac_upscale 1 / ac_framegen 1,
    // as before 0.9.22: said, not refused).
    if (upStarted_ && upRefusal_ == UpRefusal::None && !qvfrOff) {
        const UpRefusal r = up_watchdog_verdict(upWd_);
        const std::string text = up_watchdog_text(upWd_);
        if (r != UpRefusal::None && upSettings_.key != 1)
            up_refuse(context, r,
                      printf_string("no eye evaluated in the session's first %llu scene frames (%s)",
                                    static_cast<unsigned long long>(kPlayerVerdictFrames), text.c_str()));
        else
            fgen_log(printf_string("ac upscale: verdict (session %u, frame %llu): %s: %s", sessions_,
                                   static_cast<unsigned long long>(current_),
                                   r == UpRefusal::None ? (upWd_.running() ? "running" : "not asked (every view off)")
                                                        : "would refuse, ac_upscale 1 keeps it",
                                   text.c_str()));
    }
    if (fgenLive_ && fgRefusal_ == FgRefusal::None && !qvfrOff) {
        if (!fgenMadeFrames_ && fgenSettings_.key != 1)
            fg_refuse(FgRefusal::Camera,
                      printf_string("no vectors made in the session's first %llu scene frames (the game's camera not "
                                    "read back, or its depth not copied: the 'ac framegen' lines above say which)",
                                    static_cast<unsigned long long>(kPlayerVerdictFrames)));
        else
            fgen_log(
                printf_string("ac framegen: verdict (session %u, frame %llu): %s (%llu eye frames with vectors made)",
                              sessions_, static_cast<unsigned long long>(current_),
                              fgenMadeFrames_ ? "running" : "no vectors yet, ac_framegen 1 keeps it",
                              static_cast<unsigned long long>(fgenMadeFrames_)));
    }
    player_surface();
}

void W0::player_notice(const PlayerNotice& n, bool upscaler) {
    if (!n.title || !host_) return;
    // (the card keeps only the latest notice: it lists every feature refused this session)
    (upscaler ? noticeUp_ : noticeFg_) = n;
    const bool both = noticeUp_.title && noticeFg_.title;
    const PlayerCard card = player_card(noticeUp_, noticeFg_);
    player_show(card.title, card.lines, both ? " (both features refused this session: one card)" : "");
}

bool W0::player_show(const std::wstring& title, const std::wstring& lines, const char* why) {
    if (title.empty() || !host_) return false;
    const SqvfrExtNotice* t = nullptr;
    if (host_->size >= offsetof(SqvfrHost, extension) + sizeof(host_->extension) && host_->extension)
        t = static_cast<const SqvfrExtNotice*>(host_->extension(host_, SQVFR_EXT_NOTICE, SQVFR_EXT_NOTICE_VERSION));
    if (!t || t->size < offsetof(SqvfrExtNotice, show) + sizeof(t->show) || !t->show) {
        fgen_log("ac player: the headset's notice isn't available in this core: '" + utf8(title.c_str()) +
                 "' said here only");
        return false;
    }
    t->show(utf8(title.c_str()).c_str(), utf8(lines.c_str()).c_str(), 0);
    std::string text = utf8(lines.c_str());
    for (char& c : text)
        if (c == '\n') c = '|';
    fgen_log("ac player: the headset's notice shown: " + utf8(title.c_str()) + " / " + text + why);
    return true;
}

void W0::player_surface() {
    if (surfaceSaid_ || stock_.load() || !counts_.sceneFrames) return;
    surfaceSaid_ = true;
    const bool qvfrOff = gaveUp_.load();
    SurfaceGate g = surface_;
    g.upscaler = qvfrOff                         ? "refused:qvfr-off"
                 : upRefusal_ != UpRefusal::None ? std::string("refused:") + up_refusal_id(upRefusal_)
                 : upStarted_                    ? "on"
                                                 : "off";
    g.framegen = qvfrOff                         ? "refused:qvfr-off"
                 : fgRefusal_ != FgRefusal::None ? std::string("refused:") + fg_refusal_id(fgRefusal_)
                 : fgenLive_                     ? "on"
                                                 : "off";
    bool pass = false, failed = false;
    fgen_log(surface_gate_line(g, pass) + printf_string(" [session %u]", sessions_));
    fgen_log(surface_gate_control(g, failed) + printf_string(" [session %u]", sessions_));
}

void W0::up_refuse(ID3D11DeviceContext* context, UpRefusal r, const std::string& why) {
    if (upRefusal_ != UpRefusal::None) return;
    upRefusal_ = r;
    upOff_ = why;
    const PlayerNotice n = up_refusal_notice(r);
    fgen_log(
        printf_string("ac upscale: refused (session %u, frame %llu): %s: %s; the views drawn as without the "
                      "upscaler for the rest of the session (the focus views at their full size from the next frame "
                      "on)%s",
                      sessions_, static_cast<unsigned long long>(current_), up_refusal_id(r), why.c_str(),
                      n.title ? "; the headset's notice shown" : " (no notice of its own)"));
    if (upStarted_ && context) sqvfr::upscale_stop(host_, context);  // (the drawing thread: up_frame_begin's)
    upStarted_ = upSceneOk_ = false;
    upJitterLive_.store(false);
    upLive_ = false;
    if (upFocusScale_[0] < 1 || upFocusScale_[1] < 1)  // (0.9.23: nothing upscales a focus view drawn smaller now)
        up_log(printf_string("ac upscale: focus views at their full size (session %u, frame %llu): the upscaler refused "
                             "for the session (from the next frame on)",
                             sessions_, static_cast<unsigned long long>(current_)));
    upFocusScale_[0] = upFocusScale_[1] = 1.0;
    player_notice(n, true);
    player_cars_check();
}

void W0::fg_refuse(FgRefusal r, const std::string& why) {
    if (fgRefusal_ != FgRefusal::None) return;
    fgRefusal_ = r;
    fgenCaps_.store(false);  // (framegen_caps: no vectors from now, the core's next xrWaitFrame stops generating)
    fgenLive_ = false;
    uiLive_ = false;
    uiCaps_.store(false);
    const PlayerNotice n = fg_refusal_notice(r);
    fgen_log(
        printf_string("ac framegen: refused (session %u, frame %llu): %s: %s; framegen_caps answers no vectors "
                      "from now (the core shows every frame as the game's, at the full rate)%s",
                      sessions_, static_cast<unsigned long long>(current_), fg_refusal_id(r), why.c_str(),
                      n.title ? "; the headset's notice shown" : ""));
    player_notice(n, false);
    player_cars_check();
}

void W0::player_cars_check() {
    if (!carsLive_ || fgenLive_ || upLive_) return;
    cars_live_session_end();
    fgen_log(
        printf_string("ac cars: off (session %u, frame %llu): neither frame generation nor the upscaler runs now: "
                      "no learning, no volumes",
                      sessions_, static_cast<unsigned long long>(current_)));
}

}  // namespace acmod
