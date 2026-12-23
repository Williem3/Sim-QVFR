// Settings > Streaming (a panel): the clean mirror for OBS, recording and streaming ([mirror], quad/mirror_settings.h;
// the layer's mirror/). Every game's, not in a game's copy or a profile; every key applies live (the layer re-reads
// [mirror] twice a second), so a running game follows a change at once.
#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

#include <windows.h>

#include "../settings.h"
#include "card.h"
#include "window_state.h"

namespace simqvfr::launcher::ui::win {

namespace {

// The Spout feed's sizes offered (its width; the height follows the 16:9 view).
constexpr int kFeedWidths[] = {1280, 1920, 2560, 3840};

// The offered size nearest the ini's (a hand-set width shows as the closest one).
int feed_index(int width) {
    int best = 0;
    for (int i = 1; i < static_cast<int>(std::size(kFeedWidths)); ++i)
        if (std::abs(kFeedWidths[i] - width) < std::abs(kFeedWidths[best] - width))
            best = i;
    return best;
}

std::wstring feed_name(int width) {
    return std::to_wstring(width) + L" × " + std::to_wstring(width * 9 / 16);
}

// Vector glyphs for the side-by-side output cards.
constexpr const char* kIconWindow = "M2 2.75h12v10.5H2zM2 5.75h12";
constexpr const char* kIconBolt = "M9.25 1.75L3.5 9h4.25l-1 5.25L12.5 7H8.25z";
constexpr float kStreamCardRadius = 6.0f;

float output_tile_height(const std::wstring& desc, float tileW) {
    return 12 + 24 + 8 + t::kBodyStrong.lineHeight + 3 +
           app.canvas.measure_height(desc, t::kCallout, std::max(60.0f, tileW - 24)) + 12;
}

void draw_output_tile(Ctl id, const Rect& r, const char* icon, const std::wstring& label, const std::wstring& desc,
                      bool on) {
    Canvas& cv = app.canvas;
    const uint32_t bg = on ? app.c->accent_fill : app.c->surface;
    const float bgAlpha = on ? (app.dark ? 0.12f : 0.08f) : 1.0f;
    cv.fill(r, col(bg, bgAlpha), kStreamCardRadius);
    cv.stroke(r, col(on ? app.c->accent_fill : app.c->card_border, on ? (app.dark ? 0.55f : 0.45f) : 1.0f), 1,
              kStreamCardRadius);
    if (pointer_in(r))
        cv.fill(r.inset(1, 1), col(app.c->control_hover, app.dark ? 0.25f : 0.35f), kStreamCardRadius - 1);
    const Rect ir{r.x + 12, r.y + 14, 16, 16};
    cv.path(icon, ir, 16, col(on ? app.c->accent : app.c->label_secondary), 1.5f);
    const Rect sw{r.right() - 12 - kSwitchW, r.y + 10, kSwitchW, kSwitchH};
    const int state = app.pressed == id && r.contains(app.mouseX, app.mouseY) ? 2 : pointer_in(r) ? 1 : 0;
    switch_track(sw, on, false, state);
    if (focused(id)) focus_ring(sw, t::kRadiusSwitch);
    const float ty = r.y + 44;
    cv.text(label, t::kBodyStrong, {r.x + 12, ty, r.w - 24, t::kBodyStrong.lineHeight}, col(app.c->label));
    const float dh = cv.measure_height(desc, t::kCallout, r.w - 24);
    cv.text(desc, t::kCallout, {r.x + 12, ty + t::kBodyStrong.lineHeight + 3, r.w - 24, dh + 2},
            col(app.c->label_secondary), Align::Leading, false, true);
    app.hits.push_back({id, r, -1, L"", label, on ? 1 : 0, desc});
    app.drawnLabels.push_back({label, app.drawingSection, r});
}

}  // namespace

int streaming_choice_items(Ctl id, std::vector<std::wstring>& items) {
    items.clear();
    if (id == kStreamEye) {
        items = {tr(L"Left"), tr(L"Right")};  // [mirror] eye's 0, 1
        return std::clamp(app.s.mirror.eye, 0, 1);
    }
    for (int w : kFeedWidths)
        items.push_back(feed_name(w));
    return feed_index(app.s.mirror.feedWidth);
}

void streaming_choose(Ctl id, int option) {
    if (id == kStreamEye)
        app.s.mirror.eye = std::clamp(option, 0, 1);
    else if (id == kStreamFeed)
        app.s.mirror.feedWidth = kFeedWidths[std::clamp(option, 0, static_cast<int>(std::size(kFeedWidths)) - 1)];
}

std::wstring streaming_summary() {
    const MirrorSettings& m = app.s.mirror;
    if (!m.on)
        return tr(L"Off. A clean, flat view of your headset for OBS, recording or streaming.");
    if (m.window && m.spout)
        return tr(L"On: the mirror window and the Spout2 feed.");
    if (m.window)
        return tr(L"On: the mirror window.");
    if (m.spout)
        return tr(L"On: the Spout2 feed.");
    return tr(L"On, but with no output: turn on the window or the Spout2 feed.");
}

float streaming_pane(float x, float y, float w, bool draw) {
    // Its rows under its own title, as Find a setting indexes it (search.cpp).
    const std::wstring section = app.drawingSection;
    app.drawingSection = tr(L"Streaming");
    Body b(x, y, w, draw);
    const MirrorSettings& m = app.s.mirror;
    const std::wstring masterLabel = tr(L"Streaming mirror"),
                       masterDesc =
                           tr(L"A clean, flat view of your headset for OBS: the focus area already blended in, no "
                              L"warped lenses. Part of Sim-QVFR’s signed layer, so it works online too.");
    // Master toggle hero card.
    const float masterH = checkbox_height(masterDesc, w - 28) + 24;
    b.custom(masterH, [&](const Rect& r) {
        const uint32_t bg = m.on ? app.c->accent_fill : app.c->surface;
        app.canvas.fill(r, col(bg, m.on ? (app.dark ? 0.12f : 0.08f) : 1.0f), kStreamCardRadius);
        app.canvas.stroke(r, col(m.on ? app.c->accent_fill : app.c->card_border, m.on ? 0.45f : 1.0f), 1,
                          kStreamCardRadius);
        checkbox(kStreamOn, r.inset(14, 12), m.on, masterLabel, masterDesc);
        // Make the hero card's outer padding clickable as well.
        for (auto it = app.hits.rbegin(); it != app.hits.rend(); ++it) {
            if (it->id == kStreamOn) {
                it->r = r;
                break;
            }
        }
    });
    const std::wstring windowLabel = tr(L"Mirror window"), spoutLabel = tr(L"Spout2 feed"), eyeLabel = tr(L"Eye"),
                       fovLabel = tr(L"Field of view"), feedLabel = tr(L"Feed size"), colorLabel = tr(L"Colour fix");
    b.reveal(kStreamOn, m.on, masterLabel, {windowLabel, spoutLabel, eyeLabel, fovLabel, feedLabel, colorLabel},
             [&](Body& r) {
                 const std::wstring winDesc =
                     tr(L"A desktop window named “Sim-QVFR Mirror”. In OBS: Window Capture, any capture method.");
                 const std::wstring spoutDesc =
                     tr(L"Full resolution straight from the GPU, no window needed. In OBS: Spout2 Capture, sender "
                        L"“Sim-QVFR” (the free obs-spout2 plugin).");
                 // Two side-by-side output toggle cards (stacked on narrow panes).
                 const bool sideBySide = w >= 420.0f;
                 constexpr float kGap = 10.0f;
                 if (sideBySide) {
                     const float tw = std::floor((w - kGap) / 2);
                     const float th = std::max(output_tile_height(winDesc, tw), output_tile_height(spoutDesc, tw));
                     r.custom(th, [&](const Rect& area) {
                         draw_output_tile(kStreamWindow, {area.x, area.y, tw, th}, kIconWindow, windowLabel, winDesc,
                                          m.window);
                         draw_output_tile(kStreamSpout, {area.x + tw + kGap, area.y, area.w - tw - kGap, th}, kIconBolt,
                                          spoutLabel, spoutDesc, m.spout);
                     });
                 } else {
                     r.custom(output_tile_height(winDesc, w), [&](const Rect& area) {
                         draw_output_tile(kStreamWindow, area, kIconWindow, windowLabel, winDesc, m.window);
                     });
                     r.custom(output_tile_height(spoutDesc, w), [&](const Rect& area) {
                         draw_output_tile(kStreamSpout, area, kIconBolt, spoutLabel, spoutDesc, m.spout);
                     });
                 }
                 // Unified controls card: Eye, Field of view, Feed size, Colour fix.
                 constexpr float kPadX = 14.0f, kPadY = 12.0f;
                 const auto fill_controls = [&](Body& in) {
                     std::vector<std::wstring> items;
                     const int eye = streaming_choice_items(kStreamEye, items);
                     in.segments(kStreamEye, eyeLabel, items, eye);
                     in.divider();
                     in.slider({kStreamFov, fovLabel, m.fov, L"°", L"", false, L"",
                                tr(L"How wide the view is (16:9). Smaller zooms in; it never goes wider than the "
                                   L"headset shows.")});
                     if (m.spout) {
                         in.divider();
                         const int feed = streaming_choice_items(kStreamFeed, items);
                         in.popup(kStreamFeed, feedLabel, items[static_cast<size_t>(feed)], items);
                     }
                     in.divider();
                     in.toggle(
                         kStreamColor, colorLabel, m.unormSrgb,
                         tr(L"Colours look darker or washed out compared with the headset? Turn this on. Only some "
                            L"games need it."));
                 };
                 Body measure(0, 0, w - 2 * kPadX, false);
                 fill_controls(measure);
                 const float ch = measure.height() + 2 * kPadY;
                 r.custom(ch, [&](const Rect& card) {
                     app.canvas.fill(card, col(app.c->surface), kStreamCardRadius);
                     app.canvas.stroke(card, col(app.c->card_border), 1, kStreamCardRadius);
                     Body in(card.x + kPadX, card.y + kPadY, card.w - 2 * kPadX, true);
                     fill_controls(in);
                 });
             });
    // Footer notes + Done button (returns to Settings when opened from there).
    const std::wstring footerNote =
        std::wstring(tr(L"Changes apply while you play. To record without the focus outline, turn the outline off in "
                        L"the headset menu.")) +
        L" " + tr(L"Not available in X-Plane yet (Vulkan).");
    const std::wstring doneLabel = tr(L"Done");
    const float doneW = std::max(84.0f, button_width(doneLabel));
    const float noteW = std::max(80.0f, w - doneW - 14);
    const float noteH = app.canvas.measure_height(footerNote, t::kSubheadline, noteW);
    const float footH = std::max(t::kControlHeight, noteH);
    b.custom(footH, [&](const Rect& r) {
        app.canvas.text(footerNote, t::kSubheadline, {r.x, r.y + (footH - noteH) / 2, noteW, noteH + 2},
                        col(app.c->label_muted), Align::Leading, false, true);
        reader_text({r.x, r.y, noteW, footH}, footerNote);
        button(kPanelClose, {r.right() - doneW, r.y + (footH - t::kControlHeight) / 2, doneW, t::kControlHeight},
               doneLabel, Btn::Secondary, nullptr, 1);
    });
    app.drawingSection = section;
    return b.height();
}

}  // namespace simqvfr::launcher::ui::win
