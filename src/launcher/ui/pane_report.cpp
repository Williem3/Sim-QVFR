// Report an issue (its panel), the report's zip (and dragging it into the issue), exporting the logs, the Get help card,
// and the description box (a native edit over the canvas).
#include <algorithm>
#include <map>
#include <cmath>
#include <string>
#include <vector>

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include "../launcher.h"
#include "../launch_plan.h"
#include "../crash_blame.h"
#include "../report.h"
#include "../update_check.h"
#include "../../games/game.h"
#include "../../log_prefix.h"
#include "launcher_version.h"
#include "window_state.h"
#include "card.h"
#include "controls.h"
#include "form.h"

namespace simqvfr::launcher::ui::win {

namespace {

// What the report's zip holds, said where it is made and where it is attached: the issue is public.
constexpr const wchar_t* kReportZipPublic =
    I18N(L"The zip holds your logs, game settings and recent captures (screenshots of the game). Anyone can see it once "
         L"it is in the issue.");


// "<prefix>-<local time>.zip".
std::wstring zip_name(const wchar_t* prefix) {
    SYSTEMTIME now;
    GetLocalTime(&now);
    return std::wstring(prefix) + L"-" + file_stamp(now) + L".zip";
}

// The files a report zips (report_files): the session logs, the ini files, the CPU captures and hang dumps,
// the game's crash reports and the OpenXR loader's output.
std::vector<ReportFile> logs_to_zip() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    const std::wstring gameCrashes = game_crashes_folder(games::launcher_game().crashReports);
    return report_files({logs_folder(), runtime_info_path(), app.ini, gameCrashes},
                        (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
}

// Explorer, `path` selected in its folder.
void show_in_explorer(const std::wstring& path) {
    const std::wstring select = L"/select,\"" + path + L"\"";
    ShellExecuteW(app.hwnd, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
}

}  // namespace

// Export logs: the files a report zips, in logs\sim-qvfr-logs-<time>.zip with details.md (version, PC,
// headset, settings, the last session), and Explorer showing it. No issue: for logs asked for directly.
void export_logs() {
    const std::wstring logs = logs_folder();
    CreateDirectoryW(logs.c_str(), nullptr);
    const std::wstring name = zip_name(L"sim-qvfr-logs");
    reload_runtime();
    IssueReport report{widen(SIM_QVFR_VERSION), app.s, app.runtime, system_info(), name};
    report.causes = likely_causes(app.s, app.runtime);
    report.gameSettings = newest_game_settings(logs);
    report.lastCrash = last_crash_text(runtime_info_path());
    report.launchError = last_launch_error(logs);
    report.gameNotes = session_report_notes(report.runtime.session.log);
    std::vector<ReportFile> files = logs_to_zip();
    files.push_back({L"details.md", L"", utf8(issue_details(report))});
    const std::wstring zip = logs + L"\\" + name;
    const std::wstring error = write_zip(zip, files);
    if (error.empty()) {
        app.exportZip = zip;
        show_in_explorer(zip);
    } else {
        app.status = Status::Error;
        app.error = trf(L"Could not write the logs' zip: {error}", {{L"error", error}});
        app.exportZip.clear();
    }
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

// Report an issue: the logs zipped into logs\sim-qvfr-report-<time>.zip (with the issue's text as
// issue.md), Explorer showing it, and a new issue on the kind's form, its fields prefilled (report.h).
void report_issue() {
    const std::wstring logs = logs_folder();
    CreateDirectoryW(logs.c_str(), nullptr);
    const std::wstring name = zip_name(L"sim-qvfr-report");
    reload_runtime();
    IssueReport report{widen(SIM_QVFR_VERSION), app.s, app.runtime, system_info(), name, app.reportKind};
    const int length = GetWindowTextLengthW(app.reportEdit);
    report.description.resize(static_cast<size_t>(std::max(length, 0)));
    GetWindowTextW(app.reportEdit, report.description.data(), length + 1);
    for (size_t at; (at = report.description.find(L"\r\n")) != std::wstring::npos;)  // the edit's line ends
        report.description.erase(at, 1);
    report.causes = likely_causes(app.s, app.runtime);
    report.gameSettings = newest_game_settings(logs);
    report.lastCrash = last_crash_text(runtime_info_path());
    report.launchError = last_launch_error(logs);
    report.gameNotes = session_report_notes(report.runtime.session.log);
    std::vector<ReportFile> files = logs_to_zip();
    files.push_back({L"issue.md", L"", utf8(issue_body(report))});
    const std::wstring zip = logs + L"\\" + name;
    const std::wstring error = write_zip(zip, files);
    if (error.empty()) {
        app.reportZip = zip;
        InvalidateRect(app.hwnd, nullptr, FALSE);
        show_in_explorer(zip);
    } else {
        app.status = Status::Error;
        app.error = trf(L"Could not write the report's zip: {error}", {{L"error", error}});
        report.zipName.clear();
        app.reportZip.clear();
        InvalidateRect(app.hwnd, nullptr, FALSE);
    }
    // A game a community mod adds: its author's repository, unless the last crash was in Sim-QVFR's own core.
    ModIssueTarget target;
    bool community = false;
    const bool modderRepo = shown_game_issue_target(target, community);
    const IssueRoute route = issue_route(community, modderRepo, last_crash_in_core(runtime_info_path(), games::launcher_game().name));
    if (route == IssueRoute::Modder) {
        // Their form only when GitHub shows it's on their default branch (asked once a session, briefly); else, or
        // when GitHub can't be asked, a plain issue with every field in its body.
        if (!target.form.empty()) {
            static std::map<std::wstring, bool> checked;
            const std::wstring key = target.repo + L"/" + std::wstring(target.form.begin(), target.form.end());
            auto it = checked.find(key);
            if (it == checked.end()) {
                std::string body;
                std::wstring why;
                const bool fetched = fetch_releases(body, why, issue_form_api_path(target.repo, target.form).c_str(), 2500);
                it = checked.emplace(key, issue_form_found(fetched, body)).first;
            }
            target.form = usable_issue_form(target.form, it->second);
        }
        const std::string url = mod_issue_url(report, target);
        ShellExecuteA(app.hwnd, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    if (route == IssueRoute::ModderNoRepo) {  // no place for reports named: the logs are saved, its page opens
        if (!target.source.empty())
            ShellExecuteW(app.hwnd, L"open", target.source.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    // [launcher] issue_repo: another repository with the forms, to try them before they reach this one's.
    wchar_t repo[128] = {};
    GetPrivateProfileStringW(L"launcher", L"issue_repo", kIssueRepo, repo, static_cast<DWORD>(std::size(repo)), app.ini.c_str());
    std::vector<IssueField> fields = issue_fields(report);
    if (route == IssueRoute::OursCoreFault && !fields.empty())  // "what": says why it came here, not to the mod's author
        fields.front().value = core_fault_note(target.modName) + fields.front().value;
    const std::string url =
        issue_url(repo, kIssueTemplates[std::clamp(report.kind, 0, kIssueKindCount - 1)], issue_title(report), fields);
    ShellExecuteA(app.hwnd, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// The report's zip in Explorer, selected.
void show_report_zip() { show_in_explorer(app.reportZip); }

// The zip tile held down: dragged, the zip itself (Explorer's data object for it, so a browser's drop takes it
// as a file, the issue's upload); only clicked, Explorer shows it. GitHub has no API to attach it for the user.
void drag_report_zip(int px, int py) {
    if (GetFileAttributesW(app.reportZip.c_str()) == INVALID_FILE_ATTRIBUTES) {  // deleted meanwhile
        app.reportZip.clear();
        InvalidateRect(app.hwnd, nullptr, FALSE);
        return;
    }
    POINT pt{px, py};
    ClientToScreen(app.hwnd, &pt);
    if (!DragDetect(app.hwnd, pt)) {
        show_report_zip();
        return;
    }
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (FAILED(SHParseDisplayName(app.reportZip.c_str(), nullptr, &pidl, 0, nullptr)))
        return;
    IShellFolder* folder = nullptr;
    PCUITEMID_CHILD child = nullptr;
    IDataObject* data = nullptr;
    if (SUCCEEDED(SHBindToParent(pidl, IID_PPV_ARGS(&folder), &child))) {
        folder->GetUIObjectOf(app.hwnd, 1, &child, IID_IDataObject, nullptr, reinterpret_cast<void**>(&data));
        folder->Release();
    }
    if (data) {
        DWORD effect = 0;
        SHDoDragDrop(app.hwnd, data, nullptr, DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
        data->Release();
    }
    CoTaskMemFree(pidl);
}

namespace {

float report_zip_section(float x, float y, float w, bool draw);

}  // namespace

// The Report an issue panel's content: what the last session points to, then the kind of problem, what happened and
// the button (report_issue), then the zip to drag into the issue.
float report_pane(float x, float y, float w, bool draw) {
    float h = 0;
    // Known causes the last session shows come first: many problems end there.
    const std::vector<Cause> causes = likely_causes(app.s, app.runtime);
    if (!causes.empty()) {
        std::vector<Row> rows;
        for (const Cause& c : causes) {
            Row row;
            row.label = c.shownTitle;  // the report carries the English (report.cpp)
            row.desc = c.shownFix;
            row.control = [](const Rect&) {};  // text only
            rows.push_back(row);
        }
        h += section(x, y + h, w, tr(L"Before you report"), rows,
                     tr(L"What the launcher noticed about the last session, and what to try. The report includes "
                        L"these."),
                     draw);
        h += t::kSpace6;
    }
    Row kind;
    kind.label = tr(L"Kind of problem");
    std::vector<std::wstring> kinds;  // as shown; the report writes the English (kIssueKinds)
    for (const wchar_t* k : kIssueKinds)
        kinds.push_back(tr(k));
    kind.controlW = popup_width(kinds.data(), kIssueKindCount, 160);
    kind.controlH = t::kControlHeight;
    kind.control = [](const Rect& r) { popup_button(kDiagKind, r, tr(kIssueKinds[app.reportKind]), false); };
    Row description;
    constexpr float kEditH = 96;
    description.fullHeight = [](float) { return t::kBody.lineHeight + t::kSpace2 + kEditH; };
    description.full = [](const Rect& r) {
        app.canvas.text(tr(L"What happened?"), t::kBody, {r.x, r.y, r.w, t::kBody.lineHeight}, col(app.c->label));
        const Rect field{r.x, r.y + t::kBody.lineHeight + t::kSpace2, r.w, kEditH};
        app.canvas.fill(field, col(app.c->field_bg), t::kRadiusControl);
        app.canvas.stroke(field, col(app.c->control_border), 1, t::kRadiusControl);
        if (focused(kDiagDescription) || GetFocus() == app.reportEdit)
            focus_ring(field, t::kRadiusControl);
        app.reportEditRect = {field.x + 6, field.y + 5, field.w - 12, field.h - 10};
        app.hits.push_back({kDiagDescription, field});
        if (!IsWindowVisible(app.reportEdit) || !report_edit_fits()) {  // the edit is hidden: its text, clipped here
            std::wstring text(static_cast<size_t>(GetWindowTextLengthW(app.reportEdit)), L'\0');
            GetWindowTextW(app.reportEdit, text.data(), static_cast<int>(text.size()) + 1);
            app.canvas.push_clip(field);
            const std::wstring shown =
                text.empty() ? std::wstring(tr(L"What you saw, and what you expected instead.")) : text;
            app.canvas.text(shown, t::kBody, app.reportEditRect,
                            col(text.empty() ? app.c->label_secondary : app.c->label), Align::Leading, false, true);
            app.canvas.pop_clip();
        }
    };
    Row report;
    report.fullHeight = [](float) { return t::kControlHeight; };
    report.full = [](const Rect& r) {
        const float reportW = button_width(tr(L"Report an issue"));
        button(kDiagReport, {r.x, r.y, reportW, t::kControlHeight}, tr(L"Report an issue"), true);
    };
    h += section(x, y + h, w, tr(L"Describe the problem"), {kind, description, report},
                 tr(L"Needs a free GitHub account. Opens a bug report on GitHub with the details filled in, and zips "
                    L"the logs for you to drag into it."),
                 draw);
    if (!app.reportZip.empty()) {
        h += t::kSpace6;
        h += report_zip_section(x, y + h, w, draw);
    }
    return h;
}

// The Get help card: what the last session points to, then reporting an issue (its panel), exporting the logs alone,
// copying the summary, the logs folder.
Card help_card() {
    Card c{Tab::Game, tr(L"Get help")};
    c.body = [](Body& b) {
        const std::vector<Cause> causes = likely_causes(app.s, app.runtime);
        if (causes.empty())
            b.note(tr(L"Nothing stood out in the last session."));
        for (size_t i = 0; i < causes.size() && i < 2; ++i)  // the report carries the English (report.cpp)
            b.row(causes[i].shownTitle, causes[i].shownFix, L"");
        if (causes.size() > 2) {
            std::vector<std::wstring> labels;
            for (size_t i = 2; i < causes.size(); ++i)
                labels.push_back(causes[i].shownTitle);
            const size_t more = causes.size() - 2;
            b.more(trn(static_cast<long long>(more), L"{count} more cause", L"{count} more causes",
                       {{L"count", std::to_wstring(more)}}),
                   labels, [causes](Body& m) {
                for (size_t i = 2; i < causes.size(); ++i)
                    m.row(causes[i].shownTitle, causes[i].shownFix, L"");
            });
        }
        b.actions({{kReportOpen, tr(L"Report an issue…"), Btn::Primary}});
        // Where a report goes and that its zip is public: behind Show details (the Report an issue panel says both again
        // before anything is sent), so the card leads with the causes and the button.
        b.more(tr(L"details"), {}, [](Body& m) {
            // Where it goes: a community mod's game, to its author (unless the last crash was Sim-QVFR's own).
            ModIssueTarget target;
            bool community = false;
            const bool modderRepo = shown_game_issue_target(target, community);
            switch (issue_route(community, modderRepo, last_crash_in_core(runtime_info_path(), games::launcher_game().name))) {
            case IssueRoute::Modder:
                m.note(trf(L"{game} comes from {mod}, so reports go to its author on GitHub ({repo}). Needs a free GitHub "
                           L"account: it opens an issue there with the details filled in, and zips the logs for you to drag "
                           L"into it.",
                           {{L"game", target.game}, {L"mod", target.modName}, {L"repo", target.repo}}));
                break;
            case IssueRoute::ModderNoRepo:
                m.note(trf(L"{game} comes from {mod}, whose author names no GitHub repository for reports: this zips the "
                           L"logs and opens the mod’s page, to contact its author there.",
                           {{L"game", target.game}, {L"mod", target.modName}}));
                break;
            case IssueRoute::OursCoreFault:
                m.note(trf(L"The last crash was in Sim-QVFR itself, not in {mod}, so this report goes to Sim-QVFR’s GitHub "
                           L"page. Needs a free GitHub account; the logs are zipped for you to drag in.",
                           {{L"mod", target.modName}}));
                break;
            case IssueRoute::Ours:
                m.note(tr(L"Needs a free GitHub account: it opens a bug report on the developer’s GitHub page with the details "
                          L"filled in, and zips the logs for you to drag into it."));
                break;
            }
            m.note(tr(kReportZipPublic));
        });
        // No GitHub account, or asked for the logs alone: other ways, behind a More.
        b.more(tr(L"other ways to share"), {tr(L"Export logs"), tr(L"Copy summary"), tr(L"Open the logs folder")},
               [](Body& m) {
            m.actions({{kDiagExport, tr(L"Save the logs as a zip")},
                       {kDiagCopy, tr(L"Copy summary")},
                       {kDiagLogs, tr(L"Open the logs folder")}});
            m.note(tr(L"No GitHub account? Save the logs as a zip and send it where you ask for help, with a few words "
                      L"on what happened."));
        });
        if (!app.exportZip.empty()) {
            const size_t slash = app.exportZip.find_last_of(L'\\');
            b.note(trf(L"Saved {file} and shown in Explorer.",
                       {{L"file", slash == std::wstring::npos ? app.exportZip : app.exportZip.substr(slash + 1)}}));
        }
    };
    return c;
}

namespace {

// The report's zip, to drag from here onto the issue: the step reports most often miss.
float report_zip_section(float x, float y, float w, bool draw) {
    Row zip;
    constexpr float kTileH = 56;
    zip.fullHeight = [](float) { return kTileH; };
    zip.full = [](const Rect& r) {
        const Rect tile{r.x, r.y, r.w, kTileH};
        // Pressed a step stronger than hovered.
        const bool over = pointer_in(tile), down = app.pressed == kDiagZip && tile.contains(app.mouseX, app.mouseY);
        app.canvas.fill(tile, col(app.c->accent_fill, down ? 0.22f : over ? 0.16f : 0.1f), t::kRadiusControl);
        app.canvas.stroke(tile, col(app.c->accent, 0.6f), 1, t::kRadiusControl);
        if (focused(kDiagZip))
            focus_ring(tile, t::kRadiusControl);
        // A file with a zipper.
        constexpr const char* kIconZip = "M4 1.75h5.5l3 3v9.5H4zM9.5 1.75v3h3M7 3h1M7 5h1M7 7h1M6.75 9h1.5v2h-1.5z";
        const float iw = 28;
        app.canvas.path(kIconZip, {tile.x + t::kSpace4, tile.y + (kTileH - iw) / 2, iw, iw}, 16, col(app.c->accent), 1.4f);
        const float tx = tile.x + t::kSpace4 + iw + t::kSpace3, tw = tile.right() - t::kSpace4 - tx;
        const size_t slash = app.reportZip.find_last_of(L'\\');
        const std::wstring name = slash == std::wstring::npos ? app.reportZip : app.reportZip.substr(slash + 1);
        // Cut with an ellipsis in a narrow window (a long zip name).
        app.canvas.text(fit(tr(L"Drag this onto the GitHub issue"), t::kHeadline, tw), t::kHeadline,
                        {tx, tile.y + 9, tw, t::kHeadline.lineHeight}, col(app.c->label));
        app.canvas.text(fit(name + L" · " + tr(L"click to show it in Explorer"), t::kCallout, tw), t::kCallout,
                        {tx, tile.y + 9 + t::kHeadline.lineHeight + 2, tw, t::kCallout.lineHeight}, col(app.c->label_secondary));
        app.hits.push_back({kDiagZip, tile});
    };
    return section(x, y, w, tr(L"Attach the logs"), {zip},
                   tr(L"GitHub can’t attach it for you: drop it into the issue’s “Screenshots and logs” box.") +
                       std::wstring(L" ") + tr(kReportZipPublic),
                   draw);
}

}  // namespace

void place_report_edit() {
    const Rect& r = app.reportEditRect;
    if (!app.reportEdit)
        return;
    if (app.panel != PanelKind::Report || !report_edit_fits() || app.popup.open || app.sheet.open) {
        if (GetFocus() == app.reportEdit)
            SetFocus(app.hwnd);
        ShowWindow(app.reportEdit, SW_HIDE);
        return;
    }
    const float k = app.canvas.dpi_scale();
    edit_font();
    const int x = static_cast<int>(std::lround(r.x * k)), y = static_cast<int>(std::lround(r.y * k));
    const int w = static_cast<int>(std::lround(r.w * k)), h = static_cast<int>(std::lround(r.h * k));
    SetWindowPos(app.reportEdit, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (app.reportBrushRgb != app.c->field_bg)  // the theme changed: its colours (WM_CTLCOLOREDIT)
        InvalidateRect(app.reportEdit, nullptr, TRUE);
}

namespace {

// The description box's keys: Tab and Shift+Tab move on through the window's focus order; Escape leaves it.
LRESULT CALLBACK report_edit_proc(HWND edit, UINT message, WPARAM wParam, LPARAM lParam) {
    static const WNDPROC base = reinterpret_cast<WNDPROC>(GetPropW(edit, L"simqvfr.base"));
    if (message == WM_KEYDOWN && (wParam == VK_TAB || wParam == VK_ESCAPE)) {
        app.focus = kDiagDescription;
        SetFocus(app.hwnd);
        if (wParam == VK_TAB)
            on_key(VK_TAB);
        InvalidateRect(app.hwnd, nullptr, FALSE);
        return 0;
    }
    if (message == WM_CHAR && (wParam == L'\t' || wParam == 27))  // already handled as keys
        return 0;
    if (message == WM_SETFOCUS || message == WM_KILLFOCUS)
        InvalidateRect(app.hwnd, nullptr, FALSE);  // the field's focus ring
    return CallWindowProcW(base, edit, message, wParam, lParam);
}

}  // namespace

void create_report_edit() {
    app.reportEdit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
                                     0, 0, 0, 0, app.hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!app.reportEdit)
        return;
    SendMessageW(app.reportEdit, EM_SETLIMITTEXT, 4000, 0);  // the link has room for about that much
    SetPropW(app.reportEdit, L"simqvfr.base", reinterpret_cast<HANDLE>(GetWindowLongPtrW(app.reportEdit, GWLP_WNDPROC)));
    SetWindowLongPtrW(app.reportEdit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(report_edit_proc));
}

}  // namespace simqvfr::launcher::ui::win
