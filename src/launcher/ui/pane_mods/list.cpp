// Mods in the launcher (src/launcher/ui/pane_mods/): the Settings panel, with its Mods section (Sim-QVFR's own,
// third-party, developer folder: a row per mod, its status in pills) and the app's own settings under it.
#include <algorithm>
#include <string>
#include <vector>

#include "../../mod_catalog.h"
#include "../../update_check.h"
#include "launcher_version.h"
#include "../../../games/game.h"
#include "../../../mod_api/mod_trust.h"
#include "../window_state.h"
#include "../card.h"
#include "../controls.h"
#include "internal.h"

namespace simqvfr::launcher::ui::win {

namespace {

// ---- The Settings panel's mods list and a mod's Details (drawn to Willie's mockups) ---------------------------------

constexpr const char* kIconChevronRight = "M6 3.5L10.5 8 6 12.5";
constexpr const char* kIconChevronDown = "M3.5 6L8 10.5 12.5 6";
constexpr const char* kIconFolder = "M1.75 4.25v8h12.5v-6.5H7.5L6 4.25z";
constexpr const char* kIconUpload = "M8 11V2.75M4.75 6L8 2.75 11.25 6M2.75 10.5v2.75h10.5V10.5";

}  // namespace

namespace pane_mods_impl {

// A game's full name from its id (a built-in game or one a mod adds), else the id.
std::wstring mod_game_name(const std::wstring& id) {
    std::string narrow;
    for (wchar_t c : id)
        narrow += c < 0x80 ? static_cast<char>(c) : '?';
    if (const games::GameInfo* g = games::game_by_id(narrow.c_str()))
        return g->name;
    return id;
}

}  // namespace pane_mods_impl

namespace {

std::wstring games_line(const ModEntry& m) {
    std::wstring line;
    for (const std::wstring& g : m.games)
        line += (line.empty() ? L"" : L", ") + mod_game_name(g);
    return line;
}

}  // namespace

namespace pane_mods_impl {

// A pill: its text in a tone's colour on that tone's tint. Tones: 0 green, 1 amber, 2 red, 3 grey, 4 muted text with a
// green icon (Official: a fact, not an alarm); `bare`: no fill (the green "Approved"). Returns its width; draws only
// with `draw`.
float pill(float x, float y, int tone, const std::wstring& text, const char* icon, bool bare, bool draw) {
    const float iconW = icon ? 16.0f : 0.0f;
    const float padX = bare ? 4.0f : 10.0f;
    const float w = std::ceil(app.canvas.measure(text, t::kBadge)) + 2 * padX + iconW + 2;
    if (draw) {
        const uint32_t bg[] = {app.c->success_bg, app.c->warning_bg, app.c->danger_bg, app.c->segment_track, 0};
        const uint32_t fg[] = {app.c->success, app.c->warning, app.c->danger, app.c->label_secondary,
                               app.c->text_muted};
        if (!bare && tone != 4)  // as every chip: its tint, the control radius, no edge
            app.canvas.fill({x, y, w, 22}, col(bg[tone]), t::kRadiusControl);
        if (icon)
            app.canvas.path(icon, {x + padX, y + 5, 12, 12}, 16, col(tone == 4 ? app.c->success : fg[tone]), 1.6f);
        app.canvas.text(text, t::kBadge, {x + padX + iconW, y, w - 2 * padX - iconW, 22}, col(fg[tone]), Align::Center);
    }
    return w;
}

}  // namespace pane_mods_impl

namespace {

// The pills a mod's row shows: what loads, in short.
struct PillSpec {
    int tone;
    std::wstring text;
    const char* icon;
    bool bare;
};

std::vector<PillSpec> row_pills(size_t i) {
    const ModEntry& m = app.mods[i];
    const ModStatus& st = app.modStatus[i];
    std::vector<PillSpec> p;
    if (!m.error.empty()) {
        p.push_back({2, tr(L"Won’t load"), nullptr, false});
        return p;
    }
    if (m.patchesGameCode)  // whatever else it is: said first
        p.push_back({1, tr(L"Patches game code"), kIconWarn, false});
    if (m.experimental)  // a caution in words, no fill: the fill is kept for what patches the game
        p.push_back({1, tr(L"Experimental"), nullptr, true});
    if (m.developer) {
        p.push_back({1, tr(L"Developer folder, offline only"), nullptr, false});
        return p;
    }
    if (update_available(i))
        p.push_back({1, tr(L"Update available"), nullptr, false});
    switch (st.offline.trust) {
    case ModTrust::Official: p.push_back({4, tr(L"Official"), kIconCheck, true}); break;
    case ModTrust::FirstPartyUnsignedBuild:
        p.push_back({3, channel_named(SIM_QVFR_CHANNEL) == Channel::Nightly ? tr(L"Nightly, unsigned") : tr(L"Unsigned build"),
                     nullptr, false});
        break;
    case ModTrust::Community:
        p.push_back({0, tr(L"Approved"), kIconCheck, true});
        if (!st.facts.signatureTrusted)
            p.push_back({1, tr(L"Unsigned, offline only"), nullptr, true});
        else
            p.push_back(st.approval.online ? PillSpec{1, tr(L"Online allowed"), nullptr, false}
                                           : PillSpec{3, tr(L"Signed, offline"), nullptr, false});
        break;
    case ModTrust::Refused:
        if (st.approvable)
            p.push_back(st.approval.sha256.empty() ? PillSpec{1, tr(L"Needs approval"), nullptr, false}
                                                   : PillSpec{2, tr(L"File changed"), nullptr, false});
        else
            p.push_back({2, tr(L"Won’t load"), nullptr, false});
        break;
    }
    return p;
}

constexpr float kModRowH = 56;

// One group of the list ("Sim-QVFR's own", "Third-party"): its heading and caption, then its rows in a rounded card; each row
// opens the mod's Details.
void mod_group(Body& b, const std::wstring& title, const std::wstring& caption, const std::vector<size_t>& rows) {
    if (rows.empty())
        return;
    b.custom(t::kHeadline.lineHeight, [&](const Rect& r) {  // a section's heading, as every panel's (headline)
        app.canvas.text(title, t::kHeadline, {r.x, r.y, r.w, r.h}, col(app.c->label));
        const float tw = std::ceil(app.canvas.measure(title, t::kHeadline));
        app.canvas.text(caption, t::kSubheadline, {r.x + tw + 10, r.y, r.w - tw - 10, r.h}, col(app.c->label_muted));
        reader_text(r, title + L". " + caption, 3);
    });
    b.custom(kModRowH * static_cast<float>(rows.size()), [&](const Rect& box) {
        app.canvas.fill(box, col(app.c->group_bg), t::kRadiusGroup);
        app.canvas.stroke(box, col(app.c->card_border), 1, t::kRadiusGroup);
        for (size_t k = 0; k < rows.size(); ++k) {
            const size_t i = rows[k];
            const ModEntry& m = app.mods[i];
            const Rect row{box.x, box.y + kModRowH * static_cast<float>(k), box.w, kModRowH};
            if (pointer_in(row))
                app.canvas.fill(row.inset(1, 1), col(app.c->control_hover, 0.6f), t::kRadiusGroup - 1);
            if (k > 0)
                app.canvas.line(row.x + 12, row.y + 0.5f, row.right() - 12, row.y + 0.5f, col(app.c->separator), 1);
            // No icon: a mod's row has none of its own to show, and the same default on every row says nothing.
            // Pills and the chevron, trailing.
            const std::vector<PillSpec> pills = row_pills(i);
            float px = row.right() - 14 - 12;
            app.canvas.path(kIconChevronRight, {px, row.y + (kModRowH - 12) / 2, 12, 12}, 16, col(app.c->label_muted), 1.6f);
            px -= 10;
            std::wstring spoken;
            for (auto it = pills.rbegin(); it != pills.rend(); ++it) {
                const float w = pill(0, 0, it->tone, it->text, it->icon, it->bare, false);
                px -= w;
                pill(px, row.y + (kModRowH - 22) / 2, it->tone, it->text, it->icon, it->bare, true);
                px -= 6;
                spoken = it->text + (spoken.empty() ? L"" : L", " + spoken);
            }
            const float tx = row.x + 16, tw = std::max(40.0f, px - tx - 8);
            const std::wstring name = m.name.empty() ? m.id : m.name;
            app.canvas.text(fit(name, t::kBodyStrong, tw), t::kBodyStrong, {tx, row.y + 9, tw, 20}, col(app.c->label));
            std::wstring sub = m.error.empty() ? games_line(m) : m.error;
            if (m.error.empty() && !mod_api::first_party_mod(m.id) && !m.version.empty())
                sub += (sub.empty() ? L"" : L", ") + trf(L"v{version}", {{L"version", m.version}});
            app.canvas.text(fit(sub, t::kSubheadline, tw), t::kSubheadline, {tx, row.y + 29, tw, 17}, col(app.c->label_secondary));
            reader_text(row, name + L". " + sub + L". " + spoken);
            app.hits.push_back({static_cast<Ctl>(kModDetails0 + static_cast<int>(i)), row, -1, {}, name});
            if (focused(static_cast<Ctl>(kModDetails0 + static_cast<int>(i))))
                focus_ring(row.inset(1, 1), t::kRadiusGroup - 1);
        }
    });
}

}  // namespace

// The Settings panel (the rail's Settings button): the app's own settings, not a game's. Its Mods section lists every
// installed mod, whichever games it covers.
float settings_pane(float x, float y, float w, bool draw) {
    ensure_read();
    Body b(x, y, w, draw);
    // Header: "Mods" and what approval means; Rescan, Open the folder, Check for updates, Add mod… trailing.
    const std::wstring title = tr(L"Mods");
    const std::wstring intro = tr(L"Mods from anyone other than Sim-QVFR stay off until you approve them.");
    const std::vector<Body::ButtonSpec> tools = {{kModsReload, tr(L"Rescan"), Btn::Secondary, kIconReset},
                                                 {kModsOpenFolder, tr(L"Open the folder"), Btn::Secondary, kIconFolder},
                                                 {kModsCheck, tr(L"Check for updates"), Btn::Secondary},
                                                 {kModsAdd, tr(L"Add mod…"), Btn::Primary, kIconPlus}};
    float toolsW = 0;
    for (const Body::ButtonSpec& s : tools)
        toolsW += button_width(s.label) + (s.icon ? 24.0f : 0.0f) + (toolsW > 0 ? 6.0f : 0.0f);
    const float titleW = std::ceil(app.canvas.measure(title, t::kHeadline));
    const bool oneLine = w - toolsW >= titleW + 16;  // the buttons on the title's line, else on their own under it
    // Under the title, the buttons in rows that stop at the panel's edge (a longer language): a button that doesn't fit
    // starts the next row, each row after the first aligned right.
    std::vector<Rect> places;
    {
        float bx = oneLine ? w - toolsW : 0, by = oneLine ? 0 : t::kControlHeight + 8;
        size_t rowStart = 0;
        const auto align_right = [&](size_t from) {
            if (from == 0 || from >= places.size())
                return;
            const float shift = w - places.back().right();
            for (size_t k = from; k < places.size(); ++k)
                places[k].x += shift;
        };
        for (const Body::ButtonSpec& s : tools) {
            const float bw = button_width(s.label) + (s.icon ? 24.0f : 0.0f);
            if (!oneLine && bx > 0 && bx + bw > w) {
                align_right(rowStart);
                rowStart = places.size();
                bx = 0;
                by += t::kControlHeight + 6;
            }
            places.push_back({bx, by, bw, t::kControlHeight});
            bx += bw + 6;
        }
        align_right(rowStart);
    }
    const float introH = app.canvas.measure_height(intro, t::kCallout, w);
    const float lineH = t::kControlHeight;
    const float buttonsB = places.empty() ? lineH : places.back().bottom();
    const float headH = std::max(lineH, buttonsB) + 2 + introH;
    b.custom(headH, [&](const Rect& r) {
        app.canvas.text(title, t::kHeadline, {r.x, r.y, w, lineH}, col(app.c->label));
        reader_text({r.x, r.y, titleW, lineH}, title, 2);
        for (size_t k = 0; k < tools.size(); ++k) {
            const Body::ButtonSpec& s = tools[k];
            const Rect br{r.x + places[k].x, r.y + places[k].y, places[k].w, places[k].h};
            button(s.id, br, s.label, s.style, s.icon);  // a secondary one edged (controls.cpp)
        }
        const float iy = r.y + std::max(lineH, buttonsB) + 2;
        app.canvas.text(intro, t::kCallout, {r.x, iy, w, introH + 2}, col(app.c->label_secondary), Align::Leading, false, true);
        reader_text({r.x, iy, w, introH}, intro);
    });
    if (app.modsBusy)
        b.note(tr(L"Working…"));
    else if (!app.modsMessage.empty()) {
        // Wrapped, in its tone's colour: a refusal says why in full.
        const uint32_t tones[] = {app.c->success, app.c->warning, app.c->danger, app.c->label_secondary};
        const uint32_t tone = tones[std::clamp(app.modsTone, 0, 3)];
        const std::wstring message = app.modsMessage;
        const float mh = app.canvas.measure_height(message, t::kCallout, w);
        b.custom(mh, [message, mh, tone](const Rect& r) {
            app.canvas.text(message, t::kCallout, {r.x, r.y, r.w, mh + 2}, col(tone), Align::Leading, false, true);
            reader_text(r, message);
        });
    }
    // Built in (Sim-QVFR's own), then third-party.
    std::vector<size_t> own, others, developer;
    for (size_t i = 0; i < app.mods.size() && i < app.modStatus.size(); ++i)
        (app.mods[i].developer                 ? developer
         : mod_api::first_party_mod(app.mods[i].id) ? own
                                                    : others)
            .push_back(i);
    std::wstring ownCaption;
    if (!own.empty()) {
        const ModEntry& first = app.mods[own.front()];
        if (!first.version.empty())
            ownCaption = trf(L"v{version}", {{L"version", first.version}});
        if (!first.sdk.empty())
            ownCaption += (ownCaption.empty() ? L"" : L", ") + trf(L"SDK {version}", {{L"version", first.sdk}});
    }
    mod_group(b, tr(L"Sim-QVFR’s own"), ownCaption, own);
    mod_group(b, tr(L"Third-party"), tr(L"Not made by Sim-QVFR"), others);
    more_games_group(b);  // Sim-QVFR's own mods not installed (game_picker_ui.cpp)
    if (!app.modsDeveloperFolder.empty()) {  // developer mode on: always said, even with no mod in the folder yet
        const std::wstring label = trf(L"Developer mode is on: mods in {folder} load without approval, offline only.",
                                       {{L"folder", app.modsDeveloperFolder}});
        const uint32_t tone = app.c->warning;
        const float lh = app.canvas.measure_height(label, t::kCallout, w);
        b.custom(lh, [label, lh, tone](const Rect& r) {
            app.canvas.text(label, t::kCallout, {r.x, r.y, r.w, lh + 2}, col(tone), Align::Leading, false, true);
            reader_text(r, label);
        });
        mod_group(b, tr(L"Developer folder"), tr(L"Your own builds"), developer);
    }
    // The games in the rail and their colours (Games in the rail, once on the Game tab). Each section as the mods' are:
    // its heading, its rows in a card.
    b.boxed(tr(L"Games in the rail"), [](Body& in) { games_card().body(in); });
    // The launcher's language (lang.h; [launcher] language): Windows' language, English, or a lang\ file; it applies at
    // once. Here with the app's other settings (it was in About).
    b.boxed(tr(L"Language"), [](Body& in) {
        std::vector<std::wstring> names;
        const int selected = language_items(names);
        const std::wstring value = names[static_cast<size_t>(std::clamp(selected, 0, static_cast<int>(names.size()) - 1))];
        // As wide as the language shown (at least 160): its description gets the rest (its menu shows every name whole).
        in.popup_help(kLanguage, tr(L"Launcher language"), value, names,
                      tr(L"The launcher’s and the headset menu’s text; it changes in a running game too. Translations are "
                         L"files in the lang folder; a line not translated yet shows in English."),
                      popup_width(&value, 1, 160));
    });
    // The clean mirror for OBS, recording and streaming: its own panel (pane_streaming.cpp).
    b.boxed(tr(L"Streaming"), [](Body& in) {
        in.action(tr(L"Streaming mirror"), streaming_summary(), kStreamingOpen, tr(L"Open…"));
    });
    // The launcher's window and the system tray (tray.cpp).
    b.boxed(tr(L"System tray"), [](Body& in) {
        in.toggle(kCloseToTray, tr(L"Close to tray"), app.s.closeToTray,
                  tr(L"Closing or minimizing the window keeps the launcher running in the tray."));
        in.toggle(kTrayOnGameStart, tr(L"Hide to tray when a game starts"), app.s.trayOnGameStart,
                  tr(L"The window goes to the tray once Launch has started the game."));
    });
    // Focus as its own layer moved to each game's Game tab, the Composer card (pane_games.cpp): a per-game choice.
    // Settings from an older Sim-QVFR in another folder (an install beside a portable 1.2; settings_upgrade_ui.cpp).
    b.boxed(tr(L"Earlier settings"), [](Body& in) {
        in.action(tr(L"Import from Sim-QVFR 1.2"),
                  tr(L"Brings the settings, saved profiles and each game’s own settings over from an earlier Sim-QVFR’s "
                     L"folder. What is here now is backed up first."),
                  kImportSettings, tr(L"Import…"));
    });
    // The way back to the release before this one (update_install.cpp start_go_previous).
    b.boxed(tr(L"Previous release"), [](Body& in) {
        in.action(tr(L"Go back to the previous release"),
                  app.installing ? app.installProgress.step
                                 : tr(L"Installs the Sim-QVFR release before this one over it, from GitHub. About’s Go "
                                      L"back undoes it."),
                  kGoStable, tr(L"Go back…"));
    });
    // The drop zone: a zip dropped anywhere on the window adds it; a click chooses one. Room under it to the end.
    b.custom(56 + t::kSpace4, [](const Rect& whole) {
        const Rect r{whole.x, whole.y, whole.w, 56};
        const bool over = pointer_in(r);
        if (over)
            app.canvas.fill(r, col(app.c->control_hover, 0.5f), t::kRadiusControl);
        // One dashed rounded outline, closed at its corners.
        app.canvas.stroke_dashed(r, col(over ? app.c->accent : app.c->control_border), 1, t::kRadiusControl, 4, 4);
        const std::wstring text = tr(L"Drop a mod’s .zip anywhere in this window to add it");
        const float tw = std::ceil(app.canvas.measure(text, t::kCallout));
        const float x0 = r.x + (r.w - tw - 22) / 2;
        app.canvas.path(kIconUpload, {x0, r.y + (r.h - 14) / 2, 14, 14}, 16, col(app.c->label_secondary), 1.5f);
        app.canvas.text(text, t::kCallout, {x0 + 22, r.y, tw + 2, r.h}, col(app.c->label_secondary));
        app.hits.push_back({kModsAdd, r, -1, {}, text});
    });
    return b.height();
}

}  // namespace simqvfr::launcher::ui::win
