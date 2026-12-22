// Mods in the launcher (src/launcher/ui/pane_mods/): the settings each mod's settings.json declares, as rows on
// its cards, and what the Mods card's controls do when pressed (mods_press).
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <wrl/client.h>
#include <wincodec.h>

#include "../../launcher.h"
#include "../../mod_catalog.h"
#include "../../settings.h"
#include "../../../games/game.h"
#include "../../../mod_api/mod_trust.h"
#include "../window_state.h"
#include "../card.h"
#include "../controls.h"
#include "internal.h"

namespace simqvfr::launcher::ui::win {

namespace {

// A running game reads its mods' settings from its launch's copy of the ini (runtime.ini's live_ini), not the
// launcher's: mod `id`'s values (as the launcher's ini now holds them) copied there, so a change on the card reaches the
// drive, as the headset menu's does (it writes both). Only the values that differ; nothing while no game runs.
void push_mod_live(const std::wstring& id) {
    const std::wstring running = running_live_ini(runtime_info_path());
    if (running.empty() || _wcsicmp(running.c_str(), app.ini.c_str()) == 0)
        return;
    for (const ModEntry& m : app.mods)
        if (m.id == id && !m.settings.empty())
            mod_api::write_mod_values(running, m.id, m.settings, mod_values(app.ini, m.id, m.settings));
}

}  // namespace

namespace pane_mods_impl {

const Icon& mod_icon(const std::wstring& path) {
    static std::map<std::wstring, Icon> cache;
    const auto it = cache.find(path);
    if (it != cache.end())
        return it->second;
    Icon& icon = cache[path];
    static const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);  // the window's thread, once
    (void)com;
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    UINT w = 0, h = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                                  &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > kModImageSide ||
        h > kModImageSide || FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeCustom)))
        return icon;
    std::vector<uint32_t> pixels(static_cast<size_t>(w) * h);
    if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(pixels.size() * 4),
                                     reinterpret_cast<BYTE*>(pixels.data()))))
        return icon;
    icon.pixels = std::move(pixels);
    icon.w = static_cast<int>(w);
    icon.h = static_cast<int>(h);
    return icon;
}

}  // namespace pane_mods_impl

namespace {

Ctl setting_ctl(size_t mod, size_t k) {
    return static_cast<Ctl>(kModSetting0 + static_cast<int>(mod) * kModSettingsMax + static_cast<int>(k));
}

// The hits a control just pushed (`id`'s) show its tooltip.
void tip_hits(Ctl id, const std::wstring& tip) {
    if (tip.empty())
        return;
    for (Hit& h : app.hits)
        if (h.id == id && h.tip.empty())
            h.tip = tip;
}

// A setting greyed out by its enable_if: its label and its value dimmed, and what it waits for.
void disabled_row(Body& b, const ModSetting& s, const std::wstring& value, const std::wstring& why) {
    const std::wstring desc = why.empty() ? s.help : (s.help.empty() ? why : s.help + L" " + why);
    const float vw = std::ceil(app.canvas.measure(value, t::kValue)) + 2;
    b.trailing(
        s.label, desc, vw, 20,
        [value](const Rect& r) { app.canvas.text(value, t::kValue, r, col(app.c->label_muted), Align::Trailing); },
        s.label + L": " + value + L". " + desc);
}

void settings_rows_of(Body& b, size_t i, int section) {
    const ModEntry& m = app.mods[i];
    const ModValues values = mod_values(app.ini, m.id, m.settings);
    const bool running = game_running();
    const OwnHelpOnly ownHelp;  // no Sim-QVFR help icon on a label of theirs
    for (size_t k = 0; k < m.settings.size() && k < static_cast<size_t>(kModSettingsMax); ++k) {
        const ModSetting& s = m.settings[k];
        if (s.kind == ModSetting::Kind::Section || s.section != section || !mod_setting_shown(m.settings, k, values))
            continue;
        const Ctl id = setting_ctl(i, k);
        const OwnTip ownTip(s.label, s.tooltip);  // its tooltip as the ⓘ after its label
        const bool enabled = mod_setting_enabled(m.settings, k, values);
        const std::wstring why = enabled ? std::wstring()
                                         : trf(L"Available when {condition}.",
                                               {{L"condition", mod_condition_text(s.enableIf.any() || s.section < 0
                                                                                      ? s.enableIf
                                                                                      : m.settings[static_cast<size_t>(s.section)].enableIf,
                                                                                  m.settings)}});
        const std::string value = s.has_value() ? values.at(s.key) : std::string();
        switch (s.kind) {
        case ModSetting::Kind::Section: break;
        case ModSetting::Kind::Toggle:
            b.toggle(id, s.label, value == "1", enabled ? s.help : (s.help.empty() ? why : s.help + L" " + why), !enabled,
                     Applies::NextLaunch);
            break;
        case ModSetting::Kind::Choice:
        case ModSetting::Kind::Preset: {
            int selected = 0;
            std::vector<std::wstring> items;
            for (const ModOption& o : s.options)
                items.push_back(o.label);
            if (s.kind == ModSetting::Kind::Preset) {
                // Its options, then Custom: chosen when the values match none of them (as Overview's profiles).
                const int chosen = mod_preset_selected(s, values);
                items.push_back(tr(L"Custom"));
                selected = chosen >= 0 ? chosen : static_cast<int>(s.options.size());
            } else {
                for (size_t o = 0; o < s.options.size(); ++o)
                    if (s.options[o].value == value)
                        selected = static_cast<int>(o);
            }
            if (!enabled) {
                disabled_row(b, s, items[static_cast<size_t>(selected)], why);
                break;
            }
            // Up to four fit a segmented control; a choice of 5 to 8 is a pop-up button (mod_choice_items lists them).
            if (s.kind == ModSetting::Kind::Choice && items.size() > 4)
                b.popup(id, s.label, items[static_cast<size_t>(selected)], items);
            else
                b.segments(id, s.label, items, selected);
            if (!s.help.empty())
                b.note(s.help);
            break;
        }
        case ModSetting::Kind::Slider: {
            const size_t n = i * kModSettingsMax + k;
            double v = 0;
            mod_slider_value(value, s, v);
            const int pos = std::clamp(static_cast<int>(std::llround((v - s.min) / s.step)), 0, s.steps());
            if (!enabled) {
                disabled_row(b, s, widen(value) + s.unit, why);
                break;
            }
            // Being dragged: the drag's position stands (it is written as it moves).
            if (n < app.modSliders.size() && !(app.dragging == id && app.modSliders[n] >= 0)) {
                app.modSliders[n] = pos;
                app.modSlidersWritten[n] = pos;
            }
            const int shownPos = n < app.modSliders.size() ? app.modSliders[n] : pos;
            SliderSpec spec{id, s.label, shownPos, L""};
            spec.text = widen(mod_number_text(s.min + shownPos * s.step, s)) + s.unit;
            b.slider(spec);
            if (!s.help.empty())
                b.note(s.help);
            break;
        }
        case ModSetting::Kind::Number:
            // Its value on a button: a click opens a field to type the exact number in.
            if (!enabled) {
                disabled_row(b, s, widen(value) + s.unit, why);
                break;
            }
            b.action(s.label, s.help, id, widen(value) + s.unit);
            break;
        case ModSetting::Kind::Text:
            if (s.status) {
                // The mod's live line (status.json), read again while the launcher runs; from the last run when the
                // game isn't running.
                const auto it = m.status.find(s.key);
                std::wstring line = it != m.status.end() && !it->second.empty() ? it->second : std::wstring();
                if (line.empty())
                    line = running ? tr(L"Waiting for the mod…") : tr(L"Shows while the game runs");
                else if (!running)
                    line += L" " + std::wstring(tr(L"(last run)"));
                b.row(s.label, s.text.empty() ? s.help : s.text, line);
            } else if (!s.label.empty()) {
                b.row(s.label, s.text, L"");
            } else {
                b.note(s.text);
            }
            break;
        case ModSetting::Kind::Image: {
            const std::wstring path = mod_image_path(m.folder, s.image);
            const Icon* ic = path.empty() ? nullptr : &mod_icon(path);
            if (!ic || ic->w <= 0) {
                b.note(trf(L"{file} can’t be shown (a PNG of up to 512 KB and 1024 × 1024 in the mod’s folder).",
                           {{L"file", s.image}}));
                break;
            }
            // At its own size or smaller: the card's width, kModImageShownH high.
            const float scale = std::min({1.0f, b.width() / static_cast<float>(ic->w), kModImageShownH / static_cast<float>(ic->h)});
            const float w = std::floor(ic->w * scale), h = std::floor(ic->h * scale);
            const std::wstring spoken = s.help.empty() ? s.label : s.label + L". " + s.help;
            b.custom(h, [ic, w, h, spoken](const Rect& r) {
                app.canvas.image({r.x, r.y, w, h}, ic->pixels, ic->w, ic->h, std::hash<const void*>{}(ic));
                reader_text({r.x, r.y, w, h}, spoken);
            });
            if (!s.help.empty())
                b.note(s.help);
            break;
        }
        }
        if (b.drawing())
            tip_hits(id, s.tooltip);
    }
}

}  // namespace

namespace pane_mods_impl {

void settings_rows(Body& b, size_t i, int section) {
    const ModEntry& m = app.mods[i];
    if (section >= 0 && static_cast<size_t>(section) < m.settings.size()) {
        const ModSetting& head = m.settings[static_cast<size_t>(section)];
        if (!head.help.empty())
            b.note(head.help);
        if (head.collapsed) {
            std::vector<std::wstring> labels;
            for (const ModSetting& s : m.settings)
                if (s.section == section && s.kind != ModSetting::Kind::Section)
                    labels.push_back(s.label);
            b.more(head.label, labels, [i, section](Body& inner) { settings_rows_of(inner, i, section); });
            return;
        }
    }
    settings_rows_of(b, i, section);
}

}  // namespace pane_mods_impl

namespace {

// The number of mod `i`'s entry `k`: a field for the exact value (the main button writes it, on its step and range).
void edit_number(size_t i, size_t k) {
    const ModEntry& m = app.mods[i];
    const ModSetting& s = m.settings[k];
    Sheet sh;
    sh.title = s.label;
    char step[32];
    std::snprintf(step, sizeof step, "%g", s.step);
    sh.text = (s.help.empty() ? L"" : s.help + L"\n\n") +
              trf(L"From {min} to {max}, in steps of {step}.",
                  {{L"min", widen(mod_number_text(s.min, s)) + s.unit},
                   {L"max", widen(mod_number_text(s.max, s)) + s.unit},
                   {L"step", widen(step) + s.unit}});
    sh.field = true;
    sh.fieldLabel = s.label;
    sh.fieldText = widen(mod_setting_value(app.ini, m.id, s));
    sh.buttons = {tr(L"Cancel"), tr(L"Set")};
    const std::wstring id = m.id;
    const std::string key = s.key;
    sh.done = [id, key](int button, const std::wstring& text) {
        if (button != 1)
            return;
        for (const ModEntry& mod : app.mods) {
            if (mod.id != id)
                continue;
            for (const ModSetting& setting : mod.settings) {
                if (setting.key != key || setting.kind != ModSetting::Kind::Number)
                    continue;
                std::string narrow;
                for (wchar_t c : text)
                    if (c != L' ')
                        narrow += c == L',' ? '.' : c < 0x80 ? static_cast<char>(c) : '?';
                if (!write_mod_setting(app.ini, id, setting, narrow))
                    notify(tr(L"Not set"), trf(L"“{text}” isn’t a number.", {{L"text", text}}));
                else
                    push_mod_live(id);
                InvalidateRect(app.hwnd, nullptr, FALSE);
                return;
            }
        }
    };
    open_sheet(std::move(sh));
}

// The slider a mod setting control is, or null.
const ModSetting* slider_of(Ctl id, size_t& mod, size_t& n) {
    if (id < kModSetting0 || id > kModSettingLast)
        return nullptr;
    n = static_cast<size_t>(id - kModSetting0);
    mod = n / kModSettingsMax;
    const size_t k = n % kModSettingsMax;
    if (mod >= app.mods.size() || k >= app.mods[mod].settings.size() || n >= app.modSliders.size())
        return nullptr;
    const ModSetting& s = app.mods[mod].settings[k];
    return s.kind == ModSetting::Kind::Slider ? &s : nullptr;
}

}  // namespace

int* mod_slider_value(Ctl id) {
    size_t mod = 0, n = 0;
    const ModSetting* s = slider_of(id, mod, n);
    if (!s)
        return nullptr;
    if (app.modSliders[n] < 0) {  // not drawn yet: from the ini
        double v = 0;
        mod_slider_value(mod_setting_value(app.ini, app.mods[mod].id, *s), *s, v);
        app.modSliders[n] = app.modSlidersWritten[n] =
            std::clamp(static_cast<int>(std::llround((v - s->min) / s->step)), 0, s->steps());
    }
    return &app.modSliders[n];
}

Range mod_slider_range(Ctl id) {
    size_t mod = 0, n = 0;
    const ModSetting* s = slider_of(id, mod, n);
    return {0, s ? s->steps() : 0};
}

int mod_choice_items(Ctl id, std::vector<std::wstring>& items) {
    if (id < kModSetting0 || id > kModSettingLast)
        return -1;
    const size_t n = static_cast<size_t>(id - kModSetting0), mod = n / kModSettingsMax, k = n % kModSettingsMax;
    if (mod >= app.mods.size() || k >= app.mods[mod].settings.size())
        return -1;
    const ModSetting& s = app.mods[mod].settings[k];
    if (s.kind != ModSetting::Kind::Choice)
        return -1;
    const std::string value = mod_setting_value(app.ini, app.mods[mod].id, s);
    int selected = 0;
    items.clear();
    for (size_t o = 0; o < s.options.size(); ++o) {
        items.push_back(s.options[o].label);
        if (s.options[o].value == value)
            selected = static_cast<int>(o);
    }
    return selected;
}

void mods_sliders_flush() {
    for (size_t mod = 0; mod < app.mods.size(); ++mod)
        for (size_t k = 0; k < app.mods[mod].settings.size() && k < static_cast<size_t>(kModSettingsMax); ++k) {
            const ModSetting& s = app.mods[mod].settings[k];
            const size_t n = mod * kModSettingsMax + k;
            if (s.kind != ModSetting::Kind::Slider || n >= app.modSliders.size() || app.modSliders[n] < 0 ||
                app.modSliders[n] == app.modSlidersWritten[n])
                continue;
            const int pos = std::clamp(app.modSliders[n], 0, s.steps());
            if (write_mod_setting(app.ini, app.mods[mod].id, s, mod_number_text(s.min + pos * s.step, s))) {
                app.modSlidersWritten[n] = pos;
                push_mod_live(app.mods[mod].id);
            }
        }
}

bool mods_press(Ctl id, int option) {
    if (details_press(id))
        return true;
    if (id == kModsReload) {
        mods_refresh();
        return true;
    }
    if (id == kGoStable) {
        start_go_previous();
        return true;
    }
    if (id == kImportSettings) {
        start_import_settings();
        return true;
    }
    if (id == kModsOpenFolder) {
        const std::wstring folder = mods_folder_path();
        std::error_code ec;
        fs::create_directories(folder, ec);
        ShellExecuteW(app.hwnd, L"explore", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return true;
    }
    if (id == kModsAdd) {
        wchar_t path[MAX_PATH] = {};
        OPENFILENAMEW ofn{sizeof(ofn)};
        ofn.hwndOwner = app.hwnd;
        ofn.lpstrFilter = L"Sim-QVFR mod (*.zip)\0*.zip\0";
        ofn.lpstrFile = path;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrTitle = tr(L"Choose a mod’s zip");
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn))
            start_mod_add(path);
        return true;
    }
    if (id == kModsCheck) {
        start_mods_check();
        read_games_index();  // More games from Sim-QVFR too
        return true;
    }
    if (id >= kModInstall0 && id <= kModInstallLast) {
        const size_t i = static_cast<size_t>(id - kModInstall0);
        if (i < app.mods.size())
            start_mod_install(i, false);
        return true;
    }
    if (id >= kModRestore0 && id <= kModRestoreLast) {
        const size_t i = static_cast<size_t>(id - kModRestore0);
        if (i < app.mods.size())
            start_mod_install(i, true);
        return true;
    }
    if (id >= kModSource0 && id <= kModSourceLast) {
        const size_t i = static_cast<size_t>(id - kModSource0);
        std::string link;
        if (i < app.mods.size())
            for (wchar_t c : app.mods[i].source)
                link += c < 0x80 ? static_cast<char>(c) : ' ';
        if (!link.empty() && valid_source_link(link))
            ShellExecuteW(app.hwnd, L"open", app.mods[i].source.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return true;
    }
    if (id >= kModDetails0 && id <= kModDetailsLast) {
        const size_t i = static_cast<size_t>(id - kModDetails0);
        if (i < app.mods.size() && i < app.modStatus.size())
            open_mod_details(i);
        return true;
    }
    if (id >= kModRemove0 && id <= kModRemoveLast) {
        const size_t i = static_cast<size_t>(id - kModRemove0);
        if (i < app.mods.size())
            remove_mod(i);
        return true;
    }
    if (id >= kModApprove0 && id <= kModApproveLast) {
        const size_t i = static_cast<size_t>(id - kModApprove0);
        if (i < app.mods.size() && i < app.modStatus.size())
            approve(i);
        return true;
    }
    if (id >= kModOnline0 && id <= kModOnlineLast) {
        const size_t i = static_cast<size_t>(id - kModOnline0);
        if (i < app.mods.size() && i < app.modStatus.size())
            allow_online(i);
        return true;
    }
    if (id >= kModSetting0 && id <= kModSettingLast) {
        const int n = id - kModSetting0;
        const size_t i = static_cast<size_t>(n / kModSettingsMax), k = static_cast<size_t>(n % kModSettingsMax);
        if (i >= app.mods.size() || k >= app.mods[i].settings.size())
            return true;
        const ModEntry& m = app.mods[i];
        const ModSetting& s = m.settings[k];
        if (s.kind == ModSetting::Kind::Section)  // a card's title: nothing to press
            return true;
        // Hidden or greyed out by its conditions: nothing to do.
        const ModValues values = mod_values(app.ini, m.id, m.settings);
        if (!mod_setting_shown(m.settings, k, values) || !mod_setting_enabled(m.settings, k, values))
            return true;
        std::string value;
        switch (s.kind) {
        case ModSetting::Kind::Slider: return true;  // dragged or keyed: slider_value and changed() write it
        case ModSetting::Kind::Number: edit_number(i, k); return true;
        case ModSetting::Kind::Preset:
            if (option >= 0 && option < static_cast<int>(s.options.size()))  // Custom (after them) sets nothing
                if (apply_mod_preset(app.ini, m.id, m.settings, s, static_cast<size_t>(option)))
                    push_mod_live(m.id);
            InvalidateRect(app.hwnd, nullptr, FALSE);
            return true;
        case ModSetting::Kind::Toggle: value = values.at(s.key) == "1" ? "0" : "1"; break;
        case ModSetting::Kind::Choice:
            if (option < 0 && s.options.size() > 4) {  // its pop-up button: the list opens (choose() picks one)
                open_popup(id);
                return true;
            }
            if (option < 0 || option >= static_cast<int>(s.options.size()))
                return true;
            value = s.options[static_cast<size_t>(option)].value;
            break;
        default: return true;
        }
        if (write_mod_setting(app.ini, m.id, s, value))
            push_mod_live(m.id);
        InvalidateRect(app.hwnd, nullptr, FALSE);
        return true;
    }
    return false;
}

}  // namespace simqvfr::launcher::ui::win
