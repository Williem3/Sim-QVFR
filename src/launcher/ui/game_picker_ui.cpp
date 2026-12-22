// Sim-QVFR's games as mods, in the window (docs/architecture/mod-manager-plan.md "Choosing games"): the first start's
// game picker over everything, and Settings > Mods' "More games from Sim-QVFR". Both list Sim-QVFR's own mods the mods
// index offers that aren't installed (game_picker.h) and install them through the index's path (mod_update.h
// install_mod_release: GitHub's digest, the zip's SHA256.txt, Sim-QVFR's signature), one at a time on a
// worker.
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include "../game_picker.h"
#include "../launcher.h"
#include "../mod_update.h"
#include "../settings_upgrade.h"
#include "../update_check.h"
#include "launcher_version.h"
#include "../../games/game.h"
#include "window_state.h"
#include "card.h"
#include "controls.h"

namespace simqvfr::launcher::ui::win {

// A worker's message (kGamesWorkMessage): the index read, or an install's progress, one mod's outcome, or the end.
struct GamesWork {
    enum class Kind { Index, Progress, OneDone, AllDone } kind = Kind::Index;
    bool indexOk = false, notPublished = false;
    ModsIndex index;
    std::wstring error;
    size_t row = 0;
    std::wstring id;
    InstallProgress progress;
    InstallResult result;
};

namespace {

namespace fs = std::filesystem;

std::wstring core_version() {
    const std::string v = SIM_QVFR_VERSION;
    return std::wstring(v.begin(), v.end());
}

std::wstring ini_folder() { return fs::path(app.ini).parent_path().wstring(); }

void post(GamesWork* w, HWND hwnd) {
    if (!PostMessageW(hwnd, kGamesWorkMessage, 0, reinterpret_cast<LPARAM>(w)))
        delete w;
}

const games::GameInfo* game_of(const std::wstring& id) {
    std::string narrow;
    for (const wchar_t c : id)
        narrow += c < 0x80 ? static_cast<char>(c) : '?';
    return games::game_by_id(narrow.c_str());
}

bool found_on_pc(const std::wstring& gameId) {
    const games::GameInfo* g = game_of(gameId);
    return g && game_installed(*g);
}

// Installs the rows `rows` (their releases from the index) one after the other, then says it is done.
void start_installs(const std::vector<size_t>& rows) {
    if (rows.empty() || app.gamesInstalling)
        return;
    if (game_running()) {
        app.modsMessage = tr(L"Close the game first: a mod’s DLL may be in use.");
        app.modsTone = 1;
        return;
    }
    struct Job {
        size_t row;
        std::wstring id;
        ModRelease release;
    };
    std::vector<Job> jobs;
    for (size_t r : rows)
        if (r < app.gameRows.size() && !app.gameRows[r].entry.release.tag.empty()) {
            app.gameRows[r].state = 1;
            app.gameRows[r].error.clear();
            jobs.push_back({r, app.gameRows[r].entry.id, app.gameRows[r].entry.release});
        }
    if (jobs.empty())
        return;
    app.gamesInstalling = true;
    app.gamesProgress = {tr(L"Starting"), 0};
    std::thread([hwnd = app.hwnd, jobs, folder = launcher_mods_folder(), ini = app.ini, core = core_version(),
                 signedOnly = true] {
        std::error_code ec;
        fs::create_directories(folder, ec);
        for (const Job& j : jobs) {
            auto* start = new GamesWork;
            start->kind = GamesWork::Kind::Progress;
            start->row = j.row;
            start->progress = {tr(L"Starting"), 0};
            post(start, hwnd);
            int lastPercent = -1;
            std::wstring lastStep;
            auto* done = new GamesWork;
            done->kind = GamesWork::Kind::OneDone;
            done->row = j.row;
            done->id = j.id;
            done->result = install_mod_release(folder, j.id, j.release, L"",
                                               [&](const InstallProgress& p) {
                                                   const int percent = static_cast<int>(p.share * 100);
                                                   if (p.step == lastStep && percent == lastPercent)
                                                       return;
                                                   lastStep = p.step;
                                                   lastPercent = percent;
                                                   auto* w = new GamesWork;
                                                   w->kind = GamesWork::Kind::Progress;
                                                   w->row = j.row;
                                                   w->progress = p;
                                                   post(w, hwnd);
                                               },
                                               signedOnly, core);
            // Sim-QVFR's own mod from its own release: first-party on an unsigned build too (mod_update.h).
            if (done->result.ok)
                record_mod_update(ini, folder, j.id);
            post(done, hwnd);
        }
        auto* end = new GamesWork;
        end->kind = GamesWork::Kind::AllDone;
        post(end, hwnd);
    }).detach();
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

int ticked_count() {
    int n = 0;
    for (const App::GameRow& r : app.gameRows)
        n += r.entry.ticked && r.state != 3 && !r.entry.release.tag.empty();
    return n;
}

// A row's line under its description: its size and badges, or how its install goes.
void row_badges(const App::GameRow& row, float x, float y, float w) {
    Canvas& cv = app.canvas;
    const PickerEntry& e = row.entry;
    if (row.state == 1 || row.state == 2) {
        const std::wstring step = row.state == 1 ? std::wstring(tr(L"Waiting")) : app.gamesProgress.step;
        const std::wstring text = row.state == 2 ? trf(L"{step}: {percent}%", {{L"step", step},
                                                                            {L"percent", std::to_wstring(static_cast<int>(app.gamesProgress.share * 100))}})
                                                 : step;
        cv.text(fit(text, t::kCallout, w), t::kCallout, {x, y, w, 20}, col(app.c->label_secondary));
        return;
    }
    if (row.state == 3) {
        badge(x, y, 0, tr(L"Installed"));
        return;
    }
    if (row.state == 4) {
        cv.text(fit(row.error, t::kCallout, w), t::kCallout, {x, y, w, 20}, col(app.c->danger));
        return;
    }
    if (!e.needsNewer.empty()) {
        cv.text(fit(e.needsNewer, t::kCallout, w), t::kCallout, {x, y, w, 20}, col(app.c->warning));
        return;
    }
    float bx = x;
    const std::wstring size = trf(L"v{version}, {size}", {{L"version", e.version}, {L"size", download_size(e.size)}});
    cv.text(size, t::kCallout, {bx, y, w, 20}, col(app.c->label_secondary));
    bx += std::ceil(cv.measure(size, t::kCallout)) + 10;
    if (e.found)
        bx += badge(bx, y, 0, tr(L"Found on this PC")) + 6;
    if (e.used)
        badge(bx, y, 3, tr(L"You used this"));
}

// The game's tile: its colour and short name, as in the rail (a game the launcher doesn't know: the mod's id).
void game_tile(const PickerEntry& e, const Rect& r) {
    const games::GameInfo* g = e.games.empty() ? nullptr : game_of(e.games.front());
    const t::Accent a = g ? game_accent(*g) : t::Accent{app.c->accent, app.c->accent, app.c->on_accent, app.c->accent};
    app.canvas.fill(r, col(a.accent), 8);
    // Its short name (both, for SCS), centred, in the rail's face.
    std::vector<std::wstring> names;
    for (const std::wstring& id : e.games)
        if (const games::GameInfo* gi = game_of(id))
            names.push_back(rail_abbreviation(*gi));
    if (names.empty())
        names.push_back(e.id);
    const t::TypeStyle& style = names.size() > 1 ? t::kTabLabel : t::kTitle2;
    const float lineH = style.lineHeight, top = r.y + (r.h - lineH * static_cast<float>(names.size())) / 2;
    for (size_t k = 0; k < names.size(); ++k)
        app.canvas.text(fit(names[k], style, r.w - 4), style, {r.x + 2, top + lineH * static_cast<float>(k), r.w - 4, lineH},
                        col(a.on_accent), Align::Center);
}

// The row's description and the text a screen reader hears for it.
std::wstring spoken(const App::GameRow& row) {
    std::wstring s = row.entry.title + L". " + row.entry.description;
    if (row.entry.found)
        s += L". " + std::wstring(tr(L"Found on this PC"));
    if (row.entry.used)
        s += L". " + std::wstring(tr(L"You used this"));
    return s;
}

}  // namespace

void refresh_game_rows() {
    if (app.gamesIndex != 2 || app.gamesInstalling)
        return;
    std::vector<App::GameRow> rows;
    std::vector<PickerEntry> entries = picker_entries(app.gamesIndexData, installed_first_party_mods(launcher_mods_folder()),
                                                      core_version(), found_on_pc, ini_folder(), upgrade_played_games(app.ini));
    if (app.pickerOpen && app.gameRows.empty())
        select_used(entries);  // the first start: the games the earlier release was used with, ticked (asked all the same)
    for (PickerEntry& e : entries) {
        App::GameRow r;
        // A row that was ticked stays ticked.
        for (const App::GameRow& old : app.gameRows)
            if (old.entry.id == e.id)
                e.ticked = old.entry.ticked;
        r.entry = std::move(e);
        rows.push_back(std::move(r));
    }
    app.gameRows = std::move(rows);
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

void read_games_index() {
    if (app.gamesIndex == 1 || app.gamesInstalling)
        return;
    app.gamesIndex = 1;
    app.gamesIndexError.clear();
    std::thread([hwnd = app.hwnd] {
        auto* w = new GamesWork;
        w->kind = GamesWork::Kind::Index;
        std::string body;
        w->indexOk = fetch_mods_index(body, w->error, &w->notPublished) && parse_mods_index(body, w->index, w->error);
        post(w, hwnd);
    }).detach();
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

void games_work_done(GamesWork* raw) {
    const std::unique_ptr<GamesWork> w(raw);
    switch (w->kind) {
    case GamesWork::Kind::Index:
        app.gamesIndex = w->indexOk ? 2 : 3;
        app.gamesIndexError = w->error;
        app.gamesNotPublished = !w->indexOk && w->notPublished;
        if (w->indexOk) {
            app.gamesIndexData = std::move(w->index);
            refresh_game_rows();
        }
        break;
    case GamesWork::Kind::Progress:
        if (w->row < app.gameRows.size())
            app.gameRows[w->row].state = 2;
        app.gamesProgress = w->progress;
        break;
    case GamesWork::Kind::OneDone:
        if (w->row < app.gameRows.size()) {
            app.gameRows[w->row].state = w->result.ok ? 3 : 4;
            app.gameRows[w->row].error = w->result.ok ? std::wstring() : w->result.error;
            if (w->result.ok)
                app.gameRows[w->row].entry.ticked = false;
        }
        break;
    case GamesWork::Kind::AllDone: {
        app.gamesInstalling = false;
        int failed = 0, installed = 0;
        for (const App::GameRow& r : app.gameRows) {
            failed += r.state == 4;
            installed += r.state == 3;
        }
        mods_refresh();
        if (app.pickerOpen) {
            mark_picked(app.ini);  // the picker was answered, whatever came of it
            if (!failed)
                close_game_picker(false);
        } else {
            app.modsMessage = failed ? tr(L"A game couldn’t be installed: its row says why.")
                                     : tr(L"Installed: its games are in the rail.");
            app.modsTone = failed ? 2 : 0;
            refresh_game_rows();
        }
        (void)installed;
        break;
    }
    }
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

void start_game_picker_if_needed() {
#if defined(SIM_QVFR_TEST_BUILD)
    set_test_releases(test_releases_folder(fs::path(app.ini).parent_path().wstring()));  // test-releases.txt by the exe
#endif
    if (!app.iniFound)
        return;
    switch (picker_start(app.ini, launcher_mods_folder())) {
    case PickerStart::No: return;
    case PickerStart::Silent: mark_picked(app.ini); return;  // an install from before the picker, with its mods
    case PickerStart::Show: break;
    }
    app.pickerOpen = true;
    app.pickerScroll = 0;
    app.focus = kPickerSkip;
    app.focusOption = -1;
    read_games_index();
}

void open_game_picker() {
    if (app.pickerOpen || app.gamesInstalling)
        return;
    app.pickerOpen = true;
    app.pickerScroll = 0;
    app.focus = kPickerSkip;
    app.focusOption = -1;
    if (app.gamesIndex == 2)
        refresh_game_rows();
    else
        read_games_index();
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

void close_game_picker(bool skipped) {
    if (!app.pickerOpen || app.gamesInstalling)
        return;
    (void)skipped;
    mark_picked(app.ini);
    app.pickerOpen = false;
    app.focus = kNone;
    app.focusOption = -1;
    refresh_game_rows();
    InvalidateRect(app.hwnd, nullptr, FALSE);
    if (app.iniFound && !app.s.updateCheck && !app.s.updateAsked)
        ask_update_check();  // the first start's other question, one at a time
}

void game_picker_overlay() {
    if (!app.pickerOpen)
        return;
    const StrongHover clearHover;
    Canvas& cv = app.canvas;
    const float W = cv.width(), H = cv.height();
    cv.fill({0, 0, W, H}, {0, app.dark ? 0.55f : 0.32f});
    app.hits.clear();
    app.drawnLabels.clear();
    const float w = std::min(640.0f, W - 32), pad = 24, inner = w - 2 * pad;
    const float rowH = 76, headerH = 112, footerH = 92;
    const bool test = test_releases_on();
    float listH = 0;
    if (app.gamesIndex == 2)
        listH = app.gameRows.empty() ? 48.0f : static_cast<float>(app.gameRows.size()) * rowH;
    else
        listH = app.gamesIndex == 3 ? 120.0f : 48.0f;
    const float h = std::min(headerH + (test ? 24.0f : 0.0f) + listH + footerH, H - 32);
    const Rect card{std::round((W - w) / 2), std::round(std::max(16.0f, (H - h) / 2)), w, h};
    cv.fill(card, col(app.c->bg), t::kRadiusGroup);
    cv.stroke(card.inset(0.5f, 0.5f), col(app.c->field_border), 1, t::kRadiusGroup);
    // Header.
    const std::wstring title = tr(L"Choose your games");
    cv.text(title, t::kTitle3, {card.x + pad, card.y + 22, inner, t::kTitle3.lineHeight}, col(app.c->label));
    reader_text({card.x + pad, card.y + 22, inner, t::kTitle3.lineHeight}, title, 1);
    const std::wstring intro = tr(L"Sim-QVFR adds each game as a mod of its own. Tick the games you play: only those are "
                                  L"downloaded and shown in the launcher.");
    const float introH = cv.measure_height(intro, t::kCallout, inner);
    cv.text(intro, t::kCallout, {card.x + pad, card.y + 54, inner, introH + 2}, col(app.c->label_secondary), Align::Leading,
            false, true);
    reader_text({card.x + pad, card.y + 54, inner, introH}, intro);
    float y = card.y + headerH;
    if (test) {  // a test package's stand-in (mod_update.h set_test_releases): said plainly
        const std::wstring note = tr(L"TEST BUILD: games come from a local test folder, not GitHub, and aren’t signed.");
        cv.text(fit(note, t::kCallout, inner), t::kCallout, {card.x + pad, y - 6, inner, 20}, col(app.c->warning));
        reader_text({card.x + pad, y - 6, inner, 20}, note);
        y += 24;
    }
    // The list, scrolled.
    const Rect list{card.x + pad, y, inner, card.bottom() - footerH - y};
    app.pickerScrollMax = std::max(0.0f, listH - list.h);
    app.pickerScroll = std::clamp(app.pickerScroll, 0.0f, app.pickerScrollMax);
    cv.push_clip(list);
    const size_t firstHit = app.hits.size();
    float ry = list.y - app.pickerScroll;
    if (app.gamesIndex == 0 || app.gamesIndex == 1) {
        const std::wstring text = tr(L"Reading the list of Sim-QVFR’s games…");
        cv.text(text, t::kCallout, {list.x, ry + 12, inner, 20}, col(app.c->label_secondary));
        reader_text({list.x, ry + 12, inner, 20}, text);
    } else if (app.gamesIndex == 3) {
        // Nothing published yet (GitHub's 404) said plainly; the technical detail on a smaller second line.
        const std::wstring text =
            app.gamesNotPublished
                ? tr(L"No games are published yet. Try again later, or add a mod’s zip with Add Mod… in Settings > Mods.")
                : tr(L"The list of Sim-QVFR’s games couldn’t be read. Retry, or skip for now: you can add games later in "
                     L"Settings > Mods, or add a mod’s zip with Add Mod….");
        const float th = cv.measure_height(text, t::kCallout, inner);
        cv.text(text, t::kCallout, {list.x, ry + 8, inner, th + 2}, col(app.c->label), Align::Leading, false, true);
        reader_text({list.x, ry + 8, inner, th}, text);
        cv.text(fit(app.gamesIndexError, t::kSubheadline, inner), t::kSubheadline, {list.x, ry + 12 + th, inner, 16},
                col(app.c->label_secondary));
        reader_text({list.x, ry + 12 + th, inner, 16}, app.gamesIndexError);
        const std::wstring retry = tr(L"Retry");
        button(kPickerRetryIndex, {list.x, ry + 36 + th, button_width(retry), t::kControlHeight}, retry, Btn::Secondary);
    } else if (app.gameRows.empty()) {
        const std::wstring text = tr(L"Every game Sim-QVFR offers is installed already.");
        cv.text(text, t::kCallout, {list.x, ry + 12, inner, 20}, col(app.c->label_secondary));
        reader_text({list.x, ry + 12, inner, 20}, text);
    } else {
        for (size_t i = 0; i < app.gameRows.size() && i <= kPickerTickLast - kPickerTick0; ++i, ry += rowH) {
            const App::GameRow& row = app.gameRows[i];
            const PickerEntry& e = row.entry;
            const Rect r{list.x, ry, inner, rowH};
            if (i > 0)
                cv.line(r.x, r.y + 0.5f, r.right(), r.y + 0.5f, col(app.c->separator), 1);
            game_tile(e, {r.x, r.y + 14, 48, 48});
            const float tx = r.x + 62, tw = inner - 62 - kSwitchW - 16;
            cv.text(fit(e.title, t::kBodyStrong, tw), t::kBodyStrong, {tx, r.y + 12, tw, 20}, col(app.c->label));
            cv.text(fit(e.description, t::kCallout, tw), t::kCallout, {tx, r.y + 32, tw, 18}, col(app.c->label_secondary));
            row_badges(row, tx, r.y + 52, tw);
            const bool can = !e.release.tag.empty() && row.state != 3 && row.state != 1 && row.state != 2 && !app.gamesInstalling;
            if (row.state == 4 && !app.gamesInstalling) {  // failed: its Retry where the tick is
                const std::wstring retry = tr(L"Retry");
                const float bw = button_width(retry);
                button(static_cast<Ctl>(kPickerRetry0 + i), {r.right() - bw, r.y + (rowH - t::kControlHeight) / 2, bw,
                                                             t::kControlHeight},
                       retry, Btn::Secondary);
                continue;
            }
            const Rect s{r.right() - kSwitchW, r.y + (rowH - kSwitchH) / 2, kSwitchW, kSwitchH};
            switch_track(s, e.ticked || row.state == 3, !can, can && pointer_in(r) ? 1 : 0);
            if (can) {
                const Ctl id = static_cast<Ctl>(kPickerTick0 + i);
                app.hits.push_back({id, r, -1, L"", e.title, e.ticked ? 1 : 0, spoken(row)});
                if (focused(id))
                    focus_ring(s, t::kRadiusSwitch);
            } else {
                reader_text(r, spoken(row));
            }
        }
    }
    clip_hits_since(firstHit, list);
    cv.pop_clip();
    // Footer: where games are changed later; Select found games leading; Skip for now and Install trailing.
    const float fy = card.bottom() - footerH;
    cv.line(card.x, fy + 0.5f, card.right(), fy + 0.5f, col(app.c->separator), 1);
    const std::wstring later = tr(L"You can add or remove games any time in Settings > Mods.");
    cv.text(fit(later, t::kCallout, inner), t::kCallout, {card.x + pad, fy + 10, inner, 20}, col(app.c->label_secondary));
    reader_text({card.x + pad, fy + 10, inner, 20}, later);
    const float by = fy + 40;
    if (app.gamesIndex == 2 && !app.gamesInstalling) {
        const std::wstring found = tr(L"Select found games");
        button(kPickerSelectFound, {card.x + pad, by, button_width(found), t::kControlHeight}, found, Btn::Secondary);
    }
    const int n = ticked_count();
    bool anyFailed = false;
    for (const App::GameRow& r : app.gameRows)
        anyFailed = anyFailed || r.state == 4;
    const std::wstring main = app.gamesInstalling ? tr(L"Installing…")
                              : n > 0             ? trn(n, L"Install {count} Game", L"Install {count} Games",
                                                        {{L"count", std::to_wstring(n)}})
                                                  : tr(L"Install");
    float bx = card.right() - pad - button_width(main);
    if (n > 0 && !app.gamesInstalling) {
        button(kPickerInstall, {bx, by, button_width(main), t::kControlHeight}, main, Btn::Primary);
    } else {  // nothing ticked (or installing): shown, does nothing
        const Rect r{bx, by, button_width(main), t::kControlHeight};
        cv.fill(r, col(app.c->control_bg), t::kRadiusControl);
        cv.text(main, kButtonLabel, r, col(app.c->label_tertiary), Align::Center);
        reader_text(r, main);
    }
    if (!app.gamesInstalling) {
        const std::wstring skip = anyFailed ? tr(L"Close") : tr(L"Skip for now");
        const float sw = button_width(skip);
        bx -= sw + 8;
        button(kPickerSkip, {bx, by, sw, t::kControlHeight}, skip, Btn::Ghost);
    }
}

bool game_picker_press(Ctl id, int) {
    if (id >= kPickerTick0 && id <= kPickerTickLast) {
        const size_t i = static_cast<size_t>(id - kPickerTick0);
        if (i < app.gameRows.size() && !app.gamesInstalling)
            app.gameRows[i].entry.ticked = !app.gameRows[i].entry.ticked;
    } else if (id >= kPickerRetry0 && id <= kPickerRetryLast) {
        start_installs({static_cast<size_t>(id - kPickerRetry0)});
    } else if (id == kPickerSelectFound) {
        std::vector<PickerEntry> entries;
        for (const App::GameRow& r : app.gameRows)
            entries.push_back(r.entry);
        select_found(entries);
        for (size_t i = 0; i < entries.size(); ++i)
            if (app.gameRows[i].state != 3)
                app.gameRows[i].entry.ticked = app.gameRows[i].entry.ticked || entries[i].ticked;
    } else if (id == kPickerSkip) {
        close_game_picker(true);
    } else if (id == kPickerInstall) {
        std::vector<size_t> rows;
        for (size_t i = 0; i < app.gameRows.size(); ++i)
            if (app.gameRows[i].entry.ticked && app.gameRows[i].state != 3)
                rows.push_back(i);
        start_installs(rows);
    } else if (id == kPickerRetryIndex) {
        read_games_index();
    } else if (id >= kMoreInstall0 && id <= kMoreInstallLast) {
        start_installs({static_cast<size_t>(id - kMoreInstall0)});
    } else if (id >= kMoreRestore0 && id <= kMoreRestoreLast) {
        const size_t i = static_cast<size_t>(id - kMoreRestore0);
        if (i < app.gameRows.size() && !app.gamesInstalling) {
            if (game_running()) {
                app.modsMessage = tr(L"Close the game first: the mod’s DLL is in use.");
                app.modsTone = 1;
            } else {
                const InstallResult r = restore_mod_backup(launcher_mods_folder(), app.gameRows[i].entry.id, L"");
                if (r.ok)
                    record_mod_update(app.ini, launcher_mods_folder(), app.gameRows[i].entry.id);
                app.modsMessage = r.ok ? tr(L"Went back: its games are in the rail again.") : r.error;
                app.modsTone = r.ok ? 0 : 2;
                mods_refresh();
                refresh_game_rows();
            }
        }
    } else {
        return false;
    }
    InvalidateRect(app.hwnd, nullptr, FALSE);
    return true;
}

void more_games_group(Body& b) {
    if (app.gamesIndex == 0 && b.drawing() && !app.searchIndexing) read_games_index();
    b.boxed(tr(L"More games from Sim-QVFR"), [](Body& in) {  // a panel section: its rows in a card
        if (test_releases_on())
            in.note(tr(L"TEST BUILD: games come from a local test folder, not GitHub, and aren’t signed."));
        if (app.gamesIndex == 0 || app.gamesIndex == 1) {
            in.note(tr(L"Reading the list of Sim-QVFR’s games…"));
            return;
        }
        if (app.gamesIndex == 3) {
            in.action(app.gamesNotPublished ? tr(L"No games are published yet") : tr(L"The list couldn’t be read"),
                      app.gamesNotPublished ? trf(L"Try again later, or add a mod’s zip with Add Mod…. ({why})", {{L"why", app.gamesIndexError}})
                                            : app.gamesIndexError,
                      kPickerRetryIndex, tr(L"Retry"));
            return;
        }
        if (app.gameRows.empty()) {
            in.note(tr(L"Every game Sim-QVFR offers is installed."));
            return;
        }
        for (size_t i = 0; i < app.gameRows.size() && i <= kMoreInstallLast - kMoreInstall0; ++i) {
            const App::GameRow& row = app.gameRows[i];
            const PickerEntry& e = row.entry;
            std::wstring desc = e.description;
            if (row.state == 1 || row.state == 2)
                desc = row.state == 1 ? std::wstring(tr(L"Waiting")) : app.gamesProgress.step;
            else if (row.state == 4)
                desc = row.error;
            else if (!e.needsNewer.empty())
                desc = e.needsNewer;
            else
                desc += L", " + download_size(e.size);
            std::wstring backupFolder, backupVersion;
            const bool backup = find_mod_backup(launcher_mods_folder(), e.id, backupFolder, backupVersion);
            const std::wstring install = row.state == 4 ? tr(L"Retry") : tr(L"Install");
            const std::wstring back = trf(L"Go back to {version}", {{L"version", backupVersion}});
            const bool canInstall = !e.release.tag.empty() && row.state != 1 && row.state != 2 && !app.gamesInstalling;
            const float iw = canInstall ? button_width(install) : 0, gw = backup && !app.gamesInstalling ? button_width(back) : 0;
            const float tw = iw + gw + (iw > 0 && gw > 0 ? 8 : 0);
            in.trailing(e.title, desc, tw, t::kControlHeight, [=](const Rect& r) {
                float x = r.x;
                if (gw > 0) {
                    button(static_cast<Ctl>(kMoreRestore0 + i), {x, r.y, gw, t::kControlHeight}, back, Btn::Secondary);
                    x += gw + 8;
                }
                if (iw > 0)
                    button(static_cast<Ctl>(kMoreInstall0 + i), {x, r.y, iw, t::kControlHeight}, install, Btn::Secondary);
            });
        }
    });
}

}  // namespace simqvfr::launcher::ui::win
