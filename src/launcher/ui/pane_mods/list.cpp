// Mods in the launcher (src/launcher/ui/pane_mods/): the Settings panel, with its Mods section (Sim-QVFR's own,
// third-party, developer folder: a row per mod, its status in pills) and the app's own settings under it.
#include <algorithm>
#include <string>
#include <vector>

#include "../../mod_catalog.h"
#include "../../update_check.h"
#include "launcher_version.h"
#include "../../../games/game.h"
#include "../../../mod_api/mod_trust.h"
#include "../window_state.h"
#include "../card.h"
#include "../controls.h"
#include "internal.h"

namespace simqvfr::launcher::ui::win {

namespace {

// ---- The Settings panel's mods list and a mod's Details (drawn to Willie's mockups) ---------------------------------

constexpr const char* kIconCube = "M8 1.75l5.5 3.1v6.3L8 14.25l-5.5-3.1v-6.3zM2.5 4.85L8 8l5.5-3.15M8 8v6.25";
constexpr const char* kIconChevronRight = "M6 3.5L10.5 8 6 12.5";
constexpr const char* kIconChevronDown = "M3.5 6L8 10.5 12.5 6";
constexpr const char* kIconFolder = "M1.75 4.25v8h12.5v-6.5H7.5L6 4.25z";
constexpr const char* kIconUpload = "M8 11V2.75M4.75 6L8 2.75 11.25 6M2.75 10.5v2.75h10.5V10.5";

std::wstring mod_abbrev(const ModEntry& m) {
    if (m.games.size() > 1 && _wcsicmp(m.id.c_str(), L"scs") == 0) return L"SCS";
    if (!m.games.empty()) {
        std::string narrow;
        for (const wchar_t c : m.games.front()) narrow += c < 0x80 ? static_cast<char>(c) : '?';
        if (const games::GameInfo* g = games::game_by_id(narrow.c_str())) return rail_abbreviation(*g);
    }
    return L"";
}

t::Accent mod_tile_accent(const ModEntry& m) {
    if (!m.games.empty()) {
        std::string narrow;
        for (const wchar_t c : m.games.front()) narrow += c < 0x80 ? static_cast<char>(c) : '?';
        if (const games::GameInfo* g = games::game_by_id(narrow.c_str())) return game_accent(*g);
    }
    return {app.c->accent, app.c->accent_fill, app.c->on_accent, app.c->focus_ring};
}

}  // namespace

namespace pane_mods_impl {

// Strip a trailing " (experimental)" suffix for display only, so every experimental mod gets a uniform badge.
std::wstring clean_mod_title(const ModEntry& m, bool& experimental) {
    experimental = m.experimental;
    std::wstring name = m.name.empty() ? m.id : m.name;
    constexpr std::wstring_view kSuffix = L" (experimental)";
    if (name.size() > kSuffix.size()) {
        const std::wstring tail = name.substr(name.size() - kSuffix.size());
        if (_wcsicmp(tail.c_str(), kSuffix.data()) == 0) {
            name.resize(name.size() - kSuffix.size());
            experimental = true;
        }
    }
    return name;
}

// A game's full name from its id (a built-in game or one a mod adds), else the id.
std::wstring mod_game_name(const std::wstring& id) {
    std::string narrow;
    for (wchar_t c : id)
        narrow += c < 0x80 ? static_cast<char>(c) : '?';
    if (const games::GameInfo* g = games::game_by_id(narrow.c_str()))
        return g->name;
    return id;
}

}  // namespace pane_mods_impl

namespace {

std::wstring games_line(const ModEntry& m) {
    std::wstring line;
    for (const std::wstring& g : m.games)
        line += (line.empty() ? L"" : L", ") + mod_game_name(g);
    return line;
}

}  // namespace

namespace pane_mods_impl {

// A pill: its text in a tone's colour on that tone's tint. Tones: 0 green, 1 amber, 2 red, 3 grey, 4 muted text with a
// green icon (Official: a fact, not an alarm); `bare`: no fill; `outline`: subtle tinted outline (Experimental).
float pill(float x, float y, int tone, const std::wstring& text, const char* icon, bool bare, bool draw, bool outline) {
    const float iconW = icon ? 16.0f : 0.0f;
    const float padX = bare ? 4.0f : 9.0f;
    const float w = std::ceil(app.canvas.measure(text, t::kBadge)) + 2 * padX + iconW + 2;
    if (draw) {
        const uint32_t bg[] = {app.c->success_bg, app.c->warning_bg, app.c->danger_bg, app.c->segment_track, 0};
        const uint32_t fg[] = {app.c->success, app.c->warning, app.c->danger, app.c->label_secondary,
                               app.c->text_muted};
        if (outline && tone != 4) {
            app.canvas.fill({x, y, w, 22}, col(fg[tone], app.dark ? 0.07f : 0.08f), t::kRadiusControl);
            app.canvas.stroke({x, y, w, 22}, col(fg[tone], 0.36f), 1, t::kRadiusControl);
        } else if (!bare && tone != 4) {
            app.canvas.fill({x, y, w, 22}, col(bg[tone]), t::kRadiusControl);
            if (tone == 3) app.canvas.stroke({x, y, w, 22}, col(app.c->card_border), 1, t::kRadiusControl);
        }
        if (icon)
            app.canvas.path(icon, {x + padX, y + 5, 12, 12}, 16, col(tone == 4 ? app.c->success : fg[tone]), 1.6f);
        app.canvas.text(text, t::kBadge, {x + padX + iconW, y, w - 2 * padX - iconW, 22}, col(fg[tone]), Align::Center);
    }
    return w;
}

}  // namespace pane_mods_impl

namespace {

// The pills a mod's row shows: what loads, in short.
struct PillSpec {
    int tone;
    std::wstring text;
    const char* icon;
    bool bare;
    bool outline = false;
};

std::vector<PillSpec> row_pills(size_t i, bool omitSharedUnsigned = false) {
    const ModEntry& m = app.mods[i];
    const ModStatus& st = app.modStatus[i];
    bool experimental = false;
    clean_mod_title(m, experimental);
    std::vector<PillSpec> p;
    if (!m.error.empty()) {
        p.push_back({2, tr(L"Won’t load"), nullptr, false});
        return p;
    }
    if (m.patchesGameCode)  // whatever else it is: said first
        p.push_back({1, tr(L"Patches game code"), kIconWarn, false});
    if (experimental) p.push_back({1, tr(L"Experimental"), nullptr, false, true});
    if (m.developer) {
        p.push_back({1, tr(L"Developer folder, offline only"), nullptr, false});
        return p;
    }
    if (update_available(i))
        p.push_back({1, tr(L"Update available"), nullptr, false});
    switch (st.offline.trust) {
    case ModTrust::Official: p.push_back({4, tr(L"Official"), kIconCheck, true}); break;
    case ModTrust::FirstPartyUnsignedBuild:
        if (!omitSharedUnsigned)
            p.push_back(
                {3,
                 channel_named(SIM_QVFR_CHANNEL) == Channel::Nightly ? tr(L"Nightly, unsigned") : tr(L"Unsigned build"),
                 nullptr, false});
        break;
    case ModTrust::Community:
        p.push_back({0, tr(L"Approved"), kIconCheck, true});
        if (!st.facts.signatureTrusted)
            p.push_back({1, tr(L"Unsigned, offline only"), nullptr, false, true});
        else
            p.push_back(st.approval.online ? PillSpec{1, tr(L"Online allowed"), nullptr, false}
                                           : PillSpec{3, tr(L"Signed, offline"), nullptr, false});
        break;
    case ModTrust::Refused:
        if (st.approvable)
            p.push_back(st.approval.sha256.empty() ? PillSpec{1, tr(L"Needs approval"), nullptr, false}
                                                   : PillSpec{2, tr(L"File changed"), nullptr, false});
        else
            p.push_back({2, tr(L"Won’t load"), nullptr, false});
        break;
    }
    if (!m.version.empty()) p.push_back({3, trf(L"v{version}", {{L"version", m.version}}), nullptr, false});
    return p;
}

constexpr float kModRowH = 54;

// One group of the list ("Sim-QVFR's own", "Third-party"): its heading and caption, then its rows in a rounded card;
// each row shows a game-accent monogram tile, de-duplicated subtitle, uniform pills and a chevron.
void mod_group(Body& b, const std::wstring& title, const std::wstring& caption, const std::vector<size_t>& rows,
               bool showHeader = true, bool omitSharedUnsigned = false) {
    if (rows.empty())
        return;
    if (showHeader) {
        b.custom(t::kHeadline.lineHeight, [&](const Rect& r) {
            app.canvas.text(title, t::kHeadline, {r.x, r.y, r.w, r.h}, col(app.c->label));
            const float tw = std::ceil(app.canvas.measure(title, t::kHeadline));
            app.canvas.text(caption, t::kSubheadline, {r.x + tw + 10, r.y, r.w - tw - 10, r.h},
                            col(app.c->label_muted));
            reader_text(r, title + L". " + caption, 3);
        });
    }
    b.custom(kModRowH * static_cast<float>(rows.size()), [&](const Rect& box) {
        app.canvas.fill(box, col(app.c->surface), kModCardRadius);
        app.canvas.stroke(box, col(app.c->card_border), 1, kModCardRadius);
        for (size_t k = 0; k < rows.size(); ++k) {
            const size_t i = rows[k];
            const ModEntry& m = app.mods[i];
            const Rect row{box.x, box.y + kModRowH * static_cast<float>(k), box.w, kModRowH};
            if (pointer_in(row)) app.canvas.fill(row.inset(1, 1), col(app.c->control_hover, 0.55f), kModCardRadius - 1);
            if (k > 0)
                app.canvas.line(row.x + 14, row.y + 0.5f, row.right() - 14, row.y + 0.5f, col(app.c->separator), 1);
            draw_mod_tile(m, {row.x + 14, row.y + (kModRowH - 34) / 2, 34, 34});
            const std::vector<PillSpec> pills = row_pills(i, omitSharedUnsigned);
            float px = row.right() - 14 - 12;
            app.canvas.path(kIconChevronRight, {px, row.y + (kModRowH - 12) / 2, 12, 12}, 16, col(app.c->label_muted),
                            1.6f);
            px -= 10;
            std::wstring spoken;
            const float minTitleRight = row.x + 60 + 96;
            for (auto it = pills.rbegin(); it != pills.rend(); ++it) {
                const float w = pill(0, 0, it->tone, it->text, it->icon, it->bare, false, it->outline);
                // Keep the row title readable on narrow panes by dropping trailing non-critical pills when tight.
                if (it == pills.rbegin() && it->tone == 3 && !m.version.empty() && px - w < minTitleRight) {
                    spoken = it->text + (spoken.empty() ? L"" : L", " + spoken);
                    continue;
                }
                if (px - w < minTitleRight && !spoken.empty()) break;
                px -= w;
                pill(px, row.y + (kModRowH - 22) / 2, it->tone, it->text, it->icon, it->bare, true, it->outline);
                px -= 6;
                spoken = it->text + (spoken.empty() ? L"" : L", " + spoken);
            }
            bool experimental = false;
            const std::wstring name = clean_mod_title(m, experimental);
            const float tx = row.x + 60, tw = std::max(40.0f, px - tx - 8);
            app.canvas.text(fit(name, t::kBodyStrong, tw), t::kBodyStrong, {tx, row.y + 9, tw, 20}, col(app.c->label));
            const std::wstring games = games_line(m);
            std::wstring sub;
            if (!m.error.empty()) {
                sub = m.error;
            } else if (!games.empty() && _wcsicmp(games.c_str(), name.c_str()) != 0) {
                sub = games;
            } else if (mod_api::first_party_mod(m.id)) {
                sub = tr(L"Sim-QVFR official mod");
            } else if (!m.author.empty()) {
                sub = trf(L"by {author}", {{L"author", m.author}});
            }
            app.canvas.text(fit(sub, t::kSubheadline, tw), t::kSubheadline, {tx, row.y + 29, tw, 17},
                            col(app.c->label_secondary));
            reader_text(row, name + L". " + sub + L". " + spoken);
            app.hits.push_back({static_cast<Ctl>(kModDetails0 + static_cast<int>(i)), row, -1, {}, name});
            if (focused(static_cast<Ctl>(kModDetails0 + static_cast<int>(i))))
                focus_ring(row.inset(1, 1), kModCardRadius - 1);
        }
    });
}

}  // namespace

bool mod_update_available(size_t i) {
    return i < app.mods.size() && update_available(i);
}

void draw_mod_tile(const ModEntry& m, const Rect& r) {
    const t::Accent a = mod_tile_accent(m);
    const std::wstring abbr = mod_abbrev(m);
    app.canvas.fill(r, col(a.accent_fill, app.dark ? 0.16f : 0.12f), kModCardRadius);
    app.canvas.stroke(r, col(a.accent, app.dark ? 0.48f : 0.36f), 1, kModCardRadius);
    if (!abbr.empty()) {
        const t::TypeStyle style{abbr.size() >= 4 ? 10.5f : 12.0f, 16.0f, 800, false, t::Family::Jost, false, 0.0f};
        app.canvas.text(abbr, style, r, col(a.accent), Align::Center);
    } else {
        const float s = std::round(r.w * 0.46f);
        app.canvas.path(kIconCube, {r.x + (r.w - s) / 2, r.y + (r.h - s) / 2, s, s}, 16, col(a.accent), 1.5f);
    }
}

// The Mods tab of Settings (pane_settings.cpp dispatches here).
float settings_mods_tab(float x, float y, float w, bool draw) {
    if (!app.searchIndexing) {
        ensure_read();
        if (app.gamesIndex == 0 && draw) read_games_index();
    }
    Body b(x, y, w, draw);
    // Toolbar row: Rescan, Open the folder, Check for updates leading; Add mod… trailing.
    const std::vector<Body::ButtonSpec> tools = {{kModsReload, tr(L"Rescan"), Btn::Secondary, kIconReset},
                                                 {kModsOpenFolder, tr(L"Open the folder"), Btn::Secondary, kIconFolder},
                                                 {kModsCheck, tr(L"Check for updates"), Btn::Secondary},
                                                 {kModsAdd, tr(L"Add mod…"), Btn::Primary, kIconPlus}};
    float toolsW = 0;
    for (const Body::ButtonSpec& s : tools)
        toolsW += button_width(s.label) + (s.icon ? 24.0f : 0.0f) + (toolsW > 0 ? 6.0f : 0.0f);
    std::vector<Rect> places;
    {
        float bx = 0, by = 0;
        for (size_t k = 0; k < tools.size(); ++k) {
            const Body::ButtonSpec& s = tools[k];
            const float bw = button_width(s.label) + (s.icon ? 24.0f : 0.0f);
            if (k + 1 == tools.size() && toolsW <= w)
                bx = w - bw;  // pin primary Add mod… trailing when all fit on one line
            else if (bx > 0 && bx + bw > w) {
                bx = 0;
                by += t::kControlHeight + 6;
            }
            places.push_back({bx, by, bw, t::kControlHeight});
            bx += bw + 6;
        }
    }
    const float toolbarH = places.empty() ? t::kControlHeight : places.back().bottom();
    b.custom(toolbarH, [&](const Rect& r) {
        for (size_t k = 0; k < tools.size(); ++k) {
            const Body::ButtonSpec& s = tools[k];
            button(s.id, {r.x + places[k].x, r.y + places[k].y, places[k].w, places[k].h}, s.label, s.style, s.icon);
        }
    });

    // Built in (Sim-QVFR's own), third-party, and developer folder groups.
    std::vector<size_t> own, others, developer;
    bool allOwnUnsigned = true;
    for (size_t i = 0; i < app.mods.size() && i < app.modStatus.size(); ++i) {
        if (app.mods[i].developer) {
            developer.push_back(i);
        } else if (mod_api::first_party_mod(app.mods[i].id)) {
            own.push_back(i);
            if (app.modStatus[i].offline.trust != ModTrust::FirstPartyUnsignedBuild) allOwnUnsigned = false;
        } else {
            others.push_back(i);
        }
    }
    const bool omitSharedUnsigned = !own.empty() && allOwnUnsigned;
    std::wstring ownMeta;
    if (!own.empty()) {
        ownMeta = tr(L"Sim-QVFR’s own");
        const ModEntry& first = app.mods[own.front()];
        if (!first.sdk.empty()) ownMeta += L", " + trf(L"SDK {version}", {{L"version", first.sdk}});
    }
    const std::wstring unsignedTag =
        channel_named(SIM_QVFR_CHANNEL) == Channel::Nightly ? tr(L"Nightly, unsigned") : tr(L"Unsigned build");
    // Summary & status strip (always keeps Unsigned build visible; wraps status below when tight).
    const bool hasStatus = app.modsBusy || !app.modsMessage.empty();
    const std::wstring statusText = app.modsBusy ? std::wstring(tr(L"Working…")) : app.modsMessage;
    const int statusTone = app.modsBusy ? 3 : std::clamp(app.modsTone, 0, 3);
    const float ownMetaW = ownMeta.empty() ? 0.0f : std::ceil(app.canvas.measure(ownMeta, t::kSubheadline));
    const float unsignedW = omitSharedUnsigned ? pill(0, 0, 3, unsignedTag, nullptr, false, false) : 0.0f;
    const float leftW = (ownMetaW > 0 ? ownMetaW + (unsignedW > 0 ? 8.0f : 0.0f) : 0.0f) + unsignedW;
    const float statusW = hasStatus ? badge_width(statusText, statusTone) : 0.0f;
    const bool hasLeft = !own.empty() || omitSharedUnsigned;
    const bool statusInline = hasStatus && (!hasLeft || leftW + 10.0f + statusW <= w);
    const float maxStatusW = std::max(80.0f, w);
    const float wrappedStatusH = (hasStatus && !statusInline) ? badge_height(statusText, maxStatusW, statusTone) : 0.0f;
    const float topRowH = (hasLeft || statusInline) ? 22.0f : 0.0f;
    const float stripH = topRowH + (topRowH > 0 && wrappedStatusH > 0 ? 6.0f : 0.0f) + wrappedStatusH;
    if (stripH > 0) {
        b.custom(stripH, [&](const Rect& r) {
            float lx = r.x;
            const float maxLeft = statusInline ? std::max(0.0f, r.w - statusW - 10.0f) : r.w;
            if (!ownMeta.empty()) {
                const float availMeta = std::max(0.0f, maxLeft - (unsignedW > 0 ? unsignedW + 8.0f : 0.0f));
                const std::wstring shownMeta = fit(ownMeta, t::kSubheadline, availMeta);
                const float metaW = std::ceil(app.canvas.measure(shownMeta, t::kSubheadline));
                app.canvas.text(shownMeta, t::kSubheadline, {lx, r.y, std::min(availMeta, metaW + 2), 22},
                                col(app.c->label_muted));
                lx += metaW + 8;
            }
            if (omitSharedUnsigned) pill(lx, r.y, 3, unsignedTag, nullptr, false, true);
            if (statusInline) {
                badge(r.right() - statusW, r.y + 1, statusTone, statusText, statusW);
                reader_text(r, statusText);
            } else if (hasStatus) {
                const float sy = r.y + (topRowH > 0 ? topRowH + 6.0f : 0.0f);
                badge_wrapped(r.x, sy + 1, statusTone, statusText, maxStatusW);
                reader_text({r.x, sy, r.w, wrappedStatusH}, statusText);
            }
        });
    }

    mod_group(b, tr(L"Sim-QVFR’s own"), L"", own, false, omitSharedUnsigned);
    mod_group(b, tr(L"Third-party"), tr(L"Not made by Sim-QVFR"), others);
    if (!app.modsDeveloperFolder.empty()) {
        const std::wstring label = trf(L"Developer mode is on: mods in {folder} load without approval, offline only.",
                                       {{L"folder", app.modsDeveloperFolder}});
        const uint32_t tone = app.c->warning;
        const float lh = app.canvas.measure_height(label, t::kCallout, w);
        b.custom(lh, [label, lh, tone](const Rect& r) {
            app.canvas.text(label, t::kCallout, {r.x, r.y, r.w, lh + 2}, col(tone), Align::Leading, false, true);
            reader_text(r, label);
        });
        mod_group(b, tr(L"Developer folder"), tr(L"Your own builds"), developer);
    }

    // Compact dropzone + "Every game installed" status side by side (stacks when a long translation narrows the dropzone).
    const bool allInstalled = app.gamesIndex == 2 && app.gameRows.empty();
    if (!allInstalled) more_games_group(b);
    const std::wstring installedText = tr(L"All Sim-QVFR games installed");
    constexpr float kDropGap = 10.0f;
    const float chipW = allInstalled ? std::ceil(app.canvas.measure(installedText, t::kCallout)) + 42.0f : 0.0f;
    const bool sideBySide = allInstalled && (w - chipW - kDropGap >= 260.0f);
    const float dropH = sideBySide ? 40.0f : (allInstalled ? 40.0f + 8.0f + 36.0f : 44.0f);
    b.custom(dropH, [allInstalled, sideBySide, chipW, installedText](const Rect& whole) {
        const Rect r = sideBySide     ? Rect{whole.x, whole.y, whole.w - chipW - kDropGap, whole.h}
                       : allInstalled ? Rect{whole.x, whole.y, whole.w, 40.0f}
                                      : whole;
        const bool over = pointer_in(r);
        if (over) app.canvas.fill(r, col(app.c->control_hover, 0.5f), kModCardRadius);
        app.canvas.stroke_dashed(r, col(over ? app.c->accent : app.c->control_border), 1, kModCardRadius, 4, 4);
        const std::wstring text = tr(L"Drop a mod’s .zip anywhere in this window to add it");
        const std::wstring shown = fit(text, t::kCallout, std::max(40.0f, r.w - 36.0f));
        const float tw = std::ceil(app.canvas.measure(shown, t::kCallout));
        const float x0 = r.x + (r.w - tw - 22) / 2;
        app.canvas.path(kIconUpload, {x0, r.y + (r.h - 14) / 2, 14, 14}, 16, col(app.c->label_secondary), 1.5f);
        app.canvas.text(shown, t::kCallout, {x0 + 22, r.y, tw + 2, r.h}, col(app.c->label_secondary));
        app.hits.push_back({kModsAdd, r, -1, {}, text});
        if (allInstalled) {
            const Rect status = sideBySide ? Rect{r.right() + kDropGap, whole.y, chipW, whole.h}
                                           : Rect{whole.x, whole.y + 48.0f, whole.w, 36.0f};
            app.canvas.fill(status, col(app.c->success_bg, app.dark ? 0.5f : 0.85f), kModCardRadius);
            app.canvas.stroke(status, col(app.c->success, 0.25f), 1, kModCardRadius);
            const std::wstring shownStatus = fit(installedText, t::kCallout, std::max(40.0f, status.w - 40.0f));
            app.canvas.path(kIconCheck, {status.x + 12, status.y + (status.h - 12) / 2, 12, 12}, 16,
                            col(app.c->success), 1.7f);
            app.canvas.text(shownStatus, t::kCallout, {status.x + 30, status.y, status.w - 40, status.h},
                            col(app.c->label_secondary));
            reader_text(status, installedText);
        }
    });
    b.note(tr(L"Mods from anyone other than Sim-QVFR stay off until you approve them."));
    return b.height();
}

}  // namespace simqvfr::launcher::ui::win
