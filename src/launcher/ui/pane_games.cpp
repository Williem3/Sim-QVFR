// The Games card (which games are in the rail, each one's colour), the colour panel, the game's own options, and the
// Game tab's page of cards.
#include <algorithm>
#include <cmath>
#include <iterator>
#include <string>
#include <vector>

#include <windows.h>
#include <shellapi.h>

#include <filesystem>

#include "../launcher.h"
#include "../game_tabs.h"
#include "../implicit_layer.h"
#include "../openvr_dll.h"
#include "../preflight.h"
#include "../../games/ac/csp_setup.h"
#include "../../games/game.h"
#include "window_state.h"
#include "card.h"
#include "controls.h"
#include "form.h"

namespace simqvfr::launcher::ui::win {

// ---- Games ------------------------------------------------------------------------------------

// Which games are installed (launcher.h game_installed), by id: looked up when the window opens, comes back to the front
// or a game's folder is chosen.
void refresh_installed() {
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    for (std::size_t i = 0; i < count; ++i)
        app.installed[games::wide_id(*all[i])] = game_installed(*all[i]);
}

bool installed(const games::GameInfo& game) {
    const auto it = app.installed.find(games::wide_id(game));
    return it == app.installed.end() || it->second;
}

// A tab by default: installed, or added by a mod the core takes (Sim-QVFR's own, an approved community mod, or one of
// developer mode's): a game a mod brings may be one Steam doesn't list. An unapproved community mod's game: no tab.
bool shown_by_default(const games::GameInfo& game) { return installed(game) || mod_game_approved(game); }

// Sim-QVFR's own games come as mods (game_picker.h): one of them is there only while its mod is installed
// (mods\<id>, SCS's for ATS and ETS2), whatever Steam has. A community mod's game: while its mod is in the mods list
// (mod_game_listed), so a removed mod's game leaves the rail at once (games.cpp keeps its GameInfo for the process).
bool game_available(const games::GameInfo& game) {
    if (games::mod_game(&game))
        return mod_game_listed(game);
    return game_has_installed_mod(games::wide_id(game), installed_own_mods());
}

// A game has a tab when it is available and shown by default and not hidden, or when the user gave it one (one Steam
// doesn't find, installed elsewhere: its folder is chosen in Launch checks).
bool game_shown(const games::GameInfo& game) {
    return game_available(game) &&
           rail_shows(shown_by_default(game), app.s.hiddenGames, app.s.shownGames, games::wide_id(game));
}

void keep_selected_game_shown() {
    if (game_shown(games::launcher_game()))
        return;
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    for (std::size_t i = 0; i < count; ++i)
        if (game_shown(*all[i])) {
            select_game(static_cast<int>(i));
            return;
        }
}

int shown_game_count() {
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    int shown = 0;
    for (std::size_t i = 0; i < count; ++i)
        shown += game_shown(*all[i]) ? 1 : 0;
    return shown;
}

// The game whose colour the colour drop-down and panel edit: the one whose colour button opened it, else the selected
// game.
int color_game_index() {
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    if (app.colorGame >= 0 && static_cast<std::size_t>(app.colorGame) < count)
        return app.colorGame;
    for (std::size_t i = 0; i < count; ++i)
        if (all[i] == &games::launcher_game())
            return static_cast<int>(i);
    return 0;
}

const games::GameInfo& color_game() {
    std::size_t count = 0;
    return *games::all_games(count)[color_game_index()];
}

// The wheel's hue, saturation and brightness from the edited game's colour (its own, else its palette's fill).
void load_color_edit() {
    const int index = color_game_index();
    if (app.colorLoaded == index)
        return;
    app.colorLoaded = index;
    const auto it = app.s.gameColors.find(games::wide_id(color_game()));
    const uint32_t rgb = it != app.s.gameColors.end() ? it->second : builtin_accent(color_game()).accent_fill;
    float value = 1;
    rgb_hsv(rgb, app.colorHue, app.colorSat, value);
    app.colorValue = static_cast<int>(std::lround(value * 100));
}

void apply_color_edit() {
    app.s.gameColors[games::wide_id(color_game())] = hsv_rgb(app.colorHue, app.colorSat, app.colorValue / 100.0f);
    apply_theme();  // the selected game's accent may be the one changed
}

// A point on the wheel: its angle the hue, its distance from the centre the saturation (the rim: full).
void set_color_from(float x, float y) {
    const Rect& r = app.colorWheel;
    if (r.w <= 0)
        return;
    const float radius = r.w / 2, dx = (x - (r.x + radius)) / radius, dy = (y - (r.y + radius)) / radius;
    app.colorSat = std::min(1.0f, std::sqrt(dx * dx + dy * dy));
    float hue = std::atan2(-dy, dx) * 180.0f / 3.14159265f;
    app.colorHue = hue < 0 ? hue + 360 : hue;
    apply_color_edit();
    changed(false);  // saved once the pointer lets go (WM_LBUTTONUP), as a slider is
}

namespace {

// The colour wheel at `r` (square): hue round it, saturation outward, at the brightness set; a ring marks the colour.
void color_wheel(const Rect& r) {
    static std::vector<uint32_t> pixels;
    static int madeSize = -1, madeValue = -1;
    const int n = std::max(16, static_cast<int>(std::lround(r.w * app.canvas.dpi_scale())));
    if (n != madeSize || app.colorValue != madeValue) {
        madeSize = n;
        madeValue = app.colorValue;
        pixels.assign(static_cast<std::size_t>(n) * static_cast<std::size_t>(n), 0);
        const float half = n / 2.0f, value = app.colorValue / 100.0f;
        for (int py = 0; py < n; ++py)
            for (int px = 0; px < n; ++px) {
                const float dx = (px + 0.5f - half) / half, dy = (py + 0.5f - half) / half;
                const float d = std::sqrt(dx * dx + dy * dy);
                const float alpha = std::clamp((1.0f - d) * half + 0.5f, 0.0f, 1.0f);  // a smooth rim
                if (alpha <= 0)
                    continue;
                float hue = std::atan2(-dy, dx) * 180.0f / 3.14159265f;
                const uint32_t rgb = hsv_rgb(hue < 0 ? hue + 360 : hue, std::min(d, 1.0f), value);
                const auto pre = [alpha](uint32_t c) { return static_cast<uint32_t>(std::lround(c * alpha)); };
                pixels[static_cast<std::size_t>(py) * n + px] = static_cast<uint32_t>(std::lround(alpha * 255)) << 24 |
                                                                pre((rgb >> 16) & 0xff) << 16 | pre((rgb >> 8) & 0xff) << 8 |
                                                                pre(rgb & 0xff);
            }
    }
    app.canvas.image(r, pixels, n, n, static_cast<uint64_t>(n) * 1000 + static_cast<uint64_t>(app.colorValue) + 1);
    const float radius = r.w / 2, angle = app.colorHue * 3.14159265f / 180.0f;
    const float mx = r.x + radius + std::cos(angle) * app.colorSat * radius, my = r.y + radius - std::sin(angle) * app.colorSat * radius;
    app.canvas.circle(mx, my, 7, col(hsv_rgb(app.colorHue, app.colorSat, app.colorValue / 100.0f)), true);
    app.canvas.circle(mx, my, 7.5f, col(0xffffff), false, 2);
    app.canvas.circle(mx, my, 9, col(0x000000, 0.35f), false, 1);
    app.colorWheel = r;
    app.hits.push_back({kColorWheel, r});
}

}  // namespace

// A game's colour among the presets (a game's colour drop-down on the Games card; Custom… for any other): apart from the games' own colours
// (theme_tokens.h kGamePalettes) and the sections' blue, red and yellow, so a game given one stands out.
const uint32_t kColorPresets[] = {0x7a3db8, 0xc0267a, 0x4d7c0f, 0x8b5e34, 0x0e7490, 0x4b5563};
const wchar_t* const kColorPresetNames[] = {I18N(L"Purple"), I18N(L"Magenta"), I18N(L"Olive"),
                                            I18N(L"Brown"),  I18N(L"Teal blue"), I18N(L"Slate")};
static_assert(std::size(kColorPresets) == 6, "six presets");

// A preset chosen on the Games card: the edited game's colour, at once.
void use_color_preset(int preset) {
    if (preset < 0 || preset >= static_cast<int>(std::size(kColorPresets)))
        return;
    app.s.gameColors[games::wide_id(color_game())] = kColorPresets[preset];
    app.colorLoaded = -2;
    load_color_edit();
    apply_theme();  // the selected game's accent may be the one changed
    changed();
}

namespace {

// A game's note on the Games card: why its switch is locked, that Steam didn't find it, or that it's hidden.
std::wstring game_note(const games::GameInfo& game) {
    const bool shown = game_shown(game), locked = shown && shown_game_count() <= 1, found = installed(game);
    return locked  ? tr(L"The last game in the rail: show another to hide it.")
           : !found ? shown ? tr(L"Not found by Steam: choose its folder in Launch checks.")
                            : tr(L"Not found by Steam. Turn it on if it’s installed elsewhere.")
           : shown  ? L""
                    : tr(L"Hidden. Its settings are kept for when you show it again.");
}

// A game's colour button (game_row), and where its name starts after it.
constexpr float kSwatchW = 44, kSwatchH = t::kControlHeight;
constexpr float kGameTextX = kSwatchW + t::kSpace3;

// A game's row's height in a card `w` wide: its name, and its note under it.
float game_row_height(size_t i, float w) {
    std::size_t count = 0;
    const std::wstring desc = game_note(*games::all_games(count)[i]);
    const float tw = w - kGameTextX - kSwitchW - t::kSpace4;
    return std::max(28.0f, t::kBody.lineHeight + (desc.empty() ? 0 : 2 + app.canvas.measure_height(desc, t::kCallout, tw)));
}

// A game's row on the Games card: its colour (click: the drop-down of its colours), its name and where it stands, its switch.
void game_row(const Rect& r, size_t i) {
    std::size_t count = 0;
    const games::GameInfo* game = games::all_games(count)[i];
    const bool shown = game_shown(*game), locked = shown && shown_game_count() <= 1, found = installed(*game);
    const std::wstring desc = game_note(*game);
    Canvas& cv = app.canvas;
    const t::Accent a = game_accent(*game);
    // Its colour as a small pop-up button (popup_button's fill and edge): the dot, then a chevron for the drop-down of
    // its colours it opens (open_color_menu); hovered while that shows.
    const Rect swatch{r.x, r.y + (r.h - kSwatchH) / 2, kSwatchW, kSwatchH};
    const bool open = app.popup.open && app.popup.owner == kColorGame && static_cast<int>(i) == color_game_index();
    cv.fill(swatch, col(open || pointer_in(swatch) ? app.c->control_hover : app.c->control_bg), t::kRadiusControl);
    cv.stroke(swatch, col(app.c->control_border), 1, t::kRadiusControl);
    cv.circle(swatch.x + 14, swatch.y + kSwatchH / 2, 7, col(a.accent_fill), true);
    cv.path(kIconChevronDown, {swatch.x + 27, swatch.y + (kSwatchH - 12) / 2, 10, 12}, 10, col(app.c->label_secondary), 1.5f);
    if (focused(kColorGame) && app.focusOption == static_cast<int>(i))
        focus_ring(swatch, t::kRadiusControl);
    app.hits.push_back({kColorGame, swatch, static_cast<int>(i),
                        trf(L"Change {game}’s colour", {{L"game", game->shortName}}), tr(L"Change its colour")});
    const float tx = r.x + kGameTextX, tw = r.w - kGameTextX - kSwitchW - t::kSpace4;
    const float dh = desc.empty() ? 0 : cv.measure_height(desc, t::kCallout, tw);
    const float ty = r.y + (r.h - t::kBody.lineHeight - (dh > 0 ? 2 + dh : 0)) / 2;
    const std::wstring name = fit(game->name, t::kBody, tw);  // a long name in a narrow card: cut before the switch
    cv.text(name, t::kBody, {tx, ty, tw, t::kBody.lineHeight}, col(app.c->label));
    if (!found) {
        const float nx = tx + std::ceil(cv.measure(name, t::kBody)) + t::kSpace2;
        badge(nx, ty, 3, tr(L"Not found"), std::max(0.0f, tx + tw - nx));
    }
    if (dh > 0)
        cv.text(desc, t::kCallout, {tx, ty + t::kBody.lineHeight + 2, tw, dh + 2}, col(app.c->label_secondary), Align::Leading, false, true);
    const Rect sw{r.right() - kSwitchW, r.y + (r.h - kSwitchH) / 2, kSwitchW, kSwitchH};
    // Its hit is the row from the name on, so the switch answers the pointer anywhere there (a checkbox row's look).
    const Rect hit{tx, r.y, r.right() - tx, r.h};
    const int state = locked                                                             ? 0
                      : app.pressed == kGameShown && hit.contains(app.mouseX, app.mouseY) ? 2
                      : pointer_in(hit)                                                    ? 1
                                                                                           : 0;
    switch_track(sw, shown, locked, state);
    if (!locked) {
        if (focused(kGameShown) && app.focusOption == static_cast<int>(i))
            focus_ring(sw, t::kRadiusSwitch);
        app.hits.push_back({kGameShown, hit, static_cast<int>(i), L"", tr(L"In the rail"), shown ? 1 : 0});
    }
    app.drawnLabels.push_back({game->name, app.drawingSection, r});
    if (i == 0)  // Find a setting's "Colour": the games' rows, where each game's colour button is
        app.drawnLabels.push_back({tr(L"Colour"), app.drawingSection, r});
}

// The colour drop-down's actions besides a preset (its index in kColorPresets, 0 and up).
enum ColorAction { kColorActOwn = -1, kColorActCustom = -2 };

}  // namespace

// A game's colour button: the drop-down of its colours under it, the one it has checked: the game's own, the presets,
// a colour of its own (from the wheel) when it has one, then Custom… (the colour panel). It edits that game's colour.
void open_color_menu(int game) {
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    if (game < 0 || static_cast<std::size_t>(game) >= count)
        return;
    app.colorGame = game;
    app.colorLoaded = -2;
    load_color_edit();
    const games::GameInfo& g = *all[game];
    const auto custom = app.s.gameColors.find(games::wide_id(g));
    const bool hasCustom = custom != app.s.gameColors.end();
    Popup& p = app.popup;
    p = {};
    p.owner = kColorGame;
    for (const Hit& h : app.hits)
        if (h.id == kColorGame && h.option == game)
            p.anchor = h.r;
    const auto add = [&p](PopupRow kind, const std::wstring& text, int action, uint32_t rgb, bool chosen) {
        if (chosen)
            p.selected = static_cast<int>(p.items.size());
        p.items.push_back(text);
        p.kinds.push_back(kind);
        p.actions.push_back(action);
        p.swatches.push_back(rgb);
    };
    p.selected = -1;
    add(PopupRow::Item, trf(L"{game}’s own colour", {{L"game", g.shortName}}), kColorActOwn,
        builtin_accent(g).accent_fill, !hasCustom);
    for (int i = 0; i < static_cast<int>(std::size(kColorPresets)); ++i)
        add(PopupRow::Item, tr(kColorPresetNames[i]), i, kColorPresets[i], hasCustom && custom->second == kColorPresets[i]);
    if (hasCustom && std::find(std::begin(kColorPresets), std::end(kColorPresets), custom->second) == std::end(kColorPresets))
        add(PopupRow::Item, tr(L"Its own colour"), kColorActCustom, custom->second, true);
    add(PopupRow::Separator, L"", 0, kNoSwatch, false);
    add(PopupRow::Item, tr(L"Custom…"), kColorActCustom, kNoSwatch, false);
    p.hover = p.selected;
    p.open = true;
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

// An item of the colour drop-down chosen: the game's own colour back (kColorReset), a preset, or the colour panel
// (kColorCustom), each as its own control does; app.colorGame is the game.
void choose_color_menu(int option) {
    if (option < 0 || option >= static_cast<int>(app.popup.actions.size()))
        return;
    const int action = app.popup.actions[static_cast<size_t>(option)];
    if (action == kColorActOwn)
        activate(kColorReset, -1);
    else if (action == kColorActCustom)
        activate(kColorCustom, -1);
    else
        use_color_preset(action);
}

// The Games card: which games are in the rail, and each one's colour (its marker on the rail).
Card games_card() {
    Card c{Tab::Game, tr(L"Games in the rail")};
    c.body = [](Body& b) {
        std::size_t count = 0;
        games::all_games(count);
        load_color_edit();
        const games::GameInfo* const* all = games::all_games(count);
        for (size_t i = 0; i < count; ++i)
            if (game_available(*all[i]))  // a nightly: only the games whose mod is installed
                b.custom(game_row_height(i, b.width()), [i](const Rect& r) { game_row(r, i); });
        b.note(tr(L"A game’s colour marks it on the rail. Installed games are in the rail unless you hide them."));
    };
    return c;
}

// Whether the selected game can be raced online with Sim-QVFR, in one sentence the Overview and the Online racing card
// share; `tone` is badge's (1 a warning, 3 plain).
std::wstring online_status(int& tone) {
    const games::GameInfo& g = games::launcher_game();
    if (g.antiCheatStart && app.s.antiCheat) {
        tone = 1;
        return tr(L"Online at your own risk: the anti-cheat can ban you");
    }
    tone = 3;
    return tr(L"Offline sessions only");
}

// Online racing, for every game: whether Sim-QVFR can be used online, and for a game with an anti-cheat bootstrapper (LMU)
// the switch that starts it with its anti-cheat, at the player's risk.
Card online_card() {
    Card c{Tab::Game, tr(L"Online racing")};
    c.body = [](Body& b) {
        const games::GameInfo& g = games::launcher_game();
        int tone = 3;
        b.chip(tone == 3 ? 3 : tone, online_status(tone));
        if (!g.antiCheatStart) {
            b.note(trf(L"Sim-QVFR runs inside {game} and changes how it renders. Use it in offline sessions, and don’t "
                       L"report problems you see with it to the game’s developers.",
                       {{L"game", g.shortName}}));
            return;
        }
        const bool on = app.s.antiCheat;
        b.toggle(kAntiCheat, tr(L"Run with anti-cheat"), on,
                 on ? trf(L"Starts {game} through its anti-cheat, as Steam does, with Sim-QVFR running.",
                          {{L"game", g.shortName}})
                    : trf(L"Off: {game} starts without its anti-cheat, so online servers won’t let you in. Turning it "
                          L"on asks you to accept the risk first.",
                          {{L"game", g.shortName}}),
                 false, Applies::NextLaunch);
        if (on)  // the risk, only while it's on (accepted when it was turned on)
            b.note(tr(L"Sim-QVFR runs inside the game, and the anti-cheat may kick you or ban your account for it. You "
                      L"accepted that risk: Sim-QVFR and its developer aren’t responsible for kicks or bans."));
        if (on && games::mod_game(&g))  // a game a community mod adds: its mod's own online rule (mod_trust.h)
            b.note(tr(L"Its mod runs with the anti-cheat only when its author signed it, it doesn’t patch the game’s "
                      L"code, and you turned on Allow online for it in Settings > Mods. Otherwise Sim-QVFR only logs."));
    };
    if (games::launcher_game().antiCheatStart)
        c.reset = [](Settings& s) { s.antiCheat = Settings{}.antiCheat; };
    return c;
}

// The colour panel (Custom…): the wheel and its preview in an inset card, brightness below, balanced action footer.
float color_panel(float x, float y, float w, bool draw) {
    Body b(x, y, w, draw);
    b.custom(208, [](const Rect& card) {
        app.canvas.fill(card, col(app.dark ? app.c->bg : app.c->surface_2), 6.0f);
        app.canvas.stroke(card, col(app.c->line), 1, 6.0f);
        const Rect r = card.inset(14, 14);
        color_wheel({r.x, r.y, r.h, r.h});
        const games::GameInfo& game = color_game();
        const t::Accent a = game_accent(game);
        const float px = r.x + r.h + t::kSpace5, pw = std::min(190.0f, r.right() - px);
        if (pw < 100)
            return;
        app.canvas.text(tr(L"On the rail"), t::kFootnote, {px, r.y + 44, pw, 16}, col(app.c->label_muted));
        const Rect block{px, r.y + 66, pw, 64};
        app.canvas.fill(block, col(app.c->rail), 4.0f);
        app.canvas.fill({block.x, block.y, 4, block.h}, col(a.accent_fill));
        app.canvas.text(rail_abbreviation(game), t::kRailAbbrev, {block.x + 16, block.y + 10, pw - 20, 24},
                        col(app.c->rail_text));
        app.canvas.text(fit(game.name, t::kRailName, pw - 20), t::kRailName, {block.x + 16, block.y + 36, pw - 20, 16},
                        col(app.c->rail_text_muted));
    });
    b.slider({kColorValue, tr(L"Accent brightness"), app.colorValue});
    b.divider();
    // Done: the panel's close (kPanelClose) as a stop of its own (option 1), after the ✕'s (option -1).
    b.custom(t::kControlHeight, [](const Rect& r) {
        const std::wstring resetLabel = tr(L"Use its own colour");
        const std::wstring doneLabel = tr(L"Done");
        const float rw = button_width(resetLabel);
        const float dw = std::max(88.0f, button_width(doneLabel));
        button(kColorReset, {r.x, r.y, rw, r.h}, resetLabel, Btn::Secondary);
        button(kPanelClose, {r.right() - dw, r.y, dw, r.h}, doneLabel, Btn::Primary, nullptr, 1);
    });
    return b.height();
}

// The game's main thread on a core of its own ([cpu] isolate_main_thread, probe/cpu_isolation.h) and Turbo mode
// ([cpu] turbo, layer/turbo.h): every game.
Card cpu_card() {
    Card c{Tab::Game, L"CPU", Applies::Live};
    c.body = [](Body& b) {
        b.toggle(kCpuIsolateMain, tr(L"Give the main thread a core of its own"), app.s.cpuIsolateMain,
                 app.s.cpuIsolateMain
                     ? tr(L"On: the game thread that finishes each frame runs alone on one core, and the game’s other "
                          L"threads (its physics among them) use the rest, so none slows it down by sharing that core.")
                     : tr(L"Off (the default): the game’s threads share every core, as Windows places them."));
        // Where it applies and what to watch: behind its ⓘ (help.cpp), so the card shows the two switches.
        b.toggle(kTurbo, tr(L"Turbo mode"), app.s.turbo,
                 app.s.turbo
                     ? tr(L"On: the game doesn’t wait for the headset at the start of each frame. It starts its next "
                          L"frame’s work while the headset runtime waits for its display slot, for more frames when the "
                          L"CPU limits them.")
                     : tr(L"Off (the default): the game waits for the headset at the start of each frame, as it "
                          L"normally does."));
    };
    c.reset = [](Settings& s) {
        s.cpuIsolateMain = Settings{}.cpuIsolateMain;
        s.turbo = Settings{}.turbo;
    };
    return c;
}

// Composer: how the focus area reaches the headset, per game ([quad] focus_layer_on is a per-game key, so each game keeps
// its own choice). Off by default: blended into one picture by Sim-QVFR. On: the focus area as a layer of its own that
// the headset places (layer/config.cpp). Only the games the layer lets use it (ACE and ACC in this release); it had
// trouble on runtimes other than Pimax's, so a player turns it on per game where it works for them.
bool composer_game_shown() {
    const std::wstring id = games::wide_id(games::launcher_game());
    return id == L"ace" || id == L"acc";
}

Card composer_card() {
    Card c{Tab::Game, tr(L"Composer"), Applies::NextLaunch};
    c.body = [](Body& b) {
        b.toggle(kFocusLayerToggle, tr(L"Focus as its own layer"), app.s.focusLayer,
                 tr(L"The headset places the sharp focus area over the periphery itself, which saves GPU time. Off: "
                    L"Sim-QVFR blends them into one picture, as before. Frame generation and the helmet overlay switch "
                    L"back to the blended picture on their own."));
        b.note(tr(L"For this game only, off by default. On some headsets (outside Pimax’s software) the focus area can "
                  L"sit in the wrong place or show a coloured edge: turn it off again if you see that."));
    };
    c.reset = [](Settings& s) { s.focusLayer = Settings{}.focusLayer; };
    return c;
}

// Assetto Corsa EVO's render path ([experiment] ace_multiview, read by its mod at the game's start): its focus views
// drawn in the game's own stereo pass (the default) or by the classic replay of earlier versions.
bool render_path_shown() {
    return games::wide_id(games::launcher_game()) == L"ace";
}

Card render_path_card() {
    Card c{Tab::Game, tr(L"Render path"), Applies::NextLaunch};
    c.body = [](Body& b) {
        b.toggle(kAceFourViews, tr(L"Four views in the game’s own pass"), app.s.aceFourViews,
                 app.s.aceFourViews
                     ? tr(L"On (the default): Assetto Corsa EVO draws the sharp focus views in the same pass as each eye, "
                          L"with its own rain, spray and lighting.")
                     : tr(L"Off: the classic replay of earlier versions, which draws the focus views again from a copy "
                          L"of the game’s work."));
        if (app.s.aceFourViews)
            b.note(tr(L"Four views needs ACE’s DLSS at DLAA: in its other DLSS modes the focus view and frame "
                      L"generation stop (the headset says so)."));
        b.note(tr(L"Applies at the next start of the game. Turn it off to go back to the classic replay if something "
                  L"looks wrong to you."));
    };
    c.reset = [](Settings& s) { s.aceFourViews = Settings{}.aceFourViews; };
    return c;
}

// Sim-QVFR's frame generation (GameFeatures::frameGen: LMU, ACE, Assetto Corsa; layer/framegen.h), on the Picture tab
// (picture.cpp, after the upscaler's cards): on (the next launch), Automatic or Fixed 2x and Automatic's two settings
// (live; the headset menu's Game page has them too). The things that keep it off said, as the layer's FramegenBlock
// has them.
Card own_fg_card() {
    // No card tag: its switch applies at the next game start, Automatic and its sliders at once; each row says its own,
    // so the card never says "Changes now" over a row that says "Next game start".
    Card c{Tab::Picture, tr(L"Frame generation"), Applies::None};
    c.body = [](Body& b) {
        b.toggle(kOwnFg, tr(L"Frame generation"), app.s.ownFg,
                 app.s.ownFg ? tr(L"On: the game runs at half the headset’s refresh and Sim-QVFR makes the frame between "
                                  L"from its motion, so the headset gets its full rate.")
                             : tr(L"Off (the default): every frame is the game’s."),
                 false, Applies::NextLaunch);
        if (!app.s.ownFg)
            return;
        {  // Frame pacing: Lowest Latency (extrapolation) vs Picture Perfect (bidirectional interpolation)
            std::vector<std::wstring> fgModes;
            const int fgModeSel = choice_items(kOwnFgMode, fgModes);
            b.segments(kOwnFgMode, tr(L"Frame pacing"), fgModes, fgModeSel);
            b.note(app.s.ownFgInterpolate
                       ? tr(L"Picture Perfect (next game start): interpolates between two real frames for the cleanest "
                            L"image on fast cars, at the cost of one extra frame of latency.")
                       : tr(L"Lowest Latency (the default, next game start): extrapolates ahead from the latest frame for "
                            L"the fastest response, with occasional shimmer on fast sideways motion."));
        }
        b.toggle(kOwnFgAuto, tr(L"Automatic"), app.s.ownFgAuto,
                 app.s.ownFgAuto ? tr(L"On: frames are made only while the game can’t hold the headset’s refresh; while it "
                                      L"can, every frame is the game’s.")
                                 : tr(L"Off: Fixed 2x, frames always made (the game always at half the refresh)."),
                 false, Applies::Live);
        if (app.s.ownFgAuto) {
            const int below = kFramegenAutoBelow.clamp(app.s.ownFgBelow);
            // Their descriptions wrap under the label (SliderSpec::desc), not on the value's line.
            b.slider({.id = kOwnFgBelow,
                      .label = tr(L"Use 2x below"),
                      .value = below,
                      .desc = trf(L"Of the headset’s refresh: {fps72} fps at 72 Hz, {fps90} at 90 Hz. Under it, frames are "
                                  L"made; set it lower to ride out dips at the full rate.",
                                  {{L"fps72", std::to_wstring(static_cast<int>(std::lround(72.0 * below / 100.0)))},
                                   {L"fps90", std::to_wstring(static_cast<int>(std::lround(90.0 * below / 100.0)))}})});
            b.slider({.id = kOwnFgHeadroom,
                      .label = tr(L"Headroom before full rate"),
                      .value = kFramegenAutoHeadroom.clamp(app.s.ownFgHeadroom),
                      // Its worked example is in its ⓘ tip (help.cpp), so the line stays short.
                      .desc = tr(L"The margin before every frame is the game’s own again: its expected rate must clear "
                                 L"Use 2x below by this much. Less returns sooner but may fall back; more waits for a "
                                 L"clearly lighter scene.")});
        }
        if (app.s.turbo)
            b.note(tr(L"Frame generation stays off while Turbo mode is on (the CPU card): one of them paces the game."));
        else if (lmu_game_shown())
            b.note(tr(L"Le Mans Ultimate on Sim-QVFR’s own composition (not native quad views). Don’t use another frame "
                      L"generation (VectorXR, the headset’s own) at the same time: it stays off when it finds one."));
        else if (games::wide_id(games::launcher_game()) == L"ace")  // ACE's DLSS vectors on either render path
            b.note(tr(L"Assetto Corsa EVO with DLSS on in the game: at DLAA on Four views (the default), or in any DLSS "
                      L"mode on the classic replay (its motion vectors make the frames between). Don’t use another frame "
                      L"generation (VectorXR, the headset’s own) at the same time: it stays off when it finds one."));
        else if (games::wide_id(games::launcher_game()) == L"ac")  // its mod's vectors (camera, cars' learned motion)
            b.note(
                tr(L"Assetto Corsa with anti-aliasing (MSAA) on in the game. Other cars can smear for the first "
                   L"seconds of a race, until Sim-QVFR has learned them. Don’t use another frame generation "
                   L"(VectorXR, the headset’s own) at the same time: it stays off when it finds one."));
    };
    c.reset = [](Settings& s) {
        s.ownFg = Settings{}.ownFg;
        s.ownFgInterpolate = Settings{}.ownFgInterpolate;
        s.ownFgAuto = Settings{}.ownFgAuto;
        s.ownFgBelow = Settings{}.ownFgBelow;
        s.ownFgHeadroom = Settings{}.ownFgHeadroom;
    };
    return c;
}

// ---- A game another program starts (Assetto Corsa from Content Manager) --------------------------------------------

namespace {

// What the card shows, read again at most every few seconds (the registry, two ledgers, CSP's files, the running
// processes) and at once after a change.
struct ExternalState {
    ULONGLONG at = 0;
    ImplicitStatus user, machine;
    ImplicitState state = ImplicitState::NotEnabled;
    std::wstring otherFolder;
    ElevationHints elevation;
    bool launcherElevated = false;  // this launcher runs as administrator: both hives in one click
    MachineSection section = MachineSection::Hidden;
    std::wstring otherMachineFolder;  // another Sim-QVFR folder's machine-wide registration (on, its file there)
    bool otherMachineListed = false;  // ... which its own ledger lists (Use This Folder Instead may move it)
    bool gameFound = false;
    acmod::CspSetup csp;
    OpenVrDll openvr = OpenVrDll::Missing;
};
ExternalState externalState;

const ExternalState& external_state() {
    ExternalState& e = externalState;
    const ULONGLONG now = GetTickCount64();
    if (e.at != 0 && now - e.at < 3000)
        return e;
    e = {};
    e.at = now;
    const std::wstring folder = std::filesystem::path(settings_path()).parent_path().wstring();
    e.user = implicit_status(implicit_target(folder, layer_folder()));
    e.machine = implicit_status(implicit_machine_target(folder, layer_folder()));
    e.state = implicit_state(e.user);
    if (const ImplicitStatus::Other* o = implicit_other_folder(e.user))
        e.otherFolder = install_of_manifest(o->manifest);
    e.elevation = elevation_hints(HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE);
    e.launcherElevated = launcher_elevated();
    e.section = machine_section(e.launcherElevated, e.elevation, e.machine);
    if (const ImplicitStatus::Other* o = implicit_other_machine_folder(e.machine)) {
        e.otherMachineFolder = install_of_manifest(o->manifest);
        e.otherMachineListed = o->listed;
    }
    const std::wstring exe = launcher_game_exe();
    e.gameFound = !exe.empty();
    if (e.gameFound) {
        const std::wstring game = std::filesystem::path(exe).parent_path().wstring();
        std::wstring userFile;
        e.csp = acmod::read_csp_setup(game, userFile);
        if (const wchar_t* openvr = games::launcher_game().openComposite)
            e.openvr = classify_openvr_dll((std::filesystem::path(game) / openvr).wstring());
    }
    return e;
}

}  // namespace

bool external_start_card(Card& out) {
    const games::GameInfo& g = games::launcher_game();
    if (!g.externalStart)
        return false;
    out = Card{Tab::Game, trf(L"Start {game} from Content Manager", {{L"game", g.shortName}})};
    if (shown_game_experimental()) {
        out.chip = tr(L"Experimental");
        out.chipTone = 1;
    }
    out.body = [](Body& b) {
        const ExternalState& e = external_state();
        const games::GameInfo& g = games::launcher_game();
        // The registration: what it is, and the one button that changes it.
        switch (e.state) {
        case ImplicitState::Enabled:
            b.status(tr(L"Sim-QVFR for Assetto Corsa"),
                     e.machine.registered && e.machine.on
                         ? tr(L"Registered for your Windows user and machine-wide (for programs run as administrator): "
                              L"Assetto Corsa started from Content Manager runs with Sim-QVFR, elevated or not. Every "
                              L"other program is left alone.")
                         : tr(L"Registered for your Windows user: Assetto Corsa started from Content Manager runs with "
                              L"Sim-QVFR. Every other program is left alone."),
                     0, tr(L"Enabled"));
            b.actions({{kImplicitAction, tr(L"Disable"), Btn::Secondary, nullptr, kImplicitDisable}});
            break;
        case ImplicitState::EnabledNotOurs:
            b.status(tr(L"Sim-QVFR for Assetto Corsa"),
                     tr(L"Registered for this folder, but not by this launcher (its list doesn’t have it), so it can’t "
                        L"switch it off: use the OpenXR layers card."),
                     0, tr(L"Enabled"));
            break;
        case ImplicitState::SwitchedOff:
            b.status(tr(L"Sim-QVFR for Assetto Corsa"),
                     tr(L"Registered, but switched off in Windows’ list of OpenXR add-ons (the OpenXR layers card, or "
                        L"another tool): switch it on there."),
                     1, tr(L"Switched off"));
            break;
        case ImplicitState::OtherFolder:
        case ImplicitState::OtherFolderForeign:
            b.status(tr(L"Sim-QVFR for Assetto Corsa"),
                     trf(L"Enabled for another Sim-QVFR folder: {folder}. Assetto Corsa runs with that one’s settings "
                         L"and version.",
                         {{L"folder", e.otherFolder}}),
                     1, tr(L"Other folder"));
            if (e.state == ImplicitState::OtherFolder)
                b.actions({{kImplicitAction, tr(L"Use This Folder Instead"), Btn::Primary, nullptr, kImplicitMoveHere}});
            else
                b.note(tr(L"Its own launcher didn’t list it, so this one leaves it alone: disable it from that folder’s "
                          L"launcher first."));
            break;
        case ImplicitState::ManifestMissing:
            b.status(tr(L"Sim-QVFR for Assetto Corsa"),
                     tr(L"This folder’s layer file (layer\\XR_APILAYER_SIM_qvfr.json) is missing: install Sim-QVFR again."),
                     2, tr(L"Can’t enable"));
            break;
        case ImplicitState::NotEnabled:
            b.status(tr(L"Sim-QVFR for Assetto Corsa"),
                     e.launcherElevated
                         ? tr(L"Not enabled. Enable it once: Assetto Corsa then runs with Sim-QVFR whenever Content "
                              L"Manager starts it. This launcher runs as administrator, so it registers Sim-QVFR for your "
                              L"Windows user and machine-wide in the same step: programs run as administrator (as Content "
                              L"Manager is too, here) only see the machine-wide one.")
                         : tr(L"Not enabled. Enable it once: Assetto Corsa then runs with Sim-QVFR whenever Content Manager "
                              L"starts it."),
                     3, tr(L"Not enabled"));
            b.actions({{kImplicitAction, tr(L"Enable for Assetto Corsa"), Btn::Primary, nullptr, kImplicitEnable}});
            break;
        }
        b.note(tr(L"Start your races from Content Manager as usual: this launcher doesn’t start Assetto Corsa. Its "
                  L"settings here apply at the next race start; in the headset, focus size and density change at once, "
                  L"the periphery’s resolution at the next race."));

        // What the game needs.
        b.group(tr(L"What it needs"));
        if (!e.gameFound) {
            b.status(tr(L"Assetto Corsa"), tr(L"Not found: choose its folder in Launch checks."), 1, tr(L"Check"));
        } else {
            b.status(tr(L"Custom Shaders Patch"),
                     e.csp.installed ? tr(L"Installed (Content Manager installs it).")
                                     : tr(L"Not found in the game’s folder. Install it from Content Manager: without it "
                                          L"Sim-QVFR stays off."),
                     e.csp.installed ? 0 : 2, e.csp.installed ? tr(L"OK") : tr(L"Problem"));
            if (e.csp.installed) {
                const bool sps = acmod::csp_single_pass(e.csp);
                if (!acmod::csp_sps_readable(e.csp))
                    // A newer CSP keeps the switch where this card can't read it: ask, don't claim (issues 119, 133).
                    b.status(tr(L"Single-pass stereo off"),
                             tr(L"This Custom Shaders Patch version keeps the setting where Sim-QVFR can’t read it: make "
                                L"sure it’s off in Content Manager (Settings, Custom Shaders Patch, VR tweaks)."),
                             1, tr(L"Check"));
                else
                    b.status(tr(L"Single-pass stereo off"),
                             sps ? tr(L"It’s on: turn it off in Content Manager (Settings, Custom Shaders Patch, VR tweaks). "
                                      L"With it on, Sim-QVFR stays off.")
                                 : tr(L"Off, as Sim-QVFR needs (Custom Shaders Patch’s VR tweaks)."),
                             sps ? 2 : 0, sps ? tr(L"Problem") : tr(L"OK"));
            }
            const bool oc = e.openvr == OpenVrDll::OpenComposite;
            if (oc)
                b.status(L"OpenComposite",
                         tr(L"Installed in the game’s system\\x64 folder: Assetto Corsa reaches your headset through "
                            L"OpenXR."),
                         0, tr(L"OK"));
            else
                b.action(L"OpenComposite",
                         tr(L"Not installed. Assetto Corsa uses SteamVR’s OpenVR; Sim-QVFR needs it on OpenXR, through "
                            L"OpenComposite, which you download and put in place yourself (one file, as for "
                            L"Assetto Corsa Competizione). The guide shows how."),
                         kImplicitAction, tr(L"Open the guide"), kImplicitOpenComposite);
        }

        // Programs run as administrator (an elevated Content Manager, UAC off): they don't see this user's registration,
        // only the machine-wide one (implicit_layer.h machine_section). Out of sight when nothing calls for it.
        if (e.section != MachineSection::Hidden) {
            const bool elevated = e.section == MachineSection::Elevated;
            const bool machineOn = e.machine.registered && e.machine.on;
            b.group(tr(L"Programs run as administrator"));
            if (e.elevation.any()) {
                std::wstring why;
                for (const std::wstring& line : e.elevation.lines)
                    why += (why.empty() ? L"" : L"; ") + line;
                b.note(trf(L"Found: {why}. Programs run as administrator only load Sim-QVFR from the machine-wide "
                           L"registration.",
                           {{L"why", why}}));
            }
            if (e.machine.registered) {
                // This folder's, on or switched off: Disable (here when elevated, else one UAC prompt).
                if (!machineOn)
                    b.status(tr(L"Machine-wide"),
                             tr(L"Registered, but switched off in Windows’ list of OpenXR add-ons: switch it on there."), 1,
                             tr(L"Switched off"));
                else if (e.machine.listed)
                    b.action(tr(L"Machine-wide"),
                             elevated ? tr(L"Enabled: Assetto Corsa started by a Content Manager run as administrator loads "
                                           L"Sim-QVFR too. Disable above takes out both.")
                                      : tr(L"Enabled: Assetto Corsa started by a Content Manager run as administrator loads "
                                           L"Sim-QVFR too. Disable above takes out both (Windows asks for administrator "
                                           L"rights for this one)."),
                             kImplicitAction, elevated ? tr(L"Disable") : tr(L"Disable…"), kImplicitMachineOff);
                else
                    b.status(tr(L"Machine-wide"),
                             tr(L"Registered for this folder, but not by this launcher (its list doesn’t have it), so it "
                                L"can’t switch it off: use the OpenXR layers card."),
                             0, tr(L"Enabled"));
            } else if (!e.otherMachineFolder.empty()) {
                // Another Sim-QVFR folder's, as for this user's registration: moved by that folder's own ledger.
                if (e.otherMachineListed)
                    b.action(tr(L"Machine-wide"),
                             trf(L"Enabled for another Sim-QVFR folder: {folder}. Programs run as administrator get that "
                                 L"one’s settings and version.",
                                 {{L"folder", e.otherMachineFolder}}),
                             kImplicitAction, elevated ? tr(L"Use This Folder Instead") : tr(L"Use This Folder Instead…"),
                             kImplicitMachineMoveHere);
                else
                    b.status(tr(L"Machine-wide"),
                             trf(L"Enabled for another Sim-QVFR folder: {folder}. Its own launcher didn’t list it, so this "
                                 L"one leaves it alone: disable it from that folder’s launcher first.",
                                 {{L"folder", e.otherMachineFolder}}),
                             1, tr(L"Other folder"));
            } else if (elevated) {
                // Enable above does both; this row for a user registration made earlier from a normal launcher.
                if (e.state == ImplicitState::NotEnabled)
                    b.note(tr(L"Enable above registers it machine-wide as well."));
                else
                    b.action(tr(L"Machine-wide"),
                             tr(L"Not registered machine-wide: a Content Manager run as administrator starts Assetto "
                                L"Corsa without Sim-QVFR. This launcher runs as administrator, so it can add it now."),
                             kImplicitAction, tr(L"Enable"), kImplicitMachineOn);
            } else {
                b.action(tr(L"Machine-wide"),
                         e.elevation.uacOff
                             ? tr(L"User Account Control is off on this PC, so an administrator’s Content Manager and "
                                  L"Assetto Corsa run as administrator, and Windows’ OpenXR ignores your own registration "
                                  L"for them. Enable it machine-wide (asks for administrator rights).")
                             : tr(L"A Content Manager run as administrator starts Assetto Corsa as administrator too, and "
                                  L"then Windows’ OpenXR ignores your own registration. Better: don’t run Content Manager "
                                  L"as administrator. Or enable it machine-wide (asks for administrator rights)."),
                         kImplicitAction, tr(L"Enable…"), kImplicitMachineOn);
            }
        }
        b.note(tr(L"Other OpenXR programs load it too, as Windows does with any registered add-on, and it does nothing "
                  L"in them: no files, no logs, no changes. To keep it out of one, set the variable "
                  L"DISABLE_XR_APILAYER_SIM_qvfr=1 for it."));
        b.actions({{kImplicitAction, trf(L"{game} Guide", {{L"game", g.shortName}}), Btn::Secondary, nullptr, kImplicitGuide}});
    };
    return true;
}

void implicit_action(int action) {
    const auto done = [](const std::wstring& error, const std::wstring& title) {
        externalState.at = 0;  // read again
        if (!error.empty())
            notify(title, error);
        InvalidateRect(app.hwnd, nullptr, FALSE);
    };
    switch (action) {
    case kImplicitEnable: done(change_implicit(app.hwnd, ImplicitChange::Enable), tr(L"Not enabled")); return;
    case kImplicitDisable: done(change_implicit(app.hwnd, ImplicitChange::Disable), tr(L"Not disabled")); return;
    case kImplicitMoveHere: done(change_implicit(app.hwnd, ImplicitChange::MoveHere), tr(L"Not moved")); return;
    case kImplicitMachineOff: done(change_implicit(app.hwnd, ImplicitChange::DisableMachine), tr(L"Not disabled")); return;
    case kImplicitMachineMoveHere:
        done(change_implicit(app.hwnd, ImplicitChange::MoveMachineHere), tr(L"Not moved"));
        return;
    case kImplicitMachineOn: {
        // Running as administrator: it has the rights, and its programs run elevated: no sheet, no UAC hop.
        if (launcher_elevated()) {
            done(change_implicit(app.hwnd, ImplicitChange::EnableMachine), tr(L"Not enabled"));
            return;
        }
        Sheet s;
        s.title = tr(L"Enable for programs run as administrator?");
        s.text = tr(L"Windows asks for administrator rights once, and Sim-QVFR is then registered machine-wide too, so "
                    L"Assetto Corsa started by a Content Manager run as administrator loads it.\n\nAny OpenXR program run "
                    L"as administrator then loads Sim-QVFR’s layer from this folder, which your Windows user can change "
                    L"without administrator rights. Running Content Manager normally avoids that and needs nothing "
                    L"here. Disable it here when you no longer need it.");
        s.buttons = {tr(L"Cancel"), tr(L"Enable")};
        s.focus = 0;
        s.done = [done](int button, const std::wstring&) {
            if (button == 1)
                done(change_implicit(app.hwnd, ImplicitChange::EnableMachine), tr(L"Not enabled"));
        };
        open_sheet(std::move(s));
        return;
    }
    case kImplicitGuide: open_guide(kAcGuideUrl); return;  // the package's copy when it has one
    case kImplicitOpenComposite: open_guide(kAcOpenCompositeGuideUrl); return;
    default: return;
    }
}

// The Game tab's cards by their ids (core_cards.h): what everyone needs first (the checks, racing online, getting help),
// the game's CPU, then the last sessions, the OpenXR layers (for troubleshooting) last. The tab is Sim-QVFR's own on
// every game (tab_cards); the games' list is in Settings.
bool game_core_card(const std::string& id, Card& out) {
    if (id == "launch_checks")
        out = checks_card();
    else if (id == "online")
        out = online_card();
    else if (id == "get_help")
        out = help_card();
    else if (id == "cpu")
        out = cpu_card();
    else if (id == "composer") {
        if (!composer_game_shown())
            return false;
        out = composer_card();
    }
    else if (id == "render_path") {
        if (!render_path_shown())
            return false;
        out = render_path_card();
    }
    else if (id == "diagnostics")
        out = diagnostics_card();
    else if (id == "openxr_layers")
        out = layers_card();
    else
        return false;
    return true;
}

float game_page(float x, float y, float w, bool draw) { return card_grid(tab_cards(Tab::Game), x, y, w, draw); }

}  // namespace simqvfr::launcher::ui::win
