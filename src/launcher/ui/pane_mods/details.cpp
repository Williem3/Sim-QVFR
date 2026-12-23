// Mods in the launcher (src/launcher/ui/pane_mods/): a mod's Details over the Settings panel (what loads and why,
// approval, Allow online, games, updates, Technical details) and what its buttons do.
#include <algorithm>
#include <functional>
#include <string>
#include <vector>

#include <windows.h>
#include <shellapi.h>

#include "../../mod_catalog.h"
#include "../../mod_update.h"
#include "../../../games/game.h"
#include "../../../mod_api/mod_trust.h"
#include "../window_state.h"
#include "../card.h"
#include "../controls.h"
#include "internal.h"

namespace simqvfr::launcher::ui::win {

namespace {

std::wstring short_hash(const std::string& sha) { return std::wstring(sha.begin(), sha.begin() + std::min<size_t>(12, sha.size())); }

std::wstring widen_reason(const std::string& why) { return std::wstring(why.begin(), why.end()); }

constexpr const char* kIconBlock = "M3.6 3.6l8.8 8.8";
constexpr const char* kIconClose = "M4 4L12 12M12 4L4 12";

// Text cut from its start ("…\mods\hello") to fit `w`.
std::wstring fit_left(const std::wstring& text, const t::TypeStyle& style, float w) {
    if (app.canvas.measure(text, style) <= w)
        return text;
    std::wstring s = text;
    while (s.size() > 1 && app.canvas.measure(L"…" + s, style) > w)
        s.erase(0, 1);
    return L"…" + s;
}

// "owner/repo › path" for a GitHub link (its tree or blob and branch left out), else the link without https://.
std::wstring source_shown(const std::wstring& link) {
    std::wstring rest = link.rfind(L"https://", 0) == 0 ? link.substr(8) : link;
    const std::wstring gh = L"github.com/";
    if (rest.rfind(gh, 0) != 0)
        return rest;
    rest = rest.substr(gh.size());
    std::vector<std::wstring> parts;
    for (size_t at = 0; at <= rest.size();) {
        const size_t slash = rest.find(L'/', at);
        const std::wstring part = rest.substr(at, slash == std::wstring::npos ? std::wstring::npos : slash - at);
        if (!part.empty())
            parts.push_back(part);
        if (slash == std::wstring::npos)
            break;
        at = slash + 1;
    }
    if (parts.size() < 2)
        return rest;
    std::wstring shown = parts[0] + L"/" + parts[1];
    size_t from = 2;
    if (parts.size() > 3 && (parts[2] == L"tree" || parts[2] == L"blob")) {
        from = 4;  // and the branch; one named feature/…, bugfix/…, deprecate/… or release/… takes two parts
        static const wchar_t* kPrefixes[] = {L"feature", L"bugfix", L"deprecate", L"release", L"hotfix"};
        for (const wchar_t* p : kPrefixes)
            if (parts[3] == p && parts.size() > 4)
                from = 5;
    }
    std::wstring path;
    for (size_t k = from; k < parts.size(); ++k)
        path += (path.empty() ? L"" : L"/") + parts[k];
    return path.empty() ? shown : shown + L" › " + path;
}

// ---- Details ----

// The banner's tone, title and text: what the core will do with the mod, for players.
struct Banner {
    int tone;  // 0 green, 1 amber, 2 red, 3 grey
    std::wstring title, text;
};

Banner banner_of(const ModEntry& m, const ModStatus& st) {
    if (!m.error.empty())
        return {2, tr(L"Won’t load"), m.error};
    if (m.developer && st.offline.trust == ModTrust::Community)
        return {1, tr(L"Developer mode: your own build"),
                tr(L"Loads from your developer folder without approval, so each rebuild runs at the next launch. Offline "
                   L"only: it never runs while a game’s anti-cheat is active. Still a third-party mod in logs and "
                   L"reports.")};
    switch (st.offline.trust) {
    case ModTrust::Official: return {0, tr(L"Sim-QVFR’s own mod, signed by Williem3"), tr(L"It runs in every launch.")};
    case ModTrust::FirstPartyUnsignedBuild:
        return {3, tr(L"Sim-QVFR’s own mod, unsigned test build"),
                tr(L"This build isn’t signed, so the mod stays off while a game’s anti-cheat is active.")};
    case ModTrust::Community:
        if (!st.facts.signatureTrusted)
            return {1, tr(L"Third-party mod, not signed"),
                    tr(L"Not made by Sim-QVFR. You approved it, so it runs offline, but it never runs while a game’s "
                       L"anti-cheat is active.")};
        return {st.approval.online ? 1 : 3, trf(L"Third-party mod, signed by {signer}", {{L"signer", st.facts.signer}}),
                st.approval.online
                    ? tr(L"Not made by Sim-QVFR. You approved it and allowed it online: it also runs while a game’s "
                         L"anti-cheat is active, which may kick or ban you for it.")
                    : tr(L"Not made by Sim-QVFR. You approved it, so it runs offline. You can allow it online below.")};
    case ModTrust::Refused: break;
    }
    if (st.approvable && !st.approval.sha256.empty())
        return {2, tr(L"Not loading: the file changed"),
                tr(L"This mod’s file is different from the one you approved. Review the source, then approve it again to "
                   L"turn it back on.")};
    if (st.approvable)
        return {1, tr(L"Not approved yet"),
                tr(L"Not made by Sim-QVFR. It runs inside the game with the game’s access: approve it only if you trust "
                   L"who made it.")};
    return {2, tr(L"Won’t load"), widen_reason(st.offline.why)};
}

constexpr float kLabelCol = 110;

// A label/value row inside a details card: the label muted on the left, `value` paints the rest and returns its height.
float detail_row(float x, float y, float w, bool draw, bool first, const std::wstring& label,
                 const std::function<float(float vx, float vy, float vw, bool draw)>& value) {
    const float pad = 12;
    const float vh = value(x + pad + kLabelCol, y + pad, w - 2 * pad - kLabelCol, false);
    const float h = std::max(20.0f, vh) + 2 * pad;
    if (draw) {
        if (!first)
            app.canvas.line(x + pad, y + 0.5f, x + w - pad, y + 0.5f, col(app.c->separator), 1);
        app.canvas.text(label, t::kCallout, {x + pad, y + pad, kLabelCol - 8, 20}, col(app.c->label_muted));
        reader_text({x + pad, y + pad, kLabelCol - 8, 20}, label);
        value(x + pad + kLabelCol, y + pad, w - 2 * pad - kLabelCol, true);
    }
    return h;
}

// A small button inside a value (Copy, Show in Explorer): trailing at `right`, the kit's one small size (28 high).
constexpr float kSmallControlH = 28;

float small_button(Ctl id, float right, float y, const std::wstring& label, bool draw) {
    const float w = std::ceil(app.canvas.measure(label, t::kSubheadline)) + 20;
    if (draw) {
        const Rect r{right - w, y - 4, w, kSmallControlH};
        const bool over = pointer_in(r);
        Color bg = col(over ? app.c->control_hover : app.c->control_bg), fg = col(app.c->label);
        if (!(over && strong_hover(r, t::kRadiusControl, false, bg, fg))) {
            app.canvas.fill(r, bg, t::kRadiusControl);
            app.canvas.stroke(r, col(app.c->control_border), 1, t::kRadiusControl);
        }
        app.canvas.text(label, t::kSubheadline, r, fg, Align::Center);
        app.hits.push_back({id, r, -1, {}, label});
        if (focused(id))
            focus_ring(r, t::kRadiusControl);
    }
    return w;
}

// A link (accent text) with a hit.
float link_text(Ctl id, float x, float y, float w, const std::wstring& text, bool draw) {
    const std::wstring shown = fit(text, t::kCallout, w);
    const float tw = std::min(w, std::ceil(app.canvas.measure(shown, t::kCallout)));
    if (draw) {
        const Rect r{x, y, tw, 20};
        const bool over = pointer_in(r);
        app.canvas.text(shown, t::kCallout, r, link_colour(over));
        if (over)
            app.canvas.line(x, y + 17.5f, x + tw, y + 17.5f, link_colour(over), 1);
        app.hits.push_back({id, r, -1, {}, text});
        if (focused(id))
            focus_ring(r.inset(-2, -1), t::kRadiusControl);
    }
    return 20;
}

// The details' scrolled part: banner, the main card, Technical details. Height; draws with `draw`.
float details_content(size_t i, float x, float y, float w, bool draw) {
    const ModEntry& m = app.mods[i];
    const ModStatus& st = app.modStatus[i];
    const bool own = mod_api::first_party_mod(m.id);
    Canvas& cv = app.canvas;
    float h = 0;
    // The banner.
    {
        const Banner bn = banner_of(m, st);
        const uint32_t bg[] = {app.c->success_bg, app.c->warning_bg, app.c->danger_bg,
                               app.dark ? 0x232732 : app.c->surface_2};
        const uint32_t fg[] = {app.c->success, app.c->warning, app.c->danger, app.c->label};
        const float tw = w - 24 - 26;
        const float th = bn.text.empty() ? 0 : cv.measure_height(bn.text, t::kCallout, tw);
        const float bh = 12 + 20 + (th > 0 ? 2 + th : 0) + 12;
        if (draw) {
            const Rect r{x, y + h, w, bh};
            cv.fill(r, col(bg[bn.tone]), kModCardRadius);
            cv.stroke(r,
                      col(bn.tone == 3 ? (app.dark ? 0x383e4d : app.c->card_border) : fg[bn.tone],
                          bn.tone == 3 ? 1.0f : 0.35f),
                      1, kModCardRadius);
            const char* icon = bn.tone == 0   ? kIconCheck
                               : bn.tone == 1 ? kIconWarn
                               : bn.tone == 3 ? kIconShield
                                              : nullptr;
            const Rect ir{r.x + 12, r.y + 13, 16, 16};
            if (icon)
                cv.path(icon, ir, 16, col(bn.tone == 3 ? app.c->label_secondary : fg[bn.tone]), 1.6f);
            else {
                cv.circle(ir.x + 8, ir.y + 8, 6.5f, col(fg[bn.tone]), false, 1.5f);
                cv.path(kIconBlock, ir, 16, col(fg[bn.tone]), 1.5f);
            }
            cv.text(bn.title, t::kBodyStrong, {r.x + 36, r.y + 11, tw, 20}, col(fg[bn.tone]));
            if (th > 0)
                cv.text(bn.text, t::kCallout, {r.x + 36, r.y + 33, tw, th + 2}, col(app.c->label_secondary),
                        Align::Leading, false, true);
            reader_text(r, bn.title + L". " + bn.text);
        }
        h += bh + 12;
    }
    // 3-column summary stat strip (Game, Updates, Runtime).
    if (m.error.empty()) {
        constexpr float kStatH = 52.0f, kStatGap = 8.0f;
        const float sw = (w - 2 * kStatGap) / 3.0f;
        const auto it = app.modReleases.find(m.id);
        const auto failed = app.modUpdateErrors.find(m.id);
        const bool newer = update_available(i);
        const bool hasUpdates = own || !m.updatesRepo.empty() || !m.updatesProblem.empty();
        const auto tooOld = app.modNeedsNewerCore.find(m.id);
        const std::wstring gameVal = m.games.empty() ? std::wstring(tr(L"All"))
                                     : m.games.size() > 1
                                         ? trf(L"{count} games", {{L"count", std::to_wstring(m.games.size())}})
                                         : mod_game_name(m.games.front());
        const std::wstring updVal = !hasUpdates ? L"—"
                                    : newer     ? trf(L"v{version}", {{L"version", it->second.version}})
                                    : tooOld != app.modNeedsNewerCore.end() ? tr(L"Update available")
                                    : !app.modsChecked                      ? tr(L"Not checked")
                                    : failed != app.modUpdateErrors.end()   ? tr(L"Check failed")
                                    : it != app.modReleases.end()           ? tr(L"Up to date")
                                                                            : tr(L"None yet");
        const uint32_t updCol = !hasUpdates                                        ? app.c->label_secondary
                                : (newer || tooOld != app.modNeedsNewerCore.end()) ? app.c->warning
                                : failed != app.modUpdateErrors.end()              ? app.c->danger
                                : (app.modsChecked && it != app.modReleases.end()) ? app.c->success
                                                                                   : app.c->label_secondary;
        std::wstring rtVal;
        if (m.abi > 0) rtVal = trf(L"ABI {abi}", {{L"abi", std::to_wstring(m.abi)}});
        if (!m.sdk.empty()) {
            const size_t dash = m.sdk.find(L'-');
            const std::wstring shortSdk = dash == std::wstring::npos ? m.sdk : m.sdk.substr(0, dash);
            if (!shortSdk.empty()) rtVal += (rtVal.empty() ? L"" : L", ") + shortSdk;
        }
        if (rtVal.empty()) rtVal = L"—";
        if (draw) {
            const std::wstring labels[3] = {m.games.size() > 1 ? tr(L"Games") : tr(L"Game"), tr(L"Updates"),
                                            tr(L"Runtime")};
            const std::wstring values[3] = {gameVal, updVal, rtVal};
            const uint32_t vcols[3] = {app.c->label, updCol, app.c->label};
            for (int c = 0; c < 3; ++c) {
                const Rect sr{x + static_cast<float>(c) * (sw + kStatGap), y + h, sw, kStatH};
                cv.fill(sr, col(app.c->surface), kModCardRadius);
                cv.stroke(sr, col(app.c->card_border), 1, kModCardRadius);
                cv.text(labels[c], t::kFootnote, {sr.x + 10, sr.y + 8, sr.w - 20, 14}, col(app.c->label_muted));
                const t::TypeStyle& vs = c == 2 ? t::kMono : t::kBodyStrong;
                cv.text(fit(values[c], vs, sr.w - 20), vs, {sr.x + 10, sr.y + 25, sr.w - 20, 20}, col(vcols[c]));
                reader_text(sr, labels[c] + L": " + values[c]);
            }
        }
        h += kStatH + 12;
    }
    // Conditional action/trust card: Games, Patches game code, Approval, Online, Updates actions, Settings link.
    {
        using Value = std::function<float(float, float, float, bool)>;
        std::vector<std::pair<std::wstring, Value>> rows;
        // By name where the strip above can't say it: it only counts several, and a mod that won't load has no strip.
        if (m.games.size() > 1 || (!m.error.empty() && !m.games.empty()))
            rows.push_back({tr(L"Games"), [names = games_line(m)](float vx, float vy, float vw, bool d) {
                                const float th = app.canvas.measure_height(names, t::kCallout, vw);
                                if (d) {
                                    app.canvas.text(names, t::kCallout, {vx, vy, vw, th + 2}, col(app.c->label),
                                                    Align::Leading, false, true);
                                    reader_text({vx, vy, vw, th}, names);
                                }
                                return std::max(20.0f, th);
                            }});
        if (m.error.empty() && m.patchesGameCode)
            rows.push_back({tr(L"Game code"), [](float vx, float vy, float vw, bool d) {
                                const std::wstring text =
                                    tr(L"It changes the game’s own code, beyond what Sim-QVFR’s services do. It never runs "
                                       L"while a game’s anti-cheat is active (it can’t be allowed online), and is never "
                                       L"listed as verified.");
                                const float th = app.canvas.measure_height(text, t::kCallout, vw);
                                if (d) {
                                    const float pw = pill(vx, vy - 1, 1, tr(L"Patches game code"), kIconWarn, false, true);
                                    reader_text({vx, vy - 1, std::min(pw, vw), 22}, tr(L"Patches game code"));
                                    app.canvas.text(text, t::kCallout, {vx, vy + 28, vw, th + 2}, col(app.c->label_secondary),
                                                    Align::Leading, false, true);
                                }
                                return 28 + th;
                            }});
        if (m.error.empty() && st.approvable) {
            rows.push_back({tr(L"Approval"), [&st](float vx, float vy, float vw, bool d) {
                                const bool approved = st.offline.trust == ModTrust::Community;
                                const bool changed = !approved && !st.approval.sha256.empty();
                                const std::wstring head = approved ? tr(L"Approved for this exact file")
                                                          : changed ? tr(L"Needs approval again")
                                                                    : tr(L"Not approved");
                                const std::wstring sub =
                                    approved ? tr(L"If the file changes, it stops loading until you approve it again.")
                                    : changed ? trf(L"Approved {old}…, now {now}…", {{L"old", short_hash(st.approval.sha256)},
                                                                                     {L"now", short_hash(st.facts.sha256)}})
                                              : tr(L"It won’t run until you approve it.");
                                const t::TypeStyle& subStyle = changed ? t::kMono : t::kCallout;
                                const float sh = app.canvas.measure_height(sub, subStyle, vw);
                                if (d) {
                                    const int tone = approved ? 0 : 1;
                                    const Color c = col(tone == 0 ? app.c->success : app.c->warning);
                                    app.canvas.path(approved ? kIconCheck : kIconWarn, {vx, vy + 2, 16, 16}, 16, c, 1.6f);
                                    app.canvas.text(head, t::kBodyMedium, {vx + 22, vy, vw - 22, 20}, c);
                                    app.canvas.text(sub, subStyle, {vx, vy + 24, vw, sh + 2}, col(app.c->label_secondary),
                                                    Align::Leading, false, true);
                                }
                                return 24 + sh;
                            }});
            const int n = static_cast<int>(i);
            if (!(st.offline.trust == ModTrust::Community && !st.facts.signatureTrusted))  // else the banner says it
            rows.push_back({tr(L"Online"), [&st, &m, n](float vx, float vy, float vw, bool d) {
                                const bool approved = st.offline.trust == ModTrust::Community;
                                if (!st.facts.signatureTrusted || !approved || m.patchesGameCode) {
                                    const std::wstring text =
                                        m.patchesGameCode ? tr(L"Never runs while a game’s anti-cheat is active: it patches game code")
                                        : !st.facts.signatureTrusted ? tr(L"Never runs while a game’s anti-cheat is active")
                                                                     : tr(L"Approve it first.");
                                    const float th = app.canvas.measure_height(text, t::kBodyMedium, vw);
                                    if (d)
                                        app.canvas.text(text, t::kBodyMedium, {vx, vy, vw, th + 2}, col(app.c->label),
                                                        Align::Leading, false, true);
                                    return th;
                                }
                                const std::wstring text = st.approval.online
                                                              ? tr(L"Allowed while a game’s anti-cheat is active. It may kick or ban you.")
                                                              : tr(L"Off while a game’s anti-cheat is active.");
                                const float tw = vw - kSwitchW - 12;
                                const float th = app.canvas.measure_height(text, t::kCallout, tw);
                                if (d) {
                                    app.canvas.text(text, t::kCallout, {vx, vy, tw, th + 2}, col(app.c->label), Align::Leading,
                                                    false, true);
                                    const Rect s{vx + vw - kSwitchW, vy - 2, kSwitchW, kSwitchH};
                                    switch_track(s, st.approval.online, false, pointer_in(s) ? 1 : 0);
                                    const Ctl id = static_cast<Ctl>(kModOnline0 + n);
                                    app.hits.push_back({id, s, -1, {}, tr(L"Allow online"), st.approval.online ? 1 : 0});
                                    if (focused(id))
                                        focus_ring(s, t::kRadiusSwitch);
                                }
                                return std::max(th, kSwitchH - 4);
                            }});
        }
        if (m.error.empty() && (own || !m.updatesRepo.empty() || !m.updatesProblem.empty())) {
            const int n = static_cast<int>(i);
            const auto tooOld = app.modNeedsNewerCore.find(m.id);
            const auto failed = app.modUpdateErrors.find(m.id);
            const bool newer = update_available(static_cast<size_t>(n));
            std::wstring backupFolder, backupVersion;
            const bool backup = find_mod_backup(mods_folder_path(), m.id, backupFolder, backupVersion);
            // Show the Updates row whenever there is an action, problem, newer-core note, or a third-party repo source.
            if (newer || backup || !m.updatesProblem.empty() || tooOld != app.modNeedsNewerCore.end() ||
                failed != app.modUpdateErrors.end() || (!own && !m.updatesRepo.empty())) {
                rows.push_back(
                    {tr(L"Updates"), [&m, n, own, backup, backupVersion](float vx, float vy, float vw, bool d) {
                         const auto it = app.modReleases.find(m.id);
                         const auto failIt = app.modUpdateErrors.find(m.id);
                         const auto oldIt = app.modNeedsNewerCore.find(m.id);
                         const bool hasNewer = update_available(static_cast<size_t>(n));
                         const std::wstring from =
                             own ? std::wstring() : L" " + trf(L"(from {repo})", {{L"repo", m.updatesRepo}});
                         const std::wstring text =
                             !m.updatesProblem.empty() ? trf(L"None offered: {why}.", {{L"why", m.updatesProblem}})
                             : hasNewer
                                 ? trf(L"Version {version} is available.", {{L"version", it->second.version}}) + from
                             : oldIt != app.modNeedsNewerCore.end() ? oldIt->second
                             : failIt != app.modUpdateErrors.end()
                                 ? trf(L"Couldn’t check: {why}.", {{L"why", failIt->second}})
                                 : tr(L"Up to date.") + from;
                         if (d) {
                             float right = vx + vw;
                             if (hasNewer)
                                 right -=
                                     small_button(static_cast<Ctl>(kModInstall0 + n), right, vy, tr(L"Install"), true) +
                                     6;
                             if (backup)
                                 right -=
                                     small_button(static_cast<Ctl>(kModRestore0 + n), right, vy,
                                                  trf(L"Go back to {version}", {{L"version", backupVersion}}), true) +
                                     6;
                             app.canvas.text(fit(text, t::kCallout, std::max(40.0f, right - vx)), t::kCallout,
                                             {vx, vy, std::max(40.0f, right - vx), 20}, col(app.c->label));
                         }
                         return 20.0f;
                     }});
            }
        }
        if (!m.settings.empty())
            rows.push_back({tr(L"Settings"), [](float vx, float vy, float vw, bool d) {
                                return link_text(kModDetailSettings, vx, vy, vw, tr(L"Open on the Game tab ›"), d);
                            }});
        if (!rows.empty()) {
            float ch = 0;
            for (size_t k = 0; k < rows.size(); ++k)
                ch += detail_row(x, 0, w, false, k == 0, rows[k].first, rows[k].second);
            if (draw) {
                const Rect r{x, y + h, w, ch};
                cv.fill(r, col(app.c->group_bg), t::kRadiusGroup);
                cv.stroke(r, col(app.c->card_border), 1, t::kRadiusGroup);
                float ry = y + h;
                for (size_t k = 0; k < rows.size(); ++k)
                    ry += detail_row(x, ry, w, true, k == 0, rows[k].first, rows[k].second);
            }
            h += ch + 12;
        }
    }
    // Technical details: open or closed.
    {
        const std::wstring head = tr(L"Technical details");
        if (draw) {  // the shared expander's look (Body::more): its label and the chevron after it in the link blue
            constexpr float kChevronW = 10, kChevronGap = 6, kInset = 8;
            const float tw = std::ceil(cv.measure(head, kButtonLabel));
            const Rect hit{x, y + h, tw + kChevronGap + kChevronW, 24};
            const Rect fill{hit.x - kInset, hit.y, hit.w + 2 * kInset, hit.h};
            if (pointer_in(hit))
                cv.fill(fill, col(app.c->control_hover), t::kRadiusControl);
            cv.text(head, kButtonLabel, {hit.x, hit.y, tw + 2, hit.h}, col(app.c->blue_text));
            cv.path(app.modDetailTech ? "M1.5 7.5L5 4l3.5 3.5" : "M1.5 4.5L5 8l3.5-3.5",
                    {hit.x + tw + kChevronGap, hit.y + (hit.h - 12) / 2, kChevronW, 12}, 10, col(app.c->blue_text), 1.5f);
            app.hits.push_back({kModDetailTech, hit, -1, {}, head, app.modDetailTech ? 1 : 0});
            if (focused(kModDetailTech))
                focus_ring(hit.inset(-2, 0), t::kRadiusControl);
        }
        h += 24 + 8;
    }
    if (app.modDetailTech) {
        using Value = std::function<float(float, float, float, bool)>;
        std::vector<std::pair<std::wstring, Value>> rows;
        std::wstring built;
        if (!m.sdk.empty())
            built = trf(L"SDK {version}", {{L"version", m.sdk}});
        if (m.abi > 0)
            built += (built.empty() ? L"" : L", ") + trf(L"ABI {abi}", {{L"abi", std::to_wstring(m.abi)}});
        if (!built.empty())
            rows.push_back({tr(L"Built with"), [built](float vx, float vy, float vw, bool d) {
                                if (d)
                                    app.canvas.text(fit(built, t::kMono, vw), t::kMono, {vx, vy, vw, 20}, col(app.c->label));
                                return 20.0f;
                            }});
        // Its layout.json: what was left out of it, or why it isn't used (the game then has the default tabs).
        if (!m.layoutError.empty() || !m.layoutNotes.empty()) {
            std::wstring text = m.layoutError.empty() ? L"" : m.layoutError + L" (the default tabs are used).";
            for (const std::wstring& n : m.layoutNotes)
                text += (text.empty() ? L"" : L"\n") + n;
            rows.push_back({tr(L"Layout"), [text](float vx, float vy, float vw, bool d) {
                                const float th = app.canvas.measure_height(text, t::kCallout, vw);
                                if (d)
                                    app.canvas.text(text, t::kCallout, {vx, vy, vw, th + 2}, col(app.c->warning),
                                                    Align::Leading, false, true);
                                return std::max(20.0f, th);
                            }});
        }
        // Its importIni (a standalone mod's own ini, read once): which file, or why the block was left out.
        if (!m.importPath.empty() || !m.importProblem.empty()) {
            const std::wstring text = m.importProblem.empty()
                                          ? trf(L"{file} in the game’s folder, once", {{L"file", m.importPath}})
                                          : m.importProblem + L".";
            const bool problem = !m.importProblem.empty();
            rows.push_back({tr(L"Settings import"), [text, problem](float vx, float vy, float vw, bool d) {
                                const float th = app.canvas.measure_height(text, t::kCallout, vw);
                                if (d)
                                    app.canvas.text(text, t::kCallout, {vx, vy, vw, th + 2},
                                                    col(problem ? app.c->warning : app.c->label), Align::Leading, false, true);
                                return std::max(20.0f, th);
                            }});
        }
        if (!st.facts.sha256.empty())
            rows.push_back({tr(L"File hash"), [&st](float vx, float vy, float vw, bool d) {
                                if (d) {
                                    const float bw = small_button(kModDetailCopy, vx + vw, vy, tr(L"Copy"), true);
                                    app.canvas.text(fit(short_hash(st.facts.sha256) + L"…", t::kMono, vw - bw - 8), t::kMono,
                                                    {vx, vy, vw - bw - 8, 20}, col(app.c->label));
                                }
                                return 20.0f;
                            }});
        rows.push_back({tr(L"Signature"), [&st](float vx, float vy, float vw, bool d) {
                            if (d)
                                app.canvas.text(fit(signed_line(st), t::kCallout, vw), t::kCallout, {vx, vy, vw, 20},
                                                col(app.c->label));
                            return 20.0f;
                        }});
        if (!m.source.empty())
            rows.push_back({tr(L"Source"), [&m](float vx, float vy, float vw, bool d) {
                                link_text(kModDetailSource, vx, vy, vw, source_shown(m.source), d);
                                if (!m.license.empty() && d)
                                    app.canvas.text(fit(m.license, t::kSubheadline, vw), t::kSubheadline, {vx, vy + 20, vw, 17},
                                                    col(app.c->label_secondary));
                                return m.license.empty() ? 20.0f : 37.0f;
                            }});
        rows.push_back({tr(L"Folder"), [&m](float vx, float vy, float vw, bool d) {
                            if (d) {
                                const float bw = small_button(kModDetailFolder, vx + vw, vy, tr(L"Show in Explorer"), true);
                                app.canvas.text(fit_left(m.folder, t::kMono, vw - bw - 8), t::kMono, {vx, vy, vw - bw - 8, 20},
                                                col(app.c->label));
                            }
                            return 20.0f;
                        }});
        float ch = 0;
        for (size_t k = 0; k < rows.size(); ++k)
            ch += detail_row(x, 0, w, false, k == 0, rows[k].first, rows[k].second);
        if (draw) {
            const Rect r{x, y + h, w, ch};
            cv.fill(r, col(app.c->group_bg), t::kRadiusGroup);
            cv.stroke(r, col(app.c->card_border), 1, t::kRadiusGroup);
            float ry = y + h;
            for (size_t k = 0; k < rows.size(); ++k)
                ry += detail_row(x, ry, w, true, k == 0, rows[k].first, rows[k].second);
        }
        h += ch;
    }
    return h;
}

}  // namespace

// A mod's Details, over the Settings panel (app.modDetail): its header, the scrolled content, and the footer's buttons.
// Only it answers while open.
void mod_details_overlay() {
    if (app.panel != PanelKind::Settings || app.modDetail < 0)
        return;
    const StrongHover clearHover;  // its buttons and links show a clear hover
    const size_t i = static_cast<size_t>(app.modDetail);
    if (i >= app.mods.size() || i >= app.modStatus.size()) {
        app.modDetail = -1;
        return;
    }
    const ModEntry& m = app.mods[i];
    const ModStatus& st = app.modStatus[i];
    Canvas& cv = app.canvas;
    const float W = cv.width(), H = cv.height();
    cv.fill({0, 0, W, H}, {0, app.dark ? 0.45f : 0.25f});
    app.hits.clear();
    app.drawnLabels.clear();  // modal, as a panel: the Settings rows under it name none of its controls
    const float w = std::min(530.0f, W - 32), pad = 20, inner = w - 2 * pad;
    const float headerH = 72, footerH = 60, radius = 8.0f;
    const float contentH = details_content(i, 0, 0, inner, false);
    const float h = std::min(headerH + 14 + contentH + 14 + footerH, H - 32);
    const Rect card{std::round((W - w) / 2), std::round(std::max(16.0f, (H - h) / 2)), w, h};
    modal_card_frame(card, app.c->bg, radius);
    modal_band(card, card.y, headerH, app.c->surface, radius, true);
    modal_band(card, card.bottom() - footerH, footerH, app.c->surface, radius, false);
    cv.line(card.x + 1, card.y + headerH - 0.5f, card.right() - 1, card.y + headerH - 0.5f, col(app.c->line), 1);
    cv.stroke(card, col(app.dark ? 0x3d4250 : app.c->field_border), 1, radius);
    // Header: the game-accent tile, the clean name, who made it; the close button.
    draw_mod_tile(m, {card.x + pad, card.y + 16, 40, 40});
    bool experimental = false;
    const std::wstring name = clean_mod_title(m, experimental);
    const std::wstring expText = tr(L"Experimental");
    const float expW = experimental ? pill(0, 0, 1, expText, nullptr, false, false, true) : 0.0f;
    const float titleMaxW = std::max(40.0f, inner - 96 - (experimental ? expW + 8 : 0));
    const std::wstring shownName = fit(name, t::kTitle3, titleMaxW);
    cv.text(shownName, t::kTitle3, {card.x + pad + 52, card.y + 16, titleMaxW, 20}, col(app.c->label));
    if (experimental) {
        const float px = card.x + pad + 52 + std::ceil(cv.measure(shownName, t::kTitle3)) + 8;
        pill(px, card.y + 15, 1, expText, nullptr, false, true, true);
    }
    reader_text({card.x + pad + 52, card.y + 16, inner - 96, 20}, experimental ? name + L", " + expText : name, 1);
    std::wstring sub = trf(L"by {author}", {{L"author", m.author.empty() ? std::wstring(tr(L"an unknown author")) : m.author}});
    if (!m.version.empty())
        sub += L", " + trf(L"v{version}", {{L"version", m.version}});
    cv.text(fit(sub, t::kSubheadline, inner - 96), t::kSubheadline, {card.x + pad + 52, card.y + 39, inner - 96, 17},
            col(app.c->label_secondary));
    const Rect close{card.right() - pad - 28, card.y + 22, 28, 28};
    if (pointer_in(close))
        cv.fill(close, col(app.c->control_hover), t::kRadiusControl);
    cv.path(kIconClose, {close.x + 6, close.y + 6, 16, 16}, 16, col(app.c->label_secondary), 1.6f);
    app.hits.push_back({kModDetailClose, close, -1, tr(L"Close (Esc)"), tr(L"Close")});
    if (focused(kModDetailClose) && app.focusOption != 1)  // option 1: its Done, a stop of its own
        focus_ring(close, t::kRadiusControl);
    // The content, scrolled.
    const Rect body{card.x + pad, card.y + headerH + 14, inner, h - headerH - footerH - 28};
    app.modDetailScrollMax = std::max(0.0f, contentH - body.h);
    app.modDetailScroll = std::clamp(app.modDetailScroll, 0.0f, app.modDetailScrollMax);
    app.modDetailCard = card;
    cv.push_clip(body);
    const size_t firstHit = app.hits.size();
    details_content(i, body.x, body.y - app.modDetailScroll, body.w, true);
    std::vector<Hit> stops(app.hits.begin(), app.hits.end());  // its Tab order: all of it (input.cpp), the footer's below
    app.panelStopsBegin = firstHit;
    app.panelStopsEnd = stops.size();
    clip_hits_since(firstHit, body);
    cv.pop_clip();
    scroll_marks(body, app.modDetailScroll, app.modDetailScrollMax, app.c->bg, card.right() - pad / 2 - 1.5f, kScrollDetails);
    // Footer: Remove mod… leading (quiet outline); View source and the main button trailing.
    const float fy = card.bottom() - footerH;
    cv.line(card.x + 1, fy + 0.5f, card.right() - 1, fy + 0.5f, col(app.c->line), 1);
    const float by = fy + (footerH - t::kControlHeight) / 2;
    {  // Sim-QVFR's own too: into mods\.backup (remove_mod)
        const std::wstring label = tr(L"Remove mod…");
        const Rect rm{card.x + pad, by, button_width(label), t::kControlHeight};
        button(kModDetailRemove, rm, label, Btn::Danger);
        if (!pointer_in(rm)) cv.stroke(rm.inset(0.5f, 0.5f), col(app.c->danger, 0.36f), 1, t::kRadiusControl);
    }
    const bool approveFirst = m.error.empty() && st.approvable && st.offline.trust != ModTrust::Community;
    const std::wstring main = approveFirst ? (st.approval.sha256.empty() ? tr(L"Approve…") : tr(L"Approve again…")) : tr(L"Done");
    float bx = card.right() - pad - button_width(main);
    button(approveFirst ? kModDetailApprove : kModDetailClose, {bx, by, button_width(main), t::kControlHeight}, main, Btn::Primary,
           nullptr, approveFirst ? -1 : 1);  // Done: the close's option 1, a Tab stop of its own after the ✕
    if (!m.source.empty()) {
        const std::wstring label = tr(L"View source");
        const float bw = button_width(label);
        bx -= bw + 8;
        const Rect r{bx, by, bw, t::kControlHeight};
        button(kModDetailSource, r, label, Btn::Secondary);  // edged (controls.cpp)
    }
    for (size_t k = 0; k < app.hits.size(); ++k)  // the footer's buttons, drawn after the content's clip
        if (app.hits[k].id == kModDetailRemove || app.hits[k].id == kModDetailApprove || app.hits[k].id == kModDetailSource ||
            (app.hits[k].id == kModDetailClose && app.hits[k].r.y >= fy))
            stops.push_back(app.hits[k]);
    app.panelStops = std::move(stops);
}

void open_mod_details(size_t i) {
    app.modDetail = static_cast<int>(i);
    app.modDetailScroll = 0;
    const ModStatus& st = app.modStatus[i];
    // Open when there is nothing to act on; closed while the mod needs the user (its banner and buttons come first).
    app.modDetailTech = st.offline.trust != ModTrust::Refused;
    app.focus = kModDetailClose;
    app.focusOption = -1;
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

void close_mod_details() {
    if (app.modDetail < 0)
        return;
    const int i = app.modDetail;
    app.modDetail = -1;
    app.focus = static_cast<Ctl>(kModDetails0 + i);
    app.focusOption = -1;
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

namespace pane_mods_impl {

// The details' own buttons (mods_press).
bool details_press(Ctl id) {
    if (app.modDetail < 0 || static_cast<size_t>(app.modDetail) >= app.mods.size())
        return false;
    const size_t i = static_cast<size_t>(app.modDetail);
    const ModEntry& m = app.mods[i];
    switch (id) {
    case kModDetailClose: close_mod_details(); return true;
    case kModDetailTech:
        app.modDetailTech = !app.modDetailTech;
        InvalidateRect(app.hwnd, nullptr, FALSE);
        return true;
    case kModDetailCopy:
        if (i < app.modStatus.size()) {
            const std::string& sha = app.modStatus[i].facts.sha256;
            copy_text(std::wstring(sha.begin(), sha.end()));
        }
        return true;
    case kModDetailFolder: ShellExecuteW(app.hwnd, L"explore", m.folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL); return true;
    case kModDetailSource: mods_press(static_cast<Ctl>(kModSource0 + static_cast<int>(i)), -1); return true;
    case kModDetailRemove:
        close_mod_details();  // the list changes under it
        remove_mod(i);
        return true;
    case kModDetailApprove: approve(i); return true;
    case kModDetailSettings: {
        // The Game tab of a game it covers.
        // The Game tab, of a game it covers when the shown one isn't.
        const std::wstring shown = games::wide_id(games::launcher_game());
        const bool covers = std::any_of(m.games.begin(), m.games.end(),
                                        [&](const std::wstring& g) { return _wcsicmp(g.c_str(), shown.c_str()) == 0; });
        int index = -1;
        if (!covers && !m.games.empty()) {
            std::size_t count = 0;
            const games::GameInfo* const* all = games::all_games(count);
            for (std::size_t k = 0; k < count; ++k)
                if (_wcsicmp(games::wide_id(*all[k]).c_str(), m.games.front().c_str()) == 0)
                    index = static_cast<int>(k);
        }
        app.modDetail = -1;
        close_panel();
        if (index >= 0)
            select_game(index);
        activate(kPage, static_cast<int>(Pane::Game));
        return true;
    }
    default: return false;
    }
}

}  // namespace pane_mods_impl

}  // namespace simqvfr::launcher::ui::win
