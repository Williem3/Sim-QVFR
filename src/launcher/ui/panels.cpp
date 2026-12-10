// Panels: a modal card over the dimmed window, with its title and a close button, for what doesn't fit a card: Report an
// issue (the Get help card opens it), a game's own colour (Custom… on the Games card), Manage profiles (the profile
// menu) and About (the version in the rail). Escape or the close button closes it; its content scrolls when it is
// taller than the window.
#include <algorithm>
#include <cmath>
#include <string>

#include <windows.h>

#include <optional>

#include "../../games/game.h"
#include "controls.h"
#include "window_state.h"

namespace simqvfr::launcher::ui::win {

std::wstring panel_title(PanelKind kind) {
    switch (kind) {
    case PanelKind::Report: return tr(L"Report an issue");
    case PanelKind::Color: return trf(L"Colour for {game}", {{L"game", color_game().name}});
    case PanelKind::Profiles: return tr(L"Manage profiles");
    case PanelKind::About: return tr(L"About");
    case PanelKind::Settings: return tr(L"Settings");
    case PanelKind::Streaming: return tr(L"Streaming");
    default: return L"";
    }
}

float panel_content(PanelKind kind, float x, float y, float w, bool draw) {
    switch (kind) {
    case PanelKind::Report: return report_pane(x, y, w, draw);
    case PanelKind::Color: return color_panel(x, y, w, draw);
    case PanelKind::Profiles: return profiles_pane(x, y, w, draw);
    case PanelKind::About: return about_pane(x, y, w, draw);
    case PanelKind::Settings: return settings_pane(x, y, w, draw);
    case PanelKind::Streaming: return streaming_pane(x, y, w, draw);
    default: return 0;
    }
}

namespace {

// A panel's width: the forms' (Report, Manage profiles), About's text, the colour wheel's, Settings' list.
float panel_width(PanelKind kind) {
    switch (kind) {
    case PanelKind::Color: return 440;
    case PanelKind::About: return 560;
    case PanelKind::Settings: return 720;  // the mods list (Willie's mockup)
    default: return 620;
    }
}

}  // namespace

void open_panel(PanelKind kind) {
    app.popup.open = false;
    close_search();
    app.panel = kind;
    app.panelScroll = 0;
    if (kind == PanelKind::Report)
        reload_runtime();  // the causes and the report from the latest session
    if (kind == PanelKind::Color)
        load_color_edit();
    if (kind == PanelKind::Settings)
        mods_refresh();  // a mod may have been added, removed or updated
    if (kind == PanelKind::Profiles) {
        app.profileMessage.clear();
        refresh_profiles();
    }
    app.focus = kPanelClose;
    app.focusOption = -1;
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

void close_panel() {
    if (app.panel == PanelKind::None)
        return;
    app.panel = PanelKind::None;
    app.modDetail = -1;
    app.panelBody = {};
    if (app.reportEdit && GetFocus() == app.reportEdit)
        SetFocus(app.hwnd);
    app.focus = kLaunch;
    app.focusOption = -1;
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

// The open panel, over everything but a sheet and the pop-up menu: the window dimmed, its card in the middle (the
// window's background behind its sections), its header, its content clipped and scrolled. Only it answers.
void panel_overlay() {
    if (app.panel == PanelKind::None)
        return;
    // The Settings panel (Settings, its Mods) and Streaming: buttons and links with a clear hover (controls.h StrongHover).
    std::optional<StrongHover> clearHover;
    if (app.panel == PanelKind::Settings || app.panel == PanelKind::Streaming)
        clearHover.emplace();
    Canvas& cv = app.canvas;
    const float W = cv.width(), H = cv.height();
    cv.fill({0, 0, W, H}, {0, app.dark ? 0.55f : 0.32f});
    app.hits.clear();
    app.drawnLabels.clear();
    const float w = std::min(panel_width(app.panel), W - 32), pad = t::kSpace6, headerH = 60;
    const float inner = w - 2 * pad;
    const float contentH = panel_content(app.panel, 0, 0, inner, false);
    const float h = std::min(headerH + contentH + pad, H - 48);
    const Rect card{std::round((W - w) / 2), std::round(std::max(24.0f, (H - h) / 2)), w, h};
    cv.fill(card, col(app.panel == PanelKind::Color ? app.c->surface : app.c->bg), t::kRadiusGroup);  // forms: their sections on it
    cv.stroke(card, col(app.c->field_border), 1, t::kRadiusGroup);
    // Its title clearly over its sections' headings (headline, 15): 20, centred on the close button (y 30).
    constexpr t::TypeStyle kPanelTitle = {20.0f, 26.0f, 700, false, t::Family::Jost, false, 0.0f};
    reader_text({card.x + pad, card.y + 17, inner - 40, kPanelTitle.lineHeight}, panel_title(app.panel), 1);
    cv.text(fit(panel_title(app.panel), kPanelTitle, inner - 40), kPanelTitle,
            {card.x + pad, card.y + 17, inner - 40, kPanelTitle.lineHeight}, col(app.c->label));
    // Its close button: an ✕.
    const Rect close{card.right() - pad - 28, card.y + 16, 28, 28};
    if (pointer_in(close))
        cv.fill(close, col(app.c->control_hover), t::kRadiusControl);
    cv.path("M4 4L12 12M12 4L4 12", {close.x + 6, close.y + 6, 16, 16}, 16, col(app.c->label), 1.6f);
    if (focused(kPanelClose) && app.focusOption != 1)  // option 1: the panel's Done (the colour panel), a stop of its own
        focus_ring(close, t::kRadiusControl);
    app.hits.push_back({kPanelClose, close, -1, tr(L"Close (Esc)")});
    // The content, scrolled.
    const Rect body{card.x + pad, card.y + headerH, inner, h - headerH - pad};
    app.panelBody = body;
    app.panelScrollMax = std::max(0.0f, contentH - body.h);
    app.panelScroll = std::clamp(app.panelScroll, 0.0f, app.panelScrollMax);
    app.panelCard = card;
    // Drawn clipped to the body widened by a focus ring's reach at the sides and the bottom (into the card's padding), so a
    // focused control at an edge keeps its whole ring; the hits stay the body's.
    constexpr float kRingReach = 6;
    cv.push_clip({body.x - kRingReach, body.y, body.w + 2 * kRingReach, body.h + kRingReach});
    const size_t firstHit = app.hits.size();
    panel_content(app.panel, body.x, body.y - app.panelScroll, body.w, true);
    // Its Tab order: every control of it, the ones scrolled out of sight too (Tab brings each into view, input.cpp).
    app.panelStops.assign(app.hits.begin(), app.hits.end());
    app.panelStopsBegin = firstHit;
    app.panelStopsEnd = app.panelStops.size();
    clip_hits_since(firstHit, body);  // a row scrolled under the header never takes the close button's click
    cv.pop_clip();
    // Where the content is, when it scrolls: a thumb in the card's right padding, a fade at a cut edge, as wide as what
    // was drawn; under the bottom fade, the clip's extra reach for a ring covered in the panel's colour (else the
    // content shows again there at full strength).
    const uint32_t panelBg = app.panel == PanelKind::Color ? app.c->surface : app.c->bg;
    scroll_marks({body.x - kRingReach, body.y, body.w + 2 * kRingReach, body.h}, app.panelScroll, app.panelScrollMax, panelBg,
                 card.right() - pad / 2 - 1.5f, kScrollPanel);
    if (app.panelScroll < app.panelScrollMax - 0.5f)
        cv.fill({body.x - kRingReach, body.bottom(), body.w + 2 * kRingReach, kRingReach}, col(panelBg));
    mod_details_overlay();  // over the Settings panel; only it answers while open
}

}  // namespace simqvfr::launcher::ui::win
