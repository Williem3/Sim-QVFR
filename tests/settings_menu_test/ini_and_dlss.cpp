// settings_menu_test: only what changed is written, Sim-QVFR's own DLSS and DLSS-NR.
#include "common.h"

using namespace simqvfr;

namespace settings_menu_test_impl {

void only_changes_written_checks() {
    // Only what changed is written (ini_put.h): WritePrivateProfileString rewrites the whole ini for every key, even
    // one that already holds the value, and a step changes one key of the ~50 the menu writes.
    {
        const std::wstring ini = temp_path(L"simqvfr-menu-only-changes.ini");
        const auto bytes = [&ini] {
            std::string text;
            if (FILE* f = _wfopen(ini.c_str(), L"rb")) {
                char buffer[4096];
                for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), f)) > 0;)
                    text.append(buffer, n);
                std::fclose(f);
            }
            return text;
        };
        const auto put_text = [&ini](const std::string& text) {
            if (FILE* f = _wfopen(ini.c_str(), L"wb")) {
                std::fwrite(text.data(), 1, text.size(), f);
                std::fclose(f);
            }
        };
        // Spaces round the value: a rewrite by Windows would make the line "focus_percent=31".
        const std::string original = "; notes\r\n[experiment]\r\nfocus_percent = 31\r\n";
        put_text(original);
        check(ini_put(ini.c_str(), L"experiment", L"focus_percent", 31) && bytes() == original,
              "ini_put: the value already there: the file is left as it is");
        check(ini_put(ini.c_str(), L"experiment", L"focus_percent", 32) &&
                  GetPrivateProfileIntW(L"experiment", L"focus_percent", 0, ini.c_str()) == 32,
              "ini_put: a different value is written");
        check(ini_put(ini.c_str(), L"quad", L"feather_percent", 0) &&
                  GetPrivateProfileIntW(L"quad", L"feather_percent", 7, ini.c_str()) == 0,
              "ini_put: a missing key is written");
        const std::wstring longValue(200, L'x');
        check(ini_put(ini.c_str(), L"x", L"long", longValue.c_str()) && ini_put(ini.c_str(), L"x", L"long", longValue.c_str()),
              "ini_put: a value longer than its read buffer is written each time");

        // A step's write: every value again, one of them changed. Only that key's line changes. A fresh file: a
        // rewrite keeps a key's own spacing ("focus_percent =32" above).
        DeleteFileW(ini.c_str());
        MenuValues v = read_menu_values(ini.c_str());
        write_menu_values(ini.c_str(), v);
        const std::string before = bytes();
        check(write_menu_values(ini.c_str(), v) && bytes() == before, "menu step: the same values again leave the ini as it is");
        v.width = 33;
        write_menu_values(ini.c_str(), v);
        std::string expected = before;
        const size_t at = expected.find("focus_percent=35");
        if (at != std::string::npos)
            expected.replace(at, 16, "focus_percent=33");
        check(at != std::string::npos && bytes() == expected, "menu step: only the changed key's line is rewritten");
        DeleteFileW(ini.c_str());

        // On the documented ini (34 KB): 20 steps took ~7 s when every key was rewritten (0.37 s a step).
        const std::wstring documented = temp_path(L"simqvfr-menu-documented.ini");
        const bool copied = CopyFileW(L"" SIM_QVFR_DOCUMENTED_INI, documented.c_str(), FALSE) != 0;
        MenuValues d = read_menu_values(documented.c_str());
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 20; ++i) {
            d.width = 50 + i;
            write_menu_values(documented.c_str(), d);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::printf("     20 menu steps on the documented ini: %.0f ms (%.1f ms a step)\n", ms, ms / 20);
        check(copied && read_menu_values(documented.c_str()).width == 69 && ms < 3000,
              "menu step: on the documented ini, 20 steps well under the 7 s a full rewrite took");
        DeleteFileW(documented.c_str());
    }
}

void own_dlss_checks() {
    // Sim-QVFR's own DLSS (engine/dlss_settings.h): its card on the View page only where the launch can run it, its
    // choices stepped, and [dlss] in the ini, read from an older file's [experiment] lmu_dlss_* keys while [dlss] lacks
    // its own.
    {
        SettingsMenu dm;
        dm.launch = {50, 39, 39};
        const auto has_dlss = [](SettingsMenu s) { return go(s, MenuPage::Picture) && has(s, MenuItem::DlssOn); };
        check(!has_dlss(dm), "DLSS card: none without a launch that can run it");
        dm.launch.ownDlss = true;
        check(has_dlss(dm), "DLSS card: shown for the launch, on the Picture page");
        go(dm, MenuPage::Picture);
        check(at(dm, MenuItem::HeadDlss) == at(dm, MenuItem::Optimize) + 1 && at(dm, MenuItem::DlssOn) == at(dm, MenuItem::HeadDlss) + 1 &&
                  menu_page_items(dm).back() == MenuItem::DlssOn && line_of(dm, MenuItem::DlssOn).label == L"Use DLSS" &&
                  line_of(dm, MenuItem::HeadDlss).label == L"DLSS",
              "DLSS card: off, only its switch (the launcher's Use DLSS), after the Resolution card");
        pick(dm, MenuItem::DlssOn);
        check(menu_key(dm, MenuKey::Right) && dm.values.dlss.on && has(dm, MenuItem::DlssFocusMode) &&
                  has(dm, MenuItem::DlssFocusPreset) && has(dm, MenuItem::DlssEyePreset) && has(dm, MenuItem::DlssSharpening) &&
                  line_of(dm, MenuItem::DlssOn).value == L"On",
              "DLSS card: on, then the focus views' mode and preset, the eyes' preset and texture sharpening");
        check(menu_subtitle(dm).find(L"NVIDIA DLSS") == 0, "DLSS card: what runs it, under the title");
        pick(dm, MenuItem::DlssFocusMode);  // Focus views: DLAA, then smaller renders; the ends hold
        check(!menu_key(dm, MenuKey::Left) && dm.values.dlss.focusScale == 100 && line_of(dm, MenuItem::DlssFocusMode).value == L"DLAA",
              "DLSS card: Left from DLAA stays at DLAA");
        for (int i = 0; i < 4; ++i)
            menu_key(dm, MenuKey::Right);
        check(dm.values.dlss.focusScale == 50 && line_of(dm, MenuItem::DlssFocusMode).value == L"Performance (50%)" &&
                  !menu_key(dm, MenuKey::Right),
              "DLSS card: Right steps to Performance (50%), the last");
        pick(dm, MenuItem::DlssFocusPreset);
        check(line_of(dm, MenuItem::DlssFocusPreset).value == L"Default (M)",
              "DLSS card: the focus preset's default named as NGX's for Performance");
        check(menu_key(dm, MenuKey::Right) && dm.values.dlss.focusPreset == 11 && line_of(dm, MenuItem::DlssFocusPreset).value == L"K",
              "DLSS card: the focus preset steps to K");
        pick(dm, MenuItem::DlssEyePreset);
        check(dm.values.dlss.eyePreset == 11 && menu_key(dm, MenuKey::Right) && dm.values.dlss.eyePreset == 6 &&
                  line_of(dm, MenuItem::DlssEyePreset).value == L"F (cheaper)",
              "DLSS card: the eyes' preset K by default, F a step on");
        pick(dm, MenuItem::DlssSharpening);  // texture sharpening: off by default, then the focus views, then the eyes too
        check(dm.values.dlss.textureSharpening == 0 && line_of(dm, MenuItem::DlssSharpening).value == L"Off" &&
                  !menu_key(dm, MenuKey::Left),
              "DLSS card: texture sharpening off by default, Left from Off stays there");
        check(menu_key(dm, MenuKey::Right) && dm.values.dlss.textureSharpening == 1 &&
                  line_of(dm, MenuItem::DlssSharpening).value == L"Focus only" && menu_key(dm, MenuKey::Right) &&
                  dm.values.dlss.textureSharpening == 2 && line_of(dm, MenuItem::DlssSharpening).value == L"Focus and periphery" &&
                  !menu_key(dm, MenuKey::Right),
              "DLSS card: texture sharpening steps to Focus only, then Focus and periphery, the last");
        pick(dm, MenuItem::DlssLightGlow);  // the lights' glow: off by default, then low, then high
        check(at(dm, MenuItem::DlssLightGlow) == at(dm, MenuItem::DlssSharpening) + 1 && dm.values.dlss.lightGlow == 0 &&
                  line_of(dm, MenuItem::DlssLightGlow).label == L"Light glow" &&
                  line_of(dm, MenuItem::DlssLightGlow).value == L"Off" && !menu_key(dm, MenuKey::Left),
              "DLSS card: Light glow after texture sharpening, off by default, Left from Off stays there");
        check(menu_key(dm, MenuKey::Right) && dm.values.dlss.lightGlow == 50 &&
                  line_of(dm, MenuItem::DlssLightGlow).value == L"Low" && menu_key(dm, MenuKey::Right) &&
                  dm.values.dlss.lightGlow == 100 && line_of(dm, MenuItem::DlssLightGlow).value == L"High",
              "DLSS card: Light glow steps to Low (50), then High (100)");
        check(menu_key(dm, MenuKey::Right) && dm.values.dlss.lightGlow == 200 &&
                  line_of(dm, MenuItem::DlssLightGlow).value == L"Bright lights (experimental)" &&
                  !menu_key(dm, MenuKey::Right) && menu_key(dm, MenuKey::Left) && dm.values.dlss.lightGlow == 100,
              "DLSS card: Light glow's last step Bright lights (200), no wrap; Left back to High");
        dm.values.dlss.lightGlow = 0;
        const auto has_note = [&](const wchar_t* start) {
            for (const std::wstring& n : menu_notes(dm))
                if (n.rfind(start, 0) == 0)
                    return true;
            return false;
        };
        check(has_note(L"Texture sharpening was off at launch"),
              "DLSS card: texture sharpening turned on with it off at launch: the note says the next launch");
        dm.launch.sharpeningReady = true;
        check(!has_note(L"Texture sharpening was off at launch"), "DLSS card: on at launch: no such note (its settings live)");
        {  // AMD FSR, an experiment (MenuLaunch::fsr): the Upscaler row after the switch; NGX's presets go under FSR
            SettingsMenu fm = dm;
            fm.launch.fsr = true;
            check(at(fm, MenuItem::DlssUpscaler) == at(fm, MenuItem::DlssOn) + 1 &&
                      line_of(fm, MenuItem::DlssUpscaler).value == L"NVIDIA DLSS",
                  "DLSS card with FSR allowed: the Upscaler row, NVIDIA DLSS by default");
            pick(fm, MenuItem::DlssUpscaler);
            fm.values.dlss.focusScale = 100;
            menu_key(fm, MenuKey::Right);
            check(fm.values.dlss.upscaler == 1 && line_of(fm, MenuItem::DlssUpscaler).value == L"AMD FSR" &&
                      has(fm, MenuItem::DlssFocusMode) && has(fm, MenuItem::DlssSharpening) && has(fm, MenuItem::DlssLightGlow) &&
                      !has(fm, MenuItem::DlssFocusPreset) &&
                      !has(fm, MenuItem::DlssEyePreset) && line_of(fm, MenuItem::DlssFocusMode).value == L"Native AA" &&
                      line_of(fm, MenuItem::HeadDlss).label == L"FSR",
                  "Right takes AMD FSR: the focus views (DLAA named Native AA) and texture sharpening; the card is FSR's");
            {  // Light glow under FSR: Off and Bright lights only (Low and High lower DLSS's exposure)
                SettingsMenu gm = fm;
                pick(gm, MenuItem::DlssLightGlow);
                gm.values.dlss.lightGlow = 0;
                check(line_of(gm, MenuItem::DlssLightGlow).value == L"Off" && menu_key(gm, MenuKey::Right) &&
                          gm.values.dlss.lightGlow == 200 &&
                          line_of(gm, MenuItem::DlssLightGlow).value == L"Bright lights (experimental)" &&
                          !menu_key(gm, MenuKey::Right) && menu_key(gm, MenuKey::Left) && gm.values.dlss.lightGlow == 0,
                      "FSR: Light glow steps Off, Bright lights (200), the last; Left back to Off");
                gm.values.dlss.lightGlow = 100;
                check(line_of(gm, MenuItem::DlssLightGlow).value == L"Off" && menu_key(gm, MenuKey::Right) &&
                          gm.values.dlss.lightGlow == 200,
                      "FSR: High (DLSS's) reads Off under FSR; Right takes Bright lights");
            }
            check(menu_key(fm, MenuKey::Left) && fm.values.dlss.upscaler == 0 && has(fm, MenuItem::DlssFocusPreset),
                  "back to NVIDIA DLSS, its presets again");
            check(!has(dm, MenuItem::DlssUpscaler), "DLSS card without the experiment: no Upscaler row");
        }
        {  // A PC without an NVIDIA RTX card: AMD FSR runs the views; the card is FSR's, no presets, no Upscaler row
            SettingsMenu am = dm;
            am.launch.fsrPc = true;
            am.launch.fsr = true;  // the RTX test's key changes nothing here
            am.values.dlss.focusScale = 100;
            check(line_of(am, MenuItem::HeadDlss).label == L"FSR" && !has(am, MenuItem::DlssUpscaler) && !has(am, MenuItem::DlssFocusPreset) &&
                      at(am, MenuItem::DlssFsrVersion) == at(am, MenuItem::DlssOn) + 1 &&
                      at(am, MenuItem::DlssFocusMode) == at(am, MenuItem::DlssFsrVersion) + 1 &&
                      line_of(am, MenuItem::DlssOn).label == L"Use FSR" && line_of(am, MenuItem::DlssFocusMode).value == L"Native AA",
                  "FSR without an RTX card: the card FSR's, its switch Use FSR, its version, Native AA, no presets or Upscaler row");
            // FSR's version ([dlss] fsr_version, live): FSR 4 (the default: the newest the GPU has), FSR 3.1
            check(line_of(am, MenuItem::DlssFsrVersion).label == L"FSR version" &&
                      line_of(am, MenuItem::DlssFsrVersion).value == L"FSR 4",
                  "FSR version row: FSR 4 by default");
            pick(am, MenuItem::DlssFsrVersion);
            check(menu_key(am, MenuKey::Right) && am.values.dlss.fsrVersion == 3 &&
                      line_of(am, MenuItem::DlssFsrVersion).value == L"FSR 3.1",
                  "FSR version: Right takes FSR 3.1 ([dlss] fsr_version 3)");
            check(menu_key(am, MenuKey::Left) && am.values.dlss.fsrVersion == 0 &&
                      line_of(am, MenuItem::DlssFsrVersion).value == L"FSR 4",
                  "FSR version: Left back to FSR 4");
        }
        {  // ATS, ETS2 on an RTX PC (DLSS in the game's chain; MenuLaunch::fsr set for them by layer/menu.cpp): DLSS or
           // FSR live, the chain's own rows under each
            SettingsMenu sm = dm;
            sm.launch.dlssInGameChain = true;
            sm.launch.fsr = true;
            sm.values.dlss.upscaler = 0;
            sm.values.dlss.focusScale = 67;
            check(at(sm, MenuItem::DlssUpscaler) == at(sm, MenuItem::DlssOn) + 1 && has(sm, MenuItem::DlssFocusPreset) &&
                      has(sm, MenuItem::DlssEyePreset) && !has(sm, MenuItem::DlssSharpening) &&
                      !has(sm, MenuItem::DlssLightGlow),
                  "SCS games on RTX: the Upscaler row, DLSS's presets, no texture sharpening or light glow");
            pick(sm, MenuItem::DlssUpscaler);
            menu_key(sm, MenuKey::Right);
            const auto notes_have = [&](const wchar_t* start) {
                for (const std::wstring& n : menu_notes(sm))
                    if (n.rfind(start, 0) == 0)
                        return true;
                return false;
            };
            check(sm.values.dlss.upscaler == 1 && line_of(sm, MenuItem::HeadDlss).label == L"FSR" &&
                      line_of(sm, MenuItem::DlssOn).label == L"Use FSR",
                  "SCS games: Right takes AMD FSR live: the card FSR's");
            check(has(sm, MenuItem::DlssUpscaler) && at(sm, MenuItem::DlssFsrVersion) == at(sm, MenuItem::DlssUpscaler) + 1 &&
                      at(sm, MenuItem::DlssFocusMode) == at(sm, MenuItem::DlssFsrVersion) + 1 &&
                      !has(sm, MenuItem::DlssFocusPreset) && !has(sm, MenuItem::DlssEyePreset) &&
                      !has(sm, MenuItem::DlssSharpening) && !has(sm, MenuItem::DlssLightGlow),
                  "SCS games under FSR: the Upscaler row, FSR's version, then its focus modes only");
            check(line_of(sm, MenuItem::DlssFocusMode).value == L"Quality (67%)", "SCS games under FSR: 67% reads Quality");
            check(notes_have(L"Focus view drawn smaller and upscaled by FSR") &&
                      !notes_have(L"Focus view drawn smaller and upscaled by DLSS"),
                  "SCS games under FSR: the upscale note names FSR");
            sm.values.dlss.focusScale = 100;
            check(line_of(sm, MenuItem::DlssFocusMode).value == L"Native AA" &&
                      !notes_have(L"Focus view drawn smaller"),
                  "SCS games under FSR at 100%: Native AA, no upscale note");
        }

        const std::wstring ini = temp_path(L"simqvfr-menu-dlss.ini");
        DeleteFileW(ini.c_str());
        DlssSettings fresh = read_dlss_settings(ini.c_str());
        check(!fresh.on && fresh.folder.empty() && fresh.focusScale == 100 && fresh.focusPreset == 0 && fresh.eyePreset == 11 &&
                  fresh.textureSharpening == 0 && fresh.carVectors && fresh.lightGlow == 0,
              "[dlss]: an empty file reads off, DLAA, NGX's default, K, no texture sharpening, the other cars' motion on, "
              "no light glow");
        // An older file: [experiment] lmu_dlss=2, its folder, 50%, preset 0, the eyes on F.
        WritePrivateProfileStringW(L"experiment", L"lmu_dlss", L"2", ini.c_str());
        WritePrivateProfileStringW(L"experiment", L"lmu_dlss_folder", L"K:\\Games\\X", ini.c_str());
        WritePrivateProfileStringW(L"experiment", L"lmu_dlss_focus_scale", L"50", ini.c_str());
        WritePrivateProfileStringW(L"experiment", L"lmu_dlss_preset", L"0", ini.c_str());
        WritePrivateProfileStringW(L"experiment", L"lmu_dlss_eye_preset", L"F", ini.c_str());
        const DlssSettings old = read_dlss_settings(ini.c_str());
        check(old.on && old.folder == L"K:\\Games\\X" && old.focusScale == 50 && old.focusPreset == 0 && old.eyePreset == 6,
              "[dlss]: an older file's [experiment] lmu_dlss_* keys read in its place");
        DlssSettings mine = old;
        mine.on = false;
        mine.focusScale = 67;
        mine.focusPreset = 13;
        mine.eyePreset = 11;
        mine.textureSharpening = 2;
        mine.carVectors = false;
        mine.lightGlow = 50;
        check(fresh.upscaler == 0 && old.upscaler == 0, "[dlss]: upscaler NVIDIA DLSS unless the file says fsr");
        mine.upscaler = 1;
        check(fresh.fsrVersion == 0, "[dlss]: fsr_version the newest (FSR 4 where the GPU has it) unless the file says 3.1");
        mine.fsrVersion = 3;
        check(fresh.periphery && old.periphery, "[dlss]: the periphery upscaled too unless the file says 0");
        mine.periphery = false;
        check(write_dlss_settings(ini.c_str(), mine) && read_dlss_settings(ini.c_str()) == mine,
              "[dlss]: written and read back (the other cars' motion off, AMD FSR, FSR 3.1 too), ahead of the older keys");
        {
            wchar_t version[16] = {};
            GetPrivateProfileStringW(L"dlss", L"fsr_version", L"", version, 16, ini.c_str());
            check(std::wstring(version) == L"3.1", "[dlss]: fsr_version written as 3.1");
        }
        wchar_t text0[16] = {};
        GetPrivateProfileStringW(L"dlss", L"upscaler", L"", text0, 16, ini.c_str());
        check(std::wstring(text0) == L"fsr", "[dlss]: the upscaler written by name");
        wchar_t text[16] = {};
        GetPrivateProfileStringW(L"dlss", L"focus_preset", L"", text, 16, ini.c_str());
        const std::wstring focusText = text;
        GetPrivateProfileStringW(L"dlss", L"eye_preset", L"", text, 16, ini.c_str());
        check(focusText == L"M" && std::wstring(text) == L"K", "[dlss]: presets written as their letters");
        WritePrivateProfileStringW(L"dlss", L"focus_scale", L"60", ini.c_str());
        WritePrivateProfileStringW(L"dlss", L"focus_preset", L"J", ini.c_str());
        WritePrivateProfileStringW(L"dlss", L"texture_sharpening", L"7", ini.c_str());
        WritePrivateProfileStringW(L"dlss", L"light_glow", L"80", ini.c_str());
        const DlssSettings odd = read_dlss_settings(ini.c_str());
        check(odd.lightGlow == 100, "[dlss]: a light glow between the steps snaps to the nearest (80: High)");
        {  // light_glow: the old values as before, Bright lights (200), each written back (a file of its own)
            const std::wstring glowIni = temp_path(L"simqvfr-menu-glow.ini");
            for (const auto& [text, value] : {std::pair{L"0", 0}, std::pair{L"50", 50}, std::pair{L"100", 100},
                                             std::pair{L"200", 200}, std::pair{L"190", 200}}) {
                DeleteFileW(glowIni.c_str());
                WritePrivateProfileStringW(L"dlss", L"light_glow", text, glowIni.c_str());
                const DlssSettings g = read_dlss_settings(glowIni.c_str());
                check(g.lightGlow == value && write_dlss_settings(glowIni.c_str(), g) &&
                          read_dlss_settings(glowIni.c_str()).lightGlow == value,
                      "[dlss]: light_glow 0 / 50 / 100 read as before, 200 Bright lights (190 snaps to it), written back");
            }
            DeleteFileW(glowIni.c_str());
        }

        check(odd.focusScale == 58 && odd.focusPreset == 0 && odd.textureSharpening == 2,
              "[dlss]: a scale between modes snaps to the nearest; a preset not offered reads as NGX's default; a "
              "sharpening past the last reads as the last");
        check(read_menu_values(ini.c_str()).dlss == odd, "[dlss]: the menu's values read it");
        DeleteFileW(ini.c_str());
    }
}

void dlss_nr_checks() {
    // DLSS-NR on those views (engine/nr_settings.h): its card only where the launch can run it (the player's
    // nvngx_dlssnr.dll there), its switches and sliders stepped within their ranges, [dlss_nr] read with the menu's values.
    {
        SettingsMenu nm;
        nm.launch = {50, 39, 39};
        nm.launch.ownDlss = true;
        const auto has_page = [](const SettingsMenu& s) {
            const std::vector<MenuPage> pages = menu_pages(s);
            return std::find(pages.begin(), pages.end(), MenuPage::Nr) != pages.end();
        };
        const auto has_nr = [](SettingsMenu s) { return go(s, MenuPage::Nr) && has(s, MenuItem::NrOn); };
        check(!has_page(nm) && !has_nr(nm), "DLSS-NR page: none for a game that can't run it");
        nm.launch.nrPage = true;
        check(has_page(nm) && menu_pages(nm)[1] == MenuPage::Nr && !has_nr(nm),
              "DLSS-NR page: after Picture for a game that can run it; no switch without the player's DLL at launch");
        {
            SettingsMenu need = nm;
            go(need, MenuPage::Nr);
            bool says = false;
            for (const std::wstring& n : menu_notes(need))
                says |= n.rfind(L"Needs your own nvngx_dlssnr.dll", 0) == 0;
            check(says && menu_tabs(need)[1] == L"DLSS-NR", "DLSS-NR page without the DLL: it says what it needs");
        }
        nm.launch.ownNr = true;
        check(has_nr(nm), "DLSS-NR page: its switch for the launch");
        {
            SettingsMenu pic = nm;
            go(pic, MenuPage::Picture);
            check(!has(pic, MenuItem::NrOn) && !has(pic, MenuItem::HeadNr), "DLSS-NR: no longer on the Picture page");
        }
        go(nm, MenuPage::Nr);
        check(menu_page_items(nm).back() == MenuItem::NrOn && line_of(nm, MenuItem::NrOn).label == L"Use DLSS-NR" &&
                  line_of(nm, MenuItem::HeadNr).label == L"DLSS-NR",
              "DLSS-NR page: off, only its switch (the launcher's Use DLSS-NR)");
        pick(nm, MenuItem::NrOn);
        check(menu_key(nm, MenuKey::Right) && nm.values.nr.on && has(nm, MenuItem::NrIntensity) && has(nm, MenuItem::NrPeriphery) &&
                  !has(nm, MenuItem::NrPeripheryScale) && line_of(nm, MenuItem::NrOn).value == L"On",
              "DLSS-NR card: on, then the model's settings, the order, the focus working size, the edge blend, the periphery");
        check(menu_subtitle(nm).find(L"neural rendering") != std::wstring::npos, "DLSS-NR card: what it is, under the title");
        pick(nm, MenuItem::NrIntensity);
        check(!menu_key(nm, MenuKey::Right) && nm.values.nr.intensity == 100 && menu_key(nm, MenuKey::Left) &&
                  nm.values.nr.intensity == 95 && line_of(nm, MenuItem::NrIntensity).value == L"95%",
              "DLSS-NR card: intensity stops at 100%, steps down by 5");
        pick(nm, MenuItem::NrStyle);
        check(line_of(nm, MenuItem::NrStyle).value == L"Standard" && menu_key(nm, MenuKey::Right) && menu_key(nm, MenuKey::Right) &&
                  line_of(nm, MenuItem::NrStyle).value == L"Cinematic" && !menu_key(nm, MenuKey::Right),
              "DLSS-NR card: style steps Standard, Natural, Cinematic, the last");
        pick(nm, MenuItem::NrPreset);
        check(line_of(nm, MenuItem::NrPreset).value == L"Default" && menu_key(nm, MenuKey::Right) && nm.values.nr.preset == 1 &&
                  line_of(nm, MenuItem::NrPreset).value == L"A (original)",
              "DLSS-NR card: preset steps from the runtime's default to A");
        pick(nm, MenuItem::NrLocalTone);
        for (int i = 0; i < 12; ++i)
            menu_key(nm, MenuKey::Right);
        check(nm.values.nr.localTone == 200 && line_of(nm, MenuItem::NrLocalTone).value == L"200%",
              "DLSS-NR card: local tone stops at 200%");
        pick(nm, MenuItem::NrOrder);
        check(line_of(nm, MenuItem::NrOrder).value == L"After DLSS" && menu_key(nm, MenuKey::Right) && nm.values.nr.beforeDlss &&
                  line_of(nm, MenuItem::NrOrder).value == L"Before DLSS",
              "DLSS-NR card: it runs after DLSS by default, before it a step on");
        pick(nm, MenuItem::NrFocusScale);
        for (int i = 0; i < 20; ++i)
            menu_key(nm, MenuKey::Left);
        check(nm.values.nr.focusScale == kNrScaleMin, "DLSS-NR card: the focus working size stops at its minimum");
        pick(nm, MenuItem::NrLimit);
        check(line_of(nm, MenuItem::NrLimit).value == L"1.0 MP a view" && menu_key(nm, MenuKey::Right) &&
                  nm.values.nr.workingLimit == 11 && line_of(nm, MenuItem::NrLimit).value == L"1.1 MP a view",
              "DLSS-NR card: the working size limit is 1.0 megapixel a view by default, a tenth a step");
        pick(nm, MenuItem::NrPeriphery);
        check(!nm.values.nr.periphery && menu_key(nm, MenuKey::Right) && nm.values.nr.periphery &&
                  menu_page_items(nm).back() == MenuItem::NrPeripheryCoverage,
              "DLSS-NR card: the periphery off by default; on, its working size and coverage follow");
        pick(nm, MenuItem::NrPeripheryCoverage);
        check(line_of(nm, MenuItem::NrPeripheryCoverage).value == L"100%" && menu_key(nm, MenuKey::Left) &&
                  nm.values.nr.peripheryCoverage == 90,
              "DLSS-NR card: the periphery covered steps down from all of it");
        const auto has_note = [&](const wchar_t* start) {
            for (const std::wstring& n : menu_notes(nm))
                if (n.rfind(start, 0) == 0)
                    return true;
            return false;
        };
        check(has_note(L"Runs with DLSS on"), "DLSS-NR card: with DLSS off the note says it runs with DLSS on");
        nm.values.dlss.on = true;
        check(!has_note(L"Runs with DLSS on"), "DLSS-NR card: with DLSS on, no such note");

        const std::wstring ini = temp_path(L"simqvfr-menu-nr.ini");
        DeleteFileW(ini.c_str());
        check(write_nr_settings(ini.c_str(), nm.values.nr) && read_menu_values(ini.c_str()).nr == nm.values.nr,
              "[dlss_nr]: the menu's values read what the page wrote");
        DeleteFileW(ini.c_str());
    }
}

// This file's failed checks (test_util.h counts them per source file), added up by main.
int ini_and_dlss_failures() { return failures; }

}  // namespace settings_menu_test_impl
