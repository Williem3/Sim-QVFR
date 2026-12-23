// The Overview tab (docs/ui/OVERHAUL_PLAN.md §2), where the launcher opens: the selected game's panel (its profile, what
// the picture is, the last session and its chart) beside summary cards grouped by section, each saying its settings in
// plain words and opening its card on the other tabs; the Ko-fi line closes the panel.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#include <windows.h>

#include "../report.h"
#include "../session_history.h"
#include "../settings.h"
#include "../../games/game.h"
#include "../../input/hotkeys.h"
#include "../../profile/profiles.h"
#include "window_state.h"
#include "controls.h"
#include "form.h"

namespace simqvfr::launcher::ui::win {

namespace {

// The game's name on its yellow header, and the profile's segments (four in the panel's width).
constexpr t::TypeStyle kGameTitle = {30.0f, 32.0f, 900, false, t::Family::Jost, true, 0.0f};
constexpr t::TypeStyle kSegment = {12.0f, 16.0f, 600, false, t::Family::Inter, false, 0.0f};
// The segments' names a size down, for a language whose names don't fit at kSegment (before any is cut).
constexpr t::TypeStyle kSegmentSmall = {10.5f, 14.0f, 600, false, t::Family::Inter, false, 0.0f};

constexpr float kPanelW = 340, kPad = 20, kGap = 16, kTileMinW = 200, kTilePad = 16, kChartH = 96;
constexpr int kChartBars = 5;

// Chevrons (10 x 12): right on what opens a card, down on what opens a menu.
constexpr const char* kChevronRight = "M4 2.5L7.5 6L4 9.5";
constexpr const char* kChevronDown = "M1.5 4.5L5 8l3.5-3.5";
constexpr float kChevronW = 14;  // a chevron and its gap

std::wstring percent_of(int v) { return std::to_wstring(v) + L"%"; }

// A summary line drawn so it breaks between its parts, never inside one that fits a line, and with no "·" left at the
// start of a line (part_lines, shell.cpp). Drawn only: what is read keeps the line as it is.
std::wstring whole_parts(const std::wstring& line, const t::TypeStyle& style, float width) {
    return part_lines(line, style, width);
}

std::wstring fixed(const wchar_t* format, double v) {
    wchar_t buf[48];
    std::swprintf(buf, std::size(buf), format, v);
    return buf;
}

// "22° left" (positive: `plus`; both English with {degrees}, marked I18N where they are written).
std::wstring degrees_to(int v, const wchar_t* plus, const wchar_t* minus) {
    if (v == 0)
        return tr(L"centred");
    return trf(v > 0 ? plus : minus, {{L"degrees", std::to_wstring(std::abs(v))}});
}

// The selected game's sessions in the history, newest first.
std::vector<const SessionRecord*> game_sessions() {
    const std::wstring id = games::wide_id(games::launcher_game());
    std::vector<const SessionRecord*> out;
    for (const SessionRecord& r : app.sessions)
        if (r.game == id)
            out.push_back(&r);
    return out;
}

// The headset's refresh rate, the frame rate a session aims for (runtime.ini's last session; 0: not known).
double target_hz() { return app.runtime.session.refreshHz > 0 ? app.runtime.session.refreshHz : 0; }

// ---- The game's panel ----------------------------------------------------------------------------

// The profile: the three presets of this foveated mode as segments across the whole row, and Custom as a button of its
// own that opens the profile menu (saved profiles and more), at the right end of the "Profile" label's row above them, so
// the three that apply at once read apart from the one that opens a list, and the presets keep one row in every language
// (Custom beside them left too little room for their names in English, German and Russian, and fell onto a row of its
// own). Custom in use: its button in the chosen segment's ink. Too narrow for the names (a longer language), the presets
// are a size down, then each gets its share by its name's width and the name is cut ("…"). Still one control for the
// keyboard and a screen reader (kOverviewProfile, Custom its option 3).
constexpr float kProfileLabelH = 28;  // the label's row: Custom's button (28 high) at its right end
struct ProfileLayout {
    Rect label, track, custom;
    float h = 0;
};
ProfileLayout profile_layout(float x, float y, float w, const std::vector<std::wstring>& items) {
    // Custom's button: its name and chevron, as wide as they need (and no more than half the row, the label's room).
    const float customW = std::min(std::floor(w / 2), std::ceil(app.canvas.measure(items.back(), kSegment)) + 24 + kChevronW);
    const float trackY = y + kProfileLabelH + 6;
    return {{x, y, w - customW - 8, kProfileLabelH}, {x, trackY, w, 34}, {x + w - customW, y, customW, kProfileLabelH},
            kProfileLabelH + 6 + 34};
}

// The label's row and the presets' under it.
float profile_height(float w) {
    std::vector<std::wstring> items;
    choice_items(kOverviewProfile, items);
    return items.empty() ? t::kFootnote.lineHeight + 8 + 34 : profile_layout(0, 0, w, items).h;
}

// The "Profile" label, Custom at the end of its row, the presets under them, in r (profile_height high).
void profile_segments(const Rect& r) {
    Canvas& cv = app.canvas;
    std::vector<std::wstring> items;
    const int selected = choice_items(kOverviewProfile, items);
    if (items.empty()) {
        cv.text(tr(L"Profile"), t::kFootnote, {r.x, r.y, r.w, t::kFootnote.lineHeight}, col(app.c->label_muted));
        return;
    }
    const size_t presets = items.size() - 1;
    const std::wstring& customName = items.back();
    const ProfileLayout layout = profile_layout(r.x, r.y, r.w, items);
    const Rect track = layout.track, custom = layout.custom;
    cv.text(fit(tr(L"Profile"), t::kFootnote, layout.label.w), t::kFootnote, layout.label, col(app.c->label_muted));
    cv.fill(track, col(app.c->segment_track), t::kRadiusControl);
    const float room = track.w - 4 - 2 * (presets - 1);
    const auto measure_all = [&](const t::TypeStyle& style, std::vector<float>& widths) {
        float total = 0;
        widths.clear();
        for (size_t i = 0; i < presets; ++i) {
            widths.push_back(std::ceil(cv.measure(items[i], style)) + 12);  // 6 each side
            total += widths.back();
        }
        return total;
    };
    std::vector<float> widths;
    float natural = measure_all(kSegment, widths);
    t::TypeStyle style = kSegment;
    if (natural > room) {
        style = kSegmentSmall;
        natural = measure_all(style, widths);
    }
    const auto hit = [&](const Rect& rect, size_t i, const std::wstring& shown) {
        app.hits.push_back({kOverviewProfile, rect, static_cast<int>(i),
                            i == presets          ? std::wstring(tr(L"Saved profiles and more: the profile menu"))
                            : shown != items[i]   ? items[i]
                                                  : std::wstring(),
                            trf(L"Profile: {name}", {{L"name", items[i]}}), static_cast<int>(i) == selected ? 1 : 0});
    };
    const float extra = std::max(0.0f, (room - natural) / presets);
    float x = track.x + 2;
    for (size_t i = 0; i < presets; ++i) {
        const float iw = natural > room ? room * widths[i] / natural : widths[i] + extra;
        const Rect item{x, track.y + 2, iw, track.h - 4};
        const bool on = static_cast<int>(i) == selected;
        if (on)
            cv.fill(item, col(app.c->segment_selected), t::kRadiusControl - 2);
        else if (pointer_in(item))
            cv.fill(item, col(app.c->control_hover), t::kRadiusControl - 2);
        const std::wstring shown = fit(items[i], style, item.w - 8);
        cv.text(shown, style, item, col(on ? app.c->on_segment : app.c->label), Align::Center);
        if (on && focused(kOverviewProfile))
            focus_ring(item, t::kRadiusControl - 2);
        hit(item, i, shown);
        x = item.right() + 2;
    }
    {  // Custom: a button with the menu's chevron; hovered while the profile menu shows under it
        const bool on = static_cast<int>(presets) == selected;
        const bool open = app.popup.open && app.popup.owner == kProfileMenu && app.popup.opener == kOverviewProfile;
        cv.fill(custom, col(on ? app.c->segment_selected : open || pointer_in(custom) ? app.c->control_hover : app.c->control_bg),
                t::kRadiusControl);
        if (!on)
            cv.stroke(custom, col(app.c->control_border), 1, t::kRadiusControl);
        const t::TypeStyle cs = cv.measure(customName, kSegment) <= custom.w - 20 - kChevronW ? kSegment : kSegmentSmall;
        const std::wstring shown = fit(customName, cs, custom.w - 20 - kChevronW);
        const Color fg = col(on ? app.c->on_segment : app.c->label);
        const float tw = std::ceil(cv.measure(shown, cs)), tx = custom.x + (custom.w - tw - kChevronW) / 2;
        cv.text(shown, cs, {tx, custom.y, tw + 2, custom.h}, fg);
        cv.path(kChevronDown, {tx + tw + 4, custom.y + (custom.h - 12) / 2, 10, 12}, 10, fg, 1.5f);
        if (on && focused(kOverviewProfile))
            focus_ring(custom, t::kRadiusControl);
        hit(custom, presets, shown);
    }
}

// What the picture is, in words (read for the cells): "Eye tracked. Periphery 40%, focus density 100%."
std::wstring picture_summary() {
    return std::wstring(app.s.eyeTracking ? tr(L"Eye tracked") : tr(L"Fixed")) + L". " +
           trf(L"Periphery {periphery}, focus density {density}",
               {{L"periphery", percent_of(app.s.outer)}, {L"density", percent_of(app.s.inner)}}) +
           L".";
}

// What the picture is, drawn as three label-over-value cells (Foveation, Periphery, Focus density) across r's width; a
// label wraps where a language needs it. Returns their height. Read as picture_summary().
float picture_cells(const Rect& r, bool draw) {
    Canvas& cv = app.canvas;
    const std::wstring labels[3] = {tr(L"Foveation"), tr(L"Periphery"), tr(L"Focus density")};
    const std::wstring values[3] = {app.s.eyeTracking ? tr(L"Eye tracked") : tr(L"Fixed"), percent_of(app.s.outer),
                                    percent_of(app.s.inner)};
    constexpr float kCellGap = 12;
    const float cw = std::floor((r.w - 2 * kCellGap) / 3);
    float labelH = 0, valueH = 0;
    for (int i = 0; i < 3; ++i) {
        labelH = std::max(labelH, cv.measure_height(labels[i], t::kFootnote, cw));
        valueH = std::max(valueH, cv.measure_height(values[i], t::kCallout, cw));
    }
    if (draw)
        for (int i = 0; i < 3; ++i) {
            const float cx = r.x + i * (cw + kCellGap);
            cv.text(labels[i], t::kFootnote, {cx, r.y, cw + 2, labelH + 2}, col(app.c->label_muted), Align::Leading,
                    false, true);
            cv.text(values[i], t::kCallout, {cx, r.y + labelH + 2, cw + 2, valueH + 2}, col(app.c->label),
                    Align::Leading, false, true);
        }
    return labelH + 2 + valueH;
}

// A saved profile in use, under the summary ("Profile: Night race, changed since"); empty for a preset or none.
std::wstring saved_profile_line() {
    if (app.profileCurrent.empty() || is_preset_name(app.profileCurrent))
        return L"";
    return app.profileMatches ? trf(L"Profile: {name}", {{L"name", app.profileCurrent}})
                              : trf(L"Profile: {name}, changed since", {{L"name", app.profileCurrent}});
}

// The last few sessions' frame rates as bars, oldest left, the newest in blue, the target as a dashed red line; a tip
// says the same in words.
void session_chart(const Rect& r, const std::vector<const SessionRecord*>& sessions, double target) {
    Canvas& cv = app.canvas;
    const size_t n = std::min<size_t>(sessions.size(), kChartBars);
    double top = target * 1.15;
    for (size_t i = 0; i < n; ++i)
        top = std::max(top, sessions[i]->fps * 1.08);
    if (top <= 0)
        top = 1;
    const float gap = 8, bw = (r.w - gap * (kChartBars - 1)) / kChartBars, base = r.bottom() - 2;
    std::wstring values;  // the frame rates, oldest first
    for (size_t k = 0; k < n; ++k) {
        const SessionRecord& s = *sessions[n - 1 - k];
        const size_t slot = kChartBars - n + k;
        const float bh = std::max(2.0f, static_cast<float>(std::max(0.0, s.fps) / top) * (r.h - 4));
        cv.fill({r.x + slot * (bw + gap), base - bh, bw, bh}, col(k + 1 == n ? app.c->blue : app.c->field_border));
        values += (k ? L", " : L"") + fixed(L"%.1f", s.fps);
    }
    const std::wstring count = std::to_wstring(n);
    std::wstring tip = trn(static_cast<long long>(n), L"The last {count} session: {values} fps",
                           L"The last {count} sessions, oldest first: {values} fps",
                           {{L"count", count}, {L"values", values}});
    if (target > 0) {
        tip += trf(L"; the target is {fps} fps.", {{L"fps", fixed(L"%.0f", target)}});
        const float ty = base - static_cast<float>(target / top) * (r.h - 4);
        for (float dx = 0; dx < r.w; dx += 10)
            cv.line(r.x + dx, ty, r.x + std::min(r.w, dx + 6), ty, col(app.c->red), 2);
    }
    cv.fill({r.x, base, r.w, 2}, col(app.c->label));
    app.hits.push_back({kNone, r, -1, tip, tip});
}

// Ko-fi, at the panel's foot: one quiet line and a secondary button whose heart is the only red there. Returns its
// height.
float kofi_block(float x, float y, float w, bool draw) {
    Canvas& cv = app.canvas;
    const std::wstring line = tr(L"Made by one sim racer, in spare time.");
    const std::wstring label = tr(L"Support on Ko-fi");
    const float lh = cv.measure_height(line, t::kCallout, w);
    if (draw) {
        cv.text(line, t::kCallout, {x, y, w, lh + 2}, col(app.c->label_secondary), Align::Leading, false, true);
        reader_text({x, y, w, lh}, line);
        const float bw = std::min(w, button_width(label) + 16 + 8);
        button(kKofiTile, {x, y + lh + 10, bw, t::kControlHeight}, label, Btn::Support, kIconHeart);
        // As the tile it replaces read: where it goes, and its name.
        app.hits.back().tip = tr(L"Support Sim-QVFR on Ko-fi (opens ko-fi.com)");
        app.hits.back().name = tr(L"Support Sim-QVFR on Ko-fi");
    }
    return lh + 10 + t::kControlHeight;
}

// The panel: the yellow header with the game's name, the profile and the summary, then the last session (its numbers
// and the chart), or what fills it in.
float game_panel(float x, float y, float w, bool draw) {
    Canvas& cv = app.canvas;
    if (draw) {  // its card first, as high as its content
        const float h = game_panel(x, y, w, false);
        cv.fill({x, y, w, h}, col(app.c->surface), t::kRadiusGroup);
        if (app.dark)
            cv.stroke({x, y, w, h}, col(app.c->line), 1, t::kRadiusGroup);
    }
    const games::GameInfo& game = games::launcher_game();
    const float inner = w - 2 * kPad;
    if (!game_available(game)) {  // a nightly with no game mod installed: no game to show, only the way to choose them
        const std::wstring title = tr(L"No game yet");
        const std::wstring text = tr(L"Sim-QVFR adds each game as a mod of its own. Choose the games you play: they come "
                                     L"into the rail, ready to launch.");
        const std::wstring choose = tr(L"Choose games");
        const float titleH = cv.measure_height(title, kGameTitle, inner);
        const float textH = cv.measure_height(text, t::kCallout, inner);
        const float kofiY = y + kPad + titleH + 10 + textH + 16 + t::kControlHeight + 24;
        const float h = kofiY + kofi_block(x + kPad, kofiY, inner, false) + kPad - y;
        if (draw) {
            cv.text(title, kGameTitle, {x + kPad, y + kPad, inner, titleH + 2}, col(app.c->label), Align::Leading, false, true);
            reader_text({x + kPad, y + kPad, inner, titleH}, title, 1);
            const float ty = y + kPad + titleH + 10;
            cv.text(text, t::kCallout, {x + kPad, ty, inner, textH + 2}, col(app.c->label_secondary), Align::Leading, false, true);
            reader_text({x + kPad, ty, inner, textH}, text);
            button(kLaunch, {x + kPad, ty + textH + 16, button_width(choose) + 24, t::kControlHeight}, choose, Btn::Primary,
                   kIconPlus);
            kofi_block(x + kPad, kofiY, inner, true);  // after the heading and its text: read in that order
        }
        return h;
    }
    // The header.
    const std::wstring name = game.name;
    const float nameH = cv.measure_height(name, kGameTitle, inner);
    // No eyebrow and no ornament: the rail already marks the selected game.
    const float headH = kPad + nameH + kPad;
    if (draw) {
        const Rect head{x, y, w, headH};
        cv.fill(head, col(app.c->yellow), t::kRadiusGroup);
        cv.fill({x, y + headH - t::kRadiusGroup, w, t::kRadiusGroup}, col(app.c->yellow));  // square at the bottom
        cv.text(name, kGameTitle, {x + kPad, y + kPad, inner, nameH + 2}, col(app.c->ink), Align::Leading, false, true);
        reader_text(head, trf(L"Selected game: {game}", {{L"game", name}}), 1);
    }
    float by = y + headH + kPad;
    // The profile (its label and Custom on a row, the presets under them) and what the picture is.
    const float profileH = profile_height(inner);
    if (draw)
        profile_segments({x + kPad, by, inner, profileH});
    by += profileH + 4;
    // The presets' trade-off, in words (on two lines where a language needs them).
    const std::wstring tradeOff = tr(L"Performance: more frames. Quality: sharper.");
    const float th = std::max(16.0f, cv.measure_height(tradeOff, t::kSubheadline, inner));
    if (draw)
        cv.text(tradeOff, t::kSubheadline, {x + kPad, by, inner, th + 2}, col(app.c->label_muted), Align::Leading, false, true);
    by += th + 10;
    const std::wstring summary = picture_summary(), saved = saved_profile_line();
    const float sh = picture_cells({x + kPad, by, inner, 0}, false);
    if (draw) {
        reader_text({x + kPad, by, inner, sh}, summary);
        picture_cells({x + kPad, by, inner, sh}, true);
    }
    by += sh;
    if (!saved.empty()) {
        const float ph = cv.measure_height(saved, t::kCallout, inner);
        if (draw) {
            reader_text({x + kPad, by + 2, inner, ph}, saved);
            cv.text(saved, t::kCallout, {x + kPad, by + 2, inner, ph + 2}, col(app.c->label_secondary), Align::Leading, false, true);
        }
        by += 2 + ph;
    }
    by += 10;
    {  // racing online: the same sentence as the Game tab's card, which it opens
        int tone = 3;
        const std::wstring online = online_status(tone);
        tone = 1;  // offline only or at your own risk: both a caution here, not a neutral dot
        if (draw) {
            // It opens a card, so it reads as a control: an outline round the badge and a chevron, always.
            const float bw = std::min(inner - kChevronW - 4, badge_width(online, tone));
            const int index = static_cast<int>(app.overviewTargets.size());
            // Its card, by its title as drawn.
            app.overviewTargets.push_back({tr(L"Online racing"), tr(L"Online racing"), Pane::Game});
            const Rect r{x + kPad, by - 1, bw + kChevronW + 4, 24};
            const bool over = pointer_in(r);
            if (over)
                cv.fill(r, col(app.c->control_hover), t::kRadiusControl);
            badge(x + kPad, by + 1, tone, online, bw);
            cv.stroke(r.inset(0.5f, 0.5f), col(over ? app.c->label_secondary : app.c->control_border), 1,
                      t::kRadiusControl);
            cv.path(kChevronRight, {x + kPad + bw + 3, by + 5, 10, 12}, 10, col(app.c->label_secondary), 1.5f);
            if (focused(kOverviewCard) && app.focusOption == index)
                focus_ring(r, t::kRadiusControl);
            app.hits.push_back({kOverviewCard, r, index, tr(L"Online racing: open its card"),
                                trf(L"Online racing: {status}", {{L"status", online}})});
        }
        by += 24;
    }
    by += 14;
    if (draw)
        cv.fill({x + kPad, by, inner, 2}, col(app.c->label));
    by += 2 + 16;
    // The last session.
    const std::vector<const SessionRecord*> sessions = game_sessions();
    if (draw) {
        cv.text(tr(L"Last session"), t::kFootnote, {x + kPad, by + 1, inner, t::kFootnote.lineHeight}, col(app.c->label_muted));  // as Profile
        // When, and how long it covers: the stint since the last settings change, the headset menu's moments left out.
        const std::wstring when = sessions.empty() ? L"" : session_when(*sessions.front(), false);
        reader_text({x + kPad, by, inner, 18},
                    sessions.empty() ? std::wstring(tr(L"Last session"))
                                     : trf(L"Last session, {when}", {{L"when", when}}),
                    3);
        if (!sessions.empty())
            cv.text(when, t::kCallout, {x + kPad, by, inner, 18}, col(app.c->label_secondary), Align::Trailing);
    }
    by += 18 + 10;
    if (sessions.empty()) {
        const std::wstring empty =
            games::launcher_game().externalStart
                ? trf(L"No sessions yet. Start {game} from Content Manager and this fills in while you drive.",
                      {{L"game", game_name()}})
                : trf(L"No sessions yet. Launch {game} from here and this fills in while you drive.", {{L"game", game_name()}});
        const float eh = cv.measure_height(empty, t::kCallout, inner);
        if (draw) {
            reader_text({x + kPad, by, inner, eh}, empty);
            cv.text(empty, t::kCallout, {x + kPad, by, inner, eh + 2}, col(app.c->label_secondary), Align::Leading, false, true);
        }
        by += eh;
    } else {
        const SessionRecord& last = *sessions.front();
        const double target = target_hz();
        const Readouts ro = readouts(last.settings, app.runtime);
        const bool saving = !last.baseline && app.runtime.known();
        struct Figure {
            std::wstring value, label;
            uint32_t color;
        };
        const Figure figures[3] = {
            {fixed(L"%.1f", last.fps),
             target > 0 ? trf(L"fps, target {fps}", {{L"fps", fixed(L"%.0f", target)}}) : L"fps", app.c->label},
            {last.frameP90 > 0 ? fixed(L"%.1f", last.frameP90) : L"—", tr(L"ms, slow frames"), app.c->label},
            {saving ? percent_of(static_cast<int>(std::lround(ro.saved * 100))) : L"—",
             last.baseline ? tr(L"pixels saved (QVFR was off)") : tr(L"pixels saved"), app.c->blue_text},
        };
        // Each column as wide as its number or its words on one line, the room left shared out as equal gaps; where
        // that leaves less than kStatGap between them (a longer language: captions running into each other), kStatGap
        // apart, each column sized to its caption: the fewest lines for the longest caption (then for the others), the
        // room left shared out, so a short caption doesn't keep a third that a long one needs.
        float colX[3], colW[3], natural = 0;
        for (int i = 0; i < 3; ++i) {
            colW[i] = std::ceil(std::max(cv.measure(figures[i].value, t::kBigNumber), cv.measure(figures[i].label, t::kCallout))) + 2;
            natural += colW[i];
        }
        constexpr float kStatGap = 20;
        const float gap = (inner - natural) / 2;
        if (gap < kStatGap) {
            const float room = inner - 2 * kStatGap;
            // The narrowest width that shows column i's caption on `lines` lines (at least its number's width).
            const auto width_for = [&](int i, int lines) {
                const float least = std::ceil(cv.measure(figures[i].value, t::kBigNumber)) + 2;
                float lo = least, hi = std::max(least, colW[i]);
                if (cv.measure_height(figures[i].label, t::kCallout, lo) <= lines * t::kCallout.lineHeight + 0.5f)
                    return lo;
                for (int k = 0; k < 12; ++k) {
                    const float mid = (lo + hi) / 2;
                    (cv.measure_height(figures[i].label, t::kCallout, mid) <= lines * t::kCallout.lineHeight + 0.5f ? hi : lo) = mid;
                }
                return std::ceil(hi);
            };
            bool placed = false;
            for (int most = 1; most <= 4 && !placed; ++most) {  // the fewest lines the tallest caption can take
                float need[3], used = 0;
                for (int i = 0; i < 3; ++i) {  // each caption at most `most` lines; the room left then shared out
                    need[i] = width_for(i, most);
                    used += need[i];
                }
                if (used <= room) {
                    for (int i = 0; i < 3; ++i)
                        colW[i] = need[i] + (room - used) / 3;
                    placed = true;
                }
            }
            if (!placed)
                for (float& c : colW)
                    c = room / 3;
        }
        for (int i = 0; i < 3; ++i)
            colX[i] = i == 0 ? 0 : colX[i - 1] + colW[i - 1] + (gap < kStatGap ? kStatGap : gap);
        float labelH = 0;
        for (int i = 0; i < 3; ++i)
            labelH = std::max(labelH, cv.measure_height(figures[i].label, t::kCallout, colW[i]));
        if (draw) {
            reader_text({x + kPad, by, inner, t::kBigNumber.lineHeight + 2 + labelH},
                        figures[0].value + L" " + figures[0].label + L"; " + figures[1].value + L" " + figures[1].label + L"; " +
                            figures[2].value + L" " + figures[2].label);
        }
        if (draw)
            for (int i = 0; i < 3; ++i) {
                const float fx = x + kPad + colX[i];
                cv.text(figures[i].value, t::kBigNumber, {fx, by, colW[i] + 2, t::kBigNumber.lineHeight}, col(figures[i].color));
                cv.text(figures[i].label, t::kCallout, {fx, by + t::kBigNumber.lineHeight + 2, colW[i] + 2, labelH + 2},
                        col(app.c->label_secondary), Align::Leading, false, true);
            }
        by += t::kBigNumber.lineHeight + 2 + labelH + 16;
        if (draw)
            session_chart({x + kPad, by, inner, kChartH}, sessions, target);
        by += kChartH + 8;
        if (draw) {
            const size_t n = std::min<size_t>(sessions.size(), kChartBars);
            cv.text(n == 1 ? std::wstring(tr(L"Last session"))
                           : trn(static_cast<long long>(n), L"Last {count} session", L"Last {count} sessions",
                                 {{L"count", std::to_wstring(n)}}),
                    t::kSubheadline,
                    {x + kPad, by, inner, 16}, col(app.c->label_secondary));
            if (target > 0)
                cv.text(trf(L"Dashed line: {fps} fps target", {{L"fps", fixed(L"%.0f", target)}}), t::kSubheadline,
                        {x + kPad, by, inner, 16},
                        col(app.c->label_secondary), Align::Trailing);
        }
        by += 16;
        // What it means: the first likely cause (Get help's), or that it ran at the headset's rate. For the last session
        // only (the causes read it).
        if (sessions.front()->id == session_id(app.runtime.session.log)) {
            const std::vector<Cause> causes = likely_causes(app.s, app.runtime);
            std::wstring head, line;
            if (!causes.empty()) {
                head = causes.front().shownTitle;
                line = causes.front().shownFix;
            } else if (target > 0 && last.fps >= target * 0.97) {
                head = trf(L"Smooth: at your headset’s {fps} fps.", {{L"fps", fixed(L"%.0f", target)}});
            }
            if (!head.empty()) {
                const float hh = cv.measure_height(head, t::kBodyStrong, inner);
                const float lh = line.empty() ? 0 : cv.measure_height(line, t::kCallout, inner);
                if (draw) {
                    reader_text({x + kPad, by + 12, inner, hh + lh + 2}, head + (line.empty() ? L"" : L" " + line));
                    cv.text(head, t::kBodyStrong, {x + kPad, by + 12, inner, hh + 2}, col(app.c->label), Align::Leading, false, true);
                    if (lh > 0)
                        cv.text(line, t::kCallout, {x + kPad, by + 14 + hh, inner, lh + 2}, col(app.c->label_secondary),
                                Align::Leading, false, true);
                }
                by += 12 + hh + (lh > 0 ? 2 + lh : 0);
            }
        }
    }
    by += 24;
    by += kofi_block(x + kPad, by, inner, draw);
    return by + kPad - y;
}

// ---- The summary cards -----------------------------------------------------------------------------

// A summary card: its title, a line or two in plain words, a chip, and the card it opens (its title, its page; in
// English, marked I18N, shown through tr() as the card's title is drawn).
struct Tile {
    std::wstring title, line1, line2, chip;
    int tone = 3;  // badge's tones: 0 good, 1 warning, 2 problem, 3 neutral
    std::wstring opens;
    Pane pane = Pane::Picture;
};

std::vector<Tile> picture_tiles() {
    std::vector<Tile> out;
    const Readouts ro = readouts(app.s, app.runtime);
    const bool known = app.runtime.known();
    out.push_back({tr(L"Resolution"),
                   trf(L"Periphery {periphery}, focus density {density}",
                       {{L"periphery", percent_of(app.s.outer)}, {L"density", percent_of(app.s.inner)}}),
                   known ? trf(L"{size} periphery", {{L"size", px(ro.outer)}})
                         : std::wstring(tr(L"Pixel sizes after the first launch")),
                   L"", 3, I18N(L"Resolution")});
    const std::wstring focusSize = std::to_wstring(app.s.width) + L" × " + std::to_wstring(app.s.height) + L"%";
    Tile fov{tr(L"Foveation"),
             std::wstring(app.s.eyeTracking ? tr(L"Follows your eyes") : tr(L"Fixed in the middle")) + L", " +
                 trf(L"focus {size}", {{L"size", focusSize}}),
             L"", app.s.outline ? tr(L"Outline on") : tr(L"Outline off"), 3, I18N(L"Foveation")};
    if (eye_warning()) {
        fov.chip = tr(L"No eye tracking at the last launch");
        fov.tone = 1;
    }
    out.push_back(fov);
    const bool crop = game_has(&games::GameFeatures::fovCrop), helmet = game_has(&games::GameFeatures::helmet);
    if (crop || helmet) {
        // One sentence where the game has both (commas within a fact).
        static const wchar_t* const kBoth[2][2] = {{I18N(L"Crop off, helmet off"), I18N(L"Crop off, helmet on")},
                                                   {I18N(L"Crop on, helmet off"), I18N(L"Crop on, helmet on")}};
        const std::wstring line = crop && helmet ? std::wstring(tr(kBoth[app.s.crop ? 1 : 0][app.s.helmet.on ? 1 : 0]))
                                  : crop         ? std::wstring(app.s.crop ? tr(L"Crop on") : tr(L"Crop off"))
                                                 : std::wstring(app.s.helmet.on ? tr(L"Helmet on") : tr(L"Helmet off"));
        out.push_back({tr(L"View & helmet"), line, crop && app.s.crop ? tr(L"Edges cropped") : tr(L"Whole view rendered"),
                       L"", 3, I18N(L"View & helmet")});
    }
    const bool ownDlss = game_has(&games::GameFeatures::sideLoadedDlss), multiView = multi_view_game();
    if (ownDlss || multiView) {
        std::wstring line;
        // A line each: the focus view's way and the upscaler are separate facts.
        const auto add = [&line](const std::wstring& part) { line += (line.empty() ? L"" : L"\n") + part; };
        if (multiView)
            add(trf(L"Focus view by {way}", {{L"way", multi_view_way()}}));
        if (ownDlss)
            add(own_upscaler_available() && app.s.dlss.on ? trf(L"{upscaler} on", {{L"upscaler", upscaler_name()}})
                                                          : trf(L"{upscaler} off", {{L"upscaler", upscaler_name()}}));
        if (line.empty())
            line = tr(L"Sim-QVFR draws the views");
        // It opens the DLSS card where the game has one (its switch is there), else Rendering.
        out.push_back({tr(L"Rendering"), line, L"", L"", 3,
                       ownDlss ? (fsr_pc() ? I18N(L"FSR (experimental)") : I18N(L"DLSS")) : I18N(L"Rendering")});
    }
    for (Tile& tile : out)
        tile.pane = Pane::Picture;
    return out;
}

// The menu's keys in a few words: "Ctrl+Alt+arrows" when the four directions share their modifiers.
std::wstring menu_keys() {
    const Hotkeys& hk = app.s.hotkeys;
    const auto text = [&hk](HotkeyAction a) { return key_text(hk[static_cast<int>(a)].key); };
    const auto prefix = [](const std::wstring& s, const std::wstring& name) {
        return s.size() > name.size() && s.compare(s.size() - name.size(), name.size(), name) == 0 ? s.substr(0, s.size() - name.size())
                                                                                                  : std::wstring(L"?");
    };
    const std::wstring up = text(HotkeyAction::MenuUp), p = prefix(up, L"Up");
    if (p != L"?" && p == prefix(text(HotkeyAction::MenuDown), L"Down") && p == prefix(text(HotkeyAction::MenuLeft), L"Left") &&
        p == prefix(text(HotkeyAction::MenuRight), L"Right"))
        return trf(L"{modifiers}arrows", {{L"modifiers", p}});
    return up.empty() ? std::wstring(tr(L"No menu keys")) : up + L", " + text(HotkeyAction::MenuDown) + L"…";
}

std::vector<Tile> headset_tiles() {
    std::vector<Tile> out;
    out.push_back({tr(L"Headset menu"),
                   trf(L"Menu {yaw}, {pitch}",
                       {{L"yaw", degrees_to(app.s.menuYaw, I18N(L"{degrees}° right"), I18N(L"{degrees}° left"))},
                        {L"pitch", degrees_to(app.s.menuPitch, I18N(L"{degrees}° up"), I18N(L"{degrees}° down"))}}),
                   trf(L"{degrees}° wide", {{L"degrees", std::to_wstring(app.s.menuWidth)}}),
                   app.s.osd.enabled ? tr(L"Overlay on") : tr(L"Overlay off"), 3, I18N(L"Headset menu"),
                   Pane::Headset});
    const std::wstring open = key_text(app.s.hotkeys[static_cast<int>(HotkeyAction::MenuToggle)].key);
    int pads = 0;
    bool clash = false;
    for (int a = 0; a < kHotkeyActions; ++a) {
        if (static_cast<HotkeyAction>(a) == HotkeyAction::Visor && !game_has(&games::GameFeatures::helmet))
            continue;  // the visor's key only where there is a helmet
        if (static_cast<HotkeyAction>(a) == HotkeyAction::ShowcaseStock && !game_has(&games::GameFeatures::showcase))
            continue;  // Stock / QVFR only where the game has the showcase
        pads += app.s.hotkeys[a].pad.set() ? 1 : 0;
        clash = clash || hotkey_clash(app.s.hotkeys, static_cast<HotkeyAction>(a), false) >= 0 ||
                hotkey_clash(app.s.hotkeys, static_cast<HotkeyAction>(a), true) >= 0;
    }
    // No key of its own opens the menu by default: a menu key's first press does.
    out.push_back({tr(L"Hotkeys"),
                   open.empty() ? menu_keys() : trf(L"{key} opens the menu", {{L"key", open}}) + L"\n" + menu_keys(),
                   pads == 0   ? std::wstring(tr(L"No wheel buttons set"))
                               : trn(pads, L"{count} wheel button set", L"{count} wheel buttons set",
                                     {{L"count", std::to_wstring(pads)}}),
                   clash ? tr(L"Clash") : L"", 1, I18N(L"Hotkeys"), Pane::Headset});
    return out;
}

std::vector<Tile> game_tiles() {
    std::vector<Tile> out;
    // Launch checks, first, only when something needs attention.
    size_t bad = 0, warn = 0;
    std::wstring first;
    for (const Check& c : app.checks)
        if (c.tone == CheckTone::Bad || c.tone == CheckTone::Warn) {
            bad += c.tone == CheckTone::Bad ? 1 : 0;
            warn += c.tone == CheckTone::Warn ? 1 : 0;
            if (first.empty())
                first = c.title;
        }
    if (bad + warn > 0)
        out.push_back({tr(L"Launch checks"), first, L"",
                       bad > 0 ? trn(bad, L"{count} problem", L"{count} problems",
                                     {{L"count", std::to_wstring(bad)}})
                               : trn(warn, L"{count} to check", L"{count} to check",
                                     {{L"count", std::to_wstring(warn)}}),
                       bad > 0 ? 2 : 1, I18N(L"Launch checks"), Pane::Game});
    const std::vector<const SessionRecord*> sessions = game_sessions();
    Tile diag{tr(L"Diagnostics"),
              sessions.empty()        ? std::wstring(tr(L"No sessions yet"))
                                      : trn(static_cast<long long>(sessions.size()), L"{count} session recorded",
                                            L"{count} sessions recorded",
                                            {{L"count", std::to_wstring(sessions.size())}}),
              !sessions.empty() && !sessions.front()->limited.empty()
                  ? trf(L"Limited by: {what}", {{L"what", limited_text(sessions.front()->limited)}})
                  : L"",
              L"", 1, I18N(L"Diagnostics"), Pane::Game};
    if (const double target = target_hz(); !sessions.empty() && target > 0 && sessions.front()->fps < target * 0.97)
        diag.chip = trf(L"Below {fps} fps", {{L"fps", fixed(L"%.0f", target)}});
    out.push_back(diag);
    std::size_t all = 0, count = 0;
    const games::GameInfo* const* list = games::all_games(all);
    for (std::size_t i = 0; i < all; ++i)
        count += game_available(*list[i]) ? 1 : 0;  // a nightly: the games whose mod is installed
    const games::GameInfo& game = games::launcher_game();
    out.push_back({tr(L"Games"),
                   trn(static_cast<long long>(count), L"{shown} of {count} game shown",
                       L"{shown} of {count} games shown",
                       {{L"shown", std::to_wstring(shown_game_count())}, {L"count", std::to_wstring(count)}}),
                   game.antiCheatStart ? (app.s.antiCheat ? tr(L"Anti-cheat on") : tr(L"Anti-cheat off")) : L"", L"", 3,
                   I18N(L"Games in the rail"), Pane::Game});
    int below = 0;
    for (const PlannedLayer& l : app.layerPlan.layers)
        below += l.on ? 1 : 0;
    const bool lastIsThisGame = !sessions.empty() && sessions.front()->id == session_id(app.runtime.session.log);
    out.push_back({tr(L"OpenXR layers"),
                   below == 0   ? std::wstring(tr(L"No other VR add-ons"))
                                : trn(below, L"{count} other VR add-on", L"{count} other VR add-ons",
                                      {{L"count", std::to_wstring(below)}}),
                   lastIsThisGame && app.runtime.session.layerMs >= 0
                       ? trf(L"{ms} ms per frame", {{L"ms", fixed(L"%.2f", app.runtime.session.layerMs)}})
                       : L"",
                   L"", 3, I18N(L"OpenXR layers"), Pane::Game});
    return out;
}

// A tile's title in its room before the chevron: on two lines where a longer language needs them (as a card's title
// wraps), cut ("…") only after the second; its hit reads it whole.
std::vector<std::wstring> tile_title_lines(const std::wstring& title, float w) {
    const float room = std::max(0.0f, w - 2 * kTilePad - kChevronW);
    std::vector<std::wstring> lines = break_lines(title, t::kTitle2, room);
    if (lines.size() > 2) {
        std::wstring rest = lines[1];
        for (size_t i = 2; i < lines.size(); ++i)
            rest += L" " + lines[i];
        lines.resize(2);
        lines[1] = fit(rest, t::kTitle2, room);
    }
    return lines;
}

float tile_height(const Tile& tile, float w) {
    Canvas& cv = app.canvas;
    const float inner = w - 2 * kTilePad;
    float h = kTilePad + t::kTitle2.lineHeight * tile_title_lines(tile.title, w).size() + 4;
    if (!tile.line1.empty())
        h += cv.measure_height(whole_parts(tile.line1, t::kCallout, inner), t::kCallout, inner);
    if (!tile.line2.empty())
        h += 2 + cv.measure_height(whole_parts(tile.line2, t::kSubheadline, inner), t::kSubheadline, inner);
    if (!tile.chip.empty())
        h += 8 + 22;
    return std::max(96.0f, h + kTilePad);
}

void draw_tile(const Tile& tile, const Rect& r) {
    Canvas& cv = app.canvas;
    const int index = static_cast<int>(app.overviewTargets.size());
    const std::wstring opens = tr(tile.opens);  // the card's title as it is drawn
    app.overviewTargets.push_back({opens, opens, tile.pane});
    cv.fill(r, col(app.c->surface), t::kRadiusGroup);
    const bool over = pointer_in(r);
    if (over || app.dark)  // under the pointer its edge; in dark, a quiet one at rest (the card and the page are close)
        cv.stroke(r, col(over ? app.c->control_border : app.c->line), 1, t::kRadiusGroup);
    const float inner = r.w - 2 * kTilePad;
    float y = r.y + kTilePad;
    // The title (two lines where it needs them), then a chevron at the end of its first line: the tile opens its card.
    const float titleW = std::max(0.0f, inner - kChevronW);
    const std::vector<std::wstring> titleLines = tile_title_lines(tile.title, r.w);
    for (const std::wstring& line : titleLines) {
        cv.text(line, t::kTitle2, {r.x + kTilePad, y, titleW, t::kTitle2.lineHeight}, col(app.c->label));
        y += t::kTitle2.lineHeight;
    }
    cv.path(kChevronRight, {r.right() - kTilePad - 10, r.y + kTilePad + (t::kTitle2.lineHeight - 12) / 2, 10, 12}, 10,
            col(over ? app.c->label : app.c->label_secondary), 1.5f);
    y += 4;
    if (!tile.line1.empty()) {
        const std::wstring line = whole_parts(tile.line1, t::kCallout, inner);
        const float lh = cv.measure_height(line, t::kCallout, inner);
        cv.text(line, t::kCallout, {r.x + kTilePad, y, inner, lh + 2}, col(app.c->label_secondary), Align::Leading, false, true);
        y += lh;
    }
    if (!tile.line2.empty()) {
        const std::wstring line = whole_parts(tile.line2, t::kSubheadline, inner);
        const float lh = cv.measure_height(line, t::kSubheadline, inner);
        cv.text(line, t::kSubheadline, {r.x + kTilePad, y + 2, inner, lh + 2}, col(app.c->label_secondary), Align::Leading,
                false, true);
        y += 2 + lh;
    }
    if (!tile.chip.empty())
        badge(r.x + kTilePad, y + 8 + 1, tile.tone, tile.chip, inner);
    if (focused(kOverviewCard) && app.focusOption == index)
        focus_ring(r, t::kRadiusGroup);
    // Read as a whole: its title, its lines and its chip.
    std::wstring spoken = tile.title;
    for (const std::wstring* part : {&tile.line1, &tile.line2, &tile.chip})
        if (!part->empty())
            spoken += L". " + *part;
    app.hits.push_back({kOverviewCard, r, index, L"", spoken});
}

// ---- Recent sessions ------------------------------------------------------------------------------

// The selected game's last sessions as a table under the card groups: when, the frame rate (with a bar against the best
// of them, amber below the headset's rate), the slow frames (90th percentile) and the pixels saved. Each row opens the
// Diagnostics card (its own Recent sessions). Narrow: the bars go first, then the times wrap. None yet: no table (the
// game's panel says so). Returns its height.
constexpr size_t kRecentSessions = 5;
constexpr float kRecentRowH = 40, kRecentNumberPad = 20, kRecentBarMin = 60, kRecentBarMax = 160, kRecentWhenMin = 150;

float recent_sessions(float x, float y, float w, bool draw) {
    Canvas& cv = app.canvas;
    const std::vector<const SessionRecord*> all = game_sessions();
    const size_t n = std::min(all.size(), kRecentSessions);
    if (n == 0)
        return -1;
    const double target = target_hz();
    const float inner = w - 2 * kTilePad;
    // Each row's words, from the history already in memory (readouts: a computation, no file read).
    struct Row {
        std::wstring when, fps, slow, saved;
        double rate = 0;
        bool below = false;
    };
    std::vector<Row> rows;
    double best = target;
    for (size_t k = 0; k < n; ++k) {
        const SessionRecord& r = *all[k];
        Row row;
        row.when = session_when(r, k == 0);
        row.fps = fixed(L"%.1f", r.fps);
        row.slow = r.frameP90 > 0 ? trf(L"{ms} ms", {{L"ms", fixed(L"%.1f", r.frameP90)}}) : std::wstring(L"—");
        const double saved = r.baseline ? 0 : readouts(r.settings, app.runtime).saved;
        row.saved = r.baseline ? std::wstring(tr(L"Without QVFR")) : percent_of(static_cast<int>(std::lround(saved * 100)));
        row.rate = r.fps;
        row.below = target > 0 && r.fps < target * 0.97;
        best = std::max(best, r.fps);
        rows.push_back(row);
    }
    const std::wstring heads[3] = {tr(L"Frame rate"), tr(L"Slow frames"), tr(L"Pixels saved")};
    // The number columns as wide as their head or widest value; the bar and the times share what is left.
    float numW[3] = {};
    for (int c = 0; c < 3; ++c) {
        numW[c] = cv.measure(heads[c], t::kFootnote);
        for (const Row& row : rows)
            numW[c] = std::max(numW[c], cv.measure(c == 0 ? row.fps : c == 1 ? row.slow : row.saved, t::kBodyStrong));
        numW[c] = std::ceil(std::min(numW[c], inner / 4)) + kRecentNumberPad;
    }
    const float numbers = numW[0] + numW[1] + numW[2];
    float bar = std::clamp(std::floor(inner * 0.12f), kRecentBarMin, kRecentBarMax);
    if (inner - numbers - bar - 12 < kRecentWhenMin)
        bar = 0;  // narrow: the bars go first
    const float barGap = bar > 0 ? 12.0f : 0.0f;
    const float whenW = std::max(80.0f, inner - numbers - bar - barGap);
    // Heads (wrapped where a language's is longer than its column), then the rows (taller where a time wraps).
    float headH = 0;
    for (int c = 0; c < 3; ++c)
        headH = std::max(headH, cv.measure_height(heads[c], t::kFootnote, numW[c] - 8));
    std::vector<float> rowH;
    float h = kTilePad + t::kTitle2.lineHeight + 8 + headH + 4;
    for (const Row& row : rows) {
        rowH.push_back(std::max(kRecentRowH, cv.measure_height(row.when, t::kCallout, whenW - 12) + 16));
        h += rowH.back();
    }
    h += kTilePad - 8;
    if (!draw)
        return h;
    cv.fill({x, y, w, h}, col(app.c->surface), t::kRadiusGroup);
    if (app.dark)
        cv.stroke({x, y, w, h}, col(app.c->line), 1, t::kRadiusGroup);
    const std::wstring title = tr(L"Recent sessions");
    cv.text(title, t::kTitle2, {x + kTilePad, y + kTilePad, inner, t::kTitle2.lineHeight}, col(app.c->label));
    reader_text({x + kTilePad, y + kTilePad, inner, t::kTitle2.lineHeight}, title, 3);
    const float left = x + kTilePad, fpsX = left + whenW, barX = fpsX + numW[0], slowX = barX + bar + barGap,
                savedX = slowX + numW[1];
    const float colX[3] = {fpsX, slowX, savedX};
    float ry = y + kTilePad + t::kTitle2.lineHeight + 8;
    for (int c = 0; c < 3; ++c)
        cv.text(heads[c], t::kFootnote, {colX[c], ry, numW[c] - 8 + (c == 0 ? bar + barGap : 0), headH + 2},
                col(app.c->label_muted), Align::Leading, false, true);
    ry += headH + 4;
    for (size_t k = 0; k < rows.size(); ++k) {
        const Row& row = rows[k];
        const Rect r{x + 4, ry, w - 8, rowH[k]};
        const int index = static_cast<int>(app.overviewTargets.size());
        const std::wstring opens = tr(L"Diagnostics");  // the card it opens, by its title as drawn
        app.overviewTargets.push_back({opens, opens, Pane::Game});
        if (pointer_in(r))
            cv.fill(r, col(app.c->control_hover), t::kRadiusControl);
        if (k > 0)
            cv.line(left, ry + 0.5f, left + inner, ry + 0.5f, col(app.c->line), 1);
        const float wh = cv.measure_height(row.when, t::kCallout, whenW - 12);
        cv.text(row.when, t::kCallout, {left, ry + (rowH[k] - wh) / 2, whenW - 12, wh + 2}, col(app.c->label_secondary),
                Align::Leading, false, true);
        cv.text(row.fps, t::kBodyStrong, {fpsX, ry, numW[0], rowH[k]}, col(app.c->label));
        if (bar > 0) {
            const float share = best > 0 ? static_cast<float>(row.rate / best) : 0;
            const float by = ry + rowH[k] / 2 - 4;
            cv.fill({barX, by, bar, 8}, col(app.c->segment_track), 4);
            cv.fill({barX, by, std::max(8.0f, bar * share), 8}, col(row.below ? app.c->warning : app.c->blue), 4);
        }
        cv.text(row.slow, t::kBodyStrong, {slowX, ry, numW[1], rowH[k]}, col(app.c->label));
        cv.text(row.saved, t::kBodyStrong, {savedX, ry, numW[2], rowH[k]}, col(app.c->blue_text));
        if (focused(kOverviewCard) && app.focusOption == index)
            focus_ring(r, t::kRadiusControl);
        const std::wstring spoken =
            trf(L"{when}: {fps} fps, slow frames {slow}, pixels saved {saved}",
                {{L"when", row.when}, {L"fps", row.fps}, {L"slow", row.slow}, {L"saved", row.saved}});
        app.hits.push_back({kOverviewCard, r, index, tr(L"Open Diagnostics"), spoken});
        ry += rowH[k];
    }
    return h;
}

// A group's header: its section's shape, its name and a rule in its colour to the right edge.
float group_header(Tab tab, float x, float y, float w, bool draw) {
    if (draw) {
        reader_text({x, y, w, 22}, tab_label(tab), 2);
        section_shape(tab, x + 6, y + 11, 12);
        const std::wstring label = tab_label(tab);
        const float lw = std::ceil(app.canvas.measure(label, t::kTabLabel));
        app.canvas.text(label, t::kTabLabel, {x + 20, y + 11 - t::kTabLabel.lineHeight / 2, lw + 4, t::kTabLabel.lineHeight}, col(app.c->label));
        app.canvas.fill({x + 20 + lw + 14, y + 10, std::max(0.0f, w - (20 + lw + 14)), 2}, col(section_color(tab)));
    }
    return 22;
}

// A group's cards in rows (4 across where they fit, 1 at the narrowest), each row as high as its tallest.
float tile_grid(const std::vector<Tile>& tiles, float x, float y, float w, bool draw) {
    const size_t n = tiles.size();
    const int cols = std::clamp(static_cast<int>((w + kGap) / (kTileMinW + kGap)), 1, 4);
    const float tw = std::floor((w - kGap * (cols - 1)) / cols);
    float h = 0;
    for (size_t row = 0; row * cols < n; ++row) {
        float rh = 0;
        for (size_t c = 0; c < static_cast<size_t>(cols) && row * cols + c < n; ++c) {
            const size_t i = row * cols + c;
            rh = std::max(rh, tile_height(tiles[i], tw));
        }
        if (draw)
            for (size_t c = 0; c < static_cast<size_t>(cols) && row * cols + c < n; ++c) {
                const size_t i = row * cols + c;
                draw_tile(tiles[i], {x + c * (tw + kGap), y + h, tw, rh});
            }
        h += rh + kGap;
    }
    return std::max(0.0f, h - kGap);
}

}  // namespace

// "2026-11-12 14:35" as "12 Nov, 14:35" (anything else as it is): the one way a session's time shows.
std::wstring short_time(const std::wstring& time) {
    static const wchar_t* const kMonths[] = {I18N(L"Jan"), I18N(L"Feb"), I18N(L"Mar"), I18N(L"Apr"),
                                             I18N(L"May"), I18N(L"Jun"), I18N(L"Jul"), I18N(L"Aug"),
                                             I18N(L"Sep"), I18N(L"Oct"), I18N(L"Nov"), I18N(L"Dec")};
    int y = 0, mo = 0, d = 0, h = 0, mi = 0;
    if (swscanf_s(time.c_str(), L"%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) != 5 || mo < 1 || mo > 12)
        return time;
    wchar_t clock[16];
    std::swprintf(clock, std::size(clock), L"%02d:%02d", h, mi);
    return trf(L"{day} {month}, {time}",
               {{L"day", std::to_wstring(d)}, {L"month", tr(kMonths[mo - 1])}, {L"time", clock}});
}



// A session's time, stint and length as one fact: "14 Dec, 16:21, stint 2, 9 min (last)", commas within the one fact.
std::wstring session_when(const SessionRecord& r, bool last) {
    std::wstring when = short_time(r.time);
    if (r.stint > 1)
        when += L", " + trf(L"stint {number}", {{L"number", std::to_wstring(r.stint)}});
    if (r.seconds >= 0) {
        const bool minutes = r.seconds >= 60;
        const std::wstring count = std::to_wstring(static_cast<int>(std::lround(minutes ? r.seconds / 60 : r.seconds)));
        when += L", " + trf(minutes ? I18N(L"{count} min") : I18N(L"{count} s"), {{L"count", count}});
    }
    return last ? trf(L"{when} (last)", {{L"when", when}}) : when;
}


// The profile segments' items (the presets of this foveated mode, then Custom) and the one chosen: a preset in use and
// still matching, else Custom.
int overview_profile(std::vector<std::wstring>& items) {
    const std::vector<Profile> presets = builtin_profiles(app.s.eyeTracking);
    int selected = -1;
    for (size_t i = 0; i < presets.size(); ++i) {
        items.push_back(tr(presets[i].name));  // shown only: a segment is chosen by its index
        if (app.profileMatches && _wcsicmp(presets[i].name.c_str(), app.profileCurrent.c_str()) == 0)
            selected = static_cast<int>(i);
    }
    items.push_back(tr(L"Custom"));
    return selected >= 0 ? selected : static_cast<int>(items.size()) - 1;
}

// A segment chosen: a preset is used (as Use in Manage profiles); Custom opens the profile menu under itself.
void choose_overview_profile(int option) {
    const std::vector<Profile> presets = builtin_profiles(app.s.eyeTracking);
    if (option >= 0 && option < static_cast<int>(presets.size())) {
        use_profile(presets[static_cast<size_t>(option)].name);
        InvalidateRect(app.hwnd, nullptr, FALSE);
    } else {
        open_profile_menu(kOverviewProfile);
    }
}

float overview_page(float x, float y, float w, bool draw) {
    if (draw)
        app.overviewTargets.clear();
    // The panel beside the cards; narrow, above them.
    const bool side = w >= kPanelW + 24 + kTileMinW * 2 + kGap;
    const float pw = side ? kPanelW : std::min(w, 520.0f);
    const float ph = game_panel(x, y, pw, draw);
    const float rx = side ? x + pw + 24 : x, rw = side ? w - pw - 24 : w;
    float ry = side ? y : y + ph + 24;
    if (app.sessions.empty()) {  // no race yet with Sim-QVFR: what to do, in one line
        const std::wstring hello =
            game_available(games::launcher_game())
                ? tr(L"You’re set. Pick your game on the left, then press Launch. Changes here save as you make them.")
                : tr(L"No games yet: press Choose games to pick the games you play, or add them in Settings > Mods.");
        const float th = app.canvas.measure_height(hello, t::kBody, rw - 2 * kTilePad - 8);
        const Rect r{rx, ry, rw, th + 2 * 12};
        if (draw) {
            app.canvas.fill(r, col(app.c->surface), t::kRadiusGroup);
            app.canvas.fill({r.x, r.y, 4, r.h}, col(app.c->blue), t::kRadiusGroup);
            app.canvas.text(hello, t::kBody, {r.x + kTilePad + 4, r.y + 12, rw - 2 * kTilePad - 8, th + 2}, col(app.c->label),
                            Align::Leading, false, true);
            reader_text(r, hello);
        }
        ry += r.h + 20;
    }
    const struct {
        Tab tab;
        std::vector<Tile> tiles;
    } groups[] = {{Tab::Picture, picture_tiles()}, {Tab::Headset, headset_tiles()}, {Tab::Game, game_tiles()}};
    bool custom = false;
    layout_page(Tab::Picture, custom);
    for (const auto& g : groups) {
        if (custom && g.tab != Tab::Game)  // a mod's own tabs: their cards aren't Sim-QVFR's tiles
            continue;
        ry += group_header(g.tab, rx, ry, rw, draw) + 12;
        ry += tile_grid(g.tiles, rx, ry, rw, draw) + 24;
    }
    if (const float sh = recent_sessions(rx, ry, rw, draw); sh >= 0)  // under the groups: the last sessions
        ry += sh + 24;
    ry -= 24;
    return std::max(side ? ph : 0.0f, ry - y);
}

}  // namespace simqvfr::launcher::ui::win
