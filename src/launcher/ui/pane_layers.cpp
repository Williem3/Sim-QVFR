// The OpenXR layers card (layer_order.h): the order with the launcher and Windows' own list.
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include "../launcher.h"
#include "../launch_plan.h"
#include "window_state.h"
#include "card.h"
#include "controls.h"
#include "form.h"

namespace simqvfr::launcher::ui::win {

// ---- OpenXR layers -----------------------------------------------------------------------------

namespace {
constexpr wchar_t kSystemOrderFixed[] =
    I18N(L"The order of Windows’ own layers can’t be changed safely without the launcher. Their on/off switches still "
         L"apply; Launches from here has its own order.");
}  // namespace

// Reads both profiles again; Windows' draft is kept while it has changes (`keepDraft`).
void refresh_layers(bool keepDraft) {
    app.layerPlan = launcher_layer_plan();
    const bool dirty = app.layersDraft != app.layersWindows;
    app.layersWindows = read_system_layers(HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER, kImplicitLayersKey, &app.layersLockMoved);
    if (!keepDraft || !dirty || app.layersDraft.size() != app.layersWindows.size())
        app.layersDraft = app.layersWindows;
}

int layer_rows() {
    return static_cast<int>(app.layerProfile == 0 ? app.layerPlan.layers.size() : app.layersDraft.size());
}

// A layer's name as people know it; the registered name for the rest.
std::wstring friendly_layer(const std::string& name, const std::wstring& manifest) {
    static const std::pair<const char*, const wchar_t*> kKnown[] = {
        {"XR_APILAYER_MBUCCHIA_toolkit", L"OpenXR Toolkit"},
        {"XR_APILAYER_DIENERTECH_VECTORXR", L"VectorXR"},
        {"XR_APILAYER_CHEEKY_foveated_dlss", L"Cheeky Foveated DLSS"},
        {"XR_APILAYER_MBUCCHIA_quad_views_foveated", L"Quad-Views-Foveated"},
        {"XR_APILAYER_SIM_qvfr", L"Sim-QVFR"},
        {"XR_APILAYER_NOVENDOR_motion_compensation", L"OpenXR Motion Compensation"},
        {"XR_APILAYER_FREDEMMOTT_OpenKneeboard", L"OpenKneeboard"},
        {"XR_APILAYER_FREDEMMOTT_HandTrackedCockpitClicking", L"Hand Tracked Cockpit Clicking"},
    };
    for (const auto& [n, label] : kKnown)
        if (_stricmp(n, name.c_str()) == 0)
            return label;
    if (name.empty())
        return std::filesystem::path(manifest).filename().wstring();
    // Another: its own part of the name, without "XR_APILAYER_" and the vendor, in words ("XR_APILAYER_NOVENDOR_OBSMirror"
    // -> "OBS Mirror"); the registered name stays in the tooltip where it is listed.
    std::string own = name;
    if (_strnicmp(own.c_str(), "XR_APILAYER_", 12) == 0) {
        own.erase(0, 12);
        if (const size_t vendor = own.find('_'); vendor != std::string::npos && vendor + 1 < own.size())
            own.erase(0, vendor + 1);
    }
    std::wstring out;
    for (size_t i = 0; i < own.size(); ++i) {
        const char c = own[i], prev = i ? own[i - 1] : ' ', next = i + 1 < own.size() ? own[i + 1] : ' ';
        if (c == '_' || c == '-') {
            out += L' ';
            continue;
        }
        // a word starts at a capital after a small letter ("ObsMirror"), or at the last capital of a run ("OBSMirror")
        if (i && isupper(static_cast<unsigned char>(c)) &&
            (islower(static_cast<unsigned char>(prev)) || (isupper(static_cast<unsigned char>(prev)) && islower(static_cast<unsigned char>(next)))) &&
            !out.empty() && out.back() != L' ')
            out += L' ';
        out += static_cast<wchar_t>(static_cast<unsigned char>(c));
    }
    return out.empty() ? widen(name) : out;
}

// The launcher's profile changes in the ini, then the plan is read again.
void edit_launcher_layers(const std::function<void(LauncherLayers&)>& change) {
    if (!app.iniFound)
        return;
    LauncherLayers profile = read_launcher_layers(app.ini);
    change(profile);
    write_launcher_layers(app.ini, profile);
    app.iniText = ini_text();
    refresh_layers();
}

void toggle_layer(int i) {
    if (app.layerProfile == 0) {
        if (i < 0 || i >= static_cast<int>(app.layerPlan.layers.size()) || !app.layerPlan.layers[i].lock.empty())
            return;
        const PlannedLayer l = app.layerPlan.layers[i];
        edit_launcher_layers([&](LauncherLayers& p) { set_launcher_layer(p, l.name, !l.on, l.systemOn); });
    } else if (i >= 0 && i < static_cast<int>(app.layersDraft.size())) {
        app.layersDraft[i].on = !app.layersDraft[i].on;
    }
    app.layerMessage.clear();
}

void move_layer(int i, int step) {
    if (app.layerProfile == 0) {
        if (i < 0 || i >= static_cast<int>(app.layerPlan.layers.size()))
            return;
        const std::string name = app.layerPlan.layers[i].name;
        bool moved = false;
        edit_launcher_layers([&](LauncherLayers& p) { moved = move_launcher_layer(p, app.layerPlan, name, step); });
        if (moved)
            app.layerRow = i + step;
        app.layerMessage.clear();
    } else {
        // Reordering Windows' list would mean rewriting other vendors' registry values: never ours to do.
        app.layerMessage = tr(kSystemOrderFixed);
        app.layerTone = 2;
    }
}

void apply_layers() {
    const std::wstring error = apply_system_layers(app.hwnd, app.layersDraft);
    refresh_layers(!error.empty());
    app.layerMessage = error.empty()
                           ? std::wstring(tr(L"Windows’ OpenXR layers updated. A backup of each list is in the logs "
                                             L"folder."))
                           : error;
    app.layerTone = error.empty() ? 0 : 2;
}

namespace {

void mini_check(int option, const Rect& box, bool on, bool disabled, const std::wstring& name, const std::wstring& tip) {
    const Rect hit{box.x - 4, box.y - 4, box.w + 8, box.h + 8};
    const int state = disabled                                                         ? 0
                      : app.pressed == kLayerOn && hit.contains(app.mouseX, app.mouseY) ? 2
                      : pointer_in(hit)                                                  ? 1
                                                                                         : 0;
    switch_track(box, on, disabled, state);
    if (!disabled)
        app.hits.push_back({kLayerOn, hit, option, tip, name, on ? 1 : 0});
}

void arrow_button(Ctl id, int option, const Rect& r, bool disabled) {
    app.canvas.fill(r, col(!disabled && pointer_in(r) ? app.c->control_hover : app.c->control_bg, disabled ? 0.5f : 1),
                    t::kRadiusControl);
    // Pressed: the hover 8% darker (popup_button's mix, as black over it).
    if (!disabled && app.pressed == id && r.contains(app.mouseX, app.mouseY))
        app.canvas.fill(r, col(0, 0.08f), t::kRadiusControl);
    // Its edge as popup_button's (the fill alone is too close to the card to read as a button).
    app.canvas.stroke(r, col(app.c->control_border, disabled ? 0.4f : 1), 1, t::kRadiusControl);
    app.canvas.path(id == kLayerUp ? "M3 7.5L6 4.5l3 3" : "M3 4.5L6 7.5l3-3", {r.x + (r.w - 12) / 2, r.y + (r.h - 12) / 2, 12, 12},
                    12, col(disabled ? app.c->label_tertiary : app.c->label), 1.5f);
    if (!disabled)
        // The row says which layer.
        app.hits.push_back({id, r, option, L"", id == kLayerUp ? tr(L"Move up") : tr(L"Move down")});
}

constexpr float kLayerControlsW = 40 + 14 + 32 + 4 + 32;

// One movable layer's switch (disabled when locked) and its moves, at r (kLayerControlsW x 32).
void layer_controls(const Rect& r, const std::wstring& name, int index, bool on, bool switchLocked, bool canUp, bool canDown,
                    const std::wstring& tip = {}) {
    mini_check(index, {r.x, r.y + 5, 40, 22}, on, switchLocked, name, tip);
    arrow_button(kLayerUp, index, {r.x + 54, r.y, 32, 32}, !canUp);
    arrow_button(kLayerDown, index, {r.x + 90, r.y, 32, 32}, !canDown);
    if (focused(kLayerList) && app.layerRow == index)
        focus_ring({r.x - 2, r.y - 2, r.w + 4, r.h + 4}, t::kRadiusControl);
}

// The chain a frame goes through with this profile, the game first, the runtime last.
std::wstring layer_chain() {
    std::wstring chain = short_name();
    const auto add = [&chain](const std::wstring& name) { chain += L"  →  " + name; };
    if (app.layerProfile == 0) {
        for (const std::string& name : app.layerPlan.above)
            add(friendly_layer(name));
        add(friendly_layer(kLayerName));
        for (const PlannedLayer& l : app.layerPlan.layers)
            if (l.on)
                add(friendly_layer(l.name));
    } else {
        for (const SystemLayer& l : app.layersDraft)
            if (l.on)
                add(friendly_layer(l.name, l.manifest));
    }
    add(tr(L"OpenXR runtime"));
    return chain;
}

}  // namespace

// The OpenXR layers card: the profile (with the launcher, or Windows' own list), its layers nearest the game first, each
// with its switch and moves, and the chain a frame goes through.
Card layers_card() {
    Card c{Tab::Game, tr(L"OpenXR layers"), Applies::NextLaunch};
    c.body = [](Body& b) {
        // What loads, in a line; the list, its order and Windows' own list behind a More (for troubleshooting).
        int below = 0;
        std::wstring names, raw;
        for (const PlannedLayer& l : app.layerPlan.layers)
            if (l.on) {
                names += (below++ ? L", " : L"") + friendly_layer(l.name);
                raw += (raw.empty() ? L"" : L", ") + widen(l.name);
            }
        const std::wstring line = below == 0 ? trf(L"No other VR add-ons load with {game} from here.", {{L"game", short_name()}})
                                             : trn(below, L"{count} other VR add-on loads with {game} from here: {names}.",
                                                   L"{count} other VR add-ons load with {game} from here: {names}.",
                                                   {{L"count", std::to_wstring(below)}, {L"game", short_name()}, {L"names", names}});
        // Their names as people know them; the names OpenXR registers them under in the line's tooltip.
        const float lh = app.canvas.measure_height(line, t::kCallout, b.width());
        b.custom(lh, [line, lh, raw](const Rect& r) {
            reader_text(r, line);
            app.canvas.text(line, t::kCallout, {r.x, r.y, r.w, lh + 2}, col(app.c->label_secondary), Align::Leading, false, true);
            if (!raw.empty())
                app.hits.push_back({kNone, r, -1, trf(L"As OpenXR lists them: {names}", {{L"names", raw}})});
        });
        b.more(tr(kLayersMore), {tr(L"Layers for"), tr(L"Load order, nearest the game first"), tr(L"A frame’s path")},
               [](Body& b) {
            b.segments(kLayerProfile, tr(L"Layers for"), {tr(kLayerProfileNames[0]), tr(kLayerProfileNames[1])},
                       app.layerProfile);
            b.note(app.layerProfile == 0
                       ? trf(L"What {game} loads when you launch it from here. Windows’ own list stays as it is.",
                             {{L"game", short_name()}})
                       : trf(L"What every other app loads, and {game} started from Steam. Changes Windows’ registry.",
                             {{L"game", short_name()}}));
            if (app.layerProfile == 0) {
                b.group(tr(L"Load order, nearest the game first"));
                for (const std::string& name : app.layerPlan.above)
                    b.status(friendly_layer(name),
                             tr(L"No switch to turn it off per launch, so it stays above the Sim-QVFR layer."), 3,
                             tr(L"Above"));
                b.status(friendly_layer(kLayerName), tr(L"Always nearest the game."), 3, tr(L"Locked"));
                const int n = static_cast<int>(app.layerPlan.layers.size());
                for (int i = 0; i < n; ++i) {
                    const PlannedLayer& l = app.layerPlan.layers[i];
                    std::wstring desc = !l.lock.empty() ? widen(l.lock) : l.systemOn ? L"" : tr(L"Off in Windows");
                    // Cheeky's layer, left from an install of Cheeky Foveated DLSS: say what it is.
                    if (l.name == kCheekyLayer && l.lock.empty())
                        desc = std::wstring(tr(L"Cheeky’s VR add-on: Sim-QVFR no longer uses it")) +
                               (desc.empty() ? L"" : L" · " + desc);
                    const bool on = l.on, locked = !l.lock.empty();
                    const std::wstring name = friendly_layer(l.name);
                    b.trailing(name, desc, kLayerControlsW, 32,
                               [=](const Rect& r) { layer_controls(r, name, i, on, locked, i > 0, i + 1 < n); });
                }
            } else {
                const int n = static_cast<int>(app.layersDraft.size());
                for (const bool machine : {true, false}) {
                    bool any = false;
                    for (int i = 0; i < n; ++i) {
                        const SystemLayer& l = app.layersDraft[i];
                        if (l.machine != machine)
                            continue;
                        if (!any) {
                            b.group(machine ? tr(L"All users") : tr(L"This user"));
                            b.note(machine ? tr(L"Changing these needs administrator rights: Windows asks once when "
                                                L"you apply.")
                                           : tr(L"Windows loads these after the machine-wide ones."));
                        }
                        any = true;
                        // Its manifest's path is its switch's tip, not its line (no developer paths in the text).
                        std::wstring desc = l.lock.empty() ? std::wstring() : widen(l.lock);
                        if (l.name.empty())
                            desc += (desc.empty() ? L"" : L" · ") + std::wstring(tr(L"Its manifest can’t be read"));
                        const bool on = l.on;
                        const std::wstring name = friendly_layer(l.name, l.manifest), manifest = l.manifest;
                        b.trailing(name, desc, kLayerControlsW, 32,
                                   [=](const Rect& r) { layer_controls(r, name, i, on, false, false, false, manifest); });  // no moves: Windows' order is shown, not changed
                    }
                }
                if (app.layersDraft.empty())
                    b.chip(3, tr(L"No OpenXR layers are registered in Windows."));
                // Only switches apply here, so the lock's place alone is no change to apply.
                if (app.layersDraft != app.layersWindows) {
                    b.chip(1, tr(L"Changes not applied"));
                    b.actions({{kLayerRevert, tr(L"Revert")}, {kLayerApply, tr(L"Apply"), Btn::Primary}});
                }
                b.note(app.layersLockMoved
                           ? tr(L"In Windows’ list the Sim-QVFR layer is below another layer. Launches from here "
                                L"always load it nearest the game.")
                           : tr(L"Only the on/off switches change here, and the current list is backed up into the "
                                L"logs folder first."));
            }
            b.group(tr(L"A frame’s path"));
            b.note(layer_chain());
        });
        b.note(tr(L"Change these only when Launch checks or a guide asks you to."));
        if (!app.layerMessage.empty()) {
            b.chip(app.layerTone, app.layerTone == 0 ? tr(L"Applied") : tr(L"Not applied"));
            b.note(app.layerMessage);
        }
    };
    // With the launcher, Reset this card forgets the profile: launches follow Windows' order and switches again.
    if (app.layerProfile == 0)
        c.reset = [](Settings&) {
            edit_launcher_layers([](LauncherLayers& p) { p = {}; });
            app.layerMessage.clear();
        };
    return c;
}

}  // namespace simqvfr::launcher::ui::win
