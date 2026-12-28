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
            // ACE's Four views (the API path on the core's multi-view service): its focus views at DLAA, so no Focus
            // views mode row, the two presets kept with a note saying when they apply; the periphery at its launch
            // size until the next launch: the next-launch note and "(N% now)". ACE's replay route (API path, no
            // multi-view) and ACC (its DLSS on four views) keep their rows and notes as before.
            SettingsMenu ace = c;
            ace.launch.apiPath = ace.launch.apiDlss = true;
            ace.launch.liveResolution = ace.launch.peripheryNextStart = false;  // the replay route (menu.cpp)
            SettingsMenu four = ace;
            four.launch.apiMultiView = four.launch.liveResolution = four.launch.peripheryNextStart = true;
            SettingsMenu accDlss = c;
            accDlss.launch.apiDlss = true;
            const auto noted = [](const SettingsMenu& m, const wchar_t* text) {
                bool found = false;
                for (const std::wstring& n : menu_notes(m)) found |= n.find(text) != std::wstring::npos;
                return found;
            };
            const auto dlssPage = [&](SettingsMenu m, bool& mode, bool& presets, bool& dlaaNote, bool& stutterNote) {
                go(m, MenuPage::Picture);
                mode = has(m, MenuItem::DlssFocusMode);
                presets = has(m, MenuItem::DlssFocusPreset) && has(m, MenuItem::DlssEyePreset);
                pick(m, MenuItem::DlssFocusPreset);
                dlaaNote = noted(m, L"A preset applies a moment after you pick it");
                stutterNote = noted(m, L"restarts DLSS for a moment");
            };
            bool fMode, fPresets, fDlaa, fStutter, rMode, rPresets, rDlaa, rStutter, aMode, aPresets, aDlaa, aStutter;
            dlssPage(four, fMode, fPresets, fDlaa, fStutter);
            dlssPage(ace, rMode, rPresets, rDlaa, rStutter);
            dlssPage(accDlss, aMode, aPresets, aDlaa, aStutter);
            const wchar_t* kNext = L"Periphery resolution applies at the next launch in this game";
            SettingsMenu fourLow = four, aceLow = ace;
            fourLow.values.periphery = aceLow.values.periphery = 30;
            go(fourLow, MenuPage::Picture);
            go(aceLow, MenuPage::Picture);
            const std::wstring fourValue = line_of(fourLow, MenuItem::Periphery).value,
                               aceValue = line_of(aceLow, MenuItem::Periphery).value;
            const bool fourNotes = noted(fourLow, kNext) && !noted(fourLow, L"applies now up to its launch value");
            const bool aceNotes = !noted(aceLow, kNext) && noted(aceLow, L"applies now up to its launch value");
            std::printf(
                "settings menu gate four views: mode row %d presets %d DLAA note %d stutter note %d; periphery 30%% "
                "shows '%ls', next-launch note %d -> %s\n",
                fMode, fPresets, fDlaa, fStutter, fourValue.c_str(), fourNotes,
                fMode && fPresets && fDlaa && !fStutter && fourValue == L"30%  (50% now)" && fourNotes ? "PASS"
                                                                                                       : "CHECK");
            std::printf(
                "settings menu gate four views control: the replay route mode row %d stutter note %d, periphery '%ls' "
                "live note %d; ACC mode row %d -> %s\n",
                rMode, rStutter, aceValue.c_str(), aceNotes, aMode,
                rMode && rStutter && !rDlaa && aceValue == L"30%" && aceNotes && aMode && aStutter && !aDlaa
                    ? "FAIL as it must (as before)"
                    : "CHECK");
            check(fMode && fPresets && fDlaa && !fStutter && fourValue == L"30%  (50% now)" && fourNotes,
                  "four views: the Focus views mode row, the presets with their note, the periphery held at its "
                  "launch size with the next-launch note");
            // The Focus views row in each state the core reports: below DLAA running (the drawn and the asked size),
            // held at DLAA with the reason and the size drawn instead ("(DLAA now)" on the row), nothing decided yet.
            // Control: the old rule (the row hidden in four views) fails it.
            struct Want {
                FocusModeOff off;
                int scale;
                const wchar_t* value;
                bool capped;
                const wchar_t* why;  // a note holding this (null: none of the reasons)
                const wchar_t* size;
            };
            const Want wants[] = {
                {FocusModeOff::None, 67, L"Quality (67%)", false, nullptr, L"drawn at 1098x1098, upscaled by DLSS"},
                {FocusModeOff::None, 100, L"DLAA", false, nullptr, L"drawn at the size asked, 1640x1640"},
                {FocusModeOff::Unknown, 67, L"Quality (67%)", false, nullptr, nullptr},
                {FocusModeOff::ModNotAsked, 67, L"Quality (67%)  (DLAA now)", true, L"hasn't taken this mode",
                 L"Drawn at DLAA for now: 1640x1640 each"},
                {FocusModeOff::Refused, 50, L"Performance (50%)  (DLAA now)", true, L"until you pick another mode",
                 L"Drawn at DLAA for now: 1640x1640 each"},
                {FocusModeOff::KeyOff, 67, L"Quality (67%)  (DLAA now)", true, L"ace_multiview_focus_upscale=0",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::TexturesOff, 67, L"Quality (67%)  (DLAA now)", true, L"ace_multiview_focus_textures=0",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::TexturesRefused, 58, L"Balanced (58%)  (DLAA now)", true, L"refused or not made",
                 L"Drawn at DLAA for now"},
                // (the game's MSAA: the row shows it, fixed, and the note says why; no "Drawn at DLAA")
                {FocusModeOff::Msaa, 67, L"MSAA (the game's)", false, L"DLSS modes don't apply", nullptr},
                {FocusModeOff::NoFocusAa, 67, L"Quality (67%)  (DLAA now)", true, L"is FSR, or off",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::Settling, 67, L"Quality (67%)  (DLAA now)", true, L"Starting the lower mode",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::Backoff, 50, L"Performance (50%)  (DLAA now)", true, L"waiting before the lower mode",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::Capped, 58, L"Balanced (58%)  (DLAA now)", true, L"to spare NVIDIA's driver",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::TooSmall, 50, L"Performance (50%)  (DLAA now)", true, L"too small to draw smaller",
                 L"Drawn at DLAA for now"},
                // (the mod's budget on its DLSS creations: the mode before still runs, DLAA asked too)
                {FocusModeOff::Waiting, 50, L"Performance (50%)  (waits)", true, L"your mode follows within a minute",
                 L"The mode before still runs: each focus view drawn at 1640x1640, output 1640x1640"},
                {FocusModeOff::Waiting, 100, L"DLAA  (waits)", true, L"your mode follows at the next launch",
                 L"The mode before still runs"},
                {FocusModeOff::Waiting, 58, L"Balanced (58%)  (waits)", true,
                 L"your focus size follows within a minute", L"The focus size before still runs"},
            };
            int rowsWrong = 0;
            for (const Want& want : wants) {
                SettingsMenu m = four;
                m.values.dlss.focusScale = want.scale;
                m.focusMode.off = want.off;
                m.focusMode.waitWhy = want.off == FocusModeOff::Waiting ? (want.scale == 100  ? 2
                                                                           : want.scale == 58 ? 5
                                                                                              : 1)
                                                                        : 0;
                if (want.off != FocusModeOff::Unknown) {
                    const bool below = want.off == FocusModeOff::None && want.scale < 100;
                    m.focusMode.outW = m.focusMode.outH = 1640;
                    m.focusMode.drawnW = m.focusMode.drawnH = below ? 1098 : 1640;
                }
                go(m, MenuPage::Picture);
                pick(m, MenuItem::DlssFocusMode);
                const MenuLine row = line_of(m, MenuItem::DlssFocusMode);
                const bool ok = row.value == want.value && row.capped == want.capped &&
                                (!want.why || noted(m, want.why)) && (!want.size || noted(m, want.size)) &&
                                noted(m, L"A preset applies a moment after you pick it") &&
                                (want.why || !noted(m, L"Drawn at DLAA for now"));
                rowsWrong += ok ? 0 : 1;
                std::printf("     focus views row: off %d at %d%%: '%ls' capped %d notes:", static_cast<int>(want.off),
                            want.scale, row.value.c_str(), row.capped ? 1 : 0);
                for (const std::wstring& n : menu_notes(m)) std::printf(" [%ls]", n.c_str());
                std::printf("%s\n", ok ? "" : "  <- CHECK");
            }
            std::printf("settings menu gate four views focus mode rows: %zu states, %d wrong -> %s\n", std::size(wants),
                        rowsWrong, rowsWrong == 0 ? "PASS" : "CHECK");
            std::printf(
                "settings menu gate four views focus mode rows control: the old rule (the row hidden in four views) "
                "row shown=%d -> %s\n",
                fMode ? 1 : 0, !fMode ? "CHECK (the row hidden)" : "FAIL as it must");
            check(rowsWrong == 0, "four views: the Focus views row and its note in each state the core reports");
            // The game's anti-aliasing and the core's cap (2026-12-22): under MSAA (the core's rooms or the mod's word)
            // the row reads "MSAA (the game's)", dim, and the keys don't change it; capped, Focus density shows what is
            // drawn and the note says capped and why, never "at the size asked"; under the game's FSR the held note
            // says what is drawn. Control: the same states not said (a mod without gameAa, a core cap not seen) give
            // today's words.
            {
                const auto state = [&](MenuFocusMode::GameAa aa, FocusModeOff off, int scale, bool capped) {
                    SettingsMenu m = four;
                    m.values.dlss.focusScale = scale;
                    m.values.density = 100;  // (fits the launch: the menu's own fit says nothing)
                    m.focusMode.off = off;
                    m.focusMode.gameAa = aa;
                    m.focusMode.outW = m.focusMode.outH = m.focusMode.drawnW = m.focusMode.drawnH = 2064;
                    m.focusMode.capped = capped;
                    m.focusMode.capMsaa = capped && aa == MenuFocusMode::GameAa::Msaa;  // (the off switch's cap)
                    m.focusMode.askedW = m.focusMode.askedH = capped ? 2400 : 0;
                    m.focusMode.densitySent = 100;  // (the value the core was given: the menu's)
                    return m;
                };
                using A = MenuFocusMode::GameAa;
                const auto keyed = [&](SettingsMenu m) {
                    go(m, MenuPage::Picture);
                    pick(m, MenuItem::DlssFocusMode);
                    const int before = m.values.dlss.focusScale;
                    menu_key(m, MenuKey::Right);
                    return m.values.dlss.focusScale != before;
                };
                SettingsMenu msaa = state(A::Msaa, FocusModeOff::None, 100, true);
                go(msaa, MenuPage::Picture);
                pick(msaa, MenuItem::DlssFocusMode);
                const MenuLine msaaRow = line_of(msaa, MenuItem::DlssFocusMode);
                const bool msaaNotes =
                    noted(msaa,
                          L"The game's anti-aliasing is MSAA: the focus views use it too, and DLSS modes don't "
                          L"apply. Lower Focus density to draw fewer pixels.") &&
                    noted(msaa,
                          L"MSAA: the focus views can't be larger than the eye's own size yet. Drawn at "
                          L"2064x2064.") &&
                    !noted(msaa, L"the size asked");
                {  // MSAA with multisampled focus textures: a cap that stands for memory isn't said to be MSAA's
                    SettingsMenu memCap = state(A::Msaa, FocusModeOff::None, 100, true);
                    memCap.focusMode.capMsaa = false;
                    go(memCap, MenuPage::Picture);
                    pick(memCap, MenuItem::DlssFocusMode);
                    const bool general =
                        noted(memCap, L"can't be larger than the eye's own size now (the log says why)");
                    const bool msaaYet = noted(memCap, L"can't be larger than the eye's own size yet");
                    SettingsMenu noCap = state(A::Msaa, FocusModeOff::None, 100, false);
                    go(noCap, MenuPage::Picture);
                    pick(noCap, MenuItem::DlssFocusMode);
                    const bool noCapQuiet = !noted(noCap, L"can't be larger than the eye's own size");
                    const bool ok = general && !msaaYet && noCapQuiet;
                    std::printf(
                        "settings_menu gate msaa cap note: a memory cap under MSAA says the general note=%d, MSAA's "
                        "'yet'=%d; no cap: quiet=%d -> %s\n",
                        general ? 1 : 0, msaaYet ? 1 : 0, noCapQuiet ? 1 : 0, ok ? "PASS" : "CHECK");
                    check(ok, "settings menu: under MSAA the cap note only when a cap stands, MSAA's only for its own");
                    std::printf(
                        "settings_menu gate msaa cap note control: the off switch's cap says MSAA's 'yet'=%d -> %s\n",
                        noted(msaa, L"can't be larger than the eye's own size yet") ? 1 : 0,
                        noted(msaa, L"can't be larger than the eye's own size yet") ? "FAIL as it must" : "CHECK");
                }
                const bool msaaKey = keyed(msaa);
                pick(msaa, MenuItem::Density);
                const std::wstring msaaDensity = line_of(msaa, MenuItem::Density).value;
                SettingsMenu pending = msaa;  // (a live density change not given to the core yet: no figure)
                pending.values.density = 90;
                const std::wstring pendingDensity = line_of(pending, MenuItem::Density).value;
                SettingsMenu dlaaCap = state(A::Dlss, FocusModeOff::None, 100, true);
                go(dlaaCap, MenuPage::Picture);
                pick(dlaaCap, MenuItem::DlssFocusMode);
                const bool capNote = noted(dlaaCap,
                                           L"can't be larger than the eye's own size now (the log says why). "
                                           L"Drawn at 2064x2064.") &&
                                     !noted(dlaaCap, L"the size asked");
                SettingsMenu fsrPlain = state(A::Fsr, FocusModeOff::NoFocusAa, 67, false);
                go(fsrPlain, MenuPage::Picture);
                pick(fsrPlain, MenuItem::DlssFocusMode);
                const bool fsrNote = noted(fsrPlain,
                                           L"The game's anti-aliasing is FSR: focus modes need its DLSS "
                                           L"(DLAA) for now, and the focus views are drawn without "
                                           L"anti-aliasing.") &&
                                     !noted(fsrPlain, L"Drawn at DLAA for now");
                SettingsMenu fsrOther = state(A::Fsr, FocusModeOff::Backoff, 67, false);
                go(fsrOther, MenuPage::Picture);
                pick(fsrOther, MenuItem::DlssFocusMode);
                const bool fsrOtherNote = noted(fsrOther, L"waiting before the lower mode") &&
                                          noted(fsrOther, L"focus modes need its DLSS (DLAA) for now.") &&
                                          !noted(fsrOther, L"drawn without anti-aliasing") &&
                                          !noted(fsrOther, L"Drawn at DLAA for now");
                const bool ok = msaaRow.value == L"MSAA (the game's)" && msaaRow.disabled && !msaaRow.capped &&
                                msaaNotes && !msaaKey && msaaDensity == L"100%  (86% now)" &&
                                pendingDensity == L"90%" && capNote && fsrNote && fsrOtherNote;
                std::printf(
                    "settings menu gate four views game aa: MSAA row '%ls' dim=%d key changed=%d notes=%d density "
                    "'%ls' (a change not given yet '%ls'); DLAA capped note=%d; FSR plain note=%d, FSR held note=%d "
                    "-> %s\n",
                    msaaRow.value.c_str(), msaaRow.disabled ? 1 : 0, msaaKey ? 1 : 0, msaaNotes ? 1 : 0,
                    msaaDensity.c_str(), pendingDensity.c_str(), capNote ? 1 : 0, fsrNote ? 1 : 0, fsrOtherNote ? 1 : 0,
                    ok ? "PASS" : "CHECK");
                // Nothing said (gameAa 0 from an older mod, and no MSAA rooms or cap seen by the core: with MSAA rooms
                // the core's own word gives the MSAA row to any mod): today's row, key, notes and density.
                SettingsMenu old = state(A::Unknown, FocusModeOff::None, 100, false);
                go(old, MenuPage::Picture);
                pick(old, MenuItem::DlssFocusMode);
                const MenuLine oldRow = line_of(old, MenuItem::DlssFocusMode);
                const bool oldNote = noted(old, L"DLAA: each focus view drawn at the size asked, 2064x2064");
                const bool oldKey = keyed(old);
                pick(old, MenuItem::Density);
                const std::wstring oldDensity = line_of(old, MenuItem::Density).value;
                SettingsMenu oldFsr = state(A::Unknown, FocusModeOff::NoFocusAa, 67, false);
                go(oldFsr, MenuPage::Picture);
                pick(oldFsr, MenuItem::DlssFocusMode);
                const bool oldFsrNote = noted(oldFsr, L"Drawn at DLAA for now: 2064x2064 each");
                const bool asBefore = oldRow.value == L"DLAA" && !oldRow.disabled && oldNote && oldKey &&
                                      oldDensity == L"100%" && oldFsrNote;
                std::printf(
                    "settings menu gate four views game aa older mod: not said: row '%ls' key changed=%d size-asked "
                    "note=%d density '%ls' DLAA-for-now note=%d -> %s\n",
                    oldRow.value.c_str(), oldKey ? 1 : 0, oldNote ? 1 : 0, oldDensity.c_str(), oldFsrNote ? 1 : 0,
                    asBefore ? "PASS" : "CHECK (today's words changed)");
                // Control: the rule before (the size note from the output size, whatever the core drew) in the MSAA
                // capped state: it says "the size asked" for 2064x2064 while 2400x2400 was asked.
                const MenuFocusMode& cm = msaa.focusMode;
                const std::wstring oldRule = L"DLAA: each focus view drawn at the size asked, " +
                                             std::to_wstring(cm.outW) + L"x" + std::to_wstring(cm.outH);
                const bool oldTrue = cm.outW == cm.askedW && cm.outH == cm.askedH;
                std::printf(
                    "settings menu gate four views game aa control: the rule before says '%ls' (asked %dx%d, "
                    "drawn %dx%d): true=%d -> %s\n",
                    oldRule.c_str(), cm.askedW, cm.askedH, cm.drawnW, cm.drawnH, oldTrue ? 1 : 0,
                    !oldTrue ? "FAIL as it must" : "CHECK");
                check(ok && asBefore && !oldTrue,
                      "four views: the game's MSAA and FSR and the core's cap said truly; not said: as "
                      "before");
                // The game's FSR handed to the core's focus AA (2026-12-22): at Native AA the modes run and every word
                // says FSR / Native AA, never DLAA; below Native AA the note asks for Native AA. Control: the same
                // states said as plain FSR (a mod without the handover) give the DLAA words.
                const auto row_of = [&](SettingsMenu m) {
                    go(m, MenuPage::Picture);
                    pick(m, MenuItem::DlssFocusMode);
                    return line_of(m, MenuItem::DlssFocusMode).value;
                };
                const auto notes_of = [&](SettingsMenu& m) {
                    go(m, MenuPage::Picture);
                    pick(m, MenuItem::DlssFocusMode);
                };
                SettingsMenu fsrRuns = state(A::FsrNative, FocusModeOff::None, 67, false);
                fsrRuns.focusMode.drawnW = fsrRuns.focusMode.drawnH = 1383;
                notes_of(fsrRuns);
                const bool runsNote =
                    noted(fsrRuns, L"Each focus view drawn at 1383x1383, upscaled by FSR to the size asked, 2064x2064");
                const bool runsKey = keyed(fsrRuns);
                SettingsMenu fsrNative = state(A::FsrNative, FocusModeOff::None, 100, false);
                const std::wstring nativeRow = row_of(fsrNative);
                notes_of(fsrNative);
                const bool nativeNote =
                    noted(fsrNative, L"Native AA by FSR: each focus view drawn at the size asked, 2064x2064");
                SettingsMenu fsrHeld = state(A::FsrNative, FocusModeOff::Settling, 67, false);
                const std::wstring heldRow = row_of(fsrHeld);
                notes_of(fsrHeld);
                const bool heldNote = noted(fsrHeld, L"FSR must run on both focus views first") &&
                                      noted(fsrHeld, L"Drawn at Native AA for now: 2064x2064 each") &&
                                      !noted(fsrHeld, L"Drawn at DLAA") && !noted(fsrHeld, L"DLSS must run");
                SettingsMenu fsrBelow = state(A::FsrBelow, FocusModeOff::NoFocusAa, 67, false);
                const std::wstring belowRow = row_of(fsrBelow);
                notes_of(fsrBelow);
                const bool belowNote = noted(fsrBelow, L"the game's FSR isn't at Native AA. Set it to Native AA") &&
                                       !noted(fsrBelow, L"Drawn at DLAA");
                SettingsMenu fsrRefused = state(A::FsrNative, FocusModeOff::Refused, 67, false);
                notes_of(fsrRefused);
                const bool refusedNote =
                    noted(fsrRefused, L"its upscaler couldn't be made") && !noted(fsrRefused, L"NVIDIA DLSS refused");
                const bool fsrOk = refusedNote && runsNote && runsKey && nativeRow == L"Native AA" && nativeNote &&
                                   heldRow == L"Quality (67%)  (Native AA now)" && heldNote &&
                                   belowRow == L"Quality (67%)  (off now)" && belowNote;
                std::printf(
                    "settings menu gate four views game fsr handed: runs note=%d key=%d; Native AA row '%ls' note=%d; "
                    "held row '%ls' note=%d; below row '%ls' note=%d; refused note=%d -> %s\n",
                    runsNote ? 1 : 0, runsKey ? 1 : 0, nativeRow.c_str(), nativeNote ? 1 : 0, heldRow.c_str(),
                    heldNote ? 1 : 0, belowRow.c_str(), belowNote ? 1 : 0, refusedNote ? 1 : 0,
                    fsrOk ? "PASS" : "CHECK");
                check(fsrOk, "four views: the game's FSR handed over said as FSR and Native AA, never DLAA");
                SettingsMenu plainHeld = state(A::Fsr, FocusModeOff::Settling, 67, false);
                const std::wstring plainRow = row_of(plainHeld);
                std::printf("settings menu gate four views game fsr handed control: plain FSR's held row '%ls' -> %s\n",
                            plainRow.c_str(),
                            plainRow.find(L"(DLAA now)") != std::wstring::npos ? "FAIL as it must" : "CHECK");
                check(plainRow.find(L"(DLAA now)") != std::wstring::npos,
                      "four views control: without the handover the held row says DLAA now");
                // The 100% step: "Native AA" under the game's FSR (Native AA or below it), "DLAA" under its DLSS and
                // when not said (an older mod); the other steps keep their names.
                const std::wstring belowFull = row_of(state(A::FsrBelow, FocusModeOff::NoFocusAa, 100, false));
                const std::wstring dlssFull = row_of(state(A::Dlss, FocusModeOff::None, 100, false));
                const std::wstring unsaidFull = row_of(state(A::Unknown, FocusModeOff::None, 100, false));
                const std::wstring nativeLow = row_of(state(A::FsrNative, FocusModeOff::None, 50, false));
                const bool fullOk = belowFull == L"Native AA" && dlssFull == L"DLAA" && unsaidFull == L"DLAA" &&
                                    nativeLow == L"Performance (50%)";
                std::printf(
                    "settings menu gate four views focus 100%% step (pins the row's existing words, no control): FSR "
                    "below '%ls', DLSS '%ls', not said '%ls', FSR at 50%% '%ls' -> %s\n",
                    belowFull.c_str(), dlssFull.c_str(), unsaidFull.c_str(), nativeLow.c_str(),
                    fullOk ? "PASS" : "CHECK");
                check(fullOk, "four views: the 100% step says Native AA under the game's FSR, DLAA under its DLSS");
                // Focus density above the launch's (the MSAA drive: 200% asked, launched at less): multisampled focus
                // textures drawing 100% of asked show no "(N% now)"; capped in slice 1 (2064 of 2400 drawn) the true
                // share, 172%. Control: the launch layout's fit (the rule before, here a path without the core's
                // multi-view) shows a "now" figure for the same 200%.
                const auto density_of = [&](SettingsMenu m) {
                    go(m, MenuPage::Picture);
                    return line_of(m, MenuItem::Density).value;
                };
                SettingsMenu texFull = state(A::Msaa, FocusModeOff::None, 100, false);
                texFull.values.density = 200, texFull.focusMode.densitySent = 200;
                SettingsMenu sliceCap = state(A::Msaa, FocusModeOff::None, 100, true);
                sliceCap.values.density = 200, sliceCap.focusMode.densitySent = 200;
                SettingsMenu launchRule = texFull;
                launchRule.launch.apiMultiView = false;
                const std::wstring texDensity = density_of(texFull), capDensity = density_of(sliceCap),
                                   ruleDensity = density_of(launchRule);
                const bool densityOk = texDensity == L"200%" && capDensity == L"200%  (172% now)";
                std::printf(
                    "settings menu gate four views density now: MSAA focus textures at 100%% of asked '%ls', capped in "
                    "slice 1 '%ls' -> %s\n",
                    texDensity.c_str(), capDensity.c_str(), densityOk ? "PASS" : "CHECK");
                const bool ruleNow = ruleDensity.find(L"now)") != std::wstring::npos;
                std::printf("settings menu gate four views density now control: the launch fit says '%ls' -> %s\n",
                            ruleDensity.c_str(), ruleNow ? "FAIL as it must" : "CHECK");
                check(densityOk && ruleNow,
                      "four views: Focus density says '(N% now)' only when the core draws the focus smaller");
                // The Periphery line beside it (live eyes, the periphery at its launch size): the focus views take no
                // room from it on four views, so no "(N% now)" and no "lower Focus density to make room" note; the
                // stats under the core's cap count what is drawn (centre PPD and pixels at 172%, not 200%). Control:
                // the rule before (views4_fit with the launch-clamped focus, as 033fa039 ran it) caps the periphery by
                // room, and its stats took the asked 200%.
                const auto live_eyes = [](SettingsMenu m) {
                    m.launch.peripheryNextStart = false, m.launch.peripheryDown = true;
                    m.peripheryHold = PeripheryHold::None;
                    m.values.periphery = static_cast<int>(m.launch.outer);
                    m.launch.nativePpd = 20, m.launch.nativeWidth = m.launch.nativeHeight = 2000;
                    return m;
                };
                SettingsMenu perTex = live_eyes(texFull), perCap = live_eyes(sliceCap);
                go(perTex, MenuPage::Picture);
                pick(perTex, MenuItem::Periphery);
                const std::wstring perLine = line_of(perTex, MenuItem::Periphery).value;
                const bool roomNote = noted(perTex, L"to make room");
                const MenuStats texStats = menu_stats(perTex), capStats = menu_stats(perCap);
                const bool perOk = perLine == std::to_wstring(perTex.values.periphery) + L"%" && !roomNote &&
                                   texStats.centerPpd == 40 && capStats.centerPpd == 34 &&
                                   capStats.renderedPixels < texStats.renderedPixels;
                std::printf(
                    "settings menu gate four views periphery beside it: periphery '%ls', make-room note=%d; centre PPD "
                    "%d at 100%% of asked, %d capped in slice 1; rendered %.2f MP vs %.2f MP -> %s\n",
                    perLine.c_str(), roomNote ? 1 : 0, texStats.centerPpd, capStats.centerPpd,
                    texStats.renderedPixels / 1e6, capStats.renderedPixels / 1e6, perOk ? "PASS" : "CHECK");
                const MenuLaunch& pl = perTex.launch;
                const MenuValues& pv = perTex.values;
                const Views4Fit before =
                    views4_fit(views4_layout(pl.outer / 100, pl.focusWidth / 100, pl.focusHeight / 100,
                                             pl.cropWidth / 100, pl.cropHeight / 100),
                               pv.periphery / 100.0, pv.density * pv.width / 1e4, pv.density * pv.height / 1e4,
                               pv.crop_width() / 100, pv.crop_height() / 100);
                const int beforePpd = static_cast<int>(std::lround(pl.nativePpd * pv.density / 100));
                const bool beforeWrong = before.outerCapped && before.outerByRoom && beforePpd != capStats.centerPpd;
                std::printf(
                    "settings menu gate four views periphery beside it control: the rule before caps the periphery at "
                    "%.0f%% by room=%d, centre PPD %d under the core's cap -> %s\n",
                    before.outer * 100, before.outerByRoom ? 1 : 0, beforePpd,
                    beforeWrong ? "FAIL as it must" : "CHECK");
                check(perOk && beforeWrong,
                      "four views: the periphery keeps its room beside a large focus; stats count what is drawn");
            }
            // The cap's rule (engine/multiview/focus_cap.h): published and logged at each change, the headset notice
            // the first MSAA cap of a session only; a cap while focus textures are being made ("passing") counts only
            // once it stood 5 s. Control: the rule before (every cap published at once, a notice at each MSAA change)
            // on the same frames.
            {
                using simqvfr::mv12::focus_cap_step;
                struct Frame {
                    uint64_t ms;
                    bool capped, passing;
                    uint32_t asked, drawn;
                    bool msaa;
                };
                const Frame frames[] = {
                    {0, false, false, 1600, 1600, false},     // (at the size asked)
                    {100, true, false, 2400, 2064, true},     // (MSAA caps: published, logged, the notice)
                    {200, true, false, 2400, 2064, true},     // (the same: nothing)
                    {300, false, false, 2000, 2000, false},   // (density lowered: off)
                    {400, true, false, 2600, 2064, true},     // (MSAA again: logged, no second notice)
                    {500, false, false, 2000, 2000, false},   // (off)
                    {1000, true, true, 2400, 2064, false},    // (a live size change: its textures being made)
                    {1600, false, false, 2400, 2400, false},  // (made 0.6 s later: never a cap)
                    {2000, true, true, 2600, 2064, false},    // (textures that don't come: passing ...)
                    {6900, true, true, 2600, 2064, false},    // (... 4.9 s: not yet)
                    {7000, true, true, 2600, 2064, false},    // (... 5 s: it stands, published and logged)
                };
                simqvfr::mv12::FocusCapState cs;
                int notices = 0, changes = 0, published = 0, oldNotices = 0, oldPublished = 0, oldChanges = 0;
                bool okEach = true, oldCapped = false;
                const bool wantChanged[] = {false, true, false, true, true, true, false, false, false, false, true};
                for (size_t i = 0; i < std::size(frames); ++i) {
                    const Frame& f = frames[i];
                    const auto st =
                        focus_cap_step(cs, f.capped, f.passing, f.asked, f.asked, f.drawn, f.drawn, f.msaa, f.ms);
                    notices += st.notice, changes += st.changed, published += st.capped;
                    okEach = okEach && st.changed == wantChanged[i];
                    const bool oldNow = f.capped;  // (the rule before)
                    oldChanges += oldNow != oldCapped, oldPublished += oldNow, oldNotices += oldNow && f.msaa;
                    oldCapped = oldNow;
                }
                const bool ok = okEach && notices == 1 && changes == 5 && published == 4;
                std::printf("settings menu gate focus cap: changes=%d notices=%d frames published capped=%d -> %s\n",
                            changes, notices, published, ok ? "PASS" : "CHECK");
                std::printf(
                    "settings menu gate focus cap control: the rule before on the same frames: changes=%d notices=%d "
                    "published capped=%d (the textures' moment among them) -> %s\n",
                    oldChanges, oldNotices, oldPublished,
                    oldNotices > 1 && oldPublished > published ? "FAIL as it must" : "CHECK");
                check(ok && oldNotices > 1 && oldPublished > published,
                      "focus cap: a moment's cap never published, one MSAA notice a session");
            }
            // A focus size that waits: "(waits)" on Focus width, height and density with the reason on that page; the
            // size and mode together (+8): one line for both, on both pages. Control: the mode alone waits (1): the
            // size rows unmarked.
            {
                const auto sized = [&](int why, MenuPage page, MenuItem item) {
                    SettingsMenu m = four;
                    m.values.dlss.focusScale = 100;
                    m.focusMode.off = FocusModeOff::Waiting;
                    m.focusMode.waitWhy = why;
                    m.focusMode.outW = m.focusMode.outH = m.focusMode.drawnW = m.focusMode.drawnH = 1640;
                    go(m, page);
                    pick(m, item);
                    return std::make_pair(line_of(m, item), m);
                };
                const auto [width, mw] = sized(5, MenuPage::Foveation, MenuItem::Width);
                const auto [height, mh] = sized(5, MenuPage::Foveation, MenuItem::Height);
                const auto [density, md] = sized(5, MenuPage::Picture, MenuItem::Density);
                const auto [both, mb] = sized(13, MenuPage::Foveation, MenuItem::Width);
                const auto [bothDlss, mbd] = sized(13, MenuPage::Picture, MenuItem::DlssFocusMode);
                const auto [alone, ma] = sized(1, MenuPage::Foveation, MenuItem::Width);
                const bool ok = width.value.find(L"%  (waits)") != std::wstring::npos && width.capped &&
                                height.capped && height.value.find(L"(waits)") != std::wstring::npos &&
                                density.value.find(L"(waits)") != std::wstring::npos &&
                                noted(mw, L"your focus size follows within a minute") &&
                                noted(md, L"your focus size follows within a minute") &&
                                noted(mb, L"your focus size and Focus views mode follow together within a minute") &&
                                noted(mbd, L"your focus size and Focus views mode follow together within a minute") &&
                                !noted(mb, L"your focus size follows within a minute");
                std::printf(
                    "settings menu gate four views focus size waits: width '%ls', height '%ls', density '%ls'; the "
                    "reason on the Foveation page=%d, on the Resolution card=%d; both together, one line=%d (DLSS "
                    "page=%d) -> %s\n",
                    width.value.c_str(), height.value.c_str(), density.value.c_str(),
                    noted(mw, L"your focus size follows within a minute") ? 1 : 0,
                    noted(md, L"your focus size follows within a minute") ? 1 : 0,
                    noted(mb, L"follow together within a minute") ? 1 : 0,
                    noted(mbd, L"follow together within a minute") ? 1 : 0, ok ? "PASS" : "CHECK");
                std::printf(
                    "settings menu gate four views focus size waits control: the mode alone waits: width '%ls' -> %s\n",
                    alone.value.c_str(),
                    alone.value.find(L"(waits)") == std::wstring::npos ? "FAIL as it must" : "CHECK");
                check(
                    ok && alone.value.find(L"(waits)") == std::wstring::npos,
                    "four views: a focus size that waits is said on its own rows and page, both together in one line");
            }
            // Four views with the core's live eyes (launch.peripheryDown): the Periphery row live from the launch size
            // (50%) down, saying the launch size and that above it needs a relaunch; held, the row stays with
            // "(launch size now)" and the reason from the core's state. Control: the old text (no live eyes).
            {
                struct Hold {
                    PeripheryHold hold;
                    int periphery;
                    const wchar_t* value;
                    bool capped;
                    const wchar_t* note;
                };
                const Hold holds[] = {
                    {PeripheryHold::None, 30, L"30%", false,
                     L"Periphery applies now up to its launch size (50%); above "
                     L"it needs a relaunch"},
                    {PeripheryHold::None, 50, L"50%", false, L"above it needs a relaunch"},
                    {PeripheryHold::None, 70, L"70%  (50% now)", true, L"relaunch to use it"},
                    {PeripheryHold::ModPasses, 70, L"70%  (50% now)", true, L"relaunch to use it"},
                    {PeripheryHold::ModPasses, 50, L"50%", false, L"above it needs a relaunch"},
                    {PeripheryHold::Starting, 30, L"30%  (launch size now)", true, L"being made"},
                    {PeripheryHold::ModPasses, 30, L"30%  (launch size now)", true,
                     L"Periphery stays at its launch size (50%) now: the game's own passes don't draw smaller yet"},
                    {PeripheryHold::ModMsaa, 30, L"30%  (launch size now)", true, L"MSAA works at the launch size"},
                    {PeripheryHold::ModFsr, 30, L"30%  (launch size now)", true, L"FSR works at the launch size"},
                    {PeripheryHold::Framegen, 30, L"30%  (launch size now)", true, L"frame generation works"},
                    {PeripheryHold::Mod, 30, L"30%  (launch size now)", true, L"the game's mod keeps it there"},
                    {PeripheryHold::FocusTexturesOff, 30, L"30%  (launch size now)", true, L"focus textures are off"},
                    {PeripheryHold::Pass, 30, L"30%  (launch size now)", true, L"change it again to retry"},
                    {PeripheryHold::PassStill, 30, L"30%  (launch size now)", true,
                     L"held until the game's graphics settings change"},
                    {PeripheryHold::ConstRoom, 30, L"30%  (launch size now)", true, L"constants ran out of room"},
                    {PeripheryHold::NoSet, 30, L"30%  (launch size now)", true, L"couldn't be made"},
                    {PeripheryHold::ModDlssMode, 30, L"30%  (launch size now)", true, L"DLSS isn't at DLAA"},
                    {PeripheryHold::ModNoDlss, 30, L"30%  (launch size now)", true, L"DLSS hasn't run yet"},
                };
                int wrong = 0;
                for (const Hold& h : holds) {
                    SettingsMenu m = four;
                    m.launch.peripheryNextStart = false;
                    m.launch.peripheryDown = true;
                    m.peripheryHold = h.hold;
                    m.values.periphery = h.periphery;
                    go(m, MenuPage::Picture);
                    const MenuLine row = line_of(m, MenuItem::Periphery);
                    const bool ok =
                        row.value == h.value && row.capped == h.capped && noted(m, h.note) && !noted(m, kNext);
                    wrong += ok ? 0 : 1;
                    std::printf("     periphery row: hold %d at %d%%: '%ls' capped %d notes:", static_cast<int>(h.hold),
                                h.periphery, row.value.c_str(), row.capped ? 1 : 0);
                    for (const std::wstring& n : menu_notes(m)) std::printf(" [%ls]", n.c_str());
                    std::printf("%s\n", ok ? "" : "  <- CHECK");
                }
                std::printf("settings menu gate four views live periphery rows: %zu states, %d wrong -> %s\n",
                            std::size(holds), wrong, wrong == 0 ? "PASS" : "CHECK");
                {  // A pass that holds still promises no retry. Control: the Pass text (the one before) does.
                    SettingsMenu m = four;
                    m.launch.peripheryNextStart = false;
                    m.launch.peripheryDown = true;
                    m.values.periphery = 30;
                    m.peripheryHold = PeripheryHold::PassStill;
                    go(m, MenuPage::Picture);
                    const bool stillOk = !noted(m, L"retry") && noted(m, L"graphics settings");
                    m.peripheryHold = PeripheryHold::Pass;
                    go(m, MenuPage::Picture);
                    const bool oldPromise = noted(m, L"retry");
                    std::printf(
                        "settings menu gate four views pass hold still: no retry promised=%d -> %s; control: the "
                        "retried hold's text promises a retry=%d -> %s\n",
                        stillOk ? 1 : 0, stillOk ? "PASS" : "CHECK", oldPromise ? 1 : 0,
                        oldPromise ? "FAIL as it must" : "CHECK");
                    check(stillOk && oldPromise,
                          "four views with live eyes: a pass that holds still says so, no retry promised");
                }
                SettingsMenu old = four;  // (no live eyes: the next launch, as before)
                old.peripheryHold = PeripheryHold::ModPasses;
                old.values.periphery = 30;
                go(old, MenuPage::Picture);
                const std::wstring oldValue = line_of(old, MenuItem::Periphery).value;
                const bool oldText = oldValue == L"30%  (50% now)" && noted(old, kNext) &&
                                     !noted(old, L"needs a relaunch") && !noted(old, L"stays at its launch size");
                std::printf(
                    "settings menu gate four views live periphery rows control: the old text '%ls', next-launch note "
                    "%d -> %s\n",
                    oldValue.c_str(), noted(old, kNext) ? 1 : 0,
                    oldText ? "FAIL as it must (no live periphery said)" : "CHECK");
                check(wrong == 0 && oldText,
                      "four views with live eyes: the Periphery row live down from the launch size, held with the "
                      "reason; without them the next-launch text as before");
            }
            check(rMode && rStutter && !rDlaa && aceValue == L"30%" && aceNotes && aMode && aStutter && !aDlaa,
                  "the replay route and ACC: the mode row, the stutter note and the live periphery as before");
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
