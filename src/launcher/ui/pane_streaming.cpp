// Settings > Streaming (a panel): the clean mirror for OBS, recording and streaming ([mirror], quad/mirror_settings.h;
// the layer's mirror.cpp). Every game's, not in a game's copy or a profile; every key applies live (the layer re-reads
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
    // Its rows' "More" and reveal keys under its own title, as Find a setting indexes it (search.cpp).
    const std::wstring section = app.drawingSection;
    app.drawingSection = tr(L"Streaming");
    Body b(x, y, w, draw);
    const MirrorSettings& m = app.s.mirror;
    b.toggle(kStreamOn, tr(L"Streaming mirror"), m.on,
             tr(L"A clean, flat view of your headset for OBS: the focus area already blended in, no warped lenses. Part "
                L"of Sim-QVFR’s signed layer, so it works online too."));
    const std::wstring windowLabel = tr(L"Mirror window"), spoutLabel = tr(L"Spout2 feed"), eyeLabel = tr(L"Eye"),
                       fovLabel = tr(L"Field of view"), feedLabel = tr(L"Feed size"), colorLabel = tr(L"Colour fix");
    b.reveal(kStreamOn, m.on, tr(L"Streaming mirror"), {windowLabel, spoutLabel, eyeLabel, fovLabel, feedLabel, colorLabel},
             [&](Body& r) {
                 r.toggle(kStreamWindow, windowLabel, m.window,
                          tr(L"A desktop window named “Sim-QVFR Mirror”. In OBS: Window Capture, any capture method."));
                 r.toggle(kStreamSpout, spoutLabel, m.spout,
                          tr(L"Full resolution straight from the GPU, no window needed. In OBS: Spout2 Capture, sender "
                             L"“Sim-QVFR” (the free obs-spout2 plugin)."));
                 std::vector<std::wstring> items;
                 const int eye = streaming_choice_items(kStreamEye, items);
                 r.segments(kStreamEye, eyeLabel, items, eye);
                 r.slider({kStreamFov, fovLabel, m.fov, L"°", L"", false, L"",
                           tr(L"How wide the view is (16:9). Smaller zooms in; it never goes wider than the headset shows.")});
                 if (m.spout) {
                     const int feed = streaming_choice_items(kStreamFeed, items);
                     r.popup(kStreamFeed, feedLabel, items[static_cast<size_t>(feed)], items);
                 }
                 r.more(tr(L"Colour"), {colorLabel}, [&](Body& more) {
                     more.toggle(kStreamColor, colorLabel, m.unormSrgb,
                                 tr(L"Colours look darker or washed out compared with the headset? Turn this on. Only some "
                                    L"games need it."));
                 });
                 r.note(tr(L"Changes apply while you play. To record without the focus outline, turn the outline off in "
                           L"the headset menu."));
                 r.note(tr(L"Not available in X-Plane yet (Vulkan)."));
             });
    app.drawingSection = section;
    return b.height();
}

}  // namespace simqvfr::launcher::ui::win
