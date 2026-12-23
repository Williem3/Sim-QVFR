// The kit's controls (controls.h).
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include <windows.h>

#include "../settings.h"
#include "controls.h"
#include "window_state.h"

namespace simqvfr::launcher::ui::win {

// ---- Controls ----------------------------------------------------------------------------------

void focus_ring(const Rect& r, float radius) {
    // A 2px ring 3px outside the control. focused() keeps it to keyboard use (:focus-visible); the few callers that
    // skip focused() (a sheet's default button, a text field with the caret) want it after a click too.
    app.canvas.stroke({r.x - 5, r.y - 5, r.w + 10, r.h + 10}, col(app.c->focus_ring), 2, radius + 5);
}

namespace {

// Whether a control with this id and option was drawn already this frame: the focus ring goes on the first only, so one
// control at a time shows the keyboard's place. (A panel's ✕ and its Done share one id, Done as its option 1.)
bool drawn_before(Ctl id, int option) {
    return std::any_of(app.hits.begin(), app.hits.end(), [&](const Hit& h) { return h.id == id && h.option == option; });
}

}  // namespace

float* scroll_of(ScrollTarget target, float& max) {
    switch (target) {
    case kScrollPanel: max = app.panelScrollMax; return &app.panelScroll;
    case kScrollDetails: max = app.modDetailScrollMax; return &app.modDetailScroll;
    default: max = app.scrollMax; return &app.scroll;
    }
}

void scroll_marks(const Rect& view, float scroll, float scrollMax, uint32_t bg, float trackX, ScrollTarget target) {
    app.scrollBars[target] = {};
    if (scrollMax <= 0.5f || view.h <= 40)
        return;
    constexpr float kFade = 14;
    if (scroll > 0.5f)
        app.canvas.gradient({view.x, view.y, view.w, kFade}, col(bg), col(bg, 0));
    if (scroll < scrollMax - 0.5f)
        app.canvas.gradient({view.x, view.bottom() - kFade, view.w, kFade}, col(bg, 0), col(bg));
    const float track = view.h - 8, total = view.h + scrollMax;
    const float thumb = std::max(28.0f, track * view.h / total);
    const float y = view.y + 4 + (track - thumb) * std::clamp(scroll / scrollMax, 0.0f, 1.0f);
    app.scrollBars[target] = {view, y, thumb, view.y + 4, track - thumb};
    // A scrollbar: at rest a thin thumb (field-border in light, 3:1 on the page; text-disabled is enough on dark); under
    // the pointer or dragged, its track shows and the thumb widens to be easy to hold. Its hit is wider than it looks.
    const Rect hit{trackX - 5.5f, view.y, 14, view.h};
    const bool active = app.scrollDrag == target || (app.hover == kScrollbar && app.hoverOption == target && pointer_in(hit));
    const uint32_t ink = app.dark ? app.c->text_disabled : app.c->field_border;
    if (active) {
        app.canvas.fill({trackX - 2.5f, view.y + 4, 8, track}, col(ink, 0.25f), 4);
        app.canvas.fill({trackX - 2.5f, y, 8, thumb}, col(app.scrollDrag == target ? app.c->label_secondary : ink), 4);
    } else {
        app.canvas.fill({trackX, y, 3, thumb}, col(ink), 1.5f);
    }
    app.hits.push_back({kScrollbar, hit, target});
}

void modal_card_frame(const Rect& card, uint32_t bgRgb, float radius) {
    // Two soft outer shadow steps approximate elevation without D2D effect graphs or offscreen layers.
    const float shadow = app.dark ? 0.24f : 0.08f;
    app.canvas.fill(card.inset(-4, -4), {0, shadow * 0.45f}, radius + 4);
    app.canvas.fill(card.inset(-1.5f, -1.5f), {0, shadow * 0.75f}, radius + 1.5f);
    app.canvas.fill(card, col(bgRgb), radius);
}

void modal_band(const Rect& card, float y, float h, uint32_t rgb, float radius, bool top) {
    if (h <= 0) return;
    const Rect band{card.x, y, card.w, h};
    app.canvas.fill(band, col(rgb), radius);
    // Flatten the inner seam so the header/footer meets the body cleanly.
    const float flatH = std::min(h, radius);
    if (flatH > 0) app.canvas.fill({band.x, top ? band.bottom() - flatH : band.y, band.w, flatH}, col(rgb));
}

bool focused(Ctl id) { return app.keyboard && app.focus == id && !app.popup.open; }

// The pointer is over `r` (hover states), with no menu open and nothing dragged.
bool pointer_in(const Rect& r) {
    if (app.sheet.open && !app.drawingSheet)
        return false;  // under the sheet
    return app.hover != kNone && !app.popup.open && app.dragging == kNone && r.contains(app.mouseX, app.mouseY);
}

namespace {

// `a` moved toward `b` by `f` (0..1), per channel.
uint32_t mix(uint32_t a, uint32_t b, float f) {
    uint32_t out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        const float ca = static_cast<float>((a >> shift) & 0xff), cb = static_cast<float>((b >> shift) & 0xff);
        out |= static_cast<uint32_t>(std::lround(ca + (cb - ca) * f)) << shift;
    }
    return out;
}

}  // namespace

void reader_text(const Rect& r, const std::wstring& text, int heading) {
    if (!text.empty())
        app.hits.push_back({kText, r, -1, L"", text, heading});
}

namespace {

// Where a badge's text starts: after its glyph, or near the edge for a neutral one (no glyph).
float badge_lead(int tone) {
    return tone == 3 ? 10.0f : 25.0f;
}

}  // namespace

float badge_width(const std::wstring& text, int tone) {
    return badge_lead(tone) + std::ceil(app.canvas.measure(text, kBadgeStyle)) + 9;
}

float button_width(const std::wstring& label, const t::TypeStyle& style) {
    return std::ceil(app.canvas.measure(label, style)) + 2 * t::kSpace4;
}

StrongHover::StrongHover() : was(app.strongHover) { app.strongHover = true; }
StrongHover::~StrongHover() { app.strongHover = was; }

bool strong_hover(const Rect& r, float radius, bool danger, Color& bg, Color& fg) {
    if (!app.strongHover)
        return false;
    const uint32_t tone = danger ? app.c->danger : app.c->accent_fill;
    bg = col(mix(app.c->control_bg, tone, app.dark ? 0.28f : 0.16f));
    fg = col(danger ? app.c->danger : app.c->heading);
    app.canvas.fill(r, bg, radius);
    app.canvas.stroke(r.inset(0.75f, 0.75f), col(tone), 1.5f, radius);
    return true;
}

Color link_colour(bool over) {
    return col(over && app.strongHover ? mix(app.c->accent, app.dark ? 0xffffff : 0, 0.3f) : app.c->accent);
}

// A button; `icon`: a 16-box stroke path drawn before the label.
void button(Ctl id, const Rect& r, const std::wstring& label, Btn style, const char* icon, int option) {
    const bool down = app.pressed == id && r.contains(app.mouseX, app.mouseY), over = pointer_in(r);
    const float radius = t::kRadiusControl;
    Color bg{0, 0}, fg = col(app.c->label);
    switch (style) {
    case Btn::Primary:
        bg = col(down ? mix(app.c->accent_fill, 0, 0.12f) : over ? mix(app.c->accent_fill, 0xffffff, 0.1f) : app.c->accent_fill);
        fg = col(app.c->on_accent);
        break;
    case Btn::Secondary: bg = col(down ? mix(app.c->control_hover, 0, 0.08f) : over ? app.c->control_hover : app.c->control_bg); break;
    case Btn::Ghost:
        bg = over || down ? col(app.dark ? 0xffffff : 0, down ? 0.1f : 0.06f) : Color{0, 0};
        fg = col(app.c->heading);
        break;
    case Btn::Tint:
        bg = col(app.c->accent_fill, down ? 0.3f : over ? 0.24f : 0.16f);
        fg = col(app.c->accent);
        break;
    case Btn::Support:  // a secondary button; the heart is red
        bg = col(down ? mix(app.c->control_hover, 0, 0.08f) : over ? app.c->control_hover : app.c->control_bg);
        break;
    case Btn::Launch:
        bg = col(down ? mix(app.c->red, 0, 0.12f) : over ? mix(app.c->red, 0xffffff, 0.1f) : app.c->red);
        fg = col(app.c->on_red);
        break;
    case Btn::Danger:
        bg = over || down ? col(app.c->danger, down ? 0.18f : 0.12f) : Color{0, 0};
        fg = col(app.c->danger);
        break;
    case Btn::DangerSolid: {
        const uint32_t base = app.dark ? 0xc9352b : 0xb3261e;
        bg = col(down ? mix(base, 0, 0.14f) : over ? mix(base, 0xffffff, 0.12f) : base);
        fg = col(0xffffff);
        break;
    }
    }
    // The Settings panel's clear hover (StrongHover): a primary button clearly lighter, any other an accent (danger: red)
    // tint with its border and brighter text.
    bool drawn = false;
    if (app.strongHover && over && !down) {
        if (style == Btn::Primary || style == Btn::Launch || style == Btn::DangerSolid) {
            if (style == Btn::DangerSolid) {
                const uint32_t base = app.dark ? 0xc9352b : 0xb3261e;
                bg = col(mix(base, 0, 0.12f));  // keep white text above WCAG AA (4.5:1) on hover
            } else {
                const uint32_t base = style == Btn::Primary ? app.c->accent_fill : app.c->red;
                bg = col(mix(base, 0xffffff, 0.22f));
            }
        } else {
            drawn = strong_hover(r, radius, style == Btn::Danger, bg, fg);
            if (style == Btn::Tint)
                fg = col(app.c->accent);
        }
    }
    if (bg.alpha > 0 && !drawn)
        app.canvas.fill(r, bg, radius);
    if (style == Btn::DangerSolid && !drawn) {
        const bool strongDangerHover = app.strongHover && over && !down;
        app.canvas.stroke(r,
                          col(strongDangerHover ? (app.dark ? 0xff7b72 : 0x7a1610) : (app.dark ? 0xdc4d44 : 0x991f18)),
                          strongDangerHover ? 1.5f : 1.0f, radius);
    }
    // A secondary button's edge at 3:1 (field-border), as a pop-up button's: its fill alone is too close to a card or the
    // panel's background (a clear hover draws its own).
    if ((style == Btn::Secondary || style == Btn::Support) && !drawn)
        app.canvas.stroke(r, col(app.c->control_border), 1, radius);
    // A tinted button's pale fill is close to a card too: a 1px edge in its blue.
    if (style == Btn::Tint && !drawn)
        app.canvas.stroke(r, col(app.c->accent_fill), 1, radius);
    t::TypeStyle textStyle = style == Btn::Launch ? kPrimaryLabel : kButtonLabel;
    // A label wider than the button (a longer language in a fixed-width button) is a size smaller, then a half more;
    // still too wide, on two lines where the button is tall enough for them; only then cut. The hit keeps it whole.
    const float room = r.w - (icon ? 16 + 8 : 0) - 16;
    for (int step = 0; step < 2 && style != Btn::Launch && app.canvas.measure(label, textStyle) > room; ++step)
        textStyle.size -= step == 0 ? 1.0f : 0.5f;
    std::vector<std::wstring> lines;
    if (!icon && style != Btn::Launch && app.canvas.measure(label, textStyle) > room && label.find(L' ') != std::wstring::npos &&
        r.h >= 34) {
        textStyle.lineHeight = 15;
        lines = break_lines(label, textStyle, room);
        if (lines.size() != 2)
            lines.clear();
    }
    const std::wstring shown = lines.empty() ? fit(label, textStyle, room) : label;
    if (!lines.empty()) {
        for (size_t i = 0; i < 2; ++i)
            app.canvas.text(lines[i], textStyle, {r.x + 8, r.y + (r.h - 30) / 2 + 15 * i, r.w - 16, 15}, fg, Align::Center);
    } else if (icon) {
        const float tw = std::ceil(app.canvas.measure(shown, textStyle)), iw = 16, gap = 8;
        const float x0 = r.x + (r.w - tw - iw - gap) / 2;
        app.canvas.path(icon, {x0, r.y + (r.h - iw) / 2, iw, iw}, 16, style == Btn::Support ? col(app.c->red) : fg, 1.6f,
                        icon == kIconPlay || icon == kIconHeart);
        app.canvas.text(shown, textStyle, {x0 + iw + gap, r.y, tw + 2, r.h}, fg);
    } else {
        app.canvas.text(shown, textStyle, r, fg, Align::Center);
    }
    if (focused(id) && (option < 0 || app.focusOption == option) && !drawn_before(id, option))
        focus_ring(r, radius);
    app.hits.push_back({id, r, option, shown != label ? label : std::wstring(), label});
}

void button(Ctl id, const Rect& r, const std::wstring& label, bool primary) {
    button(id, r, label, primary ? Btn::Primary : Btn::Secondary);
}

float popup_width(const std::wstring* items, int count, float minWidth) {
    float w = 0;
    for (int i = 0; i < count; ++i)
        w = std::max(w, app.canvas.measure(items[i], t::kBody));
    return std::max(minWidth, std::ceil(w) + t::kSpace3 + 32);
}

void popup_button(Ctl id, const Rect& r, const std::wstring& value, bool disabled) {
    const bool open = app.popup.open && app.popup.owner == id;
    // Pressed a shade under the hover (Btn::Secondary's); disabled: no hover or pressed state.
    const bool down = !disabled && app.pressed == id && r.contains(app.mouseX, app.mouseY);
    const uint32_t bg = down                                    ? mix(app.c->control_hover, 0, 0.08f)
                        : !disabled && (open || pointer_in(r)) ? app.c->control_hover
                                                                : app.c->control_bg;
    app.canvas.fill(r, col(bg, disabled ? 0.5f : 1), t::kRadiusControl);
    // Its edge at 3:1 in both themes (field-border): the fill alone is too close to the card.
    app.canvas.stroke(r, col(app.c->control_border, disabled ? 0.4f : 1), 1, t::kRadiusControl);
    app.canvas.text(fit(value, t::kBody, r.w - t::kSpace3 - 30), t::kBody, {r.x + t::kSpace3, r.y, r.w - t::kSpace3 - 30, r.h},
                    col(disabled ? app.c->label_tertiary : app.c->label));
    // A down chevron 10 x 12 (Windows' pop-up), 12px from the trailing edge.
    app.canvas.path(kIconChevronDown, {r.right() - 22, r.y + (r.h - 12) / 2, 10, 12}, 10,
                    col(disabled ? app.c->label_tertiary : app.c->label_secondary), 1.5f);
    if (focused(id))
        focus_ring(r, t::kRadiusControl);
    app.hits.push_back({id, r});
}

namespace {

// The value column of a slider: the value, and a detail line under it (a pixel size).
constexpr float kSliderValueW = 112;

}  // namespace

// The kit's PercentSlider: track, value readout (in `unit`) and an optional detail line under the value. Height 20
// (36 with detail). `tenths`: the value is in tenths, shown with one decimal ("1.5°").
// A slider's track and thumb in `track` (20 high), its hit there when enabled. The cards draw the label and value
// themselves (card.cpp); slider() adds the value column.
void slider_track(Ctl id, const Rect& track, int value, Range range, bool disabled) {
    const float cy = track.y + track.h / 2;
    const float knob = t::kThumb, travel = track.w - knob;
    const float f = range.max > range.min ? static_cast<float>(value - range.min) / (range.max - range.min) : 0;
    const float kx = track.x + travel * f;
    const Color fill = col(disabled ? app.c->label_tertiary : app.c->accent_fill);
    // The thumb's state (Btn::Primary's mixes): lighter under the pointer, darker while dragged; none when disabled.
    const bool dragged = !disabled && app.dragging == id, over = !disabled && !dragged && pointer_in(track);
    const Color thumb = dragged ? col(mix(app.c->accent_fill, 0, 0.12f))
                        : over  ? col(mix(app.c->accent_fill, 0xffffff, 0.1f))
                                : fill;
    // The unfilled track: a 2px line in field-border (3:1), so its whole travel shows at any value.
    app.canvas.fill({track.x, cy - 1, track.w, 2}, col(app.c->control_border, disabled ? 0.5f : 1));
    // Filled from the range's start, or from 0 when it spans both signs (degrees left and right).
    const float zx = range.min < 0 && range.max > 0 ? track.x + travel * (0.0f - range.min) / (range.max - range.min) : track.x;
    const float kc = kx + knob / 2;
    app.canvas.fill({std::min(zx, kc), cy - 2, std::abs(kc - zx), 4}, fill);
    // The thumb: a rounded square in blue, a white centre mark (no shadow).
    const Rect k{kx, cy - knob / 2, knob, knob};
    if (dragged || over)  // a soft accent halo behind it, stronger while dragged
        app.canvas.fill({k.x - 3, k.y - 3, k.w + 6, k.h + 6}, col(app.c->accent_fill, dragged ? 0.22f : 0.12f),
                        t::kRadiusThumb + 3);
    app.canvas.fill(k, thumb, t::kRadiusThumb);
    app.canvas.fill({k.x + knob / 2 - 1, k.y + 5, 2, knob - 10}, col(app.c->knob, disabled ? 0.6f : 1));
    if (focused(id))
        focus_ring(k, t::kRadiusThumb);
    if (!disabled)
        app.hits.push_back({id, track});
}

void slider(Ctl id, const Rect& r, int value, Range range, const std::wstring& detail, bool disabled,
            const wchar_t* unit, bool tenths) {
    const float trackW = r.w - kSliderValueW - t::kSpace5;
    const float cy = r.y + (detail.empty() ? 10.0f : 18.0f);
    const Rect track{r.x, cy - 10, trackW, 20};
    slider_track(id, track, value, range, disabled);
    const float vx = track.right() + t::kSpace5;
    const std::wstring text = (tenths ? tenths_text(value) : std::to_wstring(value)) + unit;
    if (detail.empty()) {
        app.canvas.text(text, t::kValue, {vx, cy - 10, kSliderValueW, 20}, col(disabled ? app.c->label_tertiary : app.c->label),
                        Align::Trailing);
    } else {
        app.canvas.text(text, t::kValue, {vx, r.y, kSliderValueW, 18}, col(disabled ? app.c->label_tertiary : app.c->label),
                        Align::Trailing);
        app.canvas.text(detail, t::kSubheadline, {vx - 40, r.y + 19, kSliderValueW + 40, 16},
                        col(disabled ? app.c->label_tertiary : app.c->label_muted), Align::Trailing);
    }
}

float checkbox_height(const std::wstring& desc, float width) {
    const float text = t::kBody.lineHeight +
                       (desc.empty() ? 0 : 2 + app.canvas.measure_height(desc, t::kCallout, width - kSwitchW - t::kSpace5));
    return std::max(text, kSwitchH);
}

// The switch itself (44 x 24, a rounded rectangle): blue when on, with its square knob at the trailing end.
namespace {

// The switch, with its feedback when enabled: `state` 0 at rest, 1 hovered, 2 pressed. On: Btn::Primary's mixes; off:
// toward the label's ink (darker on light, lighter on dark).
void switch_track_in(const Rect& s, bool on, bool disabled, int state) {
    const float alpha = disabled ? 0.4f : 1;
    uint32_t track = on ? app.c->accent_fill : app.c->switch_off;
    if (!disabled && state > 0) {
        if (on)
            track = state == 2 ? mix(track, 0, 0.12f) : mix(track, 0xffffff, 0.1f);
        else
            track = mix(track, app.dark ? 0xffffff : 0, state == 2 ? 0.14f : 0.07f);
    }
    app.canvas.fill(s, col(track, alpha), t::kRadiusSwitch);
    const float knob = s.h - 6, kx = on ? s.right() - 3 - knob : s.x + 3;
    app.canvas.fill({kx, s.y + 3, knob, knob}, col(app.c->knob, disabled ? 0.6f : 1), t::kRadiusKnob);
}

}  // namespace

void switch_track(const Rect& s, bool on, bool disabled, int state) { switch_track_in(s, on, disabled, state); }

// A setting that is on or off: its label (and description) leading, a switch trailing; the whole row toggles it.
void checkbox(Ctl id, const Rect& r, bool checked, const std::wstring& label, const std::wstring& desc,
              bool disabled) {
    const float tw = r.w - kSwitchW - t::kSpace5;
    const float descH = desc.empty() ? 0 : app.canvas.measure_height(desc, t::kCallout, tw);
    const float textH = t::kBody.lineHeight + (desc.empty() ? 0 : 2 + descH);
    const float ty = r.y + (r.h - textH) / 2;
    app.canvas.text(label, t::kBody, {r.x, ty, tw, t::kBody.lineHeight}, col(disabled ? app.c->label_tertiary : app.c->label));
    if (!desc.empty())
        app.canvas.text(desc, t::kCallout, {r.x, ty + t::kBody.lineHeight + 2, tw, descH + 2},
                        col(disabled ? app.c->label_tertiary : app.c->label_secondary), Align::Leading, false, true);
    const Rect s = app.canvas.snap({r.right() - kSwitchW, r.y + (r.h - kSwitchH) / 2, kSwitchW, kSwitchH});
    // The whole row is its hit, so the switch answers the pointer anywhere in it.
    const int state = disabled                                                   ? 0
                      : app.pressed == id && r.contains(app.mouseX, app.mouseY) ? 2
                      : pointer_in(r)                                            ? 1
                                                                                 : 0;
    switch_track_in(s, checked, disabled, state);
    if (disabled) {
        app.drawnLabels.push_back({label, app.drawingSection, r});
        return;  // no hit: it does nothing
    }
    if (focused(id))
        focus_ring(s, t::kRadiusSwitch);
    app.hits.push_back({id, r, -1, L"", label, checked ? 1 : 0, desc});
    help_icon(label, r.x + std::min(tw - 14, std::ceil(app.canvas.measure(label, t::kBody)) + 6), ty);
    app.drawnLabels.push_back({label, app.drawingSection, r});
}

// A segmented choice's natural width: each item's text and its padding.
float segmented_choice_width(const std::vector<std::wstring>& items) {
    float w = 4;
    for (const auto& item : items)
        w += std::ceil(app.canvas.measure(item, t::kBodyMedium)) + 2 * t::kSpace3 + 2;
    return w;
}

// A choice of a few short items as one control: the track, the chosen segment in ink (its text inverted), a hit per
// segment (option: its index), the focus ring on the chosen one.
void segmented_choice(Ctl id, const Rect& r, const std::vector<std::wstring>& items, int selected, bool disabled) {
    app.canvas.fill(r, col(app.c->segment_track), t::kRadiusControl);
    if (items.empty())
        return;
    // Each item its natural width, the rest shared out evenly.
    std::vector<float> widths;
    float natural = 0;
    for (const auto& item : items) {
        widths.push_back(std::ceil(app.canvas.measure(item, t::kBodyMedium)) + 2 * t::kSpace3);
        natural += widths.back();
    }
    const float extra = std::max(0.0f, (r.w - 4 - 2 * (items.size() - 1) - natural) / items.size());
    float x = r.x + 2;
    for (size_t i = 0; i < items.size(); ++i) {
        const Rect item{x, r.y + 2, widths[i] + extra, r.h - 4};
        const bool on = static_cast<int>(i) == selected;
        if (on)
            app.canvas.fill(item, col(app.c->segment_selected, disabled ? 0.35f : 1), t::kRadiusControl - 2);
        else if (!disabled && app.pressed == id && item.contains(app.mouseX, app.mouseY))
            app.canvas.fill(item, col(mix(app.c->control_hover, 0, 0.08f)), t::kRadiusControl - 2);
        else if (!disabled && pointer_in(item))
            app.canvas.fill(item, col(app.c->control_hover), t::kRadiusControl - 2);
        app.canvas.text(items[i], on ? t::kBodyStrong : t::kBodyMedium, item,
                        col(on ? app.c->on_segment : disabled ? app.c->label_tertiary : app.c->label), Align::Center);
        if (on && focused(id))
            focus_ring(item, t::kRadiusControl - 2);
        if (!disabled)
            app.hits.push_back({id, item, static_cast<int>(i), L"", items[i], on ? 1 : 0});
        x = item.right() + 2;
    }
}

float segmented_width() {
    float w = 4;
    for (const auto& name : kColorNames)
        w += t::kSpace3 * 2 + 10 + 6 + app.canvas.measure(tr(name), t::kBody) + 2;
    return std::ceil(w - 2);
}

uint32_t overlay(int i) { return i == 0 ? app.c->overlay_teal : i == 1 ? app.c->overlay_magenta : app.c->overlay_green; }

void segmented(Ctl id, const Rect& r, int selected, bool disabled) {
    app.canvas.fill(r, col(app.c->segment_track), t::kRadiusControl);
    float x = r.x + 2;
    for (int i = 0; i < 3; ++i) {
        const wchar_t* name = tr(kColorNames[i]);
        const float w = t::kSpace3 * 2 + 10 + 6 + app.canvas.measure(name, t::kBody);
        const Rect item{x, r.y + 2, w, r.h - 4};
        const bool on = i == selected;
        if (on)  // the selected segment: ink on light, near-white on dark, its text inverted
            app.canvas.fill(item, col(app.c->segment_selected, disabled ? 0.35f : 1), t::kRadiusControl - 2);
        else if (!disabled && app.pressed == id && item.contains(app.mouseX, app.mouseY))
            app.canvas.fill(item, col(mix(app.c->control_hover, 0, 0.08f)), t::kRadiusControl - 2);
        else if (!disabled && pointer_in(item))
            app.canvas.fill(item, col(app.c->control_hover), t::kRadiusControl - 2);
        app.canvas.circle(item.x + t::kSpace3 + 5, item.y + item.h / 2, 5, col(overlay(i), disabled ? 0.4f : 1), true);
        if (on)  // the swatch keeps a light edge on the dark segment, a dark one on the light
            app.canvas.circle(item.x + t::kSpace3 + 5, item.y + item.h / 2, 5.5f, col(app.c->on_segment, 0.8f), false, 1);
        // On the selected segment its own text colour, also while disabled (the segment itself is faded then).
        app.canvas.text(name, t::kBody, {item.x + t::kSpace3 + 16, item.y, w - t::kSpace3 - 16, item.h},
                        col(on ? app.c->on_segment : disabled ? app.c->label_tertiary : app.c->label));
        if (on && focused(id))
            focus_ring(item, t::kRadiusControl - 2);
        if (!disabled)
            app.hits.push_back({id, item, i, L"", name, on ? 1 : 0});
        x += w + 2;
    }
}

namespace {

void glyph(int tone, float x, float y, Color c) {
    const Rect r{x, y, 12, 12};
    if (tone == 0) {  // success: circle + check
        app.canvas.path("M3.75 6.1l1.5 1.5 3-3.2", r, 12, c, 1.3f);
        app.canvas.circle(x + 6, y + 6, 5, c, false, 1.3f);
    } else if (tone == 1) {  // warning: triangle + mark
        app.canvas.path("M6 1.5l5 9H1zM6 5v2.2", r, 12, c, 1.3f);
        app.canvas.circle(x + 6, y + 8.8f, 0.6f, c, true);
    } else if (tone == 2) {  // danger: circle + x
        app.canvas.circle(x + 6, y + 6, 5, c, false, 1.3f);
        app.canvas.path("M4.25 4.25l3.5 3.5M7.75 4.25l-3.5 3.5", r, 12, c, 1.3f);
    }  // neutral: no glyph, a dot would stand in for no state
}

}  // namespace

// StatusBadge: tone 0 success, 1 warning, 2 danger, 3 neutral. Returns its width.
float badge(float x, float y, int tone, const std::wstring& text, float maxWidth) {
    const float lead = badge_lead(tone);
    const float w = std::min(maxWidth, badge_width(text, tone));
    const uint32_t bg[] = {app.c->success_bg, app.c->warning_bg, app.c->danger_bg, app.c->segment_track};
    const uint32_t fg[] = {app.c->success, app.c->warning, app.c->danger, app.c->label};
    app.canvas.fill({x, y - 1, w, 22}, col(bg[tone]), t::kRadiusControl);
    glyph(tone, x + 8, y + 4, col(fg[tone]));
    // Cut to its width with an ellipsis when maxWidth narrows it.
    const float textW = w - lead - 9;
    app.canvas.text(fit(text, kBadgeStyle, textW), kBadgeStyle, {x + lead, y - 1, textW, 22}, col(fg[tone]));
    return w;
}

namespace {

// A status sentence's lines in a chip at most `maxWidth` wide: one when it fits, else broken between words.
std::vector<std::wstring> badge_lines(const std::wstring& text, float maxWidth, int tone) {
    if (badge_width(text, tone) <= maxWidth)
        return {text};
    return break_lines(text, kBadgeStyle, std::max(20.0f, maxWidth - badge_lead(tone) - 9));
}

}  // namespace

float badge_height(const std::wstring& text, float maxWidth, int tone) {
    return 22 + kBadgeStyle.lineHeight * static_cast<float>(badge_lines(text, maxWidth, tone).size() - 1);
}

float badge_wrapped(float x, float y, int tone, const std::wstring& text, float maxWidth) {
    const std::vector<std::wstring> lines = badge_lines(text, maxWidth, tone);
    if (lines.size() == 1) {
        badge(x, y, tone, text, maxWidth);
        return 22;
    }
    const uint32_t bg[] = {app.c->success_bg, app.c->warning_bg, app.c->danger_bg, app.c->segment_track};
    const uint32_t fg[] = {app.c->success, app.c->warning, app.c->danger, app.c->label};
    float textW = 0;
    for (const std::wstring& l : lines)
        textW = std::max(textW, std::ceil(app.canvas.measure(l, kBadgeStyle)));
    const float lead = badge_lead(tone);
    const float w = std::min(maxWidth, lead + textW + 10), h = badge_height(text, maxWidth, tone);
    app.canvas.fill({x, y - 1, w, h}, col(bg[tone]), t::kRadiusControl);
    glyph(tone, x + 8, y + 4, col(fg[tone]));  // level with the first line
    for (size_t i = 0; i < lines.size(); ++i)
        app.canvas.text(lines[i], kBadgeStyle, {x + lead, y - 1 + kBadgeStyle.lineHeight * i, w - lead - 9, 22},
                        col(fg[tone]));
    return h;
}

}  // namespace simqvfr::launcher::ui::win
