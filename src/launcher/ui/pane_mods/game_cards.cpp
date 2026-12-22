// Mods in the launcher (src/launcher/ui/pane_mods/): the game tabs' side of mods: a game a mod adds (its card,
// whether it is approved), each mod's sections as cards, and the tabs its layout.json lays out.
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "../../core_cards.h"
#include "../../mod_catalog.h"
#include "../../report.h"
#include "../../../games/game.h"
#include "../../../mod_api/mod_trust.h"
#include "../window_state.h"
#include "../card.h"
#include "internal.h"

namespace simqvfr::launcher::ui::win {

bool mod_game_listed(const games::GameInfo& game) {
    const games::ModGame* mg = games::mod_game(&game);
    if (!mg)
        return false;
    ensure_read();
    return mod_listed(app.mods, mg->modId, mg->folder);
}

bool mod_game_approved(const games::GameInfo& game) {
    const games::ModGame* mg = games::mod_game(&game);
    if (!mg)
        return false;
    ensure_read();
    for (size_t i = 0; i < app.mods.size() && i < app.modStatus.size(); ++i)
        if (_wcsicmp(app.mods[i].id.c_str(), mg->modId.c_str()) == 0 &&
            _wcsicmp(app.mods[i].folder.c_str(), mg->folder.c_str()) == 0)
            return app.mods[i].error.empty() && app.modStatus[i].offline.trust != mod_api::ModTrust::Refused;
    return false;
}

bool shown_game_experimental() {
    ensure_read();
    const std::wstring game = games::wide_id(games::launcher_game());
    for (const ModEntry& m : app.mods)
        if (m.error.empty() && m.experimental &&
            std::any_of(m.games.begin(), m.games.end(), [&](const std::wstring& g) { return _wcsicmp(g.c_str(), game.c_str()) == 0; }))
            return true;
    return false;
}

bool mod_game_card(Card& card) {
    const games::GameInfo& game = games::launcher_game();
    const games::ModGame* mg = games::mod_game(&game);
    if (!mg)
        return false;
    ensure_read();
    size_t index = app.mods.size();
    for (size_t i = 0; i < app.mods.size(); ++i)
        if (_wcsicmp(app.mods[i].id.c_str(), mg->modId.c_str()) == 0 &&
            _wcsicmp(app.mods[i].folder.c_str(), mg->folder.c_str()) == 0)
            index = i;
    card = Card{Tab::Game, game.name};
    const std::wstring icon = mg->icon;
    card.body = [index, icon, name = std::wstring(game.name)](Body& b) {
        if (index >= app.mods.size()) {
            b.note(tr(L"Its mod isn’t in the mods list any more: Rescan in Settings."));
            return;
        }
        const ModEntry& m = app.mods[index];
        std::wstring by = trf(L"Mod by {author}", {{L"author", m.author.empty() ? std::wstring(tr(L"an unknown author")) : m.author}});
        if (!m.version.empty())
            by += L", v" + m.version;
        const std::wstring what = trf(L"{game} comes to Sim-QVFR through the mod {mod}. Problems with it go to its author.",
                                      {{L"game", name}, {L"mod", m.name}});
        const Icon* ic = icon.empty() ? nullptr : &mod_icon(icon);
        const float iconS = ic && ic->w > 0 ? 56.0f : 0.0f;
        const float textW = b.width() - (iconS > 0 ? iconS + 14 : 0);
        const float whatH = app.canvas.measure_height(what, t::kCallout, textW);
        const float h = std::max(iconS, 22 + 6 + whatH);
        b.custom(h, [ic, iconS, by, what, whatH, textW](const Rect& r) {
            if (iconS > 0)
                app.canvas.image({r.x, r.y, iconS, iconS}, ic->pixels, ic->w, ic->h, std::hash<const void*>{}(ic));
            const float tx = r.x + (iconS > 0 ? iconS + 14 : 0);
            app.canvas.text(by, t::kBodyStrong, {tx, r.y, textW, 22}, col(app.c->label));
            app.canvas.text(what, t::kCallout, {tx, r.y + 28, textW, whatH + 2}, col(app.c->label_secondary), Align::Leading,
                            false, true);
            reader_text(r, by + L". " + what);
        });
        const ModStatus* st = index < app.modStatus.size() ? &app.modStatus[index] : nullptr;
        if (st && st->offline.trust == mod_api::ModTrust::Refused)
            b.note(tr(L"It doesn’t run until you approve it in Settings > Mods."));
        if (m.patchesGameCode)
            b.chip(1, tr(L"Patches game code: offline only, never while an anti-cheat runs"));
        if (m.experimental)
            b.chip(1, tr(L"Experimental"));
        if (!m.source.empty())
            b.action(tr(L"Source code"), m.source + (m.license.empty() ? L"" : L" (" + m.license + L")"),
                     static_cast<Ctl>(kModSource0 + static_cast<int>(index)), tr(L"View source"));
    };
    return true;
}

namespace {

// The mod (its index in app.mods) that adds the shown game, or app.mods.size().
size_t shown_game_mod() {
    const games::ModGame* mg = games::mod_game(&games::launcher_game());
    if (!mg)
        return app.mods.size();
    ensure_read();
    for (size_t i = 0; i < app.mods.size(); ++i)
        if (_wcsicmp(app.mods[i].id.c_str(), mg->modId.c_str()) == 0 && _wcsicmp(app.mods[i].folder.c_str(), mg->folder.c_str()) == 0)
            return i;
    return app.mods.size();
}

// A mod's section (`section`; -1: its entries before the first) as a card of its own; `from`: headed "From <mod>" (a
// game the mod doesn't add).
Card section_card(size_t i, int section, Tab tab, bool from) {
    const ModEntry& m = app.mods[i];
    // Its title: the section's label, its first line whose it is; the entries before any section: "From <mod>".
    const std::wstring from_ = trf(L"From {mod}", {{L"mod", m.name}});
    const std::wstring title = section >= 0 ? m.settings[static_cast<size_t>(section)].label : from_;
    Card c{tab, title, Applies::NextLaunch};
    const bool line = from && section >= 0;
    c.body = [i, section, line, from_](Body& b) {
        if (line)
            b.chip(3, from_);
        if (i < app.mods.size())
            settings_rows(b, i, section);
    };
    return c;
}

// The sections of every mod covering the shown game whose "tab" is `tab` (their entries before the first section: the
// Game tab), each a card "From <mod>"; `skip`: the mod whose layout already places its own sections.
void mod_section_cards(Tab tab, size_t skip, std::vector<Card>& out) {
    ensure_read();
    const int want = tab == Tab::Picture ? 0 : tab == Tab::Headset ? 1 : 2;  // ModSetting::tab
    const std::wstring game = games::wide_id(games::launcher_game());
    for (size_t i = 0; i < app.mods.size(); ++i) {
        const ModEntry& m = app.mods[i];
        if (i == skip || (m.settings.empty() && m.settingsError.empty()) ||
            std::none_of(m.games.begin(), m.games.end(),
                         [&](const std::wstring& g) { return _wcsicmp(g.c_str(), game.c_str()) == 0; }))
            continue;
        if (!m.settingsError.empty()) {  // its settings.json can't be used: said where its settings would be
            if (tab == Tab::Game) {
                Card c{Tab::Game, trf(L"From {mod}", {{L"mod", m.name}})};
                const std::wstring why = m.settingsError;
                c.body = [why](Body& b) { b.note(why); };
                out.push_back(std::move(c));
            }
            continue;
        }
        const bool loose = std::any_of(m.settings.begin(), m.settings.end(), [](const ModSetting& s) {
            return s.section < 0 && s.kind != ModSetting::Kind::Section;
        });
        if (loose && tab == Tab::Game)
            out.push_back(section_card(i, -1, tab, true));
        for (size_t k = 0; k < m.settings.size(); ++k)
            if (m.settings[k].kind == ModSetting::Kind::Section && m.settings[k].tab == want)
                out.push_back(section_card(i, static_cast<int>(k), tab, true));
    }
}

}  // namespace

const ModPage* layout_page(Tab tab, bool& custom) {
    custom = false;
    const size_t i = shown_game_mod();
    if (i >= app.mods.size() || app.mods[i].pages.empty() || !app.mods[i].error.empty())
        return nullptr;
    custom = true;
    const size_t slot = tab == Tab::Picture   ? 0
                        : tab == Tab::Headset ? 1
                        : tab == Tab::ModTab3 ? 2
                        : tab == Tab::ModTab4 ? 3
                        : tab == Tab::ModTab5 ? 4
                                              : 99;
    return slot < app.mods[i].pages.size() ? &app.mods[i].pages[slot] : nullptr;
}

bool shown_game_issue_target(ModIssueTarget& t, bool& community) {
    community = false;
    const size_t i = shown_game_mod();
    if (i >= app.mods.size())
        return false;
    const ModEntry& m = app.mods[i];
    community = !mod_api::first_party_mod(m.id);
    t.repo = m.issuesRepo;
    t.form = m.issuesTemplate;
    t.fields = m.issuesFields;
    t.modId = m.id;
    t.modName = m.name;
    t.modVersion = m.version;
    t.game = games::launcher_game().name;
    t.source = m.source;
    return !t.repo.empty();
}

std::vector<Card> tab_cards(Tab tab) {
    std::vector<Card> cards;
    const size_t owner = shown_game_mod();
    bool custom = false;
    const ModPage* page = layout_page(tab, custom);
    // The Game tab: Sim-QVFR's own on every game, a game a mod adds led by its mod's card.
    if (tab == Tab::Game) {
        if (Card own; external_start_card(own))  // a game another program starts: how it starts, first
            cards.push_back(std::move(own));
        if (Card own; mod_game_card(own))
            cards.push_back(std::move(own));
        for (const CoreCardId& c : kCoreCards)
            if (c.page == 2 && std::string_view(c.id) == "openxr_layers")
                mod_section_cards(tab, custom ? owner : app.mods.size(), cards);  // the mods' cards before the layers
            else if (Card card; c.page == 2 && game_core_card(c.id, card))
                cards.push_back(std::move(card));
        if (Card card; game_core_card("openxr_layers", card))
            cards.push_back(std::move(card));
        return cards;
    }
    const auto core = [&](const std::string& id, Card& out) {
        return picture_core_card(id, out) || headset_core_card(id, out);
    };
    if (!custom) {  // today's tabs
        if (tab != Tab::Picture && tab != Tab::Headset)
            return cards;
        const int want = tab == Tab::Picture ? 0 : 1;
        for (const CoreCardId& c : kCoreCards)
            if (Card card; c.page == want && core(c.id, card))
                cards.push_back(std::move(card));
        mod_section_cards(tab, app.mods.size(), cards);
        return cards;
    }
    if (!page)
        return cards;
    // A mod's own tab: a community mod's card first on its first, then its layout's cards in order. Every card on it
    // carries this tab's mark (its shape and colour), whichever tab a core card comes from, so the mark keeps meaning
    // the tab it is on.
    if (tab == Tab::Picture && owner < app.mods.size() && !mod_api::first_party_mod(app.mods[owner].id))
        if (Card own; mod_game_card(own)) {
            own.section = tab;
            cards.push_back(std::move(own));
        }
    for (const ModCardRef& ref : page->cards) {
        if (ref.core) {
            if (Card card; core(ref.id, card)) {
                card.section = tab;
                cards.push_back(std::move(card));
            }
            continue;
        }
        const ModEntry& m = app.mods[owner];
        for (size_t k = 0; k < m.settings.size(); ++k)
            if (m.settings[k].kind == ModSetting::Kind::Section && m.settings[k].sectionId == ref.id)
                cards.push_back(section_card(owner, static_cast<int>(k), tab, false));
    }
    mod_section_cards(tab, owner, cards);  // other mods' sections for this tab
    return cards;
}

}  // namespace simqvfr::launcher::ui::win
