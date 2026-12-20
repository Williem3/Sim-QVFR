// Cards (card.h): their rows, their header and menu, the grid, the disclosures' reveal and Reset this card.
#include "card.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

#include <windows.h>

#include "controls.h"

namespace simqvfr::launcher::ui::win {

namespace {

constexpr float kRowGap = 14;      // between rows
constexpr float kLineH = 20;       // a label's line
constexpr float kTrackGap = 6;     // label line to slider track
constexpr float kChoiceH = t::kControlHeight;  // a segmented control or pop-up button (34)
constexpr float kHalfGap = 20;     // between two sliders side by side
constexpr float kHeaderH = 50;     // a card's header, to its rule
constexpr float kPad = 16;         // a card's padding
constexpr float kAfterHelp = 6 + 14 + 8;  // from a label's end past its ⓘ (6 before, 14 wide) to a tag, 8 after it

std::wstring value_text(const SliderSpec& s) {
    if (!s.text.empty())
        return s.text;
    return (s.tenths ? tenths_text(s.value) : std::to_wstring(s.value)) + s.unit;
}

// The height of a slider's description wrapped in `w` (0: none), with its gap under the label line.
float desc_height(const SliderSpec& s, float w) {
    return s.desc.empty() ? 0 : 2 + app.canvas.measure_height(s.desc, t::kCallout, w);
}

// A label's lines in `w` (its ⓘ's room kept on the last), never cut: a longer label wraps, and one with a word wider than
// `w` (a German compound) is a size smaller first, so the word stays whole where it can.
struct LabelBlock {
    std::vector<std::wstring> lines;
    t::TypeStyle style;
};
LabelBlock label_block(const std::wstring& label, float w) {
    const float room = help_for(label) ? std::max(20.0f, w - 20) : w;
    const t::TypeStyle style = fit_words(label, t::kBody, room);
    return {break_lines(label, style, room), style};
}
std::vector<std::wstring> label_lines(const std::wstring& label, float w) { return label_block(label, w).lines; }

// Where a slider's label may go: the line's width less its value and detail.
float slider_label_room(const SliderSpec& s, float w) {
    const float vw = std::ceil(app.canvas.measure(value_text(s), t::kValue)) + 2;
    const float dw = s.detail.empty() ? 0 : std::ceil(app.canvas.measure(s.detail, t::kCallout)) + 8;
    return std::max(0.0f, w - vw - dw - 8);
}

// A slider's label block: a line, or more where a longer label wraps beside its value.
float slider_label_height(const SliderSpec& s, float w) {
    return kLineH * static_cast<float>(label_lines(s.label, slider_label_room(s, w)).size());
}

// A slider's height in `w`: its label (`labelH`: its block, or a taller one shared with the slider beside it), its
// description, its track.
float slider_height(const SliderSpec& s, float w, float labelH = -1) {
    return (labelH < 0 ? slider_label_height(s, w) : labelH) + desc_height(s, w) + kTrackGap + 20;
}

// A slider's label (wrapped where it is longer than its room, its ⓘ after its last line), its value at the top right,
// its description (wrapped under the label, as a switch's) and its track, in `w` at y. `labelH`: the label block's
// height (the taller of two side by side, so their tracks line up).
void draw_slider(const SliderSpec& s, float x, float y, float w, float labelH = -1) {
    Canvas& cv = app.canvas;
    const std::wstring value = value_text(s);
    const float vw = std::ceil(cv.measure(value, t::kValue)) + 2;
    const float dw = s.detail.empty() ? 0 : std::ceil(cv.measure(s.detail, t::kCallout)) + 8;
    const float lw = slider_label_room(s, w);
    const LabelBlock block = label_block(s.label, lw);
    const std::vector<std::wstring>& lines = block.lines;
    if (labelH < 0)
        labelH = kLineH * static_cast<float>(lines.size());
    for (size_t i = 0; i < lines.size(); ++i)
        cv.text(lines[i], block.style, {x, y + kLineH * i, lw, kLineH}, col(app.c->label));
    help_icon(s.label, x + std::min(lw - 14, std::ceil(cv.measure(lines.back(), block.style)) + 6),
              y + kLineH * (lines.size() - 1));
    if (dw > 0)
        cv.text(s.detail, t::kCallout, {x + w - vw - dw, y, dw - 6, kLineH}, col(app.c->label_muted), Align::Trailing);
    cv.text(value, t::kValue, {x + w - vw, y, vw, kLineH}, col(app.c->label), Align::Trailing);
    const float dh = desc_height(s, w);
    if (dh > 0)
        cv.text(s.desc, t::kCallout, {x, y + labelH + 2, w, dh}, col(app.c->label_secondary), Align::Leading, false, true);
    slider_track(s.id, {x, y + labelH + dh + kTrackGap, w, 20}, s.value, slider_range(s.id), false);
}

// The ease of a reveal at `t` (0..1): fast at first, settling.
float ease(float t) { return 1 - (1 - t) * (1 - t) * (1 - t); }

bool animations_on() {
    BOOL on = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0);
    return on != FALSE;
}

// How far `parent`'s rows have slid open (1: all the way, or not animating).
float reveal_progress(Ctl parent) {
    const auto it = app.revealStart.find(parent);
    if (it == app.revealStart.end())
        return 1;
    const float t = static_cast<float>(GetTickCount64() - it->second) / static_cast<float>(kRevealMs);
    if (t >= 1) {
        app.revealStart.erase(it);
        return 1;
    }
    return ease(std::max(0.0f, t));
}

}  // namespace

void start_reveal(Ctl parent) {
    if (!animations_on())  // Windows' "Show animations" off: the rows appear at once
        return;
    app.revealStart[parent] = GetTickCount64();
    SetTimer(app.hwnd, kRevealTimer, 16, nullptr);
}

bool revealing() {
    const unsigned long long now = GetTickCount64();
    return std::any_of(app.revealStart.begin(), app.revealStart.end(),
                       [now](const auto& r) { return now - r.second < kRevealMs; });
}

// ---- Body --------------------------------------------------------------------------------------

void Body::gap() {
    if (!first_) {
        if (rules_ && draw_)
            app.canvas.fill({x_, std::round(y_ + h_ + kRowGap / 2), w_, 1}, col(app.c->line));
        h_ += kRowGap;
    }
    first_ = false;
}

void Body::record(const std::wstring& label, const Rect& r) {
    if (draw_ && !label.empty())
        app.drawnLabels.push_back({label, app.drawingSection, r});
}

void Body::slider(const SliderSpec& s) {
    gap();
    const float y = y_ + h_, h = slider_height(s, w_);
    if (draw_) {
        draw_slider(s, x_, y, w_);
        record(s.label, {x_, y, w_, h});
    }
    h_ += h;
}

void Body::sliders(const SliderSpec& a, const SliderSpec& b) {
    {  // a label that needs more than two lines beside its value at half the width: the two full width, one under the other
        const float half = (w_ - kHalfGap) / 2;
        if (slider_label_height(a, half) > 2 * kLineH || slider_label_height(b, half) > 2 * kLineH) {
            slider(a);
            slider(b);
            return;
        }
    }
    gap();
    const float y = y_ + h_, cw = (w_ - kHalfGap) / 2;
    // Both labels' blocks as high as the taller (a label that wraps), so the two tracks stay level.
    const float labelH = std::max(slider_label_height(a, cw), slider_label_height(b, cw));
    const float h = std::max(slider_height(a, cw, labelH), slider_height(b, cw, labelH));
    if (draw_) {
        draw_slider(a, x_, y, cw, labelH);
        draw_slider(b, x_ + cw + kHalfGap, y, cw, labelH);
        record(a.label, {x_, y, cw, h});
        record(b.label, {x_ + cw + kHalfGap, y, cw, h});
    }
    h_ += h;
}

void Body::toggle(Ctl id, const std::wstring& label, bool on, const std::wstring& help, bool disabled, Applies applies) {
    gap();
    const float rh = checkbox_height(help, w_), y = y_ + h_;
    if (draw_) {
        checkbox(id, {x_, y, w_, rh}, on, label, help, disabled);
        if (applies != Applies::None) {  // its tag after the label (and its ⓘ)
            const float lw = std::ceil(app.canvas.measure(label, t::kBody)) + (help_for(label) ? kAfterHelp : 8.0f);
            applies_tag(x_ + lw, y + (kLineH - 18) / 2, applies);
        }
    }
    h_ += rh;
}

void Body::segments(Ctl id, const std::wstring& label, const std::vector<std::wstring>& items, int selected) {
    gap();
    const float cw = segmented_choice_width(items), lw = std::ceil(app.canvas.measure(label, t::kBody)) + 26;
    const bool oneLine = lw + cw <= w_;
    const float y = y_ + h_, h = oneLine ? kChoiceH : kLineH + 6 + kChoiceH;
    if (draw_) {
        const float ly = oneLine ? y + (kChoiceH - kLineH) / 2 : y;
        app.canvas.text(label, t::kBody, {x_, ly, oneLine ? w_ - cw : w_, kLineH}, col(app.c->label));
        help_icon(label, x_ + std::ceil(app.canvas.measure(label, t::kBody)) + 6, ly);
        const Rect r = oneLine ? Rect{x_ + w_ - cw, y, cw, kChoiceH} : Rect{x_, y + kLineH + 6, w_, kChoiceH};
        segmented_choice(id, r, items, selected, false);
        record(label, {x_, y, w_, h});
    }
    h_ += h;
}

void Body::popup(Ctl id, const std::wstring& label, const std::wstring& value, const std::vector<std::wstring>& items,
                 Applies applies) {
    gap();
    const float cw = popup_width(items.data(), static_cast<int>(items.size()), 120),
                lw = std::ceil(app.canvas.measure(label, t::kBody)) + 26 +
                             (applies != Applies::None && applies != Applies::Live ? 90.0f : 0.0f);  // Live draws no tag
    const bool oneLine = lw + cw <= w_;
    const float y = y_ + h_, h = oneLine ? kChoiceH : kLineH + 6 + kChoiceH;
    if (draw_) {
        const float ly = oneLine ? y + (kChoiceH - kLineH) / 2 : y;
        app.canvas.text(label, t::kBody, {x_, ly, oneLine ? w_ - cw : w_, kLineH}, col(app.c->label));
        const float tw = std::ceil(app.canvas.measure(label, t::kBody));
        help_icon(label, x_ + tw + 6, ly);
        if (applies != Applies::None)
            applies_tag(x_ + tw + (help_for(label) ? kAfterHelp : 8.0f), ly + (kLineH - 18) / 2, applies);
        const Rect r = oneLine ? Rect{x_ + w_ - cw, y, cw, kChoiceH} : Rect{x_, y + kLineH + 6, cw, kChoiceH};
        popup_button(id, r, value, false);
        record(label, {x_, y, w_, h});
    }
    h_ += h;
}

bool popup_help_long(const std::wstring& help, float w, float controlW) {
    return !help.empty() &&
           app.canvas.measure_height(help, t::kCallout, std::max(80.0f, w - controlW - 12)) > 3 * t::kCallout.lineHeight + 1;
}

void Body::popup_help(Ctl id, const std::wstring& label, const std::wstring& value, const std::vector<std::wstring>& items,
                      const std::wstring& help, float controlW, int helpUnder) {
    gap();
    const float cw = controlW > 0 ? controlW : popup_width(items.data(), static_cast<int>(items.size()), 120);
    const float textW = std::max(80.0f, w_ - cw - 12);
    const LabelBlock block = label_block(label, textW);
    const std::vector<std::wstring>& lines = block.lines;
    const float lh = kLineH * static_cast<float>(lines.size());
    const float ly = (kChoiceH - kLineH) / 2;  // the label's first line level with the pop-up's text
    // The help under the label, in its column; where that column would make it a strip of more than three lines (a
    // longer language), under the row at the card's full width instead, as a switch's help is. `helpUnder` (0 or 1): the
    // card's choice for all its pop-up rows, so neighbouring rows share one layout.
    const bool under = helpUnder >= 0 ? helpUnder == 1 : popup_help_long(help, w_, cw);
    const float dh = help.empty() ? 0 : app.canvas.measure_height(help, t::kCallout, under ? w_ : textW);
    const float hy = under ? std::max(kChoiceH, ly + lh) + 4 : ly + lh + 2, hw = under ? w_ : textW;
    const float y = y_ + h_, h = std::max(kChoiceH, dh > 0 ? hy + dh : ly + lh);
    if (draw_) {
        for (size_t i = 0; i < lines.size(); ++i)
            app.canvas.text(lines[i], block.style, {x_, y + ly + kLineH * i, textW, kLineH}, col(app.c->label));
        help_icon(label, x_ + std::min(textW - 14, std::ceil(app.canvas.measure(lines.back(), block.style)) + 6),
                  y + ly + lh - kLineH);
        popup_button(id, {x_ + w_ - cw, y, cw, kChoiceH}, value, false);
        if (dh > 0) {  // read after the pop-up, as a note under it was
            reader_text({x_, y + hy, hw, dh}, help);
            app.canvas.text(help, t::kCallout, {x_, y + hy, hw, dh + 2}, col(app.c->label_secondary), Align::Leading, false, true);
        }
        record(label, {x_, y, w_, h});
    }
    h_ += h;
}

void Body::buttons(const std::wstring& label, const std::wstring& text, const std::vector<std::pair<Ctl, std::wstring>>& list,
                   Applies applies) {
    gap();
    float bw = 0;
    for (const auto& [id, name] : list)
        bw += button_width(name) + (bw > 0 ? t::kSpace2 : 0);
    const float tw = std::max(80.0f, w_ - bw - 12);
    const float th = text.empty() ? 0 : app.canvas.measure_height(text, t::kCallout, tw);
    const float h = std::max(kLineH + (th > 0 ? 2 + th : 0), t::kControlHeight), y = y_ + h_;
    if (draw_) {
        app.canvas.text(label, t::kBody, {x_, y, tw, kLineH}, col(app.c->label));
        const float lw = std::ceil(app.canvas.measure(label, t::kBody));
        help_icon(label, x_ + lw + 6, y);
        if (applies != Applies::None)
            applies_tag(x_ + lw + (help_for(label) ? kAfterHelp : 8.0f), y + (kLineH - 18) / 2, applies);
        if (th > 0)
            app.canvas.text(text, t::kCallout, {x_, y + kLineH + 2, tw, th + 2}, col(app.c->label_secondary), Align::Leading,
                            false, true);
        float bx = x_ + w_ - bw;
        for (const auto& [id, name] : list) {
            const float w = button_width(name);
            button(id, {bx, y + (h - t::kControlHeight) / 2, w, t::kControlHeight}, name, false);
            bx += w + t::kSpace2;
        }
        record(label, {x_, y, w_, h});
    }
    h_ += h;
}

void Body::info(const std::wstring& label, const std::wstring& value) {
    gap();
    const float y = y_ + h_;
    if (draw_)
        reader_text({x_, y_ + h_, w_, kLineH}, label + L": " + value);
    if (draw_) {
        const float vw = std::ceil(app.canvas.measure(value, t::kValue)) + 2;
        app.canvas.text(label, t::kBody, {x_, y, w_ - vw - 8, kLineH}, col(app.c->label_secondary));
        app.canvas.text(value, t::kValue, {x_ + w_ - vw, y, vw, kLineH}, col(app.c->label), Align::Trailing);
        record(label, {x_, y, w_, kLineH});
    }
    h_ += kLineH;
}

// A row with its label and a line under it leading, and something `tw` x `th` trailing (painted at its rect).
void Body::trailing(const std::wstring& label, const std::wstring& desc, float tw, float th,
                    const std::function<void(const Rect&)>& paint, const std::wstring& spoken, bool descUnder) {
    gap();
    const float textW = std::max(60.0f, w_ - tw - 12);
    // `descUnder`: the line under the label goes under the whole row (the label and its control) at the full width.
    const float dw = descUnder ? w_ : textW;
    const float dh = desc.empty() ? 0 : app.canvas.measure_height(desc, t::kCallout, dw);
    // The label on as many lines as it needs (a long cause's headline wraps rather than being cut).
    const LabelBlock block = label_block(label, textW);
    const std::vector<std::wstring>& lines = block.lines;
    const float lh = kLineH * static_cast<float>(lines.size());
    // Beside a control taller than a line (a button, a stepper: top-aligned), the label's first line level with its text.
    const float ly = th > kLineH ? (std::min(th, t::kControlHeight) - kLineH) / 2 : 0;
    const float top = descUnder ? std::max(ly + lh, th) + 4 : ly + lh + 2;  // where the line under it starts
    const float h = descUnder ? (dh > 0 ? top + dh : std::max(ly + lh, th)) : std::max(ly + lh + (dh > 0 ? 2 + dh : 0), th),
                y = y_ + h_;
    if (draw_) {
        // Read before its control: what the row says (its value), or its line under the label.
        reader_text({x_, y, w_, h}, !spoken.empty() ? spoken : desc.empty() ? L"" : label + L". " + desc);
        for (size_t i = 0; i < lines.size(); ++i)
            app.canvas.text(lines[i], block.style, {x_, y + ly + kLineH * i, textW, kLineH},
                            col(mutedLabel_ ? app.c->label_secondary : app.c->label));
        help_icon(label, x_ + std::min(textW - 14, std::ceil(app.canvas.measure(lines.back(), block.style)) + 6),
                  y + ly + lh - kLineH);
        if (dh > 0)
            app.canvas.text(desc, t::kCallout, {x_, y + top, dw, dh + 2}, col(app.c->label_secondary), Align::Leading, false,
                            true);
        paint({x_ + w_ - tw, y + (std::min(h, std::max(th, kLineH)) - th) / 2, tw, th});
        record(label, {x_, y, w_, h});
    }
    h_ += h;
}

void Body::row(const std::wstring& label, const std::wstring& desc, const std::wstring& value) {
    const float vw = value.empty() ? 0 : std::ceil(app.canvas.measure(value, t::kValue)) + 2;
    // A long value (a comparison) wraps, right-aligned, in at most 48% of the row: the label and its line keep the rest.
    if (const float vmax = std::floor(w_ * 0.48f); vw > vmax) {
        gap();
        const float y = y_ + h_;
        const float textW = std::max(60.0f, w_ - vmax - 12);
        const float vh = app.canvas.measure_height(value, t::kValue, vmax);
        const float dh = desc.empty() ? 0 : app.canvas.measure_height(desc, t::kCallout, textW);
        const LabelBlock block = label_block(label, textW);
        const std::vector<std::wstring>& lines = block.lines;
        const float lh = kLineH * static_cast<float>(lines.size());
        const float h = std::max(lh + (dh > 0 ? 2 + dh : 0), vh);
        if (draw_) {
            reader_text({x_, y, w_, h}, label + L": " + value + (desc.empty() ? L"" : L". " + desc));
            for (size_t i = 0; i < lines.size(); ++i)
                app.canvas.text(lines[i], block.style, {x_, y + kLineH * i, textW, kLineH},
                                col(mutedLabel_ ? app.c->label_secondary : app.c->label));
            help_icon(label, x_ + std::min(textW - 14, std::ceil(app.canvas.measure(lines.back(), block.style)) + 6),
                      y + lh - kLineH);
            if (dh > 0)
                app.canvas.text(desc, t::kCallout, {x_, y + lh + 2, textW, dh + 2}, col(app.c->label_secondary),
                                Align::Leading, false, true);
            app.canvas.text(value, t::kValue, {x_ + w_ - vmax, y, vmax, vh + 2}, col(app.c->label), Align::Trailing,
                            false, true);
            record(label, {x_, y, w_, h});
        }
        h_ += h;
        return;
    }
    trailing(
        label, desc, vw, kLineH,
        [value](const Rect& r) {
            if (!value.empty())
                app.canvas.text(value, t::kValue, r, col(app.c->label), Align::Trailing);
        },
        label + (value.empty() ? L"" : L": " + value) + (desc.empty() ? L"" : L". " + desc));
}

void Body::readout(const std::wstring& label, const std::wstring& desc, const std::wstring& value) {
    const float vw = std::ceil(app.canvas.measure(value, t::kBody)) + 2;
    mutedLabel_ = true;
    trailing(
        label, desc, vw, kLineH,
        [value](const Rect& r) { app.canvas.text(value, t::kBody, r, col(app.c->label), Align::Trailing); },
        label + L": " + value + (desc.empty() ? L"" : L". " + desc));
    mutedLabel_ = false;
}

void Body::status(const std::wstring& label, const std::wstring& desc, int tone, const std::wstring& text) {
    trailing(
        label, desc, badge_width(text, tone), 20, [tone, text](const Rect& r) { badge(r.x, r.y, tone, text); },
        label + L": " + text + (desc.empty() ? L"" : L". " + desc));
}

void Body::action(const std::wstring& label, const std::wstring& desc, Ctl id, const std::wstring& button, int option,
                  Btn style, bool descUnder) {
    trailing(
        label, desc, button_width(button), t::kControlHeight,
        [=](const Rect& r) { ::simqvfr::launcher::ui::win::button(id, r, button, style, nullptr, option); }, {}, descUnder);
}

void Body::actions(const std::vector<ButtonSpec>& list) {
    gap();
    float x = 0, y = 0;
    std::vector<Rect> rects;
    for (const ButtonSpec& b : list) {
        const float bw = button_width(b.label) + (b.icon ? 24.0f : 0.0f);
        if (x > 0 && x + bw > w_) {
            x = 0;
            y += t::kControlHeight + t::kSpace2;
        }
        rects.push_back({x_ + x, y_ + h_ + y, bw, t::kControlHeight});
        x += bw + t::kSpace2;
    }
    if (draw_)
        for (size_t i = 0; i < list.size(); ++i) {
            button(list[i].id, rects[i], list[i].label, list[i].style, list[i].icon, list[i].option);  // edged (controls.cpp)
            record(list[i].label, rects[i]);  // Find a setting finds a button (Report an issue…)
        }
    h_ += y + t::kControlHeight;
}

void Body::note(const std::wstring& text) {
    gap();
    const float th = app.canvas.measure_height(text, t::kCallout, w_);
    if (draw_) {
        reader_text({x_, y_ + h_, w_, th}, text);
        app.canvas.text(text, t::kCallout, {x_, y_ + h_, w_, th + 2}, col(app.c->label_secondary), Align::Leading, false, true);
    }
    h_ += th;
}

void Body::chip(int tone, const std::wstring& text) {
    gap();
    // A status sentence wider than the card wraps inside its chip (German and Russian "Changes save at once…"), never cut.
    const float h = badge_height(text, w_, tone);
    if (draw_) {
        reader_text({x_, y_ + h_, w_, h}, text);
        badge_wrapped(x_, y_ + h_ + 1, tone, text, w_);
    }
    h_ += h;
}

void Body::group(const std::wstring& text) {
    gap();
    if (draw_) {
        reader_text({x_, y_ + h_, w_, t::kFootnote.lineHeight}, text, 3);
        app.canvas.text(text, t::kFootnote, {x_, y_ + h_, w_, t::kFootnote.lineHeight}, col(app.c->label_muted));
    }
    h_ += t::kFootnote.lineHeight;
}

void Body::divider() {
    h_ += kRowGap;
    if (draw_)
        app.canvas.line(x_, y_ + h_ - 0.5f, x_ + w_, y_ + h_ - 0.5f, col(app.c->line), 1);
    first_ = false;
}

void Body::boxed(const std::wstring& title, const std::function<void(Body&)>& rows) {
    gap();
    const float hh = t::kHeadline.lineHeight;
    if (draw_) {
        reader_text({x_, y_ + h_, w_, hh}, title, 3);
        app.canvas.text(title, t::kHeadline, {x_, y_ + h_, w_, hh}, col(app.c->label));
    }
    h_ += hh + t::kSpace2;
    Body measure(x_ + kPad, 0, w_ - 2 * kPad, false);
    measure.rules_ = true;
    rows(measure);
    const float ch = measure.height() + 2 * kPad;
    if (draw_) {
        const Rect card{x_, y_ + h_, w_, ch};
        app.canvas.fill(card, col(app.c->surface), t::kRadiusGroup);
        if (app.dark)
            app.canvas.stroke(card, col(app.c->line), 1, t::kRadiusGroup);
        Body in(x_ + kPad, card.y + kPad, w_ - 2 * kPad, true);
        in.rules_ = true;
        rows(in);
    }
    h_ += ch;
}

void Body::custom(float h, const std::function<void(const Rect&)>& paint) {
    gap();
    if (draw_)
        paint({x_, y_ + h_, w_, h});
    h_ += h;
}

void Body::reveal(Ctl parent, bool on, const std::wstring& parentLabel, const std::vector<std::wstring>& hiddenLabels,
                  const std::function<void(Body&)>& rows) {
    if (draw_) {  // it just turned on (here, the headset menu, a profile): its rows slide open
        const auto last = app.revealLast.find(parent);
        if (on && last != app.revealLast.end() && !last->second)
            start_reveal(parent);
        app.revealLast[parent] = on;
    }
    if (!on) {  // hidden, values kept: Find a setting points at the parent (its row, just drawn)
        if (draw_) {
            Rect parentRow{x_, y_, w_, h_};
            for (auto it = app.drawnLabels.rbegin(); it != app.drawnLabels.rend(); ++it)
                if (it->label == parentLabel) {
                    parentRow = it->r;
                    break;
                }
            for (const std::wstring& l : hiddenLabels)
                app.drawnLabels.push_back({l, app.drawingSection, parentRow, parentLabel});
        }
        return;
    }
    const float top = y_ + h_ + kRowGap;
    Body measure(x_, top, w_, false);
    rows(measure);
    const float p = reveal_progress(parent), shown = std::floor(measure.height() * p);
    if (draw_ && shown > 0) {
        const bool clip = p < 1;
        if (clip)
            app.canvas.push_clip({x_ - 12, top - 4, w_ + 24, shown + 4});
        Body body(x_, top, w_, true);
        rows(body);
        if (clip)
            app.canvas.pop_clip();
    }
    h_ += kRowGap + shown;
    first_ = false;
}

void Body::hidden(const std::wstring& rowLabel, const std::wstring& shownWith, const std::vector<std::wstring>& labels) {
    if (!draw_)
        return;
    Rect row{x_, y_, w_, h_};
    for (auto it = app.drawnLabels.rbegin(); it != app.drawnLabels.rend(); ++it)
        if (it->label == rowLabel) {
            row = it->r;
            break;
        }
    for (const std::wstring& l : labels)
        app.drawnLabels.push_back({l, app.drawingSection, row, shownWith});
}

void Body::more(const std::wstring& label, const std::vector<std::wstring>& hiddenLabels, const std::function<void(Body&)>& rows) {
    gap();
    const std::wstring key = app.drawingSection + L"/" + label;
    const bool open = app.moreOpen.count(key) > 0;
    // A quiet text button (no fill or edge until the pointer is over it, so it doesn't read as a pop-up button), its
    // label in line with the rows' labels and the chevron after it (down: shows more, up: hides them), both in the link
    // blue, so it reads as something that opens rather than as a row's label.
    const float y = y_ + h_, h = t::kControlHeight;
    if (draw_) {
        // A sentence's start in capitals in every language: German's "{name} einblenden" would start "alle 4 Prüfungen".
        std::wstring text = open ? trf(L"Hide {name}", {{L"name", label}}) : trf(L"Show {name}", {{L"name", label}});
        if (!text.empty())
            text.replace(0, 1, lang::upper(text.substr(0, 1)));
        constexpr float kChevronW = 10, kChevronGap = 6, kInset = 8;
        const float room = std::max(0.0f, w_ - kChevronGap - kChevronW - kInset);
        const std::wstring shown = fit(text, kButtonLabel, room);
        const float tw = std::min(room, std::ceil(app.canvas.measure(shown, kButtonLabel)));
        const Rect r{x_ - kInset, y, kInset + tw + kChevronGap + kChevronW + kInset, h};
        const int index = static_cast<int>(app.moreKeys.size());
        app.moreKeys.push_back(key);
        const bool down = app.pressed == kMore && r.contains(app.mouseX, app.mouseY);
        if (down || pointer_in(r))
            app.canvas.fill(r, col(app.c->control_hover), t::kRadiusControl);
        if (down)  // a shade under the hover, as Btn::Secondary's
            app.canvas.fill(r, col(0x000000, 0.08f), t::kRadiusControl);
        app.canvas.text(shown, kButtonLabel, {x_, y, tw + 2, h}, col(app.c->blue_text));
        app.canvas.path(open ? "M1.5 7.5L5 4l3.5 3.5" : "M1.5 4.5L5 8l3.5-3.5",
                        {x_ + tw + kChevronGap, y + (h - 12) / 2, kChevronW, 12}, 10, col(app.c->blue_text), 1.5f);
        if (focused(kMore) && app.focusOption == index)  // round the label and chevron: inside the card's padding, as others
            focus_ring({x_, y, tw + kChevronGap + kChevronW, h}, t::kRadiusControl);
        app.hits.push_back({kMore, r, index, shown != text ? text : std::wstring(), text, open ? 1 : 0});
        if (!open)
            for (const std::wstring& l : hiddenLabels)
                app.drawnLabels.push_back({l, app.drawingSection, {x_, y, w_, h}, L"", key});
    }
    h_ += h;
    if (!open)
        return;
    Body body(x_, y_ + h_ + kRowGap, w_, draw_);
    rows(body);
    h_ += kRowGap + body.height();
}

// ---- Cards and the grid ------------------------------------------------------------------------

namespace {

// A card's header in `w`: its title's lines (a title longer than the room its tag and ⋯ menu leave wraps, never cut: its
// first line beside them, the lines after it the card's full width, since the tag and menu sit on the first only),
// whether its chip goes under the title (no room beside it), and the header's height to its rule.
struct Header {
    std::vector<std::wstring> lines;
    bool chipBelow = false;
    float h = kHeaderH;
};

std::wstring applies_text(Applies a) {
    return a == Applies::Live          ? tr(L"Changes now")
           : a == Applies::LiveLowered ? tr(L"Now when lowered")
                                       : tr(L"Next game start");
}

Header card_header(const Card& card, float w) {
    float right = w - kPad;
    if (card.reset)
        right -= 28 + 8;
    if (card.applies != Applies::None && card.applies != Applies::Live)  // Live draws no tag (applies_tag)
        right -= std::ceil(app.canvas.measure(applies_text(card.applies), kBadgeStyle)) + 16 + 8;
    const float room = std::max(40.0f, right - kPad), fullRoom = std::max(40.0f, w - 2 * kPad);  // no shape before the title
    Header h;
    h.lines = break_lines(card.title, t::kTitle2, room);
    if (h.lines.size() > 1) {  // the first line beside the tag and menu, the rest across the card
        std::wstring rest = card.title.substr(std::min(card.title.size(), h.lines.front().size()));
        rest.erase(0, std::min(rest.size(), rest.find_first_not_of(L' ')));
        if (rest.size() > 1 && rest[0] == L'·' && rest[1] == L' ')  // broken at a separator: not drawn (break_lines)
            rest.erase(0, std::min(rest.size(), rest.find_first_not_of(L' ', 1)));
        h.lines.resize(1);
        for (const std::wstring& line : break_lines(rest, t::kTitle2, fullRoom))
            h.lines.push_back(line);
    }
    const float lastW = std::ceil(app.canvas.measure(h.lines.back(), t::kTitle2));
    h.chipBelow =
        !card.chip.empty() && (h.lines.size() > 1 || lastW + 12 + badge_width(card.chip, card.chipTone) > room);
    h.h = kHeaderH + 22 * static_cast<float>(h.lines.size() - 1) + (h.chipBelow ? 26.0f : 0.0f);
    return h;
}

// Measured as drawn: under its title, so its Mores (remembered by "title/label") are open or closed as they will draw.
float card_height(const Card& card, float w) {
    const std::wstring section = app.drawingSection;
    app.drawingSection = card.title;
    Body body(0, 0, w - 2 * kPad, false);
    card.body(body);
    app.drawingSection = section;
    return card_header(card, w).h + 2 + kPad + body.height() + kPad;
}

// A card at r: its header (shape, title, chip; when it applies and its ⋯ menu at the end), its rule, its body.
void draw_card(const Card& card, const Rect& r, int index) {
    Canvas& cv = app.canvas;
    cv.fill(r, col(app.c->surface), t::kRadiusGroup);
    if (app.dark)  // the card and the page are close in dark: a 1px edge
        cv.stroke(r, col(app.c->line), 1, t::kRadiusGroup);
    const Header header = card_header(card, r.w);
    const float hy = r.y + 14;
    {  // read as a heading: its title, its chip, when it applies
        std::wstring spoken = card.title;
        if (!card.chip.empty())
            spoken += L", " + card.chip;
        if (card.applies != Applies::None)
            spoken += L", " + std::wstring(card.applies == Applies::Live          ? tr(L"changes now")
                                           : card.applies == Applies::LiveLowered ? tr(L"changes now when lowered")
                                                                                  : tr(L"at the next game start"));
        reader_text({r.x, r.y, r.w, header.h}, spoken, 2);
    }
    // Polish: no section shape before each card title: the rule under the header and the tab already carry the colour.
    float right = r.right() - kPad;
    if (card.reset) {  // the ⋯ menu
        const Rect m{right - 28, hy - 3, 28, 28};
        const bool open = app.popup.open && app.popup.owner == kCardMenu && !app.popup.actions.empty() &&
                          app.popup.actions[0] == index;
        if (open || pointer_in(m))
            cv.fill(m, col(app.c->control_hover), t::kRadiusControl);
        if (open || pointer_in(r) || (focused(kCardMenu) && app.focusOption == index))  // Polish: shown on hover or focus
            for (int i = -1; i <= 1; ++i)
                cv.circle(m.x + 14 + i * 5.5f, m.y + 14, 1.6f, col(app.c->label_secondary), true);
        if (focused(kCardMenu) && app.focusOption == index)
            focus_ring(m, t::kRadiusControl);
        app.hits.push_back({kCardMenu, m, index, tr(L"Card menu: reset this card")});
        right = m.x - 8;
    }
    if (card.applies != Applies::None && card.applies != Applies::Live) {
        const float tw = std::ceil(cv.measure(applies_text(card.applies), kBadgeStyle)) + 16;
        applies_tag(right - tw, hy + 2, card.applies);
        right -= tw + 8;
    }
    const float tx = r.x + kPad;
    // Its title on as many lines as it needs before its tag and ⋯ menu (a narrow card, a longer language).
    for (size_t i = 0; i < header.lines.size(); ++i)
        cv.text(header.lines[i], t::kTitle2, {tx, hy + 22 * i, std::max(0.0f, (i == 0 ? right : r.right() - kPad) - tx), 22},
                col(app.c->label));
    app.drawnLabels.push_back({card.title, card.title, {r.x, r.y, r.w, header.h}});
    if (!card.chip.empty()) {
        const float lastW = std::ceil(cv.measure(header.lines.back(), t::kTitle2));
        if (header.chipBelow)  // under the title, where beside it there is no room
            badge(tx, hy + 22 * header.lines.size() + 5, card.chipTone, card.chip, r.right() - kPad - tx);
        else
            badge(tx + lastW + 12, hy + 1, card.chipTone, card.chip, right - (tx + lastW + 12));
    }
    cv.fill({r.x, r.y + header.h, r.w, 2}, col(section_color(card.section)));  // the rule in the section's colour
    app.drawingSection = card.title;
    Body body(r.x + kPad, r.y + header.h + 2 + kPad, r.w - 2 * kPad, true);
    card.body(body);
    app.drawingSection.clear();
}

}  // namespace

float card_grid(const std::vector<Card>& cards, float x, float y, float w, bool draw) {
    // As many columns of at least kCardMinW as fit, up to four: 3 at 1440 px, 2 at 1024 to 1280, 4 at 1920.
    constexpr float kCardMinW = 360;
    const float gap = 16;
    const int cols = std::clamp(static_cast<int>((w + gap) / (kCardMinW + gap)), 1, 4);
    const float cw = std::floor((w - gap * (cols - 1)) / cols);
    // Sticky columns: a card keeps the column it was first given while this page, game and column count stay (another
    // page, game or column count: laid out afresh, balanced). A card not seen before goes where it follows or to the
    // shortest column, and is remembered there. Find a setting's indexing draws every page: it reads the current page's
    // columns but changes nothing, so the page shown doesn't lose them.
    const bool indexing = app.searchOpen && !app.searchIndexed;
    const std::wstring key = std::to_wstring(static_cast<int>(app.pane)) + L"/" +
                             games::wide_id(games::launcher_game()) + L"/" + std::to_wstring(cols);
    std::map<std::wstring, int> scratch;
    if (!indexing && app.cardGridKey != key) {
        app.cardGridKey = key;
        app.cardColumns.clear();
    }
    std::map<std::wstring, int>& remembered = app.cardGridKey == key ? app.cardColumns : scratch;
    std::vector<float> colY(static_cast<size_t>(cols), 0.0f);
    size_t last = 0;
    bool any = false;
    for (const Card& card : cards) {
        size_t c = 0;
        const auto it = remembered.find(card.title);
        if (it != remembered.end() && it->second >= 0 && it->second < cols) {
            c = static_cast<size_t>(it->second);
        } else {
            c = card.follows && any ? last
                                    : static_cast<size_t>(std::min_element(colY.begin(), colY.end()) - colY.begin());
            if (!indexing)
                remembered[card.title] = static_cast<int>(c);
        }
        last = c;
        any = true;
        const float h = card_height(card, cw);
        if (draw) {
            const int index = static_cast<int>(app.cardResets.size());
            app.cardTitles.push_back(card.title);
            app.cardResets.push_back(card.reset);
            draw_card(card, {x + c * (cw + gap), y + colY[c], cw, h}, index);
        }
        colY[c] += h + gap;
    }
    return std::max(0.0f, *std::max_element(colY.begin(), colY.end()) - gap);
}

void reset_card(int index) {
    if (index < 0 || index >= static_cast<int>(app.cardResets.size()) || !app.cardResets[static_cast<size_t>(index)])
        return;
    const std::wstring title = app.cardTitles[static_cast<size_t>(index)];
    const auto reset = app.cardResets[static_cast<size_t>(index)];
    Sheet s;
    s.title = trf(L"Reset {card}?", {{L"card", title}});
    s.text = tr(L"Its settings go back to their defaults. The other cards stay as they are.");
    s.buttons = {tr(L"Cancel"), tr(L"Reset")};
    s.focus = 0;
    s.danger = true;
    s.done = [reset](int button, const std::wstring&) {
        if (button != 1)
            return;
        reset(app.s);
        app.cardColumns.clear();  // the page laid out afresh, balanced: the player just confirmed, not tracking a card
        changed();  // saved, and sent to a running game, as any change
    };
    open_sheet(std::move(s));
}

}  // namespace simqvfr::launcher::ui::win
