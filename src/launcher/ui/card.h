// Cards (docs/ui/OVERHAUL_PLAN.md §2, §3): a card's header (its section's shape and colour, its title, when its
// settings apply, its ⋯ menu with Reset this card) over a body of compact rows, laid out in a grid of columns. Body
// lays rows out top to bottom, measuring or drawing; reveal() shows a parent's dependent rows with a short animation
// when it turns on, and hidden() records the labels a parent hides, for Find a setting.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "controls.h"
#include "form.h"
#include "window_state.h"

namespace simqvfr::launcher::ui::win {

// One slider of a row: its control, label, value, unit and the detail after the value (a pixel size: a few words on
// the label's line). `desc`: a description under the label, wrapped inside the row as a switch's is, any length.
struct SliderSpec {
    Ctl id;
    std::wstring label;
    int value;
    const wchar_t* unit = L"%";
    std::wstring detail;
    bool tenths = false;  // the value is in tenths ("1.5°")
    std::wstring text;    // shown in place of the value and unit when set (a mod's slider: its number)
    std::wstring desc;
};

class Body {
public:
    Body(float x, float y, float w, bool draw) : x_(x), y_(y), w_(w), draw_(draw) {}
    float height() const { return h_; }
    bool drawing() const { return draw_; }
    float width() const { return w_; }

    // A slider: the label and its value on a line, its description (if any) wrapped under the label, the track under it.
    void slider(const SliderSpec& s);
    // Two sliders side by side (Width and Height; a crop's two sides).
    void sliders(const SliderSpec& a, const SliderSpec& b);
    // A switch: the label and one line of help (or what it hides, when off) leading, the switch trailing.
    void toggle(Ctl id, const std::wstring& label, bool on, const std::wstring& help, bool disabled = false,
                Applies applies = Applies::None);
    // A choice of 2-4 short items: the label and a segmented control, on one line when they fit.
    void segments(Ctl id, const std::wstring& label, const std::vector<std::wstring>& items, int selected);
    // A choice from a list: the label and a pop-up button.
    void popup(Ctl id, const std::wstring& label, const std::wstring& value, const std::vector<std::wstring>& items,
               Applies applies = Applies::None);
    // A pop-up with its help: the help wrapped right under the label (as a switch's), the pop-up beside them, top-aligned
    // and `controlW` wide (one width for every pop-up of a card, so their edges line up); a help that would take more
    // than three lines there goes under the row at the card's full width.
    // `helpUnder`: -1 each row decides; 0 or 1, the card's choice for all its rows (one layout per card).
    void popup_help(Ctl id, const std::wstring& label, const std::wstring& value, const std::vector<std::wstring>& items,
                    const std::wstring& help, float controlW, int helpUnder = -1);
    // A label with one line of text under it and buttons trailing (a DLL: Choose…).
    void buttons(const std::wstring& label, const std::wstring& text, const std::vector<std::pair<Ctl, std::wstring>>& list,
                 Applies applies = Applies::None);
    // A label and a value, the value trailing.
    void info(const std::wstring& label, const std::wstring& value);
    // A label, a line under it (wrapped) and, trailing, a value (tabular), a status badge or a button.
    void row(const std::wstring& label, const std::wstring& desc, const std::wstring& value);
    // A read-only figure, as the Preview card's readouts: the label muted, the value in regular weight (no control).
    void readout(const std::wstring& label, const std::wstring& desc, const std::wstring& value);
    void status(const std::wstring& label, const std::wstring& desc, int tone, const std::wstring& text);
    // `descUnder`: the line under the label at the card's full width, under the label and the button (a long one).
    void action(const std::wstring& label, const std::wstring& desc, Ctl id, const std::wstring& button, int option = -1,
                Btn style = Btn::Secondary, bool descUnder = false);
    // Buttons in a row, wrapping onto the next line when they don't fit.
    struct ButtonSpec {
        Ctl id;
        std::wstring label;
        Btn style = Btn::Secondary;
        const char* icon = nullptr;
        int option = -1;  // which one of several (a check's index)
    };
    void actions(const std::vector<ButtonSpec>& list);
    // Muted text, wrapped (a note, why something isn't available).
    void note(const std::wstring& text);
    // A status chip (badge's tones).
    void chip(int tone, const std::wstring& text);
    // A heading inside the card (a group of its rows), upper case.
    void group(const std::wstring& text);
    // Space and a thin line between groups of rows.
    void divider();
    // A panel's section: its heading (headline), then its rows in a card of their own (surface, the group radius), a
    // thin line between each two (inset by the card's padding).
    void boxed(const std::wstring& title, const std::function<void(Body&)>& rows);
    // Anything else, `h` high, drawn by `paint` at its rect.
    void custom(float h, const std::function<void(const Rect&)>& paint);
    // `parent`'s dependent rows: on, they show (sliding open for a moment after it turned on); off, nothing, and their
    // labels are recorded as hidden by `parentLabel` (Find a setting points at the parent).
    void reveal(Ctl parent, bool on, const std::wstring& parentLabel, const std::vector<std::wstring>& hiddenLabels,
                const std::function<void(Body&)>& rows);
    // Labels a choice hides (Gaze dead-zone in Fixed mode), recorded at the row labelled `rowLabel` for Find a setting,
    // which says they show when `shownWith` is chosen.
    void hidden(const std::wstring& rowLabel, const std::wstring& shownWith, const std::vector<std::wstring>& labels);
    // Rows most people never change, behind "More: <label>" (open or closed, remembered per card); closed, their labels
    // are recorded for Find a setting, which opens it.
    void more(const std::wstring& label, const std::vector<std::wstring>& hiddenLabels, const std::function<void(Body&)>& rows);

    // A label and a line under it leading, and anything `tw` x `th` trailing, painted at its rect (a layer's switch and
    // moves).
    // `spoken`: what a screen reader reads for the row (empty: the label and its line, when it has one).
    // `descUnder`: the line under the label at the full width, under the label and the trailing control.
    void trailing(const std::wstring& label, const std::wstring& desc, float tw, float th,
                  const std::function<void(const Rect&)>& paint, const std::wstring& spoken = {}, bool descUnder = false);

private:
    void gap();
    void record(const std::wstring& label, const Rect& r);
    float x_, y_, w_;
    bool draw_;
    float h_ = 0;
    bool first_ = true;
    bool rules_ = false;  // a line in each gap between rows (boxed())
    bool mutedLabel_ = false;  // trailing()'s label in the secondary ink (readout())
};

// Whether a pop-up row's help would take more than three lines beside a `controlW` pop-up in a `w` wide body (it then
// goes under the row at the full width).
bool popup_help_long(const std::wstring& help, float w, float controlW);

// A card: its section, title, when its settings apply (None: per row), its body, and what Reset this card does
// (nullptr: no reset).
struct Card {
    Tab section;
    std::wstring title;
    Applies applies = Applies::None;
    std::function<void(Body&)> body;
    std::function<void(Settings&)> reset;
    std::wstring chip;  // a warning beside the title (Eye tracker not detected), if any
    int chipTone = 1;
    // Placed straight under the card before it (in its column), not in the shortest column: a card that depends on
    // that one's switch (DLSS-NR under DLSS, Frame generation under Foveated DLSS) shows up where it was turned on.
    bool follows = false;
};

// The cards in columns (as many of at least 360 px as fit in `w`, up to four), each in the shortest column, in order,
// from (x, y) across `w`; a card then keeps its column while the page, the game and the column count stay the same
// (app.cardColumns), so one growing moves only those under it; a profile used or a card reset lays them out afresh.
// Returns the height of the tallest column.
float card_grid(const std::vector<Card>& cards, float x, float y, float w, bool draw);

// The cards each Game tab's part makes (pane_checks.cpp, pane_diagnostics.cpp, pane_report.cpp, pane_games.cpp,
// pane_layers.cpp).
Card checks_card();
Card diagnostics_card();
Card help_card();
Card games_card();
Card online_card();  // racing online: offline only, or LMU's anti-cheat switch and its risk
Card layers_card();
// Sim-QVFR's own cards by their ids (core_cards.h): false when `id` isn't one of that tab's, or its game hasn't the
// feature (picture.cpp, headset.cpp, pane_games.cpp).
bool picture_core_card(const std::string& id, Card& out);
bool headset_core_card(const std::string& id, Card& out);
bool game_core_card(const std::string& id, Card& out);
// A tab's cards for the shown game (pane_mods.cpp): Sim-QVFR's in today's order, or for a game a mod adds with a
// layout.json, that layout's (Picture's and Headset's places; the Game tab is always Sim-QVFR's); then the mods'
// sections that name that tab, each a card "From <mod>".
std::vector<Card> tab_cards(Tab tab);
// A game another program starts (GameInfo::externalStart: Assetto Corsa from Content Manager): first on its Game tab, its
// implicit registration's state and switches, what the game needs, and what changes when (pane_games.cpp). False for
// any other game.
bool external_start_card(Card& out);
// Its buttons (kImplicitAction's option).
enum ImplicitAction { kImplicitEnable, kImplicitDisable, kImplicitMoveHere, kImplicitMachineOn, kImplicitMachineOff,
                      kImplicitGuide, kImplicitOpenComposite, kImplicitMachineMoveHere };
Card own_fg_card();  // Sim-QVFR's frame generation (GameFeatures::frameGen), on the Picture tab (pane_games.cpp)

// The card menu's Reset this card: asks first, then the card's settings go back to their defaults (a change like any
// other: saved and sent to a running game).
void reset_card(int index);

// Turning a parent on starts its rows' reveal (input.cpp); the timer repaints while one runs.
void start_reveal(Ctl parent);
bool revealing();

}  // namespace simqvfr::launcher::ui::win
