// The foveation preview (the Picture tab's Preview card: the left eye, both, or the right), its legend and readouts.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include <windows.h>

#include "../launch_plan.h"
#include "../settings.h"
#include "../../games/game.h"
#include "window_state.h"
#include "controls.h"
#include "form.h"

namespace simqvfr::launcher::ui::win {

namespace {

// One eye, a schematic, at (x, y), width w; `right`: the right eye, its crop mirrored (the outer side is the temple's,
// so on the right). The focus shape's points are the screen's in both eyes, as the compositor draws them; with a custom
// shape they are handles (kShapeCanvas: click the area to add one, drag one, right-click one to remove it). Returns its
// height.
float preview_eye(float x, float y, float w, bool draw, bool right) {
    const Readouts ro = readouts(app.s, app.runtime);
    const bool known = app.runtime.known();
    // The whole eye (the FOV crop is drawn over it); without a recommended size, the kit's example
    // aspect (2584 x 2160) shapes the drawing.
    const Size outer = known ? ro.runtime : Size{2584, 2160};
    const float W = 320, H = std::round(W * outer.height / std::max(1, outer.width)), k = w / W;
    const float frameH = H * k;
    if (draw) {
        const Rect frame{x, y, w, frameH};
        ComPtr<ID2D1RoundedRectangleGeometry> clip;
        app.canvas.factory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(frame.d2d(), t::kRadiusGroup, t::kRadiusGroup), &clip);
        ComPtr<ID2D1Layer> layer;
        ID2D1RenderTarget* rt = app.canvas.target();
        rt->CreateLayer(&layer);
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clip.Get()), layer.Get());
        const auto R = [&](float rx, float ry, float rw, float rh) { return Rect{x + rx * k, y + ry * k, rw * k, rh * k}; };
        const bool eye = app.s.eyeTracking && !eye_warning();
        const float fw = W * app.s.width / 100, fh = H * app.s.height / 100;
        // Centred on the lens in both modes (eye tracked: looking straight ahead), moved by the offset, roughly:
        // about 100 degrees of view across and top to bottom.
        const float gx = 0.5f + app.s.offset.for_mode_x(app.s.eyeTracking) / 100.0f,
                    gy = 0.5f - app.s.offset.for_mode(app.s.eyeTracking) / 100.0f;
        // The kept view (the left eye: its outer side is on the left); the focus region stays inside it.
        const bool cropHere = game_has(&games::GameFeatures::fovCrop);  // none for a game without the crop
        const int temple = cropHere && app.s.crop_width() < 1 ? app.s.cropOuter : 0,
                  nose = cropHere && app.s.crop_width() < 1 ? app.s.cropInner : 0;
        const float cl = W * static_cast<float>(right ? nose : temple) / 100,
                    cr = W * static_cast<float>(right ? temple : nose) / 100,
                    ct = H * static_cast<float>(cropHere && app.s.crop_height() < 1 ? app.s.cropTop : 0) / 100,
                    cb = H * static_cast<float>(cropHere && app.s.crop_height() < 1 ? app.s.cropBottom : 0) / 100;
        const float fx = std::clamp(gx * W - fw / 2, cl, std::max(cl, W - cr - fw)),
                    fy = std::clamp(gy * H - fh / 2, ct, std::max(ct, H - cb - fh));
        // Grid cell size shows pixel density: 8 in the periphery, 8 / ratio in the focus region.
        const double ratio = ro.focusDensity * 100 / app.s.outer;
        const float pc = 8, fc = std::clamp(static_cast<float>(pc / std::max(0.01, ratio)), 2.0f, 8.0f);
        app.canvas.fill(R(0, 0, W, H), col(app.c->preview_periphery));
        for (float gxl = 0; gxl <= W; gxl += pc)
            app.canvas.line(x + gxl * k, y, x + gxl * k, y + frameH, col(app.c->preview_canvas), 0.6f * k);
        for (float gyl = 0; gyl <= H; gyl += pc)
            app.canvas.line(x, y + gyl * k, x + w, y + gyl * k, col(app.c->preview_canvas), 0.6f * k);
        // Feather: the focus region fades in over feather % of its size, as the compositor blends it;
        // its corners rounded by corner % of half the shorter side, or with a custom shape, the outline through its
        // points (focus_shape.h; its feather drawn as the outline shrunk toward the box's middle).
        const float band = std::min(fw, fh) * app.s.feather / 100.0f;
        const bool custom = app.s.shape.custom;
        const int points = std::clamp(app.s.shape.count, kFocusPointsMin, kFocusPointsMax);
        const float corner = custom ? 0.0f : std::min(fw, fh) / 2 * app.s.corner / 100.0f;
        const auto point_at = [&](int i, float sx, float sy) {  // point i on screen, the box scaled by sx, sy
            const FocusPoint q = clamp_focus_point(app.s.shape.points[i]);
            return D2D1_POINT_2F{x + (fx + fw / 2 + q.x / 100.0f * fw * sx) * k, y + (fy + fh / 2 - q.y / 100.0f * fh * sy) * k};
        };
        const auto quad = [&](float in) {  // the custom shape, `in` from the box's edges across and down
            ComPtr<ID2D1PathGeometry> path;
            app.canvas.factory()->CreatePathGeometry(&path);
            ComPtr<ID2D1GeometrySink> sink;
            path->Open(&sink);
            sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);  // even-odd, as the shader's crossings
            const float sx = (fw - 2 * in) / fw, sy = (fh - 2 * in) / fh;
            for (int i = 0; i < points; ++i) {
                const D2D1_POINT_2F p = point_at(i, sx, sy);
                if (i == 0)
                    sink->BeginFigure(p, D2D1_FIGURE_BEGIN_FILLED);
                else
                    sink->AddLine(p);
            }
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            return path;
        };
        const int steps = band > 0.5f ? 6 : 1;
        for (int i = 0; i < steps; ++i) {
            const float in = band * i / steps, alpha = steps == 1 ? 1.0f : static_cast<float>(i + 1) / steps;
            if (custom)
                app.canvas.fill(quad(in).Get(), col(app.c->preview_focus, alpha));
            else
                app.canvas.fill(R(fx + in, fy + in, fw - 2 * in, fh - 2 * in), col(app.c->preview_focus, alpha),
                                std::max(0.0f, corner - in) * k);
        }
        // The focus region's finer grid (the kit's focus pattern), on its own grid origin, inside its shape.
        ComPtr<ID2D1Geometry> shape;
        if (custom) {
            shape = quad(0);
        } else {
            ComPtr<ID2D1RoundedRectangleGeometry> box;
            app.canvas.factory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(R(fx, fy, fw, fh).d2d(), corner * k, corner * k), &box);
            shape = box;
        }
        ComPtr<ID2D1Layer> focusLayer;
        rt->CreateLayer(&focusLayer);
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), shape.Get()), focusLayer.Get());
        for (float lx = fx; lx <= fx + fw; lx += fc)
            app.canvas.line(x + lx * k, y + fy * k, x + lx * k, y + (fy + fh) * k, col(app.c->preview_periphery), 0.4f * k);
        for (float ly = fy; ly <= fy + fh; ly += fc)
            app.canvas.line(x + fx * k, y + ly * k, x + (fx + fw) * k, y + ly * k, col(app.c->preview_periphery), 0.4f * k);
        rt->PopLayer();
        if (app.s.outline && custom)
            app.canvas.stroke(quad(1).Get(), col(overlay(static_cast<int>(app.s.color))), 2 * k);
        else if (app.s.outline)
            app.canvas.stroke(R(fx, fy, fw, fh), col(overlay(static_cast<int>(app.s.color))), 2 * k, corner * k);
        if (custom) {
            // The box the points live in, outlined faintly, and each point a handle (the picked one filled, numbered); the area
            // and the handles are hit areas (the handles on top: pushed last, found first).
            const int side = right ? 1 : 0;
            const Rect box = R(fx, fy, fw, fh);
            app.shapeBox[side] = box;
            // The area's outline a little stronger under the pointer (a click there adds a point) or while dragged in.
            const bool boxHover = pointer_in(box) && app.hover == kShapeCanvas &&
                                  app.hoverOption == side * kShapeCanvasEye + kShapeCanvasBox;
            const bool dragged = app.dragging == kShapeCanvas;
            app.canvas.stroke(box, col(app.c->preview_label, boxHover || dragged ? 0.6f : 0.35f), 1);
            app.hits.push_back({kShapeCanvas, box, side * kShapeCanvasEye + kShapeCanvasBox, {},
                                tr(L"Focus shape: click to add a point")});
            const bool whole = app.shapePoint == kFocusWholeShape;  // every handle filled, none numbered
            const int picked = std::clamp(app.shapePoint, 0, points - 1);
            const t::TypeStyle number{9 * std::max(k, 1.0f), 11 * std::max(k, 1.0f), 600, false};
            for (int i = 0; i < points; ++i) {
                const D2D1_POINT_2F p = point_at(i, 1, 1);
                const bool held = whole || i == picked;
                const float r = held ? 6.0f : 4.5f;
                // A soft accent halo: under the pointer, stronger while the point (or the whole shape) is dragged.
                const bool grabbed = dragged && held;
                const bool over = pointer_in(Rect{p.x - 8, p.y - 8, 16, 16}) && app.hover == kShapeCanvas &&
                                  app.hoverOption == side * kShapeCanvasEye + i;
                if (grabbed || over)
                    app.canvas.circle(p.x, p.y, r + 4, col(app.c->accent, grabbed ? 0.22f : 0.14f), true, 0);
                app.canvas.circle(p.x, p.y, r, col(held ? app.c->accent : app.c->preview_label), true, 0);
                app.canvas.circle(p.x, p.y, r, col(app.c->preview_canvas), false, 1.2f);
                if (held && !whole)
                    app.canvas.text(std::to_wstring(i + 1), number, {p.x + 7, p.y - 14, 20, 12}, col(app.c->preview_label),
                                    Align::Leading, false);
                app.hits.push_back({kShapeCanvas, Rect{p.x - 8, p.y - 8, 16, 16}, side * kShapeCanvasEye + i, {},
                                    trf(L"Point {n}", {{L"n", std::to_wstring(i + 1)}})});
            }
        }
        // The cropped edges, as the headset shows them; with the helmet, its rim reaches into the view.
        const bool helmet = app.s.helmet.on && game_has(&games::GameFeatures::helmet);
        const float rim = helmet ? H * app.s.helmet.rim / 100.0f : 0;
        const Color cropped = col(app.c->preview_canvas, helmet ? 1.0f : 0.9f);
        app.canvas.fill(R(0, 0, W, ct + rim), cropped);
        app.canvas.fill(R(0, H - cb - rim, W, cb + rim), cropped);
        app.canvas.fill(R(0, ct, cl + rim, H - ct - cb), cropped);
        app.canvas.fill(R(W - cr - rim, ct, cr + rim, H - ct - cb), cropped);
        if (eye) {
            const float cx = x + gx * W * k, cy = y + gy * H * k;
            const Color label = col(app.c->preview_label);
            app.canvas.circle(cx, cy, 5 * k, label, false, 1.2f * k);
            app.canvas.line(cx - 9 * k, cy, cx - 5 * k, cy, label, 1.2f * k);
            app.canvas.line(cx + 5 * k, cy, cx + 9 * k, cy, label, 1.2f * k);
            app.canvas.line(cx, cy - 9 * k, cx, cy - 5 * k, label, 1.2f * k);
            app.canvas.line(cx, cy + 5 * k, cx, cy + 9 * k, label, 1.2f * k);
        }
        const t::TypeStyle tiny{9.5f * k, 12 * k, 400, false};
        if (known) {
            app.canvas.text(trf(L"Focus {size}", {{L"size", dims(ro.focus)}}), tiny, R(fx + 6, fy + 4, W - fx - 6, 12),
                            col(app.c->preview_label), Align::Leading, false);
            app.canvas.text(trf(L"Periphery {size}", {{L"size", dims(ro.outer)}}), tiny,
                            R(cl + 8, H - cb - 17, W - cl - cr - 16, 12), col(app.c->preview_label), Align::Leading, false);
        }
        rt->PopLayer();
        app.canvas.stroke(frame, col(app.c->separator), 0.5f, t::kRadiusGroup);
    }
    return frameH;
}

}  // namespace

// The foveation preview at (x, y), width w: the left eye, the right eye, or both side by side, each named under it
// (the Preview card's Eye choice, app.previewEye). Returns its height.
float preview(float x, float y, float w, bool draw) {
    if (app.previewEye != 1)
        return preview_eye(x, y, w, draw, app.previewEye == 2);
    const float gap = 12, half = std::floor((w - gap) / 2);
    const float h = preview_eye(x, y, half, false, false);
    if (draw) {
        preview_eye(x, y, half, true, false);
        preview_eye(x + half + gap, y, half, true, true);
        app.canvas.text(fit(tr(L"Left eye"), t::kSubheadline, half), t::kSubheadline, {x, y + h + 4, half, 16},
                        col(app.c->label_secondary), Align::Center);
        app.canvas.text(fit(tr(L"Right eye"), t::kSubheadline, half), t::kSubheadline,
                        {x + half + gap, y + h + 4, half, 16}, col(app.c->label_secondary), Align::Center);
    }
    return h + 4 + 16;
}

// What the foveation preview's two marks mean. Returns its height.
float preview_legend(float x, float y, float w, bool draw) {
    if (draw) {
        const Rect focusKey{x, y + 3, 10, 10};
        app.canvas.fill(focusKey, col(app.c->preview_focus), 2);
        app.canvas.stroke(focusKey, col(app.c->accent), 1, 2);
        const std::wstring focusText =
            app.s.eyeTracking && !eye_warning() ? tr(L"Focus, follows your eyes") : tr(L"Focus, fixed");
        const float fw = std::ceil(app.canvas.measure(focusText, t::kSubheadline));
        app.canvas.text(focusText, t::kSubheadline, {x + 16, y, fw + 2, 16}, col(app.c->label_secondary));
        // Not rendered after the longer of the two focus texts, so it stays put when Foveated mode or the tracker changes.
        const float longest = std::max(std::ceil(app.canvas.measure(tr(L"Focus, follows your eyes"), t::kSubheadline)),
                                       std::ceil(app.canvas.measure(tr(L"Focus, fixed"), t::kSubheadline)));
        const float cx = x + 16 + longest + t::kSpace4;
        app.canvas.fill({cx, y + 3, 10, 10}, col(app.c->preview_canvas), 2);
        app.canvas.stroke({cx, y + 3, 10, 10}, col(app.c->label_muted), 1, 2);
        const float restW = std::max(0.0f, x + w - cx - 16);
        app.canvas.text(fit(tr(L"Not rendered"), t::kSubheadline, restW), t::kSubheadline, {cx + 16, y, restW, 16},
                        col(app.c->label_secondary));
    }
    return 16;
}

// A label and its value on one line, the value trailing. Returns the line's height.
float readout(float x, float y, float w, const std::wstring& name, const std::wstring& value, bool draw,
              const std::wstring& of) {
    if (draw) {
        reader_text({x, y, w, 20}, name + L": " + value + (of.empty() ? L"" : L" " + of));
        app.canvas.text(fit(name, t::kBody, w / 2 - 4), t::kBody, {x, y, w / 2, 20}, col(app.c->label_secondary));
        const float ow = of.empty() ? 0 : std::ceil(app.canvas.measure(of, t::kBody)) + 2;
        app.canvas.text(value, t::kBody, {x + w / 2, y, w / 2 - ow - (of.empty() ? 0 : 4), 20}, col(app.c->label), Align::Trailing);
        if (!of.empty())
            app.canvas.text(of, t::kBody, {x + w - ow, y, ow, 20}, col(app.c->label_muted), Align::Trailing);
    }
    return 20;
}

namespace {

// A share as a bar under a readout: its whole length a 2px line in field-border (3:1, as a slider's track), the share
// filled over it; `known` false (no value yet): nothing, as an empty bar reads as something that failed. Returns its
// height.
float meter(float x, float y, float w, double share, uint32_t color, bool draw, bool known = true) {
    if (draw && known) {
        app.canvas.fill({x, y + 2, w, 2}, col(app.c->control_border));
        const float f = static_cast<float>(std::clamp(share, 0.0, 1.0));
        if (f > 0)
            app.canvas.fill({x, y, std::max(6.0f, w * f), 6}, col(color));
    }
    return 6;
}

}  // namespace

// A group label (the sidebar's, a card's), in kFootnote. Returns its height.
float eyebrow(float x, float y, float w, const std::wstring& text, bool draw) {
    if (draw)
        app.canvas.text(text, t::kFootnote, {x, y, w, t::kFootnote.lineHeight}, col(app.c->label_muted));
    return t::kFootnote.lineHeight;
}

// The foveation preview's numbers: each view's size, then the pixels and VRAM against what the headset would draw.
float readouts_card(float x, float y, float w, bool draw) {
    const Readouts ro = readouts(app.s, app.runtime);
    const bool known = app.runtime.known();
    const std::wstring dash = L"—";
    float h = eyebrow(x, y, w, tr(L"Per eye"), draw) + t::kSpace2;
    h += readout(x, y + h, w, tr(L"Headset"), known ? dims(ro.runtime) : dash, draw) + 6;
    h += readout(x, y + h, w, tr(L"Periphery view"), known ? dims(ro.outer) : dash, draw) + 6;
    h += readout(x, y + h, w, tr(L"Focus view"), known ? dims(ro.focus) : dash, draw) + 6;
    h += readout(x, y + h, w, tr(L"Centre sharpness"),
                 ro.centerPpd > 0 ? std::to_wstring(std::lround(ro.centerPpd)) + L" PPD" : dash, draw);
    h += t::kSpace3;
    if (draw)
        app.canvas.line(x, y + h, x + w, y + h, col(app.c->separator), 1);
    h += t::kSpace3;
    char mp[24], of[24];
    std::snprintf(mp, sizeof(mp), "%.2f M", ro.pixels / 1e6);
    std::snprintf(of, sizeof(of), "%.2f M", ro.runtimePixels / 1e6);
    h += readout(x, y + h, w, tr(L"Pixels per frame"), known ? widen(mp) : dash, draw,
                 known ? trf(L"of {total}", {{L"total", widen(of)}}) : L"") + 6;
    h += meter(x, y + h, w, known && ro.runtimePixels > 0 ? ro.pixels / ro.runtimePixels : 0, app.c->accent_fill, draw) + 6;
    if (known) {
        const int savedPercent = static_cast<int>(std::lround(ro.saved * 100));
        const std::wstring saved =
            savedPercent >= 0
                ? trf(L"{percent} fewer pixels than full resolution",
                      {{L"percent", std::to_wstring(savedPercent) + L"%"}})
                : trf(L"{percent} more pixels than full resolution",
                      {{L"percent", std::to_wstring(-savedPercent) + L"%"}});
        if (draw)
            app.canvas.text(saved, t::kCallout, {x, y + h, w, 17}, col(savedPercent >= 0 ? app.c->success : app.c->warning));
        h += 17;
    }
    // VRAM, scaled from the last QVFR launch's measurement (settings.h's vram_estimate).
    const VramEstimate vram = vram_estimate(app.s, ro, app.runtime);
    h += t::kSpace4;
    char gb[24], budget[24] = "";
    std::snprintf(gb, sizeof(gb), "%.1f GB", vram.mb / 1024);
    if (vram.budgetMb > 0)
        std::snprintf(budget, sizeof(budget), "%.1f GB", vram.budgetMb / 1024);
    const bool vramKnown = known && vram.mb > 0;
    const std::wstring ofBudget = vramKnown && budget[0] ? trf(L"of {total}", {{L"total", widen(budget)}}) : L"";
    // No measurement yet: said in words, not a dash that reads as a broken value.
    const std::wstring vramText = vramKnown ? widen(gb) : std::wstring(tr(L"Not measured yet"));
    h += readout(x, y + h, w, tr(L"VRAM, estimated"), vramText, draw, ofBudget) + 6;
    const double share = vram.budgetMb > 0 ? vram.mb / vram.budgetMb : 0;
    h += meter(x, y + h, w, vramKnown ? share : 0,
               share > 0.9 ? app.c->danger : share > 0.75 ? app.c->warning : app.c->accent_fill, draw, vramKnown);
    return h;
}

}  // namespace simqvfr::launcher::ui::win
