// Settings panel's segmented category tabs (Mods, Games in the rail, General & tray, Backup & release).
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include <windows.h>

#include "../../games/game.h"
#include "card.h"
#include "controls.h"
#include "window_state.h"

namespace simqvfr::launcher::ui::win {

namespace {

constexpr int kSettingsTabCount = 4;
constexpr float kSectionCardRadius = 6.0f;

std::wstring rail_game_note(const games::GameInfo& game) {
    const bool shown = game_shown(game), locked = shown && shown_game_count() <= 1, found = installed(game);
    return locked   ? tr(L"The last game in the rail: show another to hide it.")
           : !found ? shown ? tr(L"Not found by Steam: choose its folder in Launch checks.")
                            : tr(L"Not found by Steam. Turn it on if it’s installed elsewhere.")
           : shown  ? L""
                    : tr(L"Hidden. Its settings are kept for when you show it again.");
}

int available_game_count() {
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    int available = 0;
    for (std::size_t i = 0; i < count; ++i)
        if (game_available(*all[i])) ++available;
    return available;
}

// Draws one Settings section card (`surface`, `6px` radius, `1px` border, `1px` separators between rows).
void settings_card(Body& b, const std::wstring& title, const std::function<void(Body&)>& rows) {
    if (!title.empty()) {
        b.custom(t::kHeadline.lineHeight, [&](const Rect& r) {
            reader_text(r, title, 3);
            app.canvas.text(title, t::kHeadline, r, col(app.c->label));
        });
    }
    constexpr float kPadX = 14.0f, kPadY = 12.0f;
    Body measure(0, 0, b.width() - 2 * kPadX, false);
    rows(measure);
    const float ch = measure.height() + 2 * kPadY;
    b.custom(ch, [&](const Rect& card) {
        app.canvas.fill(card, col(app.c->surface), kSectionCardRadius);
        app.canvas.stroke(card, col(app.c->card_border), 1, kSectionCardRadius);
        Body in(card.x + kPadX, card.y + kPadY, card.w - 2 * kPadX, true);
        rows(in);
    });
}

void draw_rail_game_cell(const Rect& r, size_t i, bool labelColor) {
    std::size_t count = 0;
    const games::GameInfo* game = games::all_games(count)[i];
    const bool shown = game_shown(*game), locked = shown && shown_game_count() <= 1, found = installed(*game);
    const std::wstring desc = rail_game_note(*game);
    Canvas& cv = app.canvas;
    const t::Accent a = game_accent(*game);
    cv.fill(r, col(app.c->surface), kSectionCardRadius);
    cv.stroke(r, col(app.c->card_border), 1, kSectionCardRadius);

    constexpr float kSwatchW = 36.0f, kSwatchH = 26.0f, kPadX = 10.0f;
    const Rect swatch{r.x + kPadX, r.y + (r.h - kSwatchH) / 2, kSwatchW, kSwatchH};
    const bool open = app.popup.open && app.popup.owner == kColorGame && static_cast<int>(i) == color_game_index();
    cv.fill(swatch, col(open || pointer_in(swatch) ? app.c->control_hover : app.c->control_bg), t::kRadiusControl);
    cv.stroke(swatch, col(app.c->control_border), 1, t::kRadiusControl);
    cv.circle(swatch.x + 12, swatch.y + kSwatchH / 2, 5.0f, col(a.accent_fill), true);
    cv.path(kIconChevronDown, {swatch.x + 21, swatch.y + (kSwatchH - 10) / 2, 9, 10}, 10, col(app.c->label_secondary),
            1.5f);
    if (focused(kColorGame) && app.focusOption == static_cast<int>(i)) focus_ring(swatch, t::kRadiusControl);
    app.hits.push_back({kColorGame, swatch, static_cast<int>(i),
                        trf(L"Change {game}’s colour", {{L"game", game->shortName}}), tr(L"Change its colour")});

    const float tx = swatch.right() + 10.0f;
    const float tw = std::max(40.0f, r.right() - kPadX - kSwitchW - 10.0f - tx);
    const float dh = desc.empty() ? 0.0f : cv.measure_height(desc, t::kCallout, tw);
    const float ty = r.y + (r.h - t::kBodyMedium.lineHeight - (dh > 0 ? 2.0f + dh : 0.0f)) / 2;
    const std::wstring name = fit(game->name, t::kBodyMedium, tw);
    cv.text(name, t::kBodyMedium, {tx, ty, tw, t::kBodyMedium.lineHeight}, col(app.c->label));
    if (!found) {
        const float nx = tx + std::ceil(cv.measure(name, t::kBodyMedium)) + t::kSpace2;
        badge(nx, ty, 3, tr(L"Not found"), std::max(0.0f, tx + tw - nx));
    }
    if (dh > 0)
        cv.text(desc, t::kCallout, {tx, ty + t::kBodyMedium.lineHeight + 2.0f, tw, dh + 2.0f},
                col(app.c->label_secondary), Align::Leading, false, true);

    const Rect sw{r.right() - kPadX - kSwitchW, r.y + (r.h - kSwitchH) / 2, kSwitchW, kSwitchH};
    const Rect hit{tx, r.y, r.right() - tx, r.h};
    const int state = locked                                                              ? 0
                      : app.pressed == kGameShown && hit.contains(app.mouseX, app.mouseY) ? 2
                      : pointer_in(hit)                                                   ? 1
                                                                                          : 0;
    switch_track(sw, shown, locked, state);
    if (!locked) {
        if (focused(kGameShown) && app.focusOption == static_cast<int>(i)) focus_ring(sw, t::kRadiusSwitch);
        app.hits.push_back({kGameShown, hit, static_cast<int>(i), L"", tr(L"In the rail"), shown ? 1 : 0});
    }
    app.drawnLabels.push_back({game->name, app.drawingSection, r});
    if (labelColor) app.drawnLabels.push_back({tr(L"Colour"), app.drawingSection, r});
}

float games_rail_tab(float x, float y, float w, bool draw) {
    load_color_edit();
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    std::vector<size_t> singleLine, withNote;
    for (size_t i = 0; i < count; ++i) {
        if (!game_available(*all[i])) continue;
        if (rail_game_note(*all[i]).empty())
            singleLine.push_back(i);
        else
            withNote.push_back(i);
    }

    const int cols = w >= 500.0f ? 2 : 1;
    constexpr float kGap = 10.0f, kCellH = 48.0f;
    const float cw = cols == 2 ? std::floor((w - kGap) / 2) : w;
    Body b(x, y, w, draw);
    const std::wstring section = app.drawingSection;
    app.drawingSection = tr(L"Games in the rail");
    b.custom(t::kCallout.lineHeight, [&](const Rect& r) {
        const std::wstring intro =
            tr(L"Choose which installed games appear in the left rail and pick each game’s marker colour.");
        app.canvas.text(fit(intro, t::kCallout, r.w), t::kCallout, r, col(app.c->label_secondary));
        reader_text(r, intro);
    });
    bool labeledColor = false;
    if (!singleLine.empty()) {
        const size_t rows = (singleLine.size() + static_cast<size_t>(cols) - 1) / static_cast<size_t>(cols);
        const float gridH = static_cast<float>(rows) * kCellH + static_cast<float>(rows - 1) * kGap;
        b.custom(gridH, [&](const Rect& area) {
            for (size_t k = 0; k < singleLine.size(); ++k) {
                const size_t row = k / static_cast<size_t>(cols);
                const size_t colIdx = k % static_cast<size_t>(cols);
                const Rect cell{area.x + static_cast<float>(colIdx) * (cw + kGap),
                                area.y + static_cast<float>(row) * (kCellH + kGap), cw, kCellH};
                draw_rail_game_cell(cell, singleLine[k], !labeledColor);
                labeledColor = true;
            }
        });
    }
    for (const size_t i : withNote) {
        const std::wstring note = rail_game_note(*all[i]);
        const float tw = std::max(80.0f, w - 120.0f);
        const float h = std::max(
            kCellH, 16.0f + t::kBodyMedium.lineHeight + 2.0f + app.canvas.measure_height(note, t::kCallout, tw));
        const bool labelColor = !labeledColor;
        labeledColor = true;
        b.custom(h, [i, labelColor](const Rect& cell) { draw_rail_game_cell(cell, i, labelColor); });
    }
    b.note(tr(L"A game’s colour marks it on the rail. Installed games are in the rail unless you hide them."));
    app.drawingSection = section;
    return b.height();
}

float general_tray_tab(float x, float y, float w, bool draw) {
    Body b(x, y, w, draw);
    const std::wstring section = app.drawingSection;
    app.drawingSection = tr(L"General & tray");
    settings_card(b, tr(L"Language & streaming"), [](Body& in) {
        std::vector<std::wstring> names;
        const int selected = language_items(names);
        const std::wstring value =
            names[static_cast<size_t>(std::clamp(selected, 0, static_cast<int>(names.size()) - 1))];
        in.popup_help(
            kLanguage, tr(L"Launcher language"), value, names,
            tr(L"The launcher’s and the headset menu’s text; it changes in a running game too. Translations are "
               L"files in the lang folder; a line not translated yet shows in English."),
            popup_width(&value, 1, 176));
        in.divider();
        in.action(tr(L"Streaming mirror"), streaming_summary(), kStreamingOpen, tr(L"Open…"));
    });
    settings_card(b, tr(L"System tray"), [](Body& in) {
        in.toggle(kCloseToTray, tr(L"Close to tray"), app.s.closeToTray,
                  tr(L"Closing or minimizing the window keeps the launcher running in the tray."));
        in.divider();
        in.toggle(kTrayOnGameStart, tr(L"Hide to tray when a game starts"), app.s.trayOnGameStart,
                  tr(L"The window goes to the tray once Launch has started the game."));
    });
    app.drawingSection = section;
    return b.height();
}

float backup_release_tab(float x, float y, float w, bool draw) {
    Body b(x, y, w, draw);
    const std::wstring section = app.drawingSection;
    app.drawingSection = tr(L"Backup & release");
    settings_card(b, tr(L"Earlier settings"), [](Body& in) {
        in.action(
            tr(L"Import from Sim-QVFR 1.2"),
            tr(L"Brings the settings, saved profiles and each game’s own settings over from an earlier Sim-QVFR’s "
               L"folder. What is here now is backed up first."),
            kImportSettings, tr(L"Import…"));
    });
    settings_card(b, tr(L"Previous release"), [](Body& in) {
        in.action(tr(L"Go back to the previous release"),
                  app.installing ? app.installProgress.step
                                 : tr(L"Installs the Sim-QVFR release before this one over it, from GitHub. About’s Go "
                                      L"back undoes it."),
                  kGoStable, tr(L"Go back…"));
    });
    app.drawingSection = section;
    return b.height();
}

}  // namespace

int settings_tab_items(std::vector<std::wstring>& items) {
    items = {tr(L"Mods"), tr(L"Games in the rail"), tr(L"General & tray"), tr(L"Backup & release")};
    return std::clamp(app.settingsTab, 0, kSettingsTabCount - 1);
}

void settings_tab_bar(const Rect& r) {
    std::vector<std::wstring> items;
    const int selected = settings_tab_items(items);
    const int counts[kSettingsTabCount] = {static_cast<int>(app.mods.size()), available_game_count(), -1, -1};

    Canvas& cv = app.canvas;
    const uint32_t trackBg = app.dark ? 0x121419 : app.c->surface_2;
    const uint32_t activeBg = app.dark ? 0x282c36 : app.c->surface;
    const uint32_t activeBorder = app.dark ? 0x3d4250 : app.c->field_border;
    cv.fill(r, col(trackBg), 7.0f);
    cv.stroke(r, col(app.c->line), 1, 7.0f);

    constexpr float kPad = 3.0f, kGap = 3.0f;
    const float slotW = (r.w - 2 * kPad - kGap * (kSettingsTabCount - 1)) / kSettingsTabCount;
    for (int i = 0; i < kSettingsTabCount; ++i) {
        const Rect item{r.x + kPad + static_cast<float>(i) * (slotW + kGap), r.y + kPad, slotW, r.h - 2 * kPad};
        const bool active = i == selected;
        if (active) {
            cv.fill(item, col(activeBg), 5.0f);
            cv.stroke(item, col(activeBorder), 1, 5.0f);
        } else if (pointer_in(item)) {
            cv.fill(item, col(app.c->control_hover, app.dark ? 0.55f : 0.7f), 5.0f);
        }
        const t::TypeStyle& style = active ? t::kBodyStrong : t::kBodyMedium;
        const std::wstring& label = items[static_cast<size_t>(i)];
        const bool hasCount = counts[i] >= 0;
        const std::wstring countText = hasCount ? std::to_wstring(counts[i]) : std::wstring();
        const float countW =
            hasCount ? std::max(18.0f, std::ceil(cv.measure(countText, t::kSubheadline)) + 10.0f) : 0.0f;
        const float gap = hasCount ? 6.0f : 0.0f;
        const float maxLabelW = std::max(24.0f, item.w - 14.0f - countW - gap);
        const std::wstring shown = fit(label, style, maxLabelW);
        const float labelW = std::ceil(cv.measure(shown, style));
        const float startX = item.x + (item.w - (labelW + gap + countW)) / 2;
        cv.text(shown, style, {startX, item.y, labelW + 2, item.h},
                col(active ? app.c->label : app.c->label_secondary));
        if (hasCount) {
            const Rect pill{startX + labelW + gap, item.y + (item.h - 17.0f) / 2, countW, 17.0f};
            cv.fill(pill, col(active ? app.c->accent_fill : app.c->surface, active ? (app.dark ? 0.22f : 0.14f) : 1.0f),
                    8.5f);
            cv.text(countText, t::kSubheadline, pill, col(active ? app.c->accent : app.c->label_secondary),
                    Align::Center);
        }
        if (active && focused(kSettingsTab)) focus_ring(item, 5.0f);
        app.hits.push_back({kSettingsTab, item, i, shown != label ? label : std::wstring(), label, active ? 1 : 0});
    }
}

float settings_pane(float x, float y, float w, bool draw) {
    switch (std::clamp(app.settingsTab, 0, kSettingsTabCount - 1)) {
        case 1:
            return games_rail_tab(x, y, w, draw);
        case 2:
            return general_tray_tab(x, y, w, draw);
        case 3:
            return backup_release_tab(x, y, w, draw);
        default:
            return settings_mods_tab(x, y, w, draw);
    }
}

}  // namespace simqvfr::launcher::ui::win
