// The Headset tab (docs/ui/OVERHAUL_PLAN.md §2): the settings menu's place, the performance overlay, the placement
// preview to drag them in, and the hotkeys as a table of actions, keys and wheel buttons.
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include <windows.h>

#include "../../games/game.h"
#include "../../input/hotkeys.h"
#include "card.h"
#include "controls.h"
#include "window_state.h"

namespace simqvfr::launcher::ui::win {

namespace {

Card menu_card() {
    Card c{Tab::Headset, tr(L"Headset menu"), Applies::Live};
    c.body = [](Body& b) {
        b.sliders({kMenuYaw, tr(L"Horizontal"), app.s.menuYaw, L"°"},
                  {kMenuPitch, tr(L"Vertical"), app.s.menuPitch, L"°"});
        b.slider({kMenuWidth, tr(L"Size"), app.s.menuWidth, L"°"});
        b.toggle(kHotkeyFooter, tr(L"Show the hotkeys under the menu"), app.s.hotkeyFooter,
                 tr(L"The in-game hotkeys and their wheel buttons, on a line under it."));
        // How to open and drive it: behind Show details, so the card shows its place and size first.
        b.more(tr(L"details"), {}, [](Body& m) {
            m.note(tr(L"Ctrl+Alt+arrows (or your keys and wheel buttons below) open it while the game has focus, or a "
                      L"click of the left stick; the right stick selects and changes. It hides 6 s after your last press, "
                      L"15 s with the performance overlay on, which also puts the frame times beside its title."));
        });
    };
    c.reset = [](Settings& s) {
        const Settings d;
        s.menuYaw = d.menuYaw;
        s.menuPitch = d.menuPitch;
        s.menuWidth = d.menuWidth;
        s.hotkeyFooter = d.hotkeyFooter;
    };
    return c;
}

Card overlay_card() {
    Card c{Tab::Headset, tr(L"Performance overlay"), Applies::Live};
    c.body = [](Body& b) {
        const bool on = app.s.osd.enabled;
        b.toggle(kOsdOn, tr(L"Show the overlay"), on,
                 on ? tr(L"Frame rate and pacing, CPU and GPU time, what limits the frame, VRAM.") : tr(L"Off"));
        b.reveal(kOsdOn, on, tr(L"Show the overlay"), {tr(L"Horizontal"), tr(L"Vertical"), tr(L"Size")}, [](Body& r) {
            r.sliders({kOsdYaw, tr(L"Horizontal"), app.s.osd.yaw, L"°"},
                      {kOsdPitch, tr(L"Vertical"), app.s.osd.pitch, L"°"});
            r.slider({kOsdSize, tr(L"Size"), app.s.osd.width, L"°"});
        });
        b.toggle(kOsdCompact, tr(L"Compact style"), app.s.osd.compact,
                 app.s.osd.compact ? tr(L"One slim row: frame rate, GPU and CPU time, coloured against the budget.")
                                   : tr(L"Off: the full card with the frame graph and details."));
        b.toggle(kLookToShow, tr(L"Look to show"), app.s.osd.lookToShow,
                 app.s.osd.lookToShow
                     ? tr(L"The overlay fades out until you look at it. Needs eye tracking: without it, it stays "
                          L"visible.")
                     : tr(L"Off: the overlay always shows."));
        b.reveal(kLookToShow, app.s.osd.lookToShow, tr(L"Look to show"), {tr(L"Hidden opacity")}, [](Body& r) {
            r.slider({kLookDim, tr(L"Hidden opacity"), app.s.osd.lookDim, L"%"});
        });
        if (game_has(&games::GameFeatures::gpuRegulator))  // a game with a GPU regulator (RF2)
            b.toggle(kRegGauges, tr(L"Regulator gauges"), app.s.osd.regulatorGauges,
                     app.s.osd.regulatorGauges
                         ? tr(L"Shows the regulator's focus and periphery beside the overlay while the regulator is "
                              L"on.")
                         : tr(L"Off: the regulator works without its gauges."));
        b.note(tr(L"Ctrl+Alt+P in the game steps it off, compact, full; the headset menu’s Headset page moves it too."));
    };
    c.reset = [](Settings& s) { s.osd = OsdPlacement{}; };
    return c;
}

// The clock ([clock]): the local time on a card of its own, for players who want it without the overlay.
Card clock_card() {
    Card c{Tab::Headset, tr(L"Clock"), Applies::Live};
    c.body = [](Body& b) {
        const bool on = app.s.clock.enabled;
        b.toggle(kClockOn, tr(L"Show the clock"), on,
                 on ? tr(L"The local time, on a small card of its own.") : tr(L"Off"));
        b.reveal(kClockOn, on, tr(L"Show the clock"), {tr(L"Horizontal"), tr(L"Vertical"), tr(L"Size")}, [](Body& r) {
            r.sliders({kClockYaw, tr(L"Horizontal"), app.s.clock.yaw, L"°"},
                      {kClockPitch, tr(L"Vertical"), app.s.clock.pitch, L"°"});
            r.slider({kClockSize, tr(L"Size"), app.s.clock.width, L"°"});
        });
        b.toggle(kClockLook, tr(L"Look to show"), app.s.clock.lookToShow,
                 app.s.clock.lookToShow
                     ? tr(L"The clock fades out until you look at it. Needs eye tracking: without it, it stays visible.")
                     : tr(L"Off: the clock always shows."));
        b.reveal(kClockLook, app.s.clock.lookToShow, tr(L"Look to show"), {tr(L"Hidden opacity")}, [](Body& r) {
            r.slider({kClockLookDim, tr(L"Hidden opacity"), app.s.clock.lookDim, L"%"});
        });
        b.toggle(kClock24, tr(L"24-hour clock"), app.s.clock.hour24,
                 app.s.clock.hour24 ? tr(L"21:47, on this card and the overlay’s.") : tr(L"9:47 PM, on this card and the overlay’s."));
        const std::wstring key = key_text(app.s.hotkeys[static_cast<int>(HotkeyAction::Clock)].key);
        b.note(key.empty() ? tr(L"The performance overlay keeps its own clock; the headset menu’s Headset page turns this one on "
                                L"and off and moves it too.")
                           : trf(L"{key} in the game shows or hides it. The performance overlay keeps its own clock; the "
                                 L"headset menu’s Headset page turns this one on and off and moves it too.",
                                 {{L"key", key}}));
    };
    c.reset = [](Settings& s) { s.clock = ClockPlacement{}; };
    return c;
}

// One eye off ([quad] eye_off): for a player who sees with one eye.
Card vision_card() {
    Card c{Tab::Headset, tr(L"Vision"), Applies::Live};
    c.body = [](Body& b) {
        std::vector<std::wstring> items;
        const int selected = choice_items(kEyeOff, items);
        b.segments(kEyeOff, tr(L"Eye off"), items, selected);
        b.note(app.s.eyeOff == 0
                   ? tr(L"For a player who sees with one eye: the eye you choose shows black, and the game stops "
                        L"rendering most of it, which saves GPU time.")
                   : tr(L"That eye shows black, and the game renders only a few pixels of it. The headset menu’s "
                        L"Picture tab changes it too."));
    };
    c.reset = [](Settings& s) { s.eyeOff = Settings{}.eyeOff; };
    return c;
}

Card placement_card() {
    Card c{Tab::Headset, tr(L"Placement"), Applies::Live};
    c.body = [](Body& b) {
        const float w = b.width();
        b.custom(placement_preview(0, 0, w, false), [](const Rect& r) { placement_preview(r.x, r.y, r.w, true); });
        b.custom(placement_caption(0, 0, w, false), [](const Rect& r) { placement_caption(r.x, r.y, r.w, true); });
        b.divider();
        b.custom(placement_readouts(0, 0, w, false), [](const Rect& r) { placement_readouts(r.x, r.y, r.w, true); });
    };
    return c;
}

// ---- Hotkeys -----------------------------------------------------------------------------------

constexpr float kHotkeyRowH = 34, kHotkeyRowGap = 6, kHotkeyGap = 8;

// The table's columns at width w: the action's, then its key's and its wheel button's.
struct Columns {
    float labelW, buttonW;
};

// What an action's two buttons say: its key (or "Press keys…" while one is caught), its wheel button.
std::wstring key_label(int a) {
    const Hotkey& k = app.s.hotkeys[a];
    // Open or close without a key of its own: any of the menu's arrow keys opens it.
    return app.captureAction == a && !app.capturePad      ? std::wstring(tr(L"Press keys…"))
           : k.key.set()                                  ? key_text(k.key)
           : a == static_cast<int>(HotkeyAction::MenuToggle) ? std::wstring(tr(L"Any arrow key"))
                                                          : std::wstring(tr(L"No key"));
}
std::wstring pad_label(int a) {
    const Hotkey& k = app.s.hotkeys[a];
    return app.captureAction == a && app.capturePad ? std::wstring(tr(L"Press a button…"))
           : k.pad.set()                           ? control_text(k.pad.control)
                                                   : std::wstring(tr(L"No button"));
}

// The binding columns are as wide as the widest binding shown, and at least kKeyMinW (a binding is what the table is
// for: "Ctrl+Alt+Right" or "Любая стрелка" whole); the action's column takes what is left, its label wrapping there
// (a size smaller first when one word of it is wider than the column) when a language's is longer, but keeps
// kActionMinW: below that the bindings give way, their text a size smaller or on two lines (controls.cpp button).
constexpr float kKeyMinW = 122, kActionMinW = 128;

Columns columns(float w) {
    float labelW = 0, keyW = kKeyMinW;
    for (int a = 0; a < kHotkeyActions; ++a) {
        labelW = std::max(labelW, std::ceil(app.canvas.measure(tr(kHotkeyLabels[a]), t::kBody)));
        keyW = std::max({keyW, button_width(key_label(a)), button_width(pad_label(a))});
    }
    labelW += 30;  // its ⓘ, or the clash mark
    labelW = std::max(std::min(labelW, kActionMinW), std::min(labelW, w - 2 * keyW - kHotkeyGap));
    return {labelW, std::max(80.0f, (w - labelW - kHotkeyGap) / 2)};
}

// An action's label in its column: on two lines (or more) where it is longer, its ⓘ or clash mark after the last.
struct HotkeyLabel {
    std::vector<std::wstring> lines;
    t::TypeStyle style;
};
HotkeyLabel hotkey_label(HotkeyAction action, float w) {
    const std::wstring label = tr(kHotkeyLabels[static_cast<int>(action)]);
    const float room = columns(w).labelW - 30;
    const t::TypeStyle style = fit_words(label, t::kBody, room);
    return {break_lines(label, style, room), style};
}
std::vector<std::wstring> hotkey_label_lines(HotkeyAction action, float w) { return hotkey_label(action, w).lines; }

float hotkey_row_height(HotkeyAction action, float w) {
    return std::max(kHotkeyRowH, t::kBody.lineHeight * hotkey_label_lines(action, w).size() + 8);
}

// What clashes for an action (its key or its wheel button is also another action's), for its tip; empty for none.
std::wstring clash_text(HotkeyAction action) {
    const Hotkey& h = app.s.hotkeys[static_cast<int>(action)];
    std::wstring text;
    if (const int other = hotkey_clash(app.s.hotkeys, action, false); other >= 0)
        text += trf(L"{key} is also {action}.", {{L"key", key_text(h.key)}, {L"action", tr(kHotkeyLabels[other])}});
    if (const int other = hotkey_clash(app.s.hotkeys, action, true); other >= 0)
        text += std::wstring(text.empty() ? L"" : L" ") +
                trf(L"Its wheel button is also {action}.", {{L"action", tr(kHotkeyLabels[other])}});
    return text;
}

// An empty binding ("No key", "No button"): a dashed field-border edge, muted text, no fill, so the bound ones stand out.
// Pressed, focused and read as the button it stands for.
void empty_binding(Ctl id, const Rect& r, const std::wstring& label, int option) {
    Canvas& cv = app.canvas;
    if (pointer_in(r))
        cv.fill(r, col(app.c->control_hover), t::kRadiusControl);
    cv.stroke_dashed(r.inset(0.5f, 0.5f), col(app.c->field_border), 1, t::kRadiusControl, 4, 3);
    const std::wstring shown = fit(label, kButtonLabel, r.w - 16);
    cv.text(shown, kButtonLabel, r, col(app.c->text_muted), Align::Center);
    if (focused(id) && app.focusOption == option)
        focus_ring(r, t::kRadiusControl);
    app.hits.push_back({id, r, option, shown != label ? label : std::wstring(), label});
}

// An action's row: its name (a warning mark and tip on a clash), its key's button, its wheel button's.
void hotkey_row(const Rect& r, HotkeyAction action) {
    const int a = static_cast<int>(action);
    const Hotkey& k = app.s.hotkeys[a];
    const Columns c = columns(r.w);
    Canvas& cv = app.canvas;
    const std::wstring label = tr(kHotkeyLabels[a]);
    const HotkeyLabel block = hotkey_label(action, r.w);
    const std::vector<std::wstring>& lines = block.lines;
    const float lh = t::kBody.lineHeight, ly = r.y + (r.h - lh * lines.size()) / 2;
    for (size_t i = 0; i < lines.size(); ++i)
        cv.text(lines[i], block.style, {r.x, ly + lh * i, c.labelW, lh}, col(app.c->label));
    const float lw = std::ceil(cv.measure(lines.back(), block.style)), lastY = ly + lh * (lines.size() - 1);
    const std::wstring clash = clash_text(action);
    if (!clash.empty()) {  // a warning triangle with a word for it in the tip
        const Rect m{r.x + lw + 6, lastY + (lh - 14) / 2, 14, 14};
        cv.path("M7 1.5l6 11H1zM7 5.5v3.2", m, 14, col(app.c->warning), 1.4f);
        cv.circle(m.x + 7, m.y + 10.6f, 0.7f, col(app.c->warning), true);
        app.hits.push_back({kNone, {r.x, r.y, c.labelW, r.h}, -1, trf(L"Clash: {clash}", {{L"clash", clash}})});
    } else {
        help_icon(label, r.x + lw + 6, lastY);
    }
    const bool keyCapture = app.captureAction == a && !app.capturePad, padCapture = app.captureAction == a && app.capturePad;
    const std::wstring keyLabel = key_label(a), padLabel = pad_label(a);
    const float x = r.x + c.labelW;
    // Waiting for a press: the primary's fill; else a secondary button (edged, controls.cpp). Each the control's
    // height, centred on a row that grows for a wrapped label.
    const float by = r.y + (r.h - kHotkeyRowH) / 2;
    const Rect keyR{x, by, c.buttonW, kHotkeyRowH}, padR{x + c.buttonW + kHotkeyGap, by, c.buttonW, kHotkeyRowH};
    // Open or close unset is still bound (any arrow key): only a truly empty one is drawn as empty.
    if (!keyCapture && !k.key.set() && action != HotkeyAction::MenuToggle)
        empty_binding(kHotkeyKey, keyR, keyLabel, a);
    else
        button(kHotkeyKey, keyR, keyLabel, keyCapture ? Btn::Primary : Btn::Secondary, nullptr, a);
    app.hits.back().tip = tr(L"Click, then press the keys: Esc cancels, Delete clears it.");
    if (!padCapture && !k.pad.set())
        empty_binding(kHotkeyPad, padR, padLabel, a);
    else
        button(kHotkeyPad, padR, padLabel, padCapture ? Btn::Primary : Btn::Secondary, nullptr, a);
    app.hits.back().tip = k.pad.set() ? trf(L"On {device}. Click, then press another.",
                                            {{L"device", k.pad.name.empty() ? k.pad.device : k.pad.name}})
                                      : std::wstring(tr(L"Click, then press a wheel or controller button."));
    app.drawnLabels.push_back({label, app.drawingSection, r});
}

// The actions' rows as one block, closer together than a card's rows (a table).
void hotkey_rows(Body& b, const std::vector<HotkeyAction>& actions) {
    const float w = b.width();
    float h = (actions.size() - 1) * kHotkeyRowGap;
    for (const HotkeyAction a : actions)
        h += hotkey_row_height(a, w);
    b.custom(h, [actions](const Rect& r) {
        float y = r.y;
        for (const HotkeyAction a : actions) {
            const float rh = hotkey_row_height(a, r.w);
            hotkey_row({r.x, y, r.w, rh}, a);
            y += rh + kHotkeyRowGap;
        }
    });
}

Card hotkeys_card() {
    Card c{Tab::Headset, tr(L"Hotkeys"), Applies::Live};
    c.body = [](Body& b) {
        b.note(tr(L"To open the headset menu from your wheel, click No button beside Open or close, then press the "
                  L"button on your wheel."));
        // The first group's name in the actions' column, and on its line the columns' names, right over the buttons.
        b.custom(t::kFootnote.lineHeight, [](const Rect& r) {
            const Columns c = columns(r.w);
            const std::wstring group = tr(L"Headset menu");
            reader_text({r.x, r.y, c.labelW, r.h}, group, 3);
            app.canvas.text(fit(group, t::kFootnote, c.labelW - 8), t::kFootnote, {r.x, r.y, c.labelW - 8, r.h},
                            col(app.c->label_muted));
            app.canvas.text(tr(L"Keyboard"), t::kFootnote, {r.x + c.labelW, r.y, c.buttonW, r.h},
                            col(app.c->label_muted), Align::Center);  // centred over its buttons, as their labels are
            app.canvas.text(tr(L"Wheel"), t::kFootnote, {r.x + c.labelW + c.buttonW + kHotkeyGap, r.y, c.buttonW, r.h},
                            col(app.c->label_muted), Align::Center);
        });
        hotkey_rows(b, {HotkeyAction::MenuToggle, HotkeyAction::MenuUp, HotkeyAction::MenuDown, HotkeyAction::MenuLeft,
                        HotkeyAction::MenuRight});
        b.group(tr(L"In the game"));
        std::vector<HotkeyAction> inGame = {HotkeyAction::Overlay};
        if (game_has(&games::GameFeatures::helmet))  // the visor steps the helmet overlay
            inGame.push_back(HotkeyAction::Visor);
        inGame.insert(inGame.end(), {HotkeyAction::CpuCapture, HotkeyAction::FrameCapture});
        if (game_has(&games::GameFeatures::showcase))  // the showcase: Stock or QVFR, live
            inGame.push_back(HotkeyAction::ShowcaseStock);
        inGame.push_back(HotkeyAction::Clock);
        hotkey_rows(b, inGame);
        b.note(pads_found());
    };
    c.reset = [](Settings& s) { s.hotkeys = default_hotkeys(); };  // the Ctrl+Alt keys, no wheel buttons
    return c;
}

}  // namespace

// The Headset tab's cards by their ids (core_cards.h).
bool headset_core_card(const std::string& id, Card& out) {
    if (id == "headset_menu")
        out = menu_card();
    else if (id == "overlay")
        out = overlay_card();
    else if (id == "clock")
        out = clock_card();
    else if (id == "vision" && game_has(&games::GameFeatures::eyeOff))  // a game whose eye passes can be turned off (LMU)
        out = vision_card();
    else if (id == "placement")
        out = placement_card();
    else if (id == "hotkeys")
        out = hotkeys_card();
    else
        return false;
    return true;
}

float headset_page(float x, float y, float w, bool draw) { return card_grid(tab_cards(Tab::Headset), x, y, w, draw); }

}  // namespace simqvfr::launcher::ui::win
