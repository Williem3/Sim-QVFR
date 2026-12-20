// The page frame: each page's header, the pop-up menu, the native edits' font, and paint, which lays out and draws the
// whole window each frame (the rail, the top bar and the page strip are shell.cpp's).
#include <algorithm>
#include <cmath>
#include <iterator>
#include <string>

#include <windows.h>

#include "../preflight.h"
#include "../settings.h"
#include "../../games/game.h"
#include "window_state.h"
#include "card.h"
#include "controls.h"

namespace simqvfr::launcher::ui::win {

// A mod's own game's third to fifth tabs (its layout.json): their cards.
static float mod_tab_page(Tab tab, float x, float y, float w, bool draw) { return card_grid(tab_cards(tab), x, y, w, draw); }

// The current page's content at (x, y), width w. Returns its height.
float pane_content(float x, float y, float w, bool draw) {
    switch (app.pane) {
    case Pane::Overview: return overview_page(x, y, w, draw);
    case Pane::Picture: return picture_page(x, y, w, draw);
    case Pane::Headset: return headset_page(x, y, w, draw);
    case Pane::Game: return game_page(x, y, w, draw);
    case Pane::LmuGame: return lmu_game_page(x, y, w, draw);
    case Pane::Developer: return app.s.developer ? developer_page(x, y, w, draw) : 0;
    case Pane::ModTab3: return mod_tab_page(Tab::ModTab3, x, y, w, draw);
    case Pane::ModTab4: return mod_tab_page(Tab::ModTab4, x, y, w, draw);
    case Pane::ModTab5: return mod_tab_page(Tab::ModTab5, x, y, w, draw);
    }
    return 0;
}

namespace {

// The tab a page of a mod's layout may take (Picture, Headset, ModTab3..5), else Overview.
Tab pane_slot(int pane) {
    switch (static_cast<Pane>(pane)) {
    case Pane::Picture: return Tab::Picture;
    case Pane::Headset: return Tab::Headset;
    case Pane::ModTab3: return Tab::ModTab3;
    case Pane::ModTab4: return Tab::ModTab4;
    case Pane::ModTab5: return Tab::ModTab5;
    default: return Tab::Overview;
    }
}

// The Game tab's first page is named for what it holds (launch checks, online racing, the CPU, diagnostics, help), not
// "Game" again under the GAME tab.
constexpr const wchar_t* kPaneLabels[] = {I18N(L"Overview"), I18N(L"Picture"), I18N(L"Headset"), I18N(L"Launch and help"),
                                          I18N(L"In-game settings"),
                                          I18N(L"Developer"), L"3", L"4", L"5"};  // 3-5: a mod's tabs, by their names

static_assert(std::size(kPaneLabels) == kPanes, "a name for every pane");

}  // namespace

// A page this game has: every one but In-game settings, which is LMU's alone (a game's own features are otherwise cards
// and rows the Picture tab leaves out).
bool pane_shown(int pane) {
    if (pane == static_cast<int>(Pane::Developer))  // [launcher] developer=1
        return app.s.developer;
    if (const Tab slot = pane_slot(pane); slot != Tab::Overview) {
        bool custom = false;  // a mod's layout: only the tabs it has; Sim-QVFR's own: Picture and Headset
        const ModPage* page = layout_page(slot, custom);
        return custom ? page != nullptr : slot == Tab::Picture || slot == Tab::Headset;
    }
    return pane != static_cast<int>(Pane::LmuGame) || lmu_game_shown();
}

// A page's name in the page strip and as its title, in the current language.
const wchar_t* pane_label(int pane) {
    bool custom = false;
    if (const Tab slot = pane_slot(pane); slot != Tab::Overview)
        if (const ModPage* page = layout_page(slot, custom))  // a mod's tab: its own name
            return page->label.c_str();
    return tr(kPaneLabels[std::clamp(pane, 0, kPanes - 1)]);
}

// The shown pane nearest `pane` in `step`'s direction (-1 or 1), or `pane` itself if shown; `from` if none.
int shown_pane(int pane, int step, int from) {
    for (int p = pane; p >= 0 && p < kPanes; p += step)
        if (pane_shown(p))
            return p;
    return from;
}

// A popup row's height: an item, a separator, or a note.
float popup_row_height(size_t i) {
    const Popup& p = app.popup;
    const PopupRow kind = i < p.kinds.size() ? p.kinds[i] : PopupRow::Item;
    return kind == PopupRow::Separator ? 9.0f : kind == PopupRow::Note ? 28.0f : kMenuItemH;
}

namespace {

// The room a row's colour dot takes before its name (Popup::swatches): none without one.
float popup_swatch_w(size_t i) {
    const Popup& p = app.popup;
    return i < p.swatches.size() && p.swatches[i] != kNoSwatch ? 22.0f : 0.0f;
}

// Where an item's text starts in its row: after the check mark's column, or (a menu where nothing is checked: a card's
// ⋯ menu) as far in as it ends, 12.
float popup_text_x() { return app.popup.selected >= 0 ? 28.0f : 12.0f; }

}  // namespace

// The open pop-up menu: under its button, as wide as the button or its longest row (check mark column included),
// right-aligned with the button when it would leave the window (and never past the window's left edge).
Rect popup_menu_rect() {
    const Popup& p = app.popup;
    float w = p.anchor.w, h = 12;
    for (size_t i = 0; i < p.items.size(); ++i) {
        w = std::max(w, std::ceil(app.canvas.measure(p.items[i], t::kBody)) + popup_text_x() + 6 + 12 + 8 + popup_swatch_w(i));
        h += popup_row_height(i);
    }
    Rect menu{p.anchor.x, p.anchor.y + p.anchor.h + 4, w, h};
    if (p.owner == kCardMenu)  // a card's ⋯ menu: under its button's trailing edge, inside its card
        menu.x = p.anchor.right() - w;
    if (menu.right() > app.canvas.width() - 8)
        menu.x = std::max(8.0f, p.anchor.right() - w);
    if (menu.bottom() > app.canvas.height())
        menu.y = p.anchor.y - menu.h - 4;
    return menu;
}

// The native edits' font (Segoe UI 13 at the window's DPI), made again when the DPI changes: the report's description
// box, the sheet's name field and Find a setting's field.
void edit_font() {
    const UINT dpi = static_cast<UINT>(std::lround(96 * app.canvas.dpi_scale()));
    if (app.reportFont && app.reportFontDpi == dpi)
        return;
    HFONT font = CreateFontW(-MulDiv(13, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    for (HWND edit : {app.reportEdit, app.sheetEdit, app.searchEdit})
        if (edit)
            SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    if (app.reportFont)
        DeleteObject(app.reportFont);
    app.reportFont = font;
    app.reportFontDpi = dpi;
}

namespace {

// The open pop-up menu, over everything: its items (the chosen one checked, the one under the pointer or the arrows in
// blue), separators and notes.
void popup_menu() {
    Canvas& cv = app.canvas;
    const Popup& p = app.popup;
    const Rect menu = popup_menu_rect();
    cv.fill(menu, col(app.c->surface), t::kRadiusGroup);
    cv.stroke(menu, col(app.c->field_border), 1, t::kRadiusGroup);
    float y = menu.y + 6;
    for (size_t i = 0; i < p.items.size(); ++i) {
        const float h = popup_row_height(i);
        const PopupRow kind = i < p.kinds.size() ? p.kinds[i] : PopupRow::Item;
        const Rect item{menu.x + 6, y, menu.w - 12, h};
        if (kind == PopupRow::Separator) {
            cv.line(item.x + 6, item.y + h / 2, item.right() - 6, item.y + h / 2, col(app.c->line), 1);
        } else if (kind == PopupRow::Note) {
            cv.text(p.items[i], t::kCallout, {item.x + 12, item.y, item.w - 18, h}, col(app.c->label_secondary));
        } else {
            // The one under the pointer or the arrows: a quiet fill and a blue mark at its leading edge (a solid blue row
            // read as a primary button).
            const bool hot = static_cast<int>(i) == p.hover;
            if (hot) {
                cv.fill(item, col(app.c->control_hover), t::kRadiusControl);
                cv.fill({item.x, item.y + 6, 3, h - 12}, col(app.c->accent_fill), 1.5f);
            }
            if (static_cast<int>(i) == p.selected)
                cv.path("M3.5 8.2l2.6 2.6L12.5 4.5", {item.x + 8, item.y + (h - 14) / 2, 14, 14}, 16, col(app.c->accent), 1.8f);
            const float sw = popup_swatch_w(i), tx = popup_text_x();
            if (sw > 0) {  // its colour, ringed so a dark or light one reads on the surface
                cv.circle(item.x + tx + 7, item.y + h / 2, 7, col(p.swatches[i]), true);
                cv.circle(item.x + tx + 7, item.y + h / 2, 7.5f, col(app.c->control_border), false, 1);
            }
            cv.text(p.items[i], t::kBody, {item.x + tx + sw, item.y, item.w - tx - 12 - sw, h}, col(app.c->label));
        }
        y += h;
    }
}

}  // namespace

void paint() {
    if (!app.canvas.begin())
        return;
    app.hits.clear();
    app.drawnLabels.clear();
    app.reportEditRect = {};
    app.sheetEditRect = {};
    app.searchEditRect = {};
    Canvas& cv = app.canvas;
    const float W = cv.width(), Hh = cv.height();
    const float railW = rail_width();
    cv.fill({0, 0, W, Hh}, col(app.c->bg));

    // The page, right of the rail and under the top bar (and a page strip, for a tab of several pages): at most
    // kContentMaxW wide, centred in the room (a wide window's cards don't stretch into long columns); the rail, the top
    // bar and the page strip's background stay the window's width, and the page scrolls from anywhere beside it.
    constexpr float kContentMaxW = 1680;
    const float pad = t::kSpace7;
    const float stripH = tab_pages(tab_of(app.pane)).size() > 1 ? 44.0f : 0.0f;
    const float mainX = railW, bodyTop = t::kTopbarHeight + stripH, bodyH = Hh - bodyTop;
    const float mainW = W - mainX;
    const float contentW = std::min(mainW - 2 * pad, kContentMaxW);
    const float contentX = mainX + pad + std::floor((mainW - 2 * pad - contentW) / 2);
    // Find a setting indexes every page's labels once per opening, drawn where nothing shows (search.cpp).
    app.cardTitles.clear();
    app.cardResets.clear();
    app.moreKeys.clear();
    if (app.searchOpen && !app.searchIndexed) {
        search_index_pages(contentX, contentW);
        app.hits.clear();
        app.drawnLabels.clear();
        app.reportEditRect = {};
        app.cardTitles.clear();
        app.cardResets.clear();
        app.moreKeys.clear();
    }
    app.scrollArea = {mainX, bodyTop, W - mainX, bodyH};
    cv.push_clip(app.scrollArea);
    const float y0 = bodyTop + pad - app.scroll;
    app.pageHitsBegin = app.hits.size();
    const float contentH = pane_content(contentX, y0, contentW, true);
    app.pageHitsEnd = app.hits.size();
    const float total = contentH + pad;
    app.scrollMax = std::max(0.0f, total - bodyH);
    if (app.scroll > app.scrollMax) {  // the page got shorter (a larger window, a card closed): back in range, drawn again
        app.scroll = app.scrollMax;
        InvalidateRect(app.hwnd, nullptr, FALSE);
    }
    draw_highlight();  // the row Find a setting jumped to
    cv.pop_clip();
    // Where the page is, when it is taller than the window: a thumb at the window's right edge, a fade at a cut edge.
    scroll_marks(app.scrollArea, app.scroll, app.scrollMax, app.c->bg, W - 6, kScrollPage);

    page_strip(contentX - 12, W);  // its pages line up with the content
    topbar(W);
    rail(Hh);  // last: its notch reaches over the page
    undo_bar(W, Hh);

    if (app.searchOpen)
        search_card();
    panel_overlay();  // over the page; only it answers while open
    game_picker_overlay();  // a nightly's first start: over the page and any panel; only it answers while open
    if (app.sheet.open)
        sheet_card();  // over everything: nothing under it answers
    else
        help_tip();
    if (app.popup.open)
        popup_menu();
    cv.end();
    place_report_edit();
    place_sheet_edit();
    place_search_edit();
    accessibility_after_paint();  // a screen reader hears the focus move and the focused control change
}

}  // namespace simqvfr::launcher::ui::win
