// The kit's controls, drawn into the canvas with their hit rectangles: buttons, popup buttons, sliders,
// checkboxes and switches, segmented controls, glyphs and badges, and the focus ring (controls.cpp).
#pragma once

#include <string>
#include <vector>

#include "../settings.h"
#include "window_state.h"

namespace simqvfr::launcher::ui::win {

// A slider's value in tenths with one decimal ("1.5", "-0.3"): the gaze dead-zone's degrees, the exposure's stops.
inline std::wstring tenths_text(int tenths) {
    const int a = tenths < 0 ? -tenths : tenths;
    return (tenths < 0 ? L"-" : L"") + std::to_wstring(a / 10) + L"." + std::to_wstring(a % 10);
}

// Button labels; the Launch button's (Jost, uppercase).
inline constexpr t::TypeStyle kButtonLabel = t::kButton;

inline constexpr t::TypeStyle kPrimaryLabel = t::kLaunch;

// StatusBadge text; measure with it when sizing one.
inline constexpr t::TypeStyle kBadgeStyle = t::kBadge;

// Secondary: a filled surface-2 button. Primary: blue (one per view). Ghost: no fill until the pointer is over it.
// Tint: blue at 16% with blue text (an action that adds). Danger: red text, no fill. DangerSolid: filled red
// confirmation CTA (a destructive sheet's main button). Support: secondary, with a red heart (Support on Ko-fi).
// Launch: red with the play triangle, the only red action.
enum class Btn { Secondary, Primary, Ghost, Tint, Danger, DangerSolid, Support, Launch };

// Button glyphs (16 x 16, stroked).
inline constexpr const char* kIconPlus = "M8 3.5v9M3.5 8h9";

inline constexpr const char* kIconPaste = "M6 2.5h4v2H6zM4.75 3.5H3.5v10h9v-10h-1.25";

inline constexpr const char* kIconReset = "M2.75 8C2.75 10.9 5.1 13.25 8 13.25S13.25 10.9 13.25 8 10.9 2.75 8 2.75C6.3 2.75 4.8 3.55 3.85 4.8M3.5 2.25V5.25H6.5";

// A down chevron, 10 x 12 (a pop-up button, a menu); right: what opens or shows more.
inline constexpr const char* kIconChevronDown = "M1.5 4.5L5 8l3.5-3.5";
inline constexpr const char* kIconChevronRight = "M4 2.5L7.5 6L4 9.5";

inline constexpr const char* kIconPlay = "M5 3.25v9.5L12.5 8z";

inline constexpr const char* kIconHeart =
    "M8 13.5C8 13.5 2 9.9 2 5.9 2 4 3.4 2.75 5 2.75 6.3 2.75 7.4 3.5 8 4.6 8.6 3.5 9.7 2.75 11 2.75 12.6 2.75 14 4 14 5.9 14 9.9 8 13.5 8 13.5Z";

// A switch row: the label (and its description) leading, the switch trailing (a 44 x 24 rounded rectangle).
inline constexpr float kSwitchW = t::kSwitchWidth, kSwitchH = t::kSwitchHeight;

// controls.cpp
void focus_ring(const Rect& r, float radius);
// Where a scrolled view is (passive, not a control): a 3px thumb at `track`'s right edge while its content overflows,
// and a fade to `bg` at a clipped top or bottom edge of `view`.
void scroll_marks(const Rect& view, float scroll, float scrollMax, uint32_t bg, float trackX, ScrollTarget target);
// The scroll of `target` (where it is and how far it goes), for the scrollbar and for Tab bringing a control into view.
float* scroll_of(ScrollTarget target, float& max);
// Text a screen reader reads where it is drawn (accessibility.cpp), in drawn order; `heading` 1-3 for a title.
void reader_text(const Rect& r, const std::wstring& text, int heading = -1);
// Lightweight Direct2D modal elevation helpers: a soft multi-step shadow halo behind `card` (no offscreen layers),
// and a rounded top or bottom band whose inner edge stays flat.
void modal_card_frame(const Rect& card, uint32_t bgRgb, float radius);
void modal_band(const Rect& card, float y, float h, uint32_t rgb, float radius, bool top);
bool focused(Ctl id);
bool pointer_in(const Rect& r);

// While one lives, buttons and links drawn show a clear hover: an accent border, an accent-tinted fill and brighter
// text (a primary button a clearly lighter accent, a danger button a red tint and border; a link brighter, underlined).
// The Settings panel and a mod's Details use it (Willie, the usual hover barely shows there).
struct StrongHover {
    bool was;
    StrongHover();
    ~StrongHover();
};
// The clear hover's colours for a hovered control (StrongHover): `bg` and `fg` replaced, and its border drawn on `r`.
// False (nothing done) outside a StrongHover.
bool strong_hover(const Rect& r, float radius, bool danger, Color& bg, Color& fg);
// A link's colour: the accent, brighter when hovered in a StrongHover.
Color link_colour(bool over);
// A badge's drawn width; `tone` 3 (neutral) has no glyph, so it is narrower.
float badge_width(const std::wstring& text, int tone = 0);
float button_width(const std::wstring& label, const t::TypeStyle& style = kButtonLabel);
// `option`: which of several buttons with one id this is (a hotkey's); its hit carries it, and its focus ring shows
// only when it is the focused one.
void button(Ctl id, const Rect& r, const std::wstring& label, Btn style, const char* icon = nullptr, int option = -1);
void button(Ctl id, const Rect& r, const std::wstring& label, bool primary);
float popup_width(const std::wstring* items, int count, float minWidth);
void popup_button(Ctl id, const Rect& r, const std::wstring& value, bool disabled);
void slider(Ctl id, const Rect& r, int value, Range range, const std::wstring& detail, bool disabled,
            const wchar_t* unit = L"%", bool tenths = false);
void slider_track(Ctl id, const Rect& track, int value, Range range, bool disabled);
float segmented_choice_width(const std::vector<std::wstring>& items);
void segmented_choice(Ctl id, const Rect& r, const std::vector<std::wstring>& items, int selected, bool disabled);
float checkbox_height(const std::wstring& desc, float width);
// `state`: 0 at rest, 1 hovered, 2 pressed (a checkbox row's feedback, for a switch drawn on its own).
void switch_track(const Rect& s, bool on, bool disabled, int state = 0);
void checkbox(Ctl id, const Rect& r, bool checked, const std::wstring& label, const std::wstring& desc,
              bool disabled = false);
float segmented_width();
uint32_t overlay(int i);
void segmented(Ctl id, const Rect& r, int selected, bool disabled);
float badge(float x, float y, int tone, const std::wstring& text, float maxWidth = 10000);
// A chip for a status sentence: as badge() where it fits `maxWidth`, else its words on more lines (the glyph level with the
// first), never cut. Returns its height; badge_height() measures it.
float badge_wrapped(float x, float y, int tone, const std::wstring& text, float maxWidth);
float badge_height(const std::wstring& text, float maxWidth, int tone = 0);

}  // namespace simqvfr::launcher::ui::win
