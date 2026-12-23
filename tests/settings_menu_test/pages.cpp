// settings_menu_test: the pages a game's features give, the View & helmet card, the Profile line, scrolling, the
// hotkeys footer, the main thread's core and frame generation.
#include "common.h"

using namespace simqvfr;

namespace settings_menu_test_impl {

void game_pages_checks() {
    // The pages a game's features give, and the page switch.
    {
        SettingsMenu c;
        c.launch = {50, 39, 39};
        check(menu_pages(c).size() == 5 && menu_subtitle(c).empty(), "five pages, nothing under the title");
        {
            // The upscaler service's page (a game a mod brings, its mod's upscale_start done: layer/menu.cpp sets
            // ownDlss with serviceDlss): on, the focus views' mode, the presets and texture sharpening under DLSS; the
            // Upscaler row and FSR's version under FSR; never the light glow (one game's tuning). Before a start
            // (ownDlss false) no DLSS section. Control: Sim-QVFR's own DLSS page (serviceDlss false) keeps its light glow.
            SettingsMenu none = c;
            SettingsMenu svc = c;
            svc.launch.ownDlss = svc.launch.serviceDlss = svc.launch.fsr = svc.launch.sharpeningReady = true;
            svc.values.dlss.on = true;
            SettingsMenu own = svc;
            own.launch.serviceDlss = false;
            const bool pagesOk =
                go(none, MenuPage::Picture) && go(svc, MenuPage::Picture) && go(own, MenuPage::Picture);
            check(pagesOk && !has(none, MenuItem::HeadDlss) && has(svc, MenuItem::HeadDlss) &&
                      has(svc, MenuItem::DlssOn) && has(svc, MenuItem::DlssUpscaler) &&
                      has(svc, MenuItem::DlssFocusMode) && has(svc, MenuItem::DlssFocusPreset) &&
                      has(svc, MenuItem::DlssEyePreset) && has(svc, MenuItem::DlssSharpening) &&
                      !has(svc, MenuItem::DlssLightGlow) && !has(svc, MenuItem::DlssFsrVersion),
                  "the upscaler service's DLSS page: on, upscaler, focus mode, presets, texture sharpening; no light "
                  "glow; none before a mod's start");
            svc.values.dlss.upscaler = 1;
            check(has(svc, MenuItem::DlssFsrVersion) && has(svc, MenuItem::DlssFocusMode) &&
                      has(svc, MenuItem::DlssSharpening) && !has(svc, MenuItem::DlssFocusPreset) &&
                      !has(svc, MenuItem::DlssLightGlow),
                  "the upscaler service under FSR: FSR's version, focus mode, texture sharpening; no presets, no light "
                  "glow");
            check(has(own, MenuItem::DlssLightGlow), "control: Sim-QVFR's own DLSS page keeps its light glow");
            // The flags as layer/menu.cpp computes them (layer/menu_features.h menu_dlss_flags), not set by hand.
            layer::MenuDlssInputs in;
            in.ngxBuilt = in.fsrBuilt = in.rtx = true;
            in.views4Room = true;
            MenuLaunch lmuL{}, atsL{}, acOff{}, acOn{}, acNone{}, lmuSvc{};
            layer::menu_dlss_flags(lmuL, lmu::kGame.features, in);
            games::GameFeatures scs{};
            scs.sideLoadedDlss = scs.layerMultiView = true;  // the SCS games' DLSS in their TAA chain
            layer::menu_dlss_flags(atsL, scs, in);
            layer::menu_dlss_flags(acOff, ac::kGame.features, in);  // no mod's start yet
            layer::MenuDlssInputs svcIn = in;
            svcIn.servicePage = true;
            layer::menu_dlss_flags(acOn, ac::kGame.features, svcIn);
            layer::menu_dlss_flags(lmuSvc, lmu::kGame.features, svcIn);
            layer::MenuDlssInputs bare = svcIn;
            bare.ngxBuilt = bare.fsrBuilt = false;
            layer::menu_dlss_flags(acNone, ac::kGame.features, bare);
            check(lmuL.ownDlss && !lmuL.serviceDlss && lmuL.nrPage && !lmuL.fsr && !lmuL.fsrPc && atsL.ownDlss &&
                      atsL.dlssInGameChain && atsL.fsr && !atsL.nrPage && !atsL.serviceDlss && lmuSvc.ownDlss &&
                      !lmuSvc.serviceDlss && lmuSvc.nrPage,
                  "menu_dlss_flags: LMU's own page with DLSS-NR, the SCS games' in their chain with FSR, as before (a "
                  "mod's start in LMU's process changes nothing)");
            check(!acOff.ownDlss && !acOff.serviceDlss && acOn.ownDlss && acOn.serviceDlss && acOn.fsr &&
                      acOn.sharpeningReady && !acOn.nrPage && !acOn.dlssInGameChain && !acNone.ownDlss,
                  "menu_dlss_flags: a mod's game gets the service's page only after a start (FSR's row, texture "
                  "sharpening live, no DLSS-NR); none in a build without NGX and FSR");
            SettingsMenu fromFlags = c;
            layer::menu_dlss_flags(fromFlags.launch, ac::kGame.features, svcIn);
            fromFlags.values.dlss.on = true;
            check(go(fromFlags, MenuPage::Picture) && has(fromFlags, MenuItem::DlssOn) &&
                      has(fromFlags, MenuItem::DlssUpscaler) && !has(fromFlags, MenuItem::DlssLightGlow),
                  "the service's page from the computed flags: on, the Upscaler row, no light glow");
            // 2026-12-17: Assetto Corsa's mod applies no mip bias: no Texture sharpening row, and the rebuild note
            // doesn't except it. Control: a service game whose mod may apply it (svc above) keeps the row.
            const auto names_sharpening = [](SettingsMenu m) {  // the DLSS section's notes
                bool named = false;
                if (pick(m, MenuItem::DlssOn))
                    for (const std::wstring& n : menu_notes(m))
                        named |= n.find(L"texture sharpening") != std::wstring::npos;
                return named;
            };
            bool sharpeningNoted = names_sharpening(fromFlags);
            fromFlags.values.dlss.upscaler = 1;
            const bool fsrRow = has(fromFlags, MenuItem::DlssSharpening);
            sharpeningNoted |= names_sharpening(fromFlags);
            fromFlags.values.dlss.upscaler = 0;
            SettingsMenu withRow = fromFlags;
            withRow.launch.noTextureSharpening = false;
            check(acOn.noTextureSharpening && !lmuL.noTextureSharpening && !has(fromFlags, MenuItem::DlssSharpening) &&
                      !fsrRow && !sharpeningNoted && has(svc, MenuItem::DlssSharpening) &&
                      has(withRow, MenuItem::DlssSharpening) && names_sharpening(withRow),
                  "Assetto Corsa's DLSS page: no Texture sharpening under DLSS or FSR, no note naming it; a service "
                  "game's page without the flag keeps it");
        }
        {
            // A game without the FOV crop, the helmet or live resolution (ACC): no View page, and a note
            // that resolution changes apply at the next launch.
            SettingsMenu g = c;
            g.launch.cropPage = g.launch.helmetPage = g.launch.liveResolution = false;
            bool next = false;
            for (const std::wstring& n : menu_notes(g))
                next |= n.find(L"next launch") != std::wstring::npos;
            check(menu_pages(g).size() == 4 && !has_page(g, MenuPage::View) && next,
                  "a game without crop, helmet or live resolution: no View page, resolution at the next launch");
        }
        {
            // Auto-fit to headset rate measures each step it writes, so only a game whose views resize live offers it
            // (menu_game_features): a mod's game without liveResolution has no Optimize row; every built-in game with
            // live resolution keeps it.
            SettingsMenu g = c;
            games::GameFeatures nextLaunch{};  // a mod.json without "liveResolution"
            nextLaunch.sharpening = true;
            layer::menu_game_features(g.launch, nextLaunch, false);
            check(!g.launch.optimize && go(g, MenuPage::Picture) && has(g, MenuItem::Density) &&
                      !has(g, MenuItem::Optimize),
                  "a game without live resolution: no Auto-fit on the Picture page");
            for (const games::GameInfo* game : {&ac::kGame, &ace::kGame, &acc::kGame, &lmu::kGame, &xplane::kGame}) {
                SettingsMenu o = c;
                layer::menu_game_features(o.launch, game->features, false);
                check(game->features.liveResolution && o.launch.optimize && go(o, MenuPage::Picture) &&
                          has(o, MenuItem::Optimize),
                      "AC, ACE, ACC, LMU and X-Plane (live resolution): Auto-fit on the Picture page");
            }
        }
        {
            // Lower periphery texture detail: only where the multi-view service applies the bias (the mod's opt-in);
            // AC Evo's classic replay applies none, so its menu has no such row.
            const games::GameFeatures& evo = ace::kGame.features;
            check(layer::menu_texture_detail(evo, true) && !layer::menu_texture_detail(evo, false) &&
                      !layer::menu_texture_detail(lmu::kGame.features, true),
                  "texture detail: with the feature and the service's bias only");
            SettingsMenu on = c, off = c;
            on.launch.textureDetail = true;
            off.launch.textureDetail = false;
            check(go(on, MenuPage::Picture) && has(on, MenuItem::TextureDetailOn) && go(off, MenuPage::Picture) &&
                      !has(off, MenuItem::TextureDetailOn),
                  "texture detail: the Picture page's row only with MenuLaunch::textureDetail");
        }
        {
            // A game whose focus sizes are live but whose periphery waits for its next start (Assetto Corsa:
            // GameAdapter::qvfr_periphery_next_start): the Resolution section says so; without the flag (every other
            // game, an older mod) no such note, as before; without live resolution the old note, not this one.
            SettingsMenu g = c;
            const auto noted = [](const SettingsMenu& m, const wchar_t* text) {
                bool found = false;
                for (const std::wstring& n : menu_notes(m))
                    found |= n.find(text) != std::wstring::npos;
                return found;
            };
            const wchar_t* kNote = L"Periphery resolution applies at the next launch in this game; focus density and "
                                   L"size apply now";
            check(!noted(g, kNote) && !noted(g, L"next launch"), "live resolution: no next-launch note (as before)");
            g.launch.peripheryNextStart = true;
            check(noted(g, kNote) && !noted(g, L"Resolution changes apply at the next launch"),
                  "the periphery at the next start: its note on the Resolution section");
            g.launch.liveResolution = false;
            check(!noted(g, kNote) && noted(g, L"Resolution changes apply at the next launch in this game"),
                  "no live resolution: the old note, not the periphery's");
            // 2026-12-17 (Assetto Corsa 0.9.25): the periphery at the next start: any value other than the launch's
            // (50%) says what is drawn now, smaller too; the launch's itself says nothing more. Control: a game whose
            // periphery is live only says it above the launch size (as before).
            g.launch.liveResolution = true;
            const auto value = [](SettingsMenu m, int periphery) {
                m.values.periphery = periphery;
                return go(m, MenuPage::Picture) ? line_of(m, MenuItem::Periphery).value : std::wstring(L"?");
            };
            const std::wstring smaller = value(g, 30), larger = value(g, 70), same = value(g, 50);
            SettingsMenu live = g;
            live.launch.peripheryNextStart = false;
            const std::wstring liveSmaller = value(live, 30), liveLarger = value(live, 70);
            std::printf("    next start: %ls | %ls | %ls; live: %ls | %ls\n", smaller.c_str(), larger.c_str(),
                        same.c_str(), liveSmaller.c_str(), liveLarger.c_str());
            SettingsMenu low = g;
            low.values.periphery = 30;
            check(smaller == L"30%  (50% now)" && larger.find(L"(50% now)") != std::wstring::npos && same == L"50%" &&
                      noted(low, kNote) && !noted(low, L"does not fit this launch") && menu_fit(low).periphery == 50,
                  "the periphery at the next start: 30% shows (50% now), 70% too, 50% plain; its note, no fit note");
            check(liveSmaller == L"30%" && liveLarger.find(L"(50% now)") != std::wstring::npos,
                  "control: a game with a live periphery: 30% plain, 70% capped (as before)");
        }
        {
            // Assetto Corsa (2026-12-09), its menu from its GameFeatures as the layer takes them (menu_features.h), its
            // mod answering qvfr_live_resolution 1 and qvfr_periphery_next_start 1: Sharpening after Focus density, the
            // Color page, the View page with the helmet and (mod 0.9.2) the crop, held to the next start, no eye off or
            // showcase, and the periphery's note.
            SettingsMenu g = c;
            layer::menu_game_features(g.launch, ac::kGame.features, true);
            const games::GameFeatures& f = ac::kGame.features;
            check(f.sharpening && f.helmet && f.liveResolution && f.peripheryNextStart && f.multiViewSwitch && f.fovCrop &&
                      !f.multiView && !f.nativeQuadViews && !f.eyeOff && !f.focusMask && !f.showcase && !f.gpuRegulator &&
                      !f.objectDetail && !f.sideLoadedDlss && !f.layerMultiView && !f.carLighting && !f.focusCorridor &&
                      !f.peripheryTextureMatch,
                  "Assetto Corsa's features: sharpening, the helmet, the FOV crop, live resolution with the periphery at "
                  "the next start, the multi-view Rendering card; nothing else");
            check(has(g, MenuItem::Sharpening) && at(g, MenuItem::Sharpening) == at(g, MenuItem::Density) + 1 &&
                      has_page(g, MenuPage::Color) && has_page(g, MenuPage::View),
                  "Assetto Corsa: Sharpening after Focus density, a Color page and a View page");
            bool noted = false;
            for (const std::wstring& n : menu_notes(g))
                noted |= n.find(L"Periphery resolution applies at the next launch in this game; focus density and size "
                                L"apply now") != std::wstring::npos;
            check(noted, "Assetto Corsa: the Resolution section's note (the periphery at the next race, the focus now)");
            SettingsMenu v = g;
            check(go(v, MenuPage::View) && has(v, MenuItem::Helmet) && has(v, MenuItem::Crop) && !has(g, MenuItem::EyeOff),
                  "Assetto Corsa: the View page holds the helmet and the crop; no eye off");
            {  // (mod 0.9.3) the crop shown now as a mask, rendered at the next race: the View page says so, in place of
               // the live crop's notes
                const auto notes_of = [](const SettingsMenu& m, bool& shown, bool& looser, bool& next, bool& live) {
                    shown = looser = next = live = false;
                    for (const std::wstring& n : menu_notes(m)) {
                        shown |= n == L"Shown now; the game renders the smaller view from the next race";
                        looser |= n == L"Less crop than at this race's start applies at the next race";
                        next |= n.find(L"The crop applies at the next launch in this game") != std::wstring::npos;
                        live |= n.find(L"Less crop than at launch") != std::wstring::npos;
                    }
                };
                bool shown, looser, next, live;
                notes_of(v, shown, looser, next, live);
                check(g.launch.cropNextStart && shown && !looser && !next && !live,
                      "Assetto Corsa: the View page says the crop shows now and renders at the next race");
                SettingsMenu w = v;  // a race started with 10% top and outer; asked: 20% top, 5% outer
                w.launch.cropWidth = 50;  // (the live crop's kept-share note never shows here)
                w.launch.cropLaunchTop = 10;
                w.launch.cropLaunchOuter = 10;
                w.values.crop = true;
                w.values.cropTop = 20;
                w.values.cropOuter = 5;
                notes_of(w, shown, looser, next, live);
                check(shown && looser && !next && !live, "a side looser than the race's start: it waits, said");
                w.values.cropOuter = 10;
                notes_of(w, shown, looser, next, live);
                check(shown && !looser, "every side as tight or tighter: shown now, nothing waits");
                w.values.crop = false;  // the crop off: every launch side is looser
                notes_of(w, shown, looser, next, live);
                check(shown && looser, "the crop turned off mid-race: it waits for the next race");
                w.values.helmet.on = true;  // nothing masked live with the helmet on: the whole crop at the next race
                notes_of(w, shown, looser, next, live);
                check(!shown && !looser && next, "the helmet on: the crop applies at the next launch");
                SettingsMenu other = c;  // every other game: no such flag, no such note
                layer::menu_game_features(other.launch, lmu::kGame.features, false);
                check(!other.launch.cropNextStart, "another game with the crop (LMU): the crop live, as before");
            }
            SettingsMenu h = g;
            check(go(h, MenuPage::Headset) && !has(h, MenuItem::ShowcaseStock), "Assetto Corsa: no showcase on the Headset page");
            // An older mod (no qvfr_periphery_next_start, 0): live as the other games, no periphery note.
            SettingsMenu o = c;
            layer::menu_game_features(o.launch, ac::kGame.features, false);
            bool oldNote = false;
            for (const std::wstring& n : menu_notes(o))
                oldNote |= n.find(L"next launch") != std::wstring::npos;
            check(!o.launch.peripheryNextStart && !oldNote, "a mod that doesn't say: no periphery note");
        }
        {
            // X-Plane 12, its pages from its GameFeatures as the layer sets them (xr_layer.cpp): no FOV crop or helmet,
            // so no View page.
            SettingsMenu g = c;
            const games::GameFeatures& f = xplane::kGame.features;
            g.launch.cropPage = f.fovCrop;
            g.launch.helmetPage = f.helmet;
            check(!f.fovCrop && !f.helmet &&
                      menu_pages(g) == std::vector<MenuPage>{MenuPage::Picture, MenuPage::Foveation, MenuPage::Headset,
                                                             MenuPage::Game},
                  "X-Plane 12: Picture, Foveation, Headset and Game (no View page)");
        }
        {
            // Object detail: only a game whose GameFeatures has it (X-Plane), as the layer sets launch.objectDetail.
            const auto has_detail = [](const SettingsMenu& s) {
                const std::vector<MenuItem> items = menu_page_items(s);
                return std::find(items.begin(), items.end(), MenuItem::ObjectDetail) != items.end();
            };
            check(xplane::kGame.features.objectDetail && !ace::kGame.features.objectDetail &&
                      !acc::kGame.features.objectDetail,
                  "games: only X-Plane has Object detail");
            SettingsMenu other = c;
            check(!other.launch.objectDetail && !has_detail(other), "Object detail: off by default, so no other game shows it");
            for (const games::GameInfo* game : {&ace::kGame, &acc::kGame}) {
                SettingsMenu g = c;
                g.launch.objectDetail = game->features.objectDetail;
                check(!has_detail(g), "Object detail: not on ACE's or ACC's settings page");
            }
            SettingsMenu x = c;
            x.launch.objectDetail = xplane::kGame.features.objectDetail;
            const std::vector<MenuItem> items = menu_page_items(x);
            const auto density = std::find(items.begin(), items.end(), MenuItem::Density);
            check(density != items.end() && density + 1 != items.end() && density[1] == MenuItem::ObjectDetail &&
                      items.size() == menu_page_items(other).size() + 1,
                  "X-Plane: Object detail on the settings page, right after Focus density");
            x.selected = static_cast<int>(density - items.begin()) + 1;
            check(menu_lines(x)[x.selected].label == L"Object detail" && menu_lines(x)[x.selected].value == L"100%",
                  "Object detail's line: 100% by default");
            check(!menu_key(x, MenuKey::Right) && x.values.objectDetail == 100, "Object detail: Right at 100% stays there");
            check(menu_key(x, MenuKey::Left) && x.values.objectDetail == 90, "Object detail: Left steps 10%");
            for (int i = 0; i < 12; ++i)
                menu_key(x, MenuKey::Left);
            check(x.values.objectDetail == 0, "Object detail: down to 0%, no lower");
        }
        {
            // Sharpening: a game whose GameFeatures has it (all four), after Focus density (and Object detail).
            const auto find = [](const SettingsMenu& s, MenuItem item) {
                const std::vector<MenuItem> items = menu_page_items(s);
                return std::find(items.begin(), items.end(), item) - items.begin();
            };
            const auto shown = [&](const SettingsMenu& s) {
                return find(s, MenuItem::Sharpening) < static_cast<std::ptrdiff_t>(menu_page_items(s).size());
            };
            check(lmu::kGame.features.sharpening && ace::kGame.features.sharpening && acc::kGame.features.sharpening &&
                      xplane::kGame.features.sharpening,
                  "games: all four have Sharpening");
            SettingsMenu other = c;
            check(!other.launch.sharpening && !shown(other), "Sharpening: off by default, so a game without it doesn't show it");
            SettingsMenu l = c;
            l.launch.sharpening = lmu::kGame.features.sharpening;
            check(shown(l) && find(l, MenuItem::Sharpening) == find(l, MenuItem::Density) + 1 &&
                      menu_page_items(l).size() == menu_page_items(other).size() + 1,
                  "LMU: Sharpening on the settings page, right after Focus density");
            SettingsMenu both = l;
            both.launch.objectDetail = true;
            check(find(both, MenuItem::Sharpening) == find(both, MenuItem::ObjectDetail) + 1,
                  "Sharpening: after Object detail when a game has both");
            l.selected = static_cast<int>(find(l, MenuItem::Sharpening));
            check(menu_lines(l)[l.selected].label == L"Sharpening" && menu_lines(l)[l.selected].value == L"Off",
                  "Sharpening's line: Off by default");
            check(!menu_key(l, MenuKey::Left) && l.values.sharpen == 0, "Sharpening: Left at Off stays there");
            check(menu_key(l, MenuKey::Right) && l.values.sharpen == 5 && menu_lines(l)[l.selected].value == L"5%",
                  "Sharpening: Right steps 5%, shown in percent");
            for (int i = 0; i < 30; ++i)
                menu_key(l, MenuKey::Right);
            check(l.values.sharpen == 100, "Sharpening: up to 100%, no higher");
            {  // Periphery texture match: only a game with it (ACE), after Sharpening, 100% down to Off in tens
                SettingsMenu m = l;
                check(find(m, MenuItem::TextureMatch) == static_cast<std::ptrdiff_t>(menu_page_items(m).size()), "Periphery texture match: not without the game's feature");
                m.launch.textureMatch = true;
                check(find(m, MenuItem::TextureMatch) == find(m, MenuItem::Sharpening) + 1, "Periphery texture match: after Sharpening");
                m.selected = static_cast<int>(find(m, MenuItem::TextureMatch));
                check(menu_lines(m)[m.selected].label == L"Periphery texture match" && menu_lines(m)[m.selected].value == L"100%",
                      "Periphery texture match's line: 100% by default");
                check(!menu_key(m, MenuKey::Right) && menu_key(m, MenuKey::Left) && m.values.textureMatch == 90,
                      "Periphery texture match: no higher than 100%, Left steps 10%");
                for (int i = 0; i < 12; ++i)
                    menu_key(m, MenuKey::Left);
                check(m.values.textureMatch == 0 && menu_lines(m)[m.selected].value == L"Off", "Periphery texture match: down to Off");
            }
        }
        {
            // focus_layer=2's test line: only with launch.focusQuads, right after Gaze dead-zone, in steps of metres.
            SettingsMenu q = c;
            go(q, MenuPage::Foveation);
            const std::vector<MenuItem> plain = menu_page_items(q);
            check(std::find(plain.begin(), plain.end(), MenuItem::FocusQuadDistance) == plain.end(),
                  "Focus quad distance: not shown without focus_layer=2");
            q.launch.focusQuads = true;
            const std::vector<MenuItem> items = menu_page_items(q);
            const auto dz = std::find(items.begin(), items.end(), MenuItem::GazeDeadzone);
            check(dz != items.end() && dz + 1 != items.end() && dz[1] == MenuItem::FocusQuadDistance,
                  "Focus quad distance: right after Gaze dead-zone with focus_layer=2");
            q.selected = static_cast<int>(dz - items.begin()) + 1;
            check(menu_lines(q)[q.selected].label == L"Focus quad distance" && menu_lines(q)[q.selected].value == L"100 m",
                  "Focus quad distance's line: 100 m by default");
            check(menu_key(q, MenuKey::Left) && menu_lines(q)[q.selected].value == L"50 m",
                  "Focus quad distance: Left steps down to 50 m");
            for (int i = 0; i < 20; ++i)
                menu_key(q, MenuKey::Left);
            check(menu_lines(q)[q.selected].value == L"1 m" && !menu_key(q, MenuKey::Left),
                  "Focus quad distance: down to 1 m, and no further");
        }
        {
            // The runtime composing the views (Pimax, Varjo): the settings page says the focus area shows inside the
            // runtime's focus region, unless the optimizer has something to say there.
            SettingsMenu n = c;
            go(n, MenuPage::Foveation);
            check(menu_subtitle(n).empty(), "runtime composition off: no note");
            check(has(n, MenuItem::FocusOffset) && has(n, MenuItem::FocusOffsetX),
                  "runtime composition off: the focus area's offsets are offered");
            n.launch.runtimeComposes = true;
            check(!has(n, MenuItem::FocusOffset) && !has(n, MenuItem::FocusOffsetX) && has(n, MenuItem::Feather) &&
                      has(n, MenuItem::Outline),
                  "runtime composing: no offsets (the runtime places the focus area), the feather and outline stay");
            check(menu_subtitle(n).find(L"inside its own focus region") != std::wstring::npos,
                  "runtime composing: Foveation notes the focus area shows inside the runtime's focus region");
            n.optimizeDetail = L"Measuring… keep driving";
            go(n, MenuPage::Picture);
            check(menu_subtitle(n) == L"Measuring… keep driving", "the optimizer's line: on the Resolution card");
        }
        check(menu_pages(c).size() == 5 && menu_page_items(c).front() == MenuItem::Page && menu_page_name(c) == L"Picture" &&
                  true,
              "five pages; the page switch first, on Picture");
        check(!menu_key(c, MenuKey::Right) && c.page == 1 && menu_page_name(c) == L"Foveation" && c.selected == 0 &&
                  (menu_key(c, MenuKey::Left), c.page == 0),
              "the switch turns to Foveation and back");
        go(c, MenuPage::Picture);
        c.launch.dlssHeld = true;
        check(!menu_notes(c).empty() && menu_notes(c).front().find(L"DLSS") == 0,
              "with DLSS holding the views, Picture says resolution waits for the next launch");
        const std::vector<uint32_t> page = draw_menu_panel(menu_title(c), menu_resolution(c), menu_stats(c),
                                                           menu_lines(c), menu_notes(c), L"hint", L"credit");
        check(page.size() == static_cast<size_t>(kPanelWidth) * kPanelHeight, "the panel draws its lines and a subtitle");

        // The pages either way round from the page switch: Left from Picture wraps to Game, then Headset, View, Foveation.
        go(c, MenuPage::Picture);
        menu_key(c, MenuKey::Left);
        check(c.page == 4 && menu_page_name(c) == L"Perf. Enhancers", "Left from the first page wraps to Game");
        menu_key(c, MenuKey::Left);
        check(c.page == 3 && menu_page_name(c) == L"Headset", "then Headset");
        menu_key(c, MenuKey::Left);
        check(c.page == 2 && menu_page_name(c) == L"View", "then View");
        menu_key(c, MenuKey::Left);
        check(c.page == 1 && menu_page_name(c) == L"Foveation", "then Foveation");
        go(c, MenuPage::Picture);
        go(c, MenuPage::Game);
        menu_key(c, MenuKey::Right);
        check(c.page == 0 && menu_page_name(c) == L"Picture", "Right from Game wraps to Picture");
    }
}

void view_helmet_checks() {
    // The View & helmet card (QVFR): the crop off shows only its switch; on, four sides, each on its own, written to
    // [crop]; the outer views shrink with it in the fit and the pixels saved. Then the helmet under it.
    {
        SettingsMenu v;
        v.launch = {50, 39, 39, 2000, 2000};
        v.values.width = v.values.height = 39;  // the launch's box
        go(v, MenuPage::View);
        check(menu_page_name(v) == L"View" &&
                  menu_page_items(v) == std::vector<MenuItem>{MenuItem::Page, MenuItem::HeadView, MenuItem::Crop, MenuItem::Helmet} &&
                  menu_resolution(v).shown && line_of(v, MenuItem::HeadView).label == L"View & helmet" &&
                  line_of(v, MenuItem::Helmet).label == L"Show a helmet",
              "View & helmet: the crop's and the helmet's switches (and the resolution: the crop changes it)");
        const int savedBefore = menu_stats(v).savedPercent;
        pick(v, MenuItem::Crop);
        check(menu_key(v, MenuKey::Right) && v.values.crop && menu_page_items(v).size() == 8, "the crop turns on: four sides");
        pick(v, MenuItem::CropTop);
        for (int i = 0; i < 50; ++i)
            menu_key(v, MenuKey::Right);
        pick(v, MenuItem::CropOuter);
        for (int i = 0; i < 10; ++i)
            menu_key(v, MenuKey::Right);
        check(v.values.cropTop == 40 && v.values.cropBottom == 0 && v.values.cropOuter == 10 && v.values.cropInner == 0,
              "the crop: the top stops at 40%; the other sides stay as they were");
        check(menu_stats(v).savedPercent > savedBefore && line_of(v, MenuItem::CropTop).value == L"40%" &&
                  menu_resolution(v).current == L"3360x780 (2.6 MP)",
              "the crop: fewer pixels; 900x600 outer views beside the 780x780 focus views");
        check(menu_notes(v).empty(), "the crop: no note when it only takes more off than at launch");
        v.launch.dlssHeld = true;
        check(menu_notes(v).front().find(L"DLSS is on") == 0, "the crop with DLSS: the savings wait for the next launch");
        const auto cropIni = (std::filesystem::temp_directory_path() / L"simqvfr_menu_crop.ini").wstring();
        DeleteFileW(cropIni.c_str());
        write_menu_values(cropIni.c_str(), v.values);
        const MenuValues back = read_menu_values(cropIni.c_str());
        DeleteFileW(cropIni.c_str());
        check(back.crop && back.cropTop == 40 && back.cropOuter == 10 && back.cropBottom == 0, "the crop: [crop] round-trips");
        // The helmet: on, its rim, corners and lighting stepped, written to [helmet].
        v.launch.dlssHeld = false;
        pick(v, MenuItem::Helmet);
        check(menu_key(v, MenuKey::Right) && v.values.helmet.on && has(v, MenuItem::HelmetRim) && has(v, MenuItem::HelmetCorners) &&
                  has(v, MenuItem::HelmetLight) && has(v, MenuItem::HelmetDebug) && line_of(v, MenuItem::Helmet).value == L"On" &&
                  menu_notes(v).empty() && line_of(v, MenuItem::HelmetRim).label == L"Rim" &&
                  line_of(v, MenuItem::HelmetLight).label == L"Lighting",
              "the helmet turns on: rim, corners, lighting and the light diagnostic, by the launcher's names");
        pick(v, MenuItem::HelmetRim);
        for (int i = 0; i < 30; ++i)
            menu_key(v, MenuKey::Right);
        pick(v, MenuItem::HelmetLight);
        menu_key(v, MenuKey::Left);
        pick(v, MenuItem::HelmetDebug);  // the light diagnostic
        menu_key(v, MenuKey::Right);
        write_menu_values(cropIni.c_str(), v.values);
        const HelmetSettings helmetBack = read_helmet_settings(cropIni.c_str());
        DeleteFileW(cropIni.c_str());
        check(helmetBack.on && helmetBack.rim == kHelmetRimMax && helmetBack.light == 60 && helmetBack.corners == 40 &&
                  helmetBack.debugLight,
              "Helmet: the rim stops at its maximum, lighting steps by 10, the light diagnostic; [helmet] round-trips");
        // With the helmet's own images: visor, size, height and depth instead of rim and corners.
        v.launch.helmetPieces = true;
        const int h = at(v, MenuItem::Helmet);
        check(at(v, MenuItem::Visor) == h + 1 && at(v, MenuItem::HelmetSize) == h + 2 && at(v, MenuItem::HelmetHeight) == h + 3 &&
                  at(v, MenuItem::HelmetDepth) == h + 4 && at(v, MenuItem::HelmetDetail) == h + 5 && !has(v, MenuItem::HelmetRim),
              "Helmet with images: visor, size, height, depth and detail rows");
        pick(v, MenuItem::HelmetDetail);
        const bool performance = line_of(v, MenuItem::HelmetDetail).value == L"Performance";
        check(performance && menu_key(v, MenuKey::Right) && v.values.helmet.detail &&
                  line_of(v, MenuItem::HelmetDetail).value == L"Detail" && line_of(v, MenuItem::HelmetDetail).label == L"Detail",
              "Helmet detail: Performance (2048) by default, Detail (4096) at a step");
        v.values.helmet.detail = false;
        pick(v, MenuItem::Visor);
        menu_key(v, MenuKey::Right);
        menu_key(v, MenuKey::Right);
        menu_key(v, MenuKey::Right);  // stops at open
        pick(v, MenuItem::HelmetHeight);
        menu_key(v, MenuKey::Left);
        check(v.values.helmet.visor == VisorPosition::Open && line_of(v, MenuItem::Visor).value == L"Open" &&
                  v.values.helmet.height == -1 && line_of(v, MenuItem::HelmetHeight).value == L"1° down",
              "Visor steps to Open and stops; height in degrees");
        // Depth: far, then 3 cm, 1 cm a step up close and 5 cm from 20 cm; back down to far.
        pick(v, MenuItem::HelmetDepth);
        const bool startsFar = line_of(v, MenuItem::HelmetDepth).value == L"Far";
        menu_key(v, MenuKey::Right);
        const bool nearest = v.values.helmet.depth == kHelmetDepthMin && line_of(v, MenuItem::HelmetDepth).value == L"3 cm";
        for (int i = 0; i < 17; ++i)
            menu_key(v, MenuKey::Right);
        const bool twenty = v.values.helmet.depth == 20;
        menu_key(v, MenuKey::Right);
        const bool coarse = v.values.helmet.depth == 25;
        for (int i = 0; i < 60; ++i)
            menu_key(v, MenuKey::Left);
        check(startsFar && nearest && twenty && coarse && v.values.helmet.depth == 0,
              "Helmet depth: Far, then 3 cm, 1 cm steps to 20 cm, then 5 cm; down again to Far");
        v.launch.helmetPieces = false;
        pick(v, MenuItem::Crop);
        v.launch.cropHeight = 50;  // launched with more off: less now is softer until the next launch
        check(!menu_notes(v).empty() && menu_notes(v).back().find(L"Less crop") == 0, "the crop: less than at launch is noted");
    }
}

void profile_checks() {
    {  // The Profile line (profile/profiles.h): first on the Picture page, stepping through and asking the layer.
        SettingsMenu p;
        p.launch = {50, 39, 39};
        check(menu_page_items(p)[1] != MenuItem::Profile, "Profile: no line without profiles");
        p.profiles = {L"Performance", L"Balanced", L"Quality", L"Night"};
        p.selected = 1;
        check(menu_page_items(p)[1] == MenuItem::Profile && menu_lines(p)[1].label == L"Profile" &&
                  menu_lines(p)[1].value == L"Your own" && menu_page_items(p)[2] == MenuItem::HeadResolution,
              "Profile: Picture's first line, before the Resolution card; none in use shows as your own");
        const MenuValues before = p.values;
        check(!menu_key(p, MenuKey::Right) && p.profile == 0 && p.profileRequest == 0 && p.values.periphery == before.periphery &&
                  menu_lines(p)[1].value == L"Performance",
              "Profile: Right from none takes the first, asks the layer to use it, changes no value itself");
        p.profileRequest = -1;
        check(!menu_key(p, MenuKey::Left) && p.profile == 3 && p.profileRequest == 3, "Profile: Left wraps to the last");
        check(!menu_key(p, MenuKey::Right) && p.profile == 0, "Profile: Right wraps to the first");
        p.profileChanged = true;
        check(menu_lines(p)[1].value == L"Performance (changed)", "Profile: changed since it was used");
        SettingsMenu none = p;
        none.profile = -1;
        check(!menu_key(none, MenuKey::Left) && none.profile == 3, "Profile: Left from none takes the last");
    }
}

void scroll_checks() {
    {  // The longest page scrolls: the page switch pinned, the list from menu_first_visible, three notes, the footer and
       // the hint, none over another.
        SettingsMenu full;
        full.launch = {50, 39, 39, 4000, 3400};
        full.launch.sharpening = true;
        full.profiles = {L"Performance", L"Balanced", L"Quality"};
        full.values.shape.custom = true;  // Custom shape: three lines in the radius's place
        go(full, MenuPage::Foveation);
        const std::vector<std::wstring> notes = {L"note one", L"note two", L"note three"};
        const std::wstring footer = L"Overlay Ctrl+Alt+P  ·  Visor Ctrl+Alt+V";
        const int height = menu_list_height(true, notes.size(), true);
        std::vector<MenuLine> lines = menu_lines(full);
        int listed = 0;
        for (size_t i = 1; i < lines.size(); ++i)
            listed += lines[i].header ? kMenuHeaderHeight : kMenuLineHeight;
        check(listed > height && menu_first_visible(lines, 1, height) == 1, "a page longer than the panel starts at its top");
        full.selected = static_cast<int>(lines.size()) - 1;  // Show focus outline, the last
        lines = menu_lines(full);
        const int first = menu_first_visible(lines, 1, height);
        int shownHeight = 0;
        for (size_t i = static_cast<size_t>(first); i < lines.size(); ++i)
            shownHeight += lines[i].header ? kMenuHeaderHeight : kMenuLineHeight;
        check(first > 1 && shownHeight <= height && menu_first_visible(lines, first, height) == first,
              "selecting the last line scrolls just far enough to show it, and stays");
        full.selected = at(full, MenuItem::EyeTracking);
        lines = menu_lines(full);
        check(menu_first_visible(lines, first, height) == at(full, MenuItem::HeadFoveation),
              "back up to Foveated mode: its heading shows with it");
        const std::vector<uint32_t> page = draw_menu_panel(menu_title(full), menu_resolution(full), menu_stats(full),
                                                           menu_lines(full), notes, L"hint", L"", footer, L"", false,
                                                           menu_tabs(full), full.page, menu_first_visible(menu_lines(full), 1, height));
        // Rows with text: any pixel brighter than the background. The notes end above the footer's band, which has text.
        const auto row_has_text = [&page](int y) {
            for (int x = 36; x < kPanelWidth - 36; ++x)
                if ((page[static_cast<size_t>(y) * kPanelWidth + x] & 0xff) > 0x60)
                    return true;
            return false;
        };
        int lastNoteRow = 0;
        for (int y = 0; y < kPanelHeight - 100; ++y)
            if (row_has_text(y))
                lastNoteRow = y;
        bool footerText = false;
        for (int y = kPanelHeight - 96; y < kPanelHeight - 56; ++y)
            footerText |= row_has_text(y);
        check(lastNoteRow < kPanelHeight - 100 && footerText, "the panel: the list and three notes end above the footer, which shows");
        // SIMQVFR_MENU_SAVE=<path>.bmp: this page saved there, and LMU's Picture page (DLSS, DLSS-NR, Vision) beside it
        // as <path>-picture.bmp, to look at.
        const auto save = [](const std::wstring& path, const std::vector<uint32_t>& pixels) {
            if (FILE* f = _wfopen(path.c_str(), L"wb")) {
                const int w = kPanelWidth, h = kPanelHeight;
                BITMAPFILEHEADER file{0x4D42, static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + w * h * 4), 0, 0,
                                      sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
                BITMAPINFOHEADER info{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
                fwrite(&file, sizeof(file), 1, f);
                fwrite(&info, sizeof(info), 1, f);
                for (const uint32_t p : pixels) {
                    const uint8_t bgra[4] = {static_cast<uint8_t>(p >> 16), static_cast<uint8_t>(p >> 8), static_cast<uint8_t>(p), 255};
                    fwrite(bgra, 4, 1, f);
                }
                fclose(f);
            }
        };
        if (wchar_t path[MAX_PATH] = {}; GetEnvironmentVariableW(L"SIMQVFR_MENU_SAVE", path, MAX_PATH)) {
            save(path, page);
            SettingsMenu lmu;
            lmu.launch = {40, 40, 40, 5190, 4168, 36.95};
            lmu.launch.sharpening = lmu.launch.ownDlss = lmu.launch.ownNr = lmu.launch.eyeOff = true;
            lmu.profiles = {L"Performance", L"Balanced", L"Quality"};
            lmu.values.dlss.on = true;
            pick(lmu, MenuItem::DlssFocusMode);
            const std::vector<MenuLine> lmuLines = menu_lines(lmu);
            const MenuResolution lmuRes = menu_resolution(lmu);
            const std::vector<std::wstring> lmuNotes = menu_notes(lmu);
            const int lmuFirst = menu_first_visible(lmuLines, 1, menu_list_height(lmuRes.shown, lmuNotes.size(), true));
            std::wstring other = path;
            other.insert(other.size() - 4, L"-picture");
            save(other, draw_menu_panel(menu_title(lmu), lmuRes, menu_stats(lmu), lmuLines, lmuNotes, L"hint", menu_subtitle(lmu),
                                        footer, L"GPU 9.8 ms · CPU 7.1 ms · 1.3 ms left · 0% missed", false,
                                        menu_tabs(lmu), lmu.page, lmuFirst));
        }
    }
}

void hotkey_footer_checks() {
    {  // The hotkeys footer ([menu] hotkey_footer): on by default, on the Headset menu card, read and written.
        SettingsMenu f;
        f.launch = {50, 39, 39};
        go(f, MenuPage::Headset);
        pick(f, MenuItem::HotkeyFooter);
        check(menu_page(f) == MenuPage::Headset && f.values.hotkeyFooter &&
                  line_of(f, MenuItem::HotkeyFooter).label == L"Show the hotkeys under the menu" &&
                  line_of(f, MenuItem::HotkeyFooter).value == L"On" && at(f, MenuItem::HotkeyFooter) < at(f, MenuItem::HeadOverlay),
              "Show the hotkeys under the menu: on by default, the Headset menu card's last line");
        check(menu_key(f, MenuKey::Right) && !f.values.hotkeyFooter && line_of(f, MenuItem::HotkeyFooter).value == L"Off",
              "the hotkeys footer: Right or Left turns it off and on");
        const std::wstring ini = temp_path(L"simqvfr-menu-footer.ini");
        DeleteFileW(ini.c_str());
        check(read_menu_values(ini.c_str()).hotkeyFooter && write_menu_values(ini.c_str(), f.values) &&
                  !read_menu_values(ini.c_str()).hotkeyFooter,
              "the hotkeys footer: unset is on; written and read back");
        DeleteFileW(ini.c_str());
    }
}

void main_thread_core_checks() {
    {  // The main thread's core ([cpu] isolate_main_thread): every game, the Game page's CPU card, off by default.
        SettingsMenu f;
        f.launch = {50, 39, 39};
        check(menu_pages(f).back() == MenuPage::Game && go(f, MenuPage::Game) && menu_page_name(f) == L"Perf. Enhancers" &&
                  menu_page_items(f) == std::vector<MenuItem>{MenuItem::Page, MenuItem::HeadCpu, MenuItem::CpuIsolateMain,
                                                         MenuItem::Turbo} &&
                  line_of(f, MenuItem::HeadCpu).label == L"CPU",
              "Game: the last page, its CPU card");
        pick(f, MenuItem::CpuIsolateMain);
        check(!f.values.cpuIsolateMain && line_of(f, MenuItem::CpuIsolateMain).label == L"Give the main thread a core of its own" &&
                  line_of(f, MenuItem::CpuIsolateMain).value == L"Off",
              "the main thread's core: the launcher's name, off by default");
        check(menu_key(f, MenuKey::Right) && f.values.cpuIsolateMain && line_of(f, MenuItem::CpuIsolateMain).value == L"On",
              "a step gives it its own core");
        const std::wstring ini = temp_path(L"simqvfr-menu-cpu.ini");
        DeleteFileW(ini.c_str());
        check(!read_menu_values(ini.c_str()).cpuIsolateMain && write_menu_values(ini.c_str(), f.values) &&
                  read_menu_values(ini.c_str()).cpuIsolateMain,
              "the main thread's core: unset is off; written and read back");
        DeleteFileW(ini.c_str());
        SettingsMenu headset;
        go(headset, MenuPage::Headset);
        check(!has(headset, MenuItem::CpuIsolateMain), "not on the Headset page");
        // Turbo mode ([cpu] turbo, layer/turbo.h): beside it, off by default, live.
        pick(f, MenuItem::Turbo);
        check(!f.values.turbo && line_of(f, MenuItem::Turbo).label == L"Turbo mode" &&
                  line_of(f, MenuItem::Turbo).value == L"Off",
              "turbo: the launcher's name, off by default");
        check(menu_key(f, MenuKey::Right) && f.values.turbo && line_of(f, MenuItem::Turbo).value == L"On",
              "a step turns turbo on");
        DeleteFileW(ini.c_str());
        check(!read_menu_values(ini.c_str()).turbo && write_menu_values(ini.c_str(), f.values) &&
                  read_menu_values(ini.c_str()).turbo,
              "turbo: unset is off; written and read back");
        DeleteFileW(ini.c_str());
    }
}

void frame_generation_checks() {
    {  // Sim-QVFR's frame generation on the Game page (LMU, ACE: a launch with it on): Mode Off, Fixed 2x, Automatic.
        SettingsMenu f;
        f.launch = {50, 39, 39};
        f.launch.ownFg = true;
        f.values.fgOn = true;
        f.values.fgAutomatic = false;
        go(f, MenuPage::Game);
        check(has(f, MenuItem::HeadOwnFg) && has(f, MenuItem::OwnFgAutomatic) && !has(f, MenuItem::OwnFgBelow),
              "frame generation: its section, Fixed 2x without Automatic's sliders");
        pick(f, MenuItem::OwnFgAutomatic);
        check(line_of(f, MenuItem::OwnFgAutomatic).value == L"Fixed 2x", "Mode: Fixed 2x");
        check(menu_key(f, MenuKey::Right) && f.values.fgOn && f.values.fgAutomatic &&
                  line_of(f, MenuItem::OwnFgAutomatic).value == L"Automatic" && has(f, MenuItem::OwnFgBelow) &&
                  has(f, MenuItem::OwnFgHeadroom),
              "Right: Automatic, its two sliders under it");
        check(!menu_key(f, MenuKey::Right) && f.values.fgAutomatic, "Automatic is the last: Right holds");
        check(menu_key(f, MenuKey::Left) && f.values.fgOn && !f.values.fgAutomatic, "Left: Fixed 2x again");
        check(menu_key(f, MenuKey::Left) && !f.values.fgOn && line_of(f, MenuItem::OwnFgAutomatic).value == L"Off" &&
                  !has(f, MenuItem::OwnFgBelow),
              "Left again: Off (live), no sliders");
        check(!menu_key(f, MenuKey::Left) && !f.values.fgOn, "Off is the first: Left holds");
        const std::wstring ini = temp_path(L"simqvfr-menu-fg.ini");
        DeleteFileW(ini.c_str());
        check(write_menu_values(ini.c_str(), f.values) &&
                  GetPrivateProfileIntW(L"experiment", L"framegen", 7, ini.c_str()) == 0 && !read_menu_values(ini.c_str()).fgOn,
              "Off writes [experiment] framegen=0");
        check(menu_key(f, MenuKey::Right) && write_menu_values(ini.c_str(), f.values) &&
                  GetPrivateProfileIntW(L"experiment", L"framegen", 7, ini.c_str()) == 1 && read_menu_values(ini.c_str()).fgOn &&
                  !read_menu_values(ini.c_str()).fgAutomatic,
              "Fixed 2x writes framegen=1, framegen_automatic=0");
        DeleteFileW(ini.c_str());
        SettingsMenu without;
        go(without, MenuPage::Game);
        check(!has(without, MenuItem::OwnFgAutomatic), "no section in a launch without it");
        // Live Frame pacing (Lowest Latency <-> Picture Perfect): shown only when ownFgInterp is true and FG is on.
        f.launch.ownFgInterp = false;
        f.values.fgOn = true;
        check(!has(f, MenuItem::OwnFgPacing), "Frame pacing hidden when backend does not support interpolation");
        f.launch.ownFgInterp = true;
        check(has(f, MenuItem::OwnFgPacing) && line_of(f, MenuItem::OwnFgPacing).value == L"Lowest Latency",
              "Frame pacing defaults to Lowest Latency when supported");
        pick(f, MenuItem::OwnFgPacing);
        check(menu_key(f, MenuKey::Right) && f.values.fgInterpolate &&
                  line_of(f, MenuItem::OwnFgPacing).value == L"Picture Perfect",
              "Right toggles Frame pacing to Picture Perfect");
        const std::wstring pacingIni = temp_path(L"simqvfr-menu-fg-pacing.ini");
        DeleteFileW(pacingIni.c_str());
        check(write_menu_values(pacingIni.c_str(), f.values) && read_menu_values(pacingIni.c_str()).fgInterpolate,
              "Picture Perfect writes framegen_mode=interpolate");
        check(menu_key(f, MenuKey::Left) && !f.values.fgInterpolate &&
                  line_of(f, MenuItem::OwnFgPacing).value == L"Lowest Latency" &&
                  write_menu_values(pacingIni.c_str(), f.values) && !read_menu_values(pacingIni.c_str()).fgInterpolate,
              "Left toggles back to Lowest Latency and writes framegen_mode=extrapolate");
        WritePrivateProfileStringW(L"experiment", L"framegen_mode", L"copy", pacingIni.c_str());
        MenuValues copyVals = read_menu_values(pacingIni.c_str());
        check(copyVals.fgCopy && !copyVals.fgInterpolate && write_menu_values(pacingIni.c_str(), copyVals) &&
                  read_menu_values(pacingIni.c_str()).fgCopy,
              "manual framegen_mode=copy preserved across menu writes");
        DeleteFileW(pacingIni.c_str());
    }
}

// This file's failed checks (test_util.h counts them per source file), added up by main.
int pages_failures() { return failures; }

}  // namespace settings_menu_test_impl
