// A pane's cards and their rows (form.h).
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include <windows.h>

#include "../settings.h"
#include "form.h"
#include "window_state.h"
#include "controls.h"

namespace simqvfr::launcher::ui::win {

namespace {

// Inside a card: rows are padded 18 across and 14 down.
constexpr float kRowPadX = 18, kRowPadY = 14;

// The width of a row's label column: the space the control leaves, or (wide rows) a column of its own.
float label_width(const Row& row, float inner) {
    return row.wide ? std::clamp(inner * 0.36f, 140.0f, 230.0f) : inner - row.controlW - t::kSpace5;
}

float row_height(const Row& row, float w) {
    const float inner = w - 2 * kRowPadX;
    if (row.full)
        return std::max(t::kRowMinHeight, row.fullHeight(inner) + 2 * kRowPadY);
    const float textW = label_width(row, inner);
    float textH = t::kBody.lineHeight;
    if (!row.desc.empty())
        textH += 2 + app.canvas.measure_height(row.desc, t::kCallout, textW);
    return std::max(t::kRowMinHeight, std::max(textH, row.controlH) + 2 * kRowPadY);
}

// The tag after a section's title: "Live" or "Live when lowered" (green), or "Next launch" (grey), 18 high; under the
// pointer, what it means (its help, as an ⓘ's).
}  // namespace

float applies_tag(float x, float y, Applies applies) {
    const bool live = applies != Applies::NextLaunch;
    const std::wstring text = applies == Applies::Live          ? tr(L"Changes now")
                              : applies == Applies::LiveLowered ? tr(L"Now when lowered")
                                                                : tr(L"Next game start");
    const Rect r{x, y, std::ceil(app.canvas.measure(text, kBadgeStyle)) + 16, 18};
    if (live) {  // the usual case, quiet: a green dot and the words, no fill (the card's title stays what the eye finds)
        constexpr t::TypeStyle kQuiet{12.0f, 16.0f, 500, false, t::Family::Inter};
        app.canvas.circle(r.x + 7, r.y + r.h / 2, 3, col(app.c->success), true);
        app.canvas.text(text, kQuiet, {r.x + 14, r.y, r.w - 14, r.h}, col(app.c->success));
    } else {  // Next game start: the exception worth noticing, filled
        app.canvas.fill(r, col(app.c->segment_track), t::kRadiusControl);
        app.canvas.text(text, kBadgeStyle, r, col(app.c->label_secondary), Align::Center);
    }
    const int index = help_index(text);
    app.hits.push_back({kHelpIcon, r, index});
    if (app.tip == index)
        app.tipAnchor = r;
    return r.w;
}

// FormSection at (x, y), width w: its heading (and when its settings apply), a card of rows, a footer under it.
// Returns its height.
float section(float x, float y, float w, const std::wstring& title, const std::vector<Row>& rows, const std::wstring& footer,
              bool draw, Applies applies) {
    float h = 0;
    if (!title.empty()) {
        if (draw) {
            app.canvas.text(title, t::kHeadline, {x + 2, y, w - 2, t::kHeadline.lineHeight}, col(app.c->heading));
            app.drawnLabels.push_back({title, title, {x, y, w, t::kHeadline.lineHeight}});
            reader_text({x, y, w, t::kHeadline.lineHeight}, title, 3);
            // Then its ⓘ (the section's reference text, kHelp by its title) and when its settings apply.
            float tx = x + 2 + std::ceil(app.canvas.measure(title, t::kHeadline)) + 6;
            if (help_for(title)) {
                help_icon(title, tx, y + (t::kHeadline.lineHeight - t::kBody.lineHeight) / 2);
                tx += 14 + t::kSpace2;  // the ⓘ, then 8 before a tag
            }
            if (applies != Applies::None)
                applies_tag(tx, y + (t::kHeadline.lineHeight - 18) / 2, applies);
        }
        h += t::kHeadline.lineHeight + t::kSpace2;
    }
    float boxH = 0;
    for (const Row& row : rows)
        boxH += row_height(row, w);
    const Rect box{x, y + h, w, boxH};
    if (draw) {
        app.canvas.fill(box, col(app.c->group_bg), t::kRadiusGroup);  // flat: no edge, no shadow
        app.drawingSection = title;  // the switches' labels (checkbox) record it too
        float ry = box.y;
        for (size_t i = 0; i < rows.size(); ++i) {
            const Row& row = rows[i];
            const float rh = row_height(row, w);
            if (!row.label.empty())
                app.drawnLabels.push_back({row.label, title, {box.x, ry, w, rh}});
            if (!row.full && (!row.desc.empty() || !row.control))  // its text (a control is named by the label)
                reader_text({box.x, ry, w, rh}, row.label + (row.desc.empty() ? L"" : (row.label.empty() ? L"" : L". ") + row.desc));
            if (i > 0)  // inset by the rows' padding at both ends
                app.canvas.fill({box.x + kRowPadX, std::round(ry), w - 2 * kRowPadX, 1}, col(app.c->separator));
            const Rect inner{box.x + kRowPadX, ry + kRowPadY, w - 2 * kRowPadX, rh - 2 * kRowPadY};
            if (row.full) {
                const float fh = row.fullHeight(inner.w);
                row.full({inner.x, inner.y + (inner.h - fh) / 2, inner.w, fh});
            } else {
                const float textW = label_width(row, inner.w);
                float textH = t::kBody.lineHeight;
                const float descH = row.desc.empty() ? 0 : app.canvas.measure_height(row.desc, t::kCallout, textW);
                if (!row.desc.empty())
                    textH += 2 + descH;
                const float ty = inner.y + (inner.h - textH) / 2;
                const Color labelColor = col(row.disabled ? app.c->label_tertiary : app.c->label);
                app.canvas.text(row.label, t::kBody, {inner.x, ty, textW, t::kBody.lineHeight}, labelColor);
                help_icon(row.label, inner.x + std::min(textW - 13, std::ceil(app.canvas.measure(row.label, t::kBody)) + 6), ty);
                if (!row.desc.empty())
                    app.canvas.text(row.desc, t::kCallout, {inner.x, ty + t::kBody.lineHeight + 2, textW, descH + 2},
                                    col(row.disabled ? app.c->label_tertiary : app.c->label_secondary), Align::Leading, false, true);
                if (row.control && row.wide) {
                    const float cx = inner.x + textW + t::kSpace5;
                    row.control({cx, inner.y + (inner.h - row.controlH) / 2, inner.right() - cx, row.controlH});
                } else if (row.control) {  // a row of text alone has none
                    row.control({inner.right() - row.controlW, inner.y + (inner.h - row.controlH) / 2, row.controlW, row.controlH});
                }
            }
            ry += rh;
        }
    }
    app.drawingSection.clear();
    h += boxH;
    if (!footer.empty()) {
        const float fw = w - 4, fh = app.canvas.measure_height(footer, t::kSubheadline, fw);
        if (draw) {
            reader_text({x, y + h + t::kSpace2, w, fh}, footer);
            app.canvas.text(footer, t::kSubheadline, {x + 2, y + h + t::kSpace2, fw, fh + 2}, col(app.c->label_muted),
                            Align::Leading, false, true);
        }
        h += t::kSpace2 + fh;
    }
    return h;
}

std::wstring px(Size s) { return std::to_wstring(s.width) + L" × " + std::to_wstring(s.height) + L" px"; }

std::wstring dims(Size s) { return std::to_wstring(s.width) + L" × " + std::to_wstring(s.height); }

// A row with a popup button: `names[selected]` of `count` choices.
Row choice_row(Ctl id, const std::wstring& label, const std::wstring* names, int count, int selected, bool disabled) {
    Row row;
    row.label = label;
    row.disabled = disabled;
    row.controlW = popup_width(names, count, 140);
    row.controlH = t::kControlHeight;
    const std::wstring value = names[selected];
    row.control = [id, value, disabled](const Rect& r) { popup_button(id, r, value, disabled); };
    return row;
}

Row slider_row(Ctl id, const std::wstring& label, const std::wstring& desc, int value, const std::wstring& detail,
               bool disabled, const wchar_t* unit, bool tenths) {
    Row row;
    row.label = label;
    row.desc = desc;
    row.wide = true;
    row.controlH = detail.empty() ? 20.0f : 36.0f;
    row.disabled = disabled;
    const Range range = slider_range(id);
    row.control = [=](const Rect& r) { slider(id, r, value, range, detail, disabled, unit, tenths); };
    return row;
}

// The current pane's content at (x, y), width w. Returns its height.
// ---- Diagnostics -------------------------------------------------------------------------------
// The last session's measurements (runtime.ini's session_* keys, written by the layer every ~10 s while ACE
// runs), for users to read and to screenshot or copy when asking for help; the CPU capture switch.

// A read-only row: its label (and a line under it) with the value on the right.
Row value_row(const std::wstring& label, const std::wstring& desc, const std::wstring& value) {
    Row row;
    row.label = label;
    row.desc = desc;
    row.controlW = std::ceil(app.canvas.measure(value, t::kValue)) + 2;
    row.controlH = 16;
    row.control = [value](const Rect& r) { app.canvas.text(value, t::kValue, r, col(app.c->label), Align::Trailing); };
    return row;
}

// `format` with one number, at whatever length it comes to (a fixed buffer too short for a description made
// swprintf_s end the launcher: the Diagnostics pane's first version).
std::wstring formatted(const wchar_t* format, double v) {
    const int n = _scwprintf(format, v);
    if (n <= 0)
        return {};
    std::wstring text(static_cast<size_t>(n), L'\0');
    swprintf_s(text.data(), static_cast<size_t>(n) + 1, format, v);
    return text;
}

}  // namespace simqvfr::launcher::ui::win
