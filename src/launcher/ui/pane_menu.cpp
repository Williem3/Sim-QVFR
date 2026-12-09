// The placement preview (the Headset tab's Placement card: the settings menu and the overlay, dragged where they
// float, with its caption and readouts), and the old pages' preview column.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>

#include <windows.h>

#include "../launch_plan.h"
#include "window_state.h"
#include "controls.h"
#include "form.h"

namespace simqvfr::launcher::ui::win {

namespace {

// Angular size of a panel: its height in degrees for a width in degrees, at any distance.
float panel_height_deg(int widthDeg, float aspect) {
    constexpr float kRad = 3.14159265f / 180;
    return 2 * std::atan(std::tan(widthDeg * kRad / 2) * aspect) / kRad;
}

float menu_height_deg(int widthDeg) { return panel_height_deg(widthDeg, kMenuAspect); }

float osd_height_deg(int widthDeg) { return panel_height_deg(widthDeg, static_cast<float>(kOsdHeight) / kOsdWidth); }

float clock_height_deg(int widthDeg) { return panel_height_deg(widthDeg, static_cast<float>(kClockHeight) / kClockWidth); }

std::wstring degrees(int v, const wchar_t* plus, const wchar_t* minus) {
    // `plus` and `minus` are whole texts with {degrees} ("{degrees} right"), marked with I18N where they are passed.
    return v == 0 ? L"0°" : trf(v > 0 ? plus : minus, {{L"degrees", std::to_wstring(std::abs(v)) + L"°"}});
}

}  // namespace

// The settings menu's place (Headset menu pane) at (x, y), width w: a kRefFovX x kRefFovY view in
// degrees with the panel, drawn in its own colours, where it floats. Returns its height.
float placement_preview(float x, float y, float w, bool draw) {
    const float k = w / kRefFovX, frameH = std::round(kRefFovY * k);
    const Rect frame{x, y, w, frameH};
    const float pw = app.s.menuWidth * k, ph = menu_height_deg(app.s.menuWidth) * k;
    const float pcx = x + (kRefFovX / 2 + app.s.menuYaw) * k, pcy = y + (kRefFovY / 2 - app.s.menuPitch) * k;
    const Rect panel{pcx - pw / 2, pcy - ph / 2, pw, ph};
    if (draw) {
        app.placeFrame = frame;
        ComPtr<ID2D1RoundedRectangleGeometry> clip;
        app.canvas.factory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(frame.d2d(), t::kRadiusGroup, t::kRadiusGroup), &clip);
        ComPtr<ID2D1Layer> layer;
        ID2D1RenderTarget* rt = app.canvas.target();
        rt->CreateLayer(&layer);
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clip.Get()), layer.Get());
        app.canvas.fill(frame, col(app.c->preview_periphery));
        // A 10° grid, with the horizon and straight ahead stronger.
        for (float d = 10; d < kRefFovX; d += 10)
            app.canvas.line(x + d * k, y, x + d * k, y + frameH, col(app.c->preview_canvas), 0.6f);
        for (float d = 10; d < kRefFovY; d += 10)
            app.canvas.line(x, y + d * k, x + w, y + d * k, col(app.c->preview_canvas), 0.6f);
        const float cx = x + w / 2, cy = y + frameH / 2;
        const Color axis = col(app.c->preview_label, 0.35f);
        app.canvas.line(cx, y, cx, y + frameH, axis, 1);
        app.canvas.line(x, cy, x + w, cy, axis, 1);
        app.canvas.circle(cx, cy, 5, col(app.c->preview_label, 0.8f), false, 1.2f);
        // The panel as the headset shows it: title, resolution line, the settings rows (the first
        // selected) and the hint, in its own colours (in panel pixels, 1024 x 972).
        const bool active = app.dragging == kMenuPanel;
        // Under the pointer (and on top there): its edge in a faint accent, before it is held.
        const auto over = [](Ctl id, const Rect& r) {
            return pointer_in(r) && app.hover == id && app.hoverOption == 1;
        };
        const bool menuOver = !active && over(kMenuPanel, panel);
        app.canvas.fill({panel.x, panel.y + 2, panel.w, panel.h}, {0, 0.35f}, 4);
        app.canvas.fill(panel, col(kMenuBackground, 0.92f), 4);
        const float m = pw * 36 / 1024, u = ph / 972;
        const auto bar = [&](float bx, float by, float bw, float bh, Color c) {
            app.canvas.fill({panel.x + bx, panel.y + by * u, bw, std::max(1.5f, bh * u)}, c, 1);
        };
        bar(m, 30, pw * 0.42f, 34, col(kMenuLabel));
        bar(m, 100, pw * 0.36f, 22, col(kMenuDim));
        bar(pw / 2, 100, pw * 0.3f, 22, col(kMenuLabel, 0.8f));
        for (int i = 0; i < 11; ++i) {
            const float ry = 200 + 50.0f * i;
            if (i == 0)
                app.canvas.fill({panel.x + m * 0.55f, panel.y + (ry - 8) * u, pw - 1.1f * m, 50 * u}, col(kMenuHighlight), 1);
            bar(m, ry + 8, pw * (0.22f + 0.04f * (i % 3)), 18, col(kMenuLabel, 0.85f));
            const float vw = pw * 0.12f;
            bar(pw - m - vw, ry + 8, vw, 18, col(kMenuLabel, 0.85f));
        }
        bar(m, 880, pw * 0.6f, 14, col(kMenuDim, 0.7f));
        app.canvas.stroke(panel, col(active || menuOver ? app.c->accent : app.c->preview_label,
                              active ? 1 : menuOver ? 0.7f : 0.45f),
                          active ? 1.5f : menuOver ? 1 : 0.75f, 4);
        if (focused(kMenuPanel))
            focus_ring(panel, 4);
        // The performance overlay, when it is on: four number tiles, the frame-time strip and its cells.
        Rect card{};
        if (app.s.osd.enabled) {
            // [osd] style=compact: the slim row, at the full card's pixels per degree (layer/overlay.cpp osd_place).
            const bool compact = app.s.osd.compact && !app.s.osd.abTable;
            const float pw0 = static_cast<float>(compact ? kOsdCompactWidth : kOsdWidth),
                        ph0 = static_cast<float>(compact ? kOsdCompactHeight : kOsdHeight);
            const float cw = app.s.osd.width * k * pw0 / kOsdWidth,
                        ch = compact ? cw * ph0 / pw0 : osd_height_deg(app.s.osd.width) * k;
            const float ccx = x + (kRefFovX / 2 + app.s.osd.yaw) * k, ccy = y + (kRefFovY / 2 - app.s.osd.pitch) * k;
            card = {ccx - cw / 2, ccy - ch / 2, cw, ch};
            const bool held = app.dragging == kOsdPanel, cardOver = !held && over(kOsdPanel, card);
            const float r = std::max(2.0f, cw * 32 / pw0), cu = cw / pw0, cv = ch / ph0;
            app.canvas.fill({card.x, card.y + 2, card.w, card.h}, {0, 0.35f}, r);
            app.canvas.fill(card, col(kOsdCard, 0.9f), r);
            const auto block = [&](float bx, float by, float bw, float bh, Color c) {
                app.canvas.fill({card.x + bx * cu, card.y + by * cv, std::max(1.0f, bw * cu), std::max(1.0f, bh * cv)}, c, 1);
            };
            for (int i = 0; i < 3 && compact; ++i) {  // three numbers, green, the clock at the end
                const float tx = 28 + i * 200.0f;
                block(tx, 14, 70, 14, col(kMenuDim, 0.8f));
                block(tx, 48, 110, 50, col(kOsdGreen, 0.9f));
            }
            if (compact)
                block(kOsdCompactWidth - 110, 52, 82, 22, col(kMenuDim, 0.8f));
            for (int i = 0; i < 4 && !compact; ++i) {
                const float tx = 36 + i * 238.0f + (i ? 24 : 0);
                block(tx, 30, 90, 14, col(kMenuDim, 0.8f));
                block(tx, 58, 110.0f + 20 * (i % 2), 40, col(kMenuLabel));
                block(tx, 126, 120, 14, col(i == 3 ? kOsdYellow : kOsdGreen, 0.9f));
            }
            if (!compact) {
                block(36, 166, kOsdWidth - 72, 60, col(kOsdTrack));
                block(44, 184, kOsdWidth - 88, 36, col(kOsdGreen, 0.75f));
            }
            for (int i = 0; i < 6 && !compact; ++i) {
                const float cx2 = 36 + (i % 3) * 317.0f, cy2 = 244 + (i / 3) * 76.0f;
                block(cx2, cy2, 100, 12, col(kMenuDim, 0.8f));
                block(cx2, cy2 + 30, 150, 22, i % 3 == 1 || i == 5 ? col(kOsdGreen, 0.55f) : col(kMenuLabel, 0.85f));
            }
            app.canvas.stroke(card, col(held || cardOver ? app.c->accent : app.c->preview_label,
                                  held ? 1 : cardOver ? 0.7f : 0.45f),
                              held ? 1.5f : cardOver ? 1 : 0.75f, r);
            if (focused(kOsdPanel))
                focus_ring(card, r);
        }
        // The clock, when it is on: its card with the time as one white bar.
        Rect clock{};
        if (app.s.clock.enabled) {
            const float cw = app.s.clock.width * k, ch = clock_height_deg(app.s.clock.width) * k;
            const float ccx = x + (kRefFovX / 2 + app.s.clock.yaw) * k, ccy = y + (kRefFovY / 2 - app.s.clock.pitch) * k;
            clock = {ccx - cw / 2, ccy - ch / 2, cw, ch};
            const bool held = app.dragging == kClockPanel, clockOver = !held && over(kClockPanel, clock);
            const float r = std::max(2.0f, cw * 28 / kClockWidth);
            app.canvas.fill({clock.x, clock.y + 2, clock.w, clock.h}, {0, 0.35f}, r);
            app.canvas.fill(clock, col(kOsdCard, 0.9f), r);
            app.canvas.fill({clock.x + cw * 0.2f, clock.y + ch * 0.32f, cw * 0.6f, std::max(1.5f, ch * 0.36f)}, col(kMenuLabel), 1);
            app.canvas.stroke(clock, col(held || clockOver ? app.c->accent : app.c->preview_label,
                                  held ? 1 : clockOver ? 0.7f : 0.45f),
                              held ? 1.5f : clockOver ? 1 : 0.75f, r);
            if (focused(kClockPanel))
                focus_ring(clock, r);
        }
        rt->PopLayer();
        app.canvas.stroke(frame, col(app.c->separator), 0.5f, t::kRadiusGroup);
        // Each named for a screen reader: what dragging it places.
        app.hits.push_back({kMenuPanel, frame, 0, L"", tr(L"Placement area: the headset menu moves where you click")});  // empty space: the panel's centre jumps there
        app.hits.push_back({kMenuPanel, panel, 1, L"", tr(L"Headset menu position")});  // the panel: dragged from where it is held
        if (app.s.osd.enabled)
            app.hits.push_back({kOsdPanel, card, 1, L"", tr(L"Overlay position")});  // the overlay, over the menu
        if (app.s.clock.enabled)
            app.hits.push_back({kClockPanel, clock, 1, L"", tr(L"Clock position")});  // the clock, over both
    }
    return frameH;
}

// How to use the placement preview. Returns its height.
float placement_caption(float x, float y, float w, bool draw) {
    const bool osd = app.s.osd.enabled, clock = app.s.clock.enabled;
    const std::wstring caption =
        osd && clock ? tr(L"Drag the menu, the overlay or the clock to place it. Headsets’ fields of view vary.")
        : osd        ? tr(L"Drag the menu or the overlay to place it. Headsets’ fields of view vary.")
        : clock      ? tr(L"Drag the menu or the clock to place it. Headsets’ fields of view vary.")
                     : tr(L"Drag the panel to place it. Headsets’ fields of view vary.");
    const float ch = app.canvas.measure_height(caption, t::kSubheadline, w);
    if (draw)
        app.canvas.text(caption, t::kSubheadline, {x, y, w, ch + 2}, col(app.c->label_secondary), Align::Leading, false, true);
    return ch;
}

// The settings menu's place and size, in numbers.
float placement_readouts(float x, float y, float w, bool draw) {
    char size[48], metres[48], distance[16];
    std::snprintf(size, sizeof(size), "%d° × %d°", app.s.menuWidth, static_cast<int>(std::lround(menu_height_deg(app.s.menuWidth))));
    std::snprintf(metres, sizeof(metres), "%.2f m", 2 * kMenuDistance * std::tan(app.s.menuWidth * 3.14159265 / 360));
    std::snprintf(distance, sizeof(distance), "%.1f m", kMenuDistance);
    float h = eyebrow(x, y, w, tr(L"Headset menu"), draw) + t::kSpace2;
    h += readout(x, y + h, w, tr(L"Horizontal"),
                 degrees(app.s.menuYaw, I18N(L"{degrees} right"), I18N(L"{degrees} left")), draw) + 6;
    h += readout(x, y + h, w, tr(L"Vertical"), degrees(app.s.menuPitch, I18N(L"{degrees} up"), I18N(L"{degrees} down")),
                 draw) + 6;
    h += readout(x, y + h, w, tr(L"Panel size"), widen(size), draw) + 6;
    h += readout(x, y + h, w, tr(L"Panel width"), widen(metres), draw) + 6;
    h += readout(x, y + h, w, tr(L"Distance"), widen(distance), draw);
    return h;
}

}  // namespace simqvfr::launcher::ui::win
