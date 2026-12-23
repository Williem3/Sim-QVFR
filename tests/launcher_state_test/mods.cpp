// launcher_state_test: the Mods card's catalog, settings.json's types, a mod's layout.json, and a mod's ini import.
#include "common.h"

namespace launcher_state_test_impl {

// settings.json's richer types (sections, presets, numbers, texts, images, conditions, tooltips): read, refused when
// wrong, and what the card's conditions and presets make of the values.
void mod_settings_types_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-mod-settings-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    std::vector<ModSetting> s;
    std::wstring error;
    const char* rich = R"({"settings":[
        {"type":"section","label":"Look","help":"How it looks.","collapsed":true},
        {"key":"quality","type":"preset","label":"Quality","options":[
            {"value":"fast","label":"Fast","set":{"glare":false,"samples":2,"mode":"fast"}},
            {"value":"fine","label":"Fine","set":{"glare":true,"samples":8,"mode":"fine"}}]},
        {"key":"glare","type":"toggle","label":"Glare","default":true,"tooltip":"Light bloom round bright things."},
        {"key":"mode","type":"choice","label":"Mode","default":"fine","options":[{"value":"fast"},{"value":"fine"}]},
        {"key":"samples","type":"number","label":"Samples","min":1,"max":64,"integer":true,"default":4},
        {"key":"delay","type":"number","label":"Delay","min":0,"max":250,"step":0.5,"unit":" ms","default":12.3,
         "enable_if":{"key":"glare","equals":true}},
        {"key":"strength","type":"slider","label":"Strength","min":0,"max":1,"step":0.1,"default":0.5,
         "show_if":{"key":"mode","in":["fine"]}},
        {"type":"section","label":"About","show_if":{"key":"strength","above":0.2}},
        {"type":"text","text":"Static words."},
        {"key":"fps","type":"text","label":"Now","status":true},
        {"type":"image","file":"diagram.png","caption":"Where the views go."}]})";
    check(parse_mod_settings(rich, s, error) && s.size() == 11, "mod settings: every new type is read");
    check(s[0].kind == ModSetting::Kind::Section && s[0].collapsed && s[0].help == L"How it looks." && s[0].section == -1 &&
              s[2].section == 0 && s[8].section == 7,
          "mod settings: a section's heading and description, and the entries after it are in it");
    check(s[1].kind == ModSetting::Kind::Preset && s[1].options.size() == 2 && s[1].options[1].set.size() == 3 &&
              s[1].options[0].set[0] == std::pair<std::string, std::string>{"glare", "0"} &&
              s[1].options[0].set[1] == std::pair<std::string, std::string>{"samples", "2"},
          "mod settings: a preset's options and the values they set, as the ini holds them");
    check(s[2].tooltip == L"Light bloom round bright things.", "mod settings: a tooltip");
    check(s[4].kind == ModSetting::Kind::Number && s[4].integer && s[4].step == 1 && s[4].def == "4",
          "mod settings: an integer number (step 1)");
    check(s[5].def == "12.5" && s[5].unit == L" ms" && s[5].step_count() == 500, "mod settings: a number on its step");
    check(s[9].kind == ModSetting::Kind::Text && s[9].status && s[8].text == L"Static words." && !s[8].status,
          "mod settings: a static text and a status line");
    check(s[10].kind == ModSetting::Kind::Image && s[10].image == L"diagram.png" && s[10].help == L"Where the views go.",
          "mod settings: an image and its caption");
    check(s[5].enableIf.op == ModCondition::Op::In && s[5].enableIf.values == std::vector<std::string>{"1"} &&
              s[6].showIf.values == std::vector<std::string>{"fine"} && s[7].showIf.op == ModCondition::Op::Above,
          "mod settings: conditions read into the ini's values");

    // Conditions and presets against values.
    ModValues v{{"glare", "1"}, {"mode", "fine"}, {"samples", "8"}, {"delay", "12.5"}, {"strength", "0.5"}};
    check(mod_setting_shown(s, 6, v) && mod_setting_enabled(s, 5, v), "mod settings: conditions met");
    check(mod_setting_shown(s, 8, v), "mod settings: a section's show_if met shows its entries");
    check(mod_preset_selected(s[1], v) == 1, "mod settings: the preset whose values all match is chosen");
    v["samples"] = "6";
    check(mod_preset_selected(s[1], v) == -1, "mod settings: a value off every preset is Custom");
    v["glare"] = "0";
    check(!mod_setting_enabled(s, 5, v) && mod_setting_shown(s, 5, v), "mod settings: enable_if not met greys it out");
    v["mode"] = "fast";
    check(!mod_setting_shown(s, 6, v), "mod settings: show_if not met hides it");
    v["strength"] = "0.1";
    check(!mod_setting_shown(s, 7, v) && !mod_setting_shown(s, 8, v) && !mod_setting_shown(s, 10, v),
          "mod settings: a hidden section hides its entries");
    check(mod_condition_text(s[5].enableIf, s) == L"Glare is On" && mod_condition_text(s[7].showIf, s) == L"Strength is above 0.2",
          "mod settings: what a condition asks, for players");
    check(mod_value_text(s[5], "12.5") == L"12.5 ms" && mod_value_text(s[3], "fine") == L"fine",
          "mod settings: a value as players read it");

    // In the ini: a preset writes its settings, a number is kept on its step and range.
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    check(apply_mod_preset(ini, L"demo", s, s[1], 0), "mod settings: a preset is written");
    const ModValues written = mod_values(ini, L"demo", s);
    check(written.at("glare") == "0" && written.at("samples") == "2" && written.at("mode") == "fast" &&
              mod_preset_selected(s[1], written) == 0 && written.count("quality") == 0,
          "mod settings: a preset's settings written, the preset itself not stored");
    check(!apply_mod_preset(ini, L"demo", s, s[1], 2), "mod settings: no such preset option");
    check(write_mod_setting(ini, L"demo", s[5], "100.26") && mod_setting_value(ini, L"demo", s[5]) == "100.5" &&
              write_mod_setting(ini, L"demo", s[5], "9999") && mod_setting_value(ini, L"demo", s[5]) == "250.0",
          "mod settings: a number written on its step, within its range");
    check(write_mod_setting(ini, L"demo", s[4], "33.6") && mod_setting_value(ini, L"demo", s[4]) == "34" &&
              !write_mod_setting(ini, L"demo", s[4], "lots"),
          "mod settings: an integer number rounds; text isn't a number");
    check(!write_mod_setting(ini, L"demo", s[0], "1") && !write_mod_setting(ini, L"demo", s[1], "fast"),
          "mod settings: a section or preset has no value of its own");

    // A number with a wide range: no step limit.
    check(parse_mod_settings(R"({"settings":[{"key":"n","type":"number","min":0,"max":1000000,"step":0.01}]})", s, error) &&
              s[0].step_count() == 100000000,
          "mod settings: a number may have far more steps than a slider");

    // Bad input refuses the file.
    for (const char* bad : {
             R"({"settings":[{"type":"section"}]})",                                             // no label
             R"({"settings":[{"key":"p","type":"preset","options":[{"value":"a","set":{"x":true}},{"value":"b","set":{"x":false}}]}]})",
             R"({"settings":[{"key":"t","type":"toggle"},{"key":"p","type":"preset","options":[{"value":"a","set":{"t":3}},{"value":"b","set":{"t":false}}]}]})",
             R"({"settings":[{"key":"t","type":"toggle"},{"key":"p","type":"preset","options":[{"value":"a","set":{}},{"value":"b","set":{"t":false}}]}]})",
             R"({"settings":[{"key":"n","type":"number","min":5,"max":5}]})",
             R"({"settings":[{"key":"n","type":"number","min":0,"max":10,"step":0.5,"integer":true}]})",
             R"({"settings":[{"key":"n","type":"number","min":0,"max":1e12,"step":0.0001}]})",
             R"({"settings":[{"type":"text"}]})",
             R"({"settings":[{"type":"text","status":true}]})",
             R"({"settings":[{"type":"image","file":"..\\x.png"}]})",
             R"({"settings":[{"type":"image","file":"x.jpg"}]})",
             R"({"settings":[{"key":"a","type":"toggle","show_if":{"key":"b","equals":true}}]})",
             R"({"settings":[{"key":"a","type":"toggle","show_if":{"key":"a","equals":true}}]})",
             R"({"settings":[{"key":"a","type":"toggle"},{"key":"b","type":"toggle","show_if":{"key":"a","equals":"yes"}}]})",
             R"({"settings":[{"key":"a","type":"toggle"},{"key":"b","type":"toggle","show_if":{"key":"a","above":1}}]})",
             R"({"settings":[{"key":"a","type":"toggle"},{"key":"b","type":"toggle","show_if":{"key":"a","equals":true,"in":[false]}}]})",
             R"({"settings":[{"key":"a","type":"toggle"},{"key":"b","type":"toggle","enable_if":{"key":"a"}}]})",
             R"({"settings":["toggle"]})"}) {
        check(!parse_mod_settings(bad, s, error) && s.empty() && !error.empty(), "mod settings: bad input refuses the file");
    }
    {
        std::string many = R"({"settings":[)";
        for (int k = 0; k <= kModSettingsMax; ++k)
            many += std::string(k ? "," : "") + R"({"type":"text","text":"x"})";
        many += "]}";
        check(!parse_mod_settings(many, s, error), "mod settings: more entries than the card takes refuse the file");
        many = R"({"settings":[)";
        for (int k = 0; k < kModSettingsMax; ++k)
            many += std::string(k ? "," : "") + R"({"type":"text","text":"x"})";
        many += "]}";
        check(kModSettingsMax == 64 && parse_mod_settings(many, s, error) && s.size() == 64,
              "mod settings: 64 entries are taken");
    }
    // A choice of up to 8 options (a pop-up past 4); a preset stays at 4.
    {
        const auto options = [](int n, bool set) {
            std::string o;
            for (int k = 0; k < n; ++k)
                o += std::string(k ? "," : "") + R"({"value":"o)" + std::to_string(k) + R"(","label":"Option )" +
                     std::to_string(k) + "\"" + (set ? R"(,"set":{"t":true})" : "") + "}";
            return o;
        };
        check(parse_mod_settings(R"({"settings":[{"key":"c","type":"choice","default":"o7","options":[)" + options(8, false) + "]}]}",
                                 s, error) &&
                  s.size() == 1 && s[0].options.size() == 8 && s[0].def == "o7" && s[0].options[5].label == L"Option 5",
              "mod settings: a choice of 8 options, its default the last");
        check(!parse_mod_settings(R"({"settings":[{"key":"c","type":"choice","options":[)" + options(9, false) + "]}]}", s, error) &&
                  error.find(L"2 to 8") != std::wstring::npos,
              "mod settings: 9 options refuse the file");
        check(parse_mod_settings(R"({"settings":[{"key":"t","type":"toggle"},{"key":"p","type":"preset","options":[)" +
                                     options(4, true) + "]}]}",
                                 s, error) &&
                  !parse_mod_settings(R"({"settings":[{"key":"t","type":"toggle"},{"key":"p","type":"preset","options":[)" +
                                          options(5, true) + "]}]}",
                                      s, error) &&
                  error.find(L"2 to 4") != std::wstring::npos,
              "mod settings: a preset still takes 2 to 4");
    }
    // The old three types read as before (schema version 1 unchanged).
    check(parse_mod_settings(R"({"settings":[{"key":"glare","type":"toggle","default":true}]})", s, error) && s[0].section == -1 &&
              !s[0].showIf.any() && s[0].tooltip.empty(),
          "mod settings: a version 1 file reads as it did");

    // The SDK demo mod's settings.json (every type) reads, its preset and conditions as the README says.
    {
        const fs::path demo = fs::path(__FILE__).parent_path().parent_path() / L"sdk" / L"examples" / L"demo-mod" / L"settings.json";
        std::ifstream in(demo, std::ios::binary);
        if (in) {
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            std::vector<ModSetting> d;
            check(parse_mod_settings(text, d, error) && d.size() == 10, "mod settings: the SDK demo's settings.json reads");
            const auto at = [&](const char* key) {
                for (size_t k = 0; k < d.size(); ++k)
                    if (d[k].key == key)
                        return k;
                return d.size();
            };
            if (d.size() == 10) {
                ModValues dv{{"qvfr", "1"}, {"focus_views", "marked"}, {"frame_width", "12"}, {"log_every", "10"}};
                check(mod_preset_selected(d[at("look")], dv) == 0 && mod_setting_shown(d, at("frame_width"), dv),
                      "mod settings: the demo's preset and show_if");
                dv["focus_views"] = "drawn";
                check(mod_preset_selected(d[at("look")], dv) == 2 && !mod_setting_shown(d, at("frame_width"), dv),
                      "mod settings: the demo's Clean preset hides the frame width");
                dv["qvfr"] = "0";
                check(!mod_setting_enabled(d, at("focus_views"), dv), "mod settings: the demo's enable_if");
            }
        }
    }
    // The status file the mod writes (mod_status.hpp).
    std::map<std::string, std::wstring> lines;
    check(parse_mod_status(R"({"status":{"fps":"90 fps","Bad Key":"x","n":3}})", lines) && lines.size() == 1 &&
              lines["fps"] == L"90 fps",
          "mod settings: status lines read, a bad key or a non-text value left out");
    check(!parse_mod_status("[]", lines) && !parse_mod_status(R"({"fps":"x"})", lines),
          "mod settings: a status.json that isn't one");
    check(parse_mod_status(R"({"status":{"long":")" + std::string(500, 'a') + R"("}})", lines) &&
              lines["long"].size() == kModStatusLine,
          "mod settings: a long status line is cut");
    fs::create_directories(dir / L"mods" / L"demo");
    ModEntry m;
    m.id = L"demo";
    m.folder = (dir / L"mods" / L"demo").wstring();
    parse_mod_settings(rich, m.settings, error);
    check(m.wants_status() && !refresh_mod_status(m), "mod settings: no status.json yet: nothing to show");
    std::ofstream(dir / L"mods" / L"demo" / L"status.json", std::ios::binary) << R"({"status":{"fps":"QVFR on"}})";
    check(refresh_mod_status(m) && m.status["fps"] == L"QVFR on" && !refresh_mod_status(m),
          "mod settings: status.json read when it changes, not again when it hasn't");

    // Images: a plain PNG name in the mod's folder, small enough.
    std::ofstream(dir / L"mods" / L"demo" / L"diagram.png", std::ios::binary) << "png";
    check(!mod_image_path(m.folder, L"diagram.png").empty() && mod_image_path(m.folder, L"..\\diagram.png").empty() &&
              mod_image_path(m.folder, L"missing.png").empty() && mod_image_path(m.folder, L"diagram.bmp").empty(),
          "mod settings: an image is a PNG of the mod's own folder");
    std::ofstream(dir / L"mods" / L"demo" / L"big.png", std::ios::binary) << std::string(kModImageBytes + 1, 'x');
    check(mod_image_path(m.folder, L"big.png").empty(), "mod settings: an image over 512 KB isn't shown");
    fs::remove_all(dir, ec);
}

// A mod's own game tabs (layout.json), its sections placed by id or on a tab of a game it doesn't add, the default
// layout (today's tabs) and the first-party mods' layout files that reproduce it; where reports go.
void mod_layout_checks() {
    std::vector<ModSetting> s;
    std::wstring error;
    check(parse_mod_settings(R"({"settings":[
        {"type":"section","id":"look","label":"Look","tab":"picture"},
        {"key":"glare","type":"toggle"},
        {"type":"section","id":"diag","label":"Diagnostics","tab":"headset"},
        {"type":"section","label":"Plain"}]})", s, error) &&
              s[0].sectionId == "look" && s[0].tab == 0 && s[2].tab == 1 && s[3].tab == 2 && s[3].sectionId.empty(),
          "layout: a section's id and tab (default game)");
    check(!parse_mod_settings(R"({"settings":[{"type":"section","label":"A","tab":"overview"}]})", s, error) &&
              !parse_mod_settings(R"({"settings":[{"type":"section","id":"a","label":"A"},{"type":"section","id":"a","label":"B"}]})", s, error) &&
              !parse_mod_settings(R"({"settings":[{"type":"section","id":"Bad Id","label":"A"}]})", s, error),
          "layout: a bad tab, a section id twice or not a name refuses settings.json");
    parse_mod_settings(R"({"settings":[{"type":"section","id":"look","label":"Look"},{"key":"glare","type":"toggle"},
        {"type":"section","id":"diag","label":"Diagnostics"}]})", s, error);

    std::vector<ModPage> pages;
    std::vector<std::wstring> notes;
    check(parse_mod_layout(R"({"pages":[
        {"id":"look","label":"Look","icon":"square","cards":[{"mod":"look"},{"core":"resolution"},{"core":"foveation"}]},
        {"id":"diag","label":"Diagnostics","icon":"circle","cards":[{"mod":"diag"},{"core":"overlay"}]}]})",
                           s, pages, notes, error) &&
              pages.size() == 2 && notes.empty() && pages[0].label == L"Look" && pages[0].icon == 0 && pages[1].icon == 1 &&
              pages[0].cards.size() == 3 && !pages[0].cards[0].core && pages[0].cards[0].id == "look" &&
              pages[0].cards[1].core && pages[0].cards[1].id == "resolution",
          "layout: tabs of core and mod cards, in order");
    check(parse_mod_layout(R"({"pages":[{"id":"a","label":"A","cards":[{"core":"warp_drive"},{"core":"launch_checks"},
        {"core":"openxr_layers"},{"mod":"nothing"},{"core":"clock"},{"core":"clock"},{"core":"clock","mod":"look"},{}]}]})",
                           s, pages, notes, error) &&
              pages.size() == 1 && pages[0].cards.size() == 1 && pages[0].cards[0].id == "clock" && notes.size() == 7,
          "layout: unknown ids, Game tab cards, missing sections, twice and malformed cards left out, each said");
    check(notes[0].find(L"core:warp_drive") != std::wstring::npos && notes[1].find(L"Game tab") != std::wstring::npos,
          "layout: the notes name the card and why");
    // Cheeky's cards (gone in 2.0.1): a layout that still names them loads as before, no note, the cards kept by id.
    check(parse_mod_layout(R"({"pages":[{"id":"a","label":"A","cards":[{"core":"dlss"},{"core":"foveated_dlss"},
        {"core":"frame_generation"}]}]})", s, pages, notes, error) &&
              pages.size() == 1 && pages[0].cards.size() == 3 && notes.empty() && pages[0].cards[1].id == "foveated_dlss",
          "layout: foveated_dlss and frame_generation still load (Cheeky's cards, shown as nothing)");
    // More tabs than Picture and Headset: up to five, each with its own mark (a shape and a colour), defaults by place.
    check(parse_mod_layout(R"({"pages":[{"id":"a","label":"A","cards":[]},{"id":"b","label":"B","cards":[]},
        {"id":"c","label":"C","icon":"ring","color":"yellow","cards":[{"core":"clock"}]},{"id":"d","label":"D","cards":[]},
        {"id":"e","label":"E","icon":"hexagon","color":"pink","cards":[]}]})", s, pages, notes, error) &&
              pages.size() == 5 && pages[0].icon == 0 && pages[0].color == 0 && pages[1].icon == 1 && pages[1].color == 1 &&
              pages[2].icon == 3 && pages[2].color == 4 && pages[3].icon == 3 && pages[3].color == 3 && pages[4].icon == 2 &&
              pages[4].color == 4 && notes.size() == 2,
          "layout: five tabs, their marks chosen or by place, an unknown icon or colour said and its default used");
    for (const char* bad : {R"({"pages":[]})", R"({"pages":[{"id":"a","label":"A","cards":[]},{"id":"b","label":"B","cards":[]},
                                                 {"id":"c","label":"C","cards":[]},{"id":"d","label":"D","cards":[]},
                                                 {"id":"e","label":"E","cards":[]},{"id":"f","label":"F","cards":[]}]})",
                            R"({"pages":[{"id":"a","cards":[]}]})", R"({"pages":[{"id":"a","label":"A"}]})",
                            R"({"pages":[{"id":"a","label":"A","cards":[]},{"id":"a","label":"B","cards":[]}]})",
                            R"({"pages":[{"label":"A","cards":[]}]})", "not json", R"({"tabs":[]})"})
        check(!parse_mod_layout(bad, s, pages, notes, error) && pages.empty() && !error.empty(),
              "layout: no tabs, more than five, no label, no cards, an id twice or none refuse layout.json");

    // The default layout: today's Picture and Headset tabs, every card of core_cards.h in its order.
    const std::vector<ModPage> def = default_layout();
    size_t picture = 0, headset = 0;
    for (const CoreCardId& c : kCoreCards) {
        picture += c.page == 0 ? 1 : 0;
        headset += c.page == 1 ? 1 : 0;
    }
    check(def.size() == 2 && def[0].label == L"Picture" && def[1].label == L"Headset" && def[0].cards.size() == picture &&
              def[1].cards.size() == headset && def[0].cards.front().id == "resolution" && def[1].cards.back().id == "hotkeys",
          "layout: the default is today's Picture and Headset tabs");
    // Sim-QVFR's own mods' layout.json: the default, exactly (the reference examples).
    const fs::path games = fs::path(__FILE__).parent_path().parent_path() / L"src" / L"games";
    int read = 0;
    for (const wchar_t* game : {L"ace", L"lmu", L"rf2", L"scssoftware", L"xplane"}) {
        std::ifstream in(games / game / L"layout.json", std::ios::binary);
        if (!in)
            continue;
        ++read;
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<ModSetting> none;
        check(parse_mod_layout(text, none, pages, notes, error) && notes.empty() && pages == def,
              "layout: a first-party mod's layout.json reproduces today's tabs");
    }
    check(read == 5 || read == 0, "layout: every first-party mod has its layout.json");
    check(known_core_card("dlss_nr") && !known_core_card("games") && guardrail_card("get_help") && !guardrail_card("clock"),
          "layout: the core card ids; the guardrail cards");

    // mod.json "issues": its repository, form and field ids.
    ModEntry m;
    check(parse_mod_manifest(R"({"id":"ams2","dll":"a.dll","source":"https://github.com/oxhype/ams2-qvfr/tree/main/src",
        "license":"MIT"})", m, error) &&
              m.issuesRepo == L"oxhype/ams2-qvfr" && m.issuesTemplate.empty() && !m.issuesBlock,
          "issues: without a block, the source's GitHub repository and a plain issue");
    check(parse_mod_manifest(R"({"id":"ams2","dll":"a.dll","source":"https://github.com/oxhype/ams2-qvfr","license":"MIT",
        "issues":{"repo":"oxhype/ams2-issues","template":"sqvfr-report.yml","fields":{"what":"description","gpu":"graphics",
        "Bad Key":"x","crash":"has space"}}})", m, error) &&
              m.issuesRepo == L"oxhype/ams2-issues" && m.issuesTemplate == "sqvfr-report.yml" && m.issuesFields.size() == 2 &&
              m.issuesFields["what"] == "description",
          "issues: the block's repository, form and field map (bad entries left out)");
    check(parse_mod_manifest(R"({"id":"ams2","dll":"a.dll","source":"https://gitlab.com/x/y","license":"MIT",
        "issues":{"template":"../evil.yml"}})", m, error) &&
              m.issuesRepo.empty() && m.issuesTemplate.empty(),
          "issues: no GitHub repository, and a form name that isn't a plain file name, left out");
    check(github_repo_of(L"https://github.com/a/b/tree/x") == L"a/b" && github_repo_of(L"https://github.com/a").empty() &&
              github_repo_of(L"https://example.org/a/b").empty(),
          "issues: a GitHub link's repository");

    // Where reports go.
    check(issue_route(false, true, false) == IssueRoute::Ours && issue_route(false, false, true) == IssueRoute::Ours,
          "report: Sim-QVFR's own games and mods report to Sim-QVFR");
    check(issue_route(true, true, false) == IssueRoute::Modder && issue_route(true, false, false) == IssueRoute::ModderNoRepo,
          "report: a community mod's game reports to its author, never to Sim-QVFR");
    check(issue_route(true, true, true) == IssueRoute::OursCoreFault && issue_route(true, false, true) == IssueRoute::OursCoreFault,
          "report: a crash in Sim-QVFR's core goes to Sim-QVFR, even for a community mod's game");
    check(core_fault_note(L"AMS2 QVFR").find(L"AMS2 QVFR") != std::wstring::npos, "report: and it says so");

    IssueReport r;
    r.version = L"1.2.4-nightly.20261126";
    r.description = L"The focus view flickers";
    r.zipName = L"sim-qvfr-report.zip";
    r.lastCrash = L"AMS2, 2026-11-26 21:00: 0xC0000005 in ams2-qvfr.dll+0x10";
    ModIssueTarget t;
    t.repo = L"oxhype/ams2-qvfr";
    t.form = "sqvfr-report.yml";
    t.fields = {{"what", "description"}};
    t.modId = L"ams2";
    t.modName = L"AMS2 QVFR";
    t.modVersion = L"0.3.0";
    t.game = L"Automobilista 2";
    const std::vector<IssueField> fields = mod_issue_fields(r, t);
    check(fields.size() == std::size(kModIssueKeys) && fields[0].id == "description" && fields[0].value == r.description &&
              fields[2].id == "version" && fields[3].value == L"AMS2 QVFR (ams2) v0.3.0" && fields[4].value == L"Automobilista 2" &&
              fields[9].value == r.lastCrash,
          "report: the author's form gets every key, under its own ids where it maps them");
    const std::string url = mod_issue_url(r, t);
    check(url.rfind("https://github.com/oxhype/ams2-qvfr/issues/new?template=sqvfr-report.yml&title=", 0) == 0 &&
              url.find("&description=The%20focus%20view%20flickers") != std::string::npos &&
              url.find("&mod=AMS2%20QVFR") != std::string::npos,
          "report: the new-issue link on the author's form, prefilled");
    t.form.clear();
    const std::string plain = mod_issue_url(r, t);
    check(plain.rfind("https://github.com/oxhype/ams2-qvfr/issues/new?title=", 0) == 0 &&
              plain.find("template=") == std::string::npos && plain.find("&body=") != std::string::npos &&
              plain.find("Last%20crash") != std::string::npos,
          "report: no form of theirs: a plain issue, every field in its body");
    r.description = std::wstring(20000, L'x') + L"\n";
    for (int k = 0; k < 400; ++k)
        r.description += L"a long line of what happened, over and over\n";
    t.form = "sqvfr-report.yml";
    const std::string longUrl = mod_issue_url(r, t, 2000);
    check(longUrl.size() <= 2000 && longUrl.find("Trimmed") != std::string::npos, "report: a long report is trimmed to fit, and says so");
    t.form.clear();
    const std::string longPlain = mod_issue_url(r, t, 2000);
    check(longPlain.size() <= 2000, "report: a long plain issue fits too");

    // The author's form, checked before a link names it: there, its link; missing or not checkable, the plain issue.
    check(issue_form_api_path(L"oxhype/ams2-qvfr", "sqvfr-report.yml") ==
              L"/repos/oxhype/ams2-qvfr/contents/.github/ISSUE_TEMPLATE/sqvfr-report.yml",
          "report: the form's place on the repository's default branch");
    check(issue_form_found(true, R"({"type":"file","name":"sqvfr-report.yml"})") &&
              !issue_form_found(false, R"({"message":"Not Found"})") && !issue_form_found(true, R"({"type":"dir"})") &&
              !issue_form_found(true, "not json") && !issue_form_found(false, ""),
          "report: the form found only when GitHub answers with its file");
    r.description = L"The focus view flickers";
    t.form = usable_issue_form("sqvfr-report.yml", true);
    check(mod_issue_url(r, t).find("template=sqvfr-report.yml") != std::string::npos,
          "report: a form that is there: the link names it");
    t.form = usable_issue_form("sqvfr-report.yml", false);
    const std::string fallback = mod_issue_url(r, t);
    check(t.form.empty() && fallback.find("template=") == std::string::npos && fallback.find("&body=") != std::string::npos,
          "report: a form that isn't there (or no answer): the plain issue, every field in its body");

    // The last crash's owner, kept for the routing.
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-layout-test";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::wstring runtime = (dir / L"runtime.ini").wstring();
    DeleteFileW(runtime.c_str());
    CrashBlame core;
    core.owner = CrashOwner::Core;
    core.fault = CrashFault{CrashFault::From::Windows, L"E:\\pkg\\layer\\sim-qvfr.dll", 0xC0000005, 0x10};
    save_last_crash(runtime, L"Automobilista 2", core, false);
    check(last_crash_in_core(runtime, L"Automobilista 2") && !last_crash_in_core(runtime, L"Le Mans Ultimate"),
          "report: a crash in the core is known as that game's");
    core.owner = CrashOwner::TheirMod;
    save_last_crash(runtime, L"Automobilista 2", core, false);
    check(!last_crash_in_core(runtime, L"Automobilista 2"), "report: a crash in the mod isn't the core's");
    fs::remove_all(dir, ec);
}

// The Mods card's catalog (mod_catalog.h): mod.json and settings.json read strictly, the mods folder scanned, settings
// in [mod_<id>], and what the core will decide shown before any launch (a third-party mod needs an approval).
void mod_catalog_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-mod-catalog-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"mods" / L"demo");
    fs::create_directories(dir / L"mods" / L"broken");
    fs::create_directories(dir / L"mods" / L"empty");  // no mod.json: not a mod

    ModEntry m;
    std::wstring error;
    check(parse_mod_manifest(R"({"id":"demo","name":"Demo mod","author":"Someone","version":"0.1","dll":"demo.dll",
                                "source":"https://github.com/someone/demo","license":"MIT",
                                "games":[{"id":"ats"},{"id":"bad id"}]})",
                             m, error) &&
              m.id == L"demo" && m.name == L"Demo mod" && m.dll == L"demo.dll" && m.games.size() == 1,
          "mods: a good mod.json is read (a game with a bad id left out)");
    check(m.source == L"https://github.com/someone/demo" && m.license == L"MIT", "mods: its source link and licence");
    check(m.sdk.empty() && m.abi == 0, "mods: no sdk or abi: unknown");
    check(!m.patchesGameCode, "mods: a mod.json without patchesGameCode doesn't patch game code");
    {
        ModEntry p;
        check(parse_mod_manifest(R"({"id":"demo","dll":"demo.dll","source":"https://github.com/someone/demo","license":"MIT",
                                    "patchesGameCode":true})", p, error) && p.patchesGameCode,
              "mods: patchesGameCode is read");
        ModEntry q;
        check(!parse_mod_manifest(R"({"id":"demo","dll":"demo.dll","source":"https://github.com/someone/demo","license":"MIT",
                                     "patchesGameCode":"yes"})", q, error),
              "mods: a patchesGameCode that isn't true or false refuses the mod.json");
    }
    ModEntry stamped;
    check(parse_mod_manifest(R"({"sdk":"1.2.3-nightly.20261124","abi":1,"id":"demo","dll":"demo.dll",
                                "source":"https://github.com/someone/demo","license":"MIT"})",
                             stamped, error) &&
              stamped.sdk == L"1.2.3-nightly.20261124" && stamped.abi == 1,
          "mods: the SDK it was built with (stamped by SqvfrMod.cmake)");
    for (const char* closed : {R"({"id":"demo","dll":"demo.dll"})", R"({"id":"demo","dll":"demo.dll","source":"https://github.com/a/b"})",
                               R"({"id":"demo","dll":"demo.dll","source":"http://github.com/a/b","license":"MIT"})",
                               R"({"id":"demo","dll":"demo.dll","source":"https://github.com","license":"MIT"})"}) {
        ModEntry c;
        check(!parse_mod_manifest(closed, c, error), "mods: a mod without a source link (https, to a project) and licence is refused");
    }
    ModEntry own;
    check(parse_mod_manifest(R"({"id":"scs","dll":"sim-qvfr-scs.dll"})", own, error), "mods: Sim-QVFR's own needs neither");
    for (const char* bad : {R"({"source":"https://github.com/someone/demo","license":"MIT","id":"demo","dll":"..\\x.dll"})", R"({"source":"https://github.com/someone/demo","license":"MIT","id":"demo","dll":"C:/x.dll"})",
                            R"({"source":"https://github.com/someone/demo","license":"MIT","id":"demo","dll":"demo.exe"})", R"({"source":"https://github.com/someone/demo","license":"MIT","id":"Demo!","dll":"d.dll"})", "not json"}) {
        ModEntry b;
        check(!parse_mod_manifest(bad, b, error), "mods: a mod.json with a bad id or dll is refused");
    }
    ModEntry wrongFolder;
    wrongFolder.id = L"other";
    check(!parse_mod_manifest(R"({"id":"demo","dll":"d.dll"})", wrongFolder, error),
          "mods: an id that isn't its folder's name is refused");

    std::vector<ModSetting> settings;
    check(parse_mod_settings(R"({"settings":[{"key":"glare","type":"toggle","label":"Glare","default":true},
        {"key":"mode","type":"choice","label":"Mode","default":"fine",
         "options":[{"value":"fast","label":"Fast"},{"value":"fine","label":"Fine"}]}]})",
                             settings, error) &&
              settings.size() == 2 && settings[0].def == "1" && settings[1].def == "fine" && settings[1].options.size() == 2,
          "mods: settings.json's toggle and choice are read");
    check(!parse_mod_settings(R"({"settings":[{"key":"a","type":"dial"}]})", settings, error) && settings.empty(),
          "mods: an unknown setting type refuses the file");
    // Sliders: a range, a step, a unit; the number kept on the step and within the range.
    check(parse_mod_settings(R"({"settings":[{"key":"gain","type":"slider","label":"Gain","min":0,"max":2,"step":0.05,
        "default":0.5,"unit":" x"}]})",
                             settings, error) &&
              settings.size() == 1 && settings[0].kind == ModSetting::Kind::Slider && settings[0].steps() == 40 &&
              settings[0].def == "0.50" && settings[0].unit == L" x",
          "mods: a slider is read, its default on its step");
    check(!parse_mod_settings(R"({"settings":[{"key":"a","type":"slider","min":1,"max":1,"step":0.1}]})", settings, error),
          "mods: a slider with no range refuses the file");
    check(!parse_mod_settings(R"({"settings":[{"key":"a","type":"slider","min":0,"max":100,"step":0.01}]})", settings, error),
          "mods: a slider with more than 1000 steps refuses the file");
    check(!parse_mod_settings(R"({"settings":[{"key":"a","type":"slider","min":0,"max":1}]})", settings, error),
          "mods: a slider without a step refuses the file");
    {
        ModSetting sl;
        sl.kind = ModSetting::Kind::Slider;
        sl.min = -10;
        sl.max = 10;
        sl.step = 2.5;
        double v = 0;
        check(mod_number_text(3.6, sl) == "2.5" && mod_number_text(99, sl) == "10.0" && mod_number_text(-0.4, sl) == "0.0",
              "mods: a slider's number on its step, within its range, never -0");
        check(mod_slider_value("7.4", sl, v) && v == 7.5 && !mod_slider_value("loud", sl, v) && !mod_slider_value("", sl, v),
              "mods: a slider's value from text");
        sl.step = 1;
        check(mod_number_text(4.4, sl) == "4", "mods: a whole-number step has no decimals");
    }
    check(!parse_mod_settings(R"({"settings":[{"key":"a","type":"toggle"},{"key":"a","type":"toggle"}]})", settings, error),
          "mods: two settings with one key refuse the file");
    check(!parse_mod_settings(R"({"settings":[{"key":"m","type":"choice","options":[{"value":"x"}]}]})", settings, error),
          "mods: a choice with one option refuses the file");

    auto put = [](const fs::path& p, const std::string& text) {
        std::ofstream(p, std::ios::binary) << text;
    };
    put(dir / L"mods" / L"demo" / L"mod.json", R"({"id":"demo","name":"Demo","author":"Someone","dll":"demo.dll","source":"https://github.com/someone/demo","license":"MIT"})");
    put(dir / L"mods" / L"demo" / L"demo.dll", "not really a dll");
    put(dir / L"mods" / L"demo" / L"settings.json",
        R"({"settings":[{"key":"glare","type":"toggle","label":"Glare","default":true},
            {"key":"gain","type":"slider","label":"Gain","min":0,"max":1,"step":0.1,"default":0.3}]})");
    put(dir / L"mods" / L"broken" / L"mod.json", R"({"id":"broken"})");
    const std::vector<ModEntry> mods = scan_mods((dir / L"mods").wstring());
    check(mods.size() == 2 && mods[0].id == L"broken" && !mods[0].error.empty() && mods[1].id == L"demo" &&
              mods[1].error.empty() && mods[1].settings.size() == 2,
          "mods: the folder's mods are found by id, a broken one says why");
    const std::wstring demoFolder = (dir / L"mods" / L"demo").wstring();
    check(mod_listed(mods, L"DEMO", demoFolder) && mod_listed(mods, L"broken", (dir / L"mods" / L"broken").wstring()) &&
              !mod_listed(mods, L"demo", (dir / L"elsewhere" / L"demo").wstring()) &&
              !mod_listed(mods, L"gone", (dir / L"mods" / L"gone").wstring()) && !mod_listed({}, L"demo", demoFolder),
          "mods: a mod is listed by its id and folder; a removed one isn't (its game leaves the rail)");
    std::vector<ModEntry> full(static_cast<size_t>(kModsMax));
    check(mod_listed(full, L"demo", demoFolder) && !mod_listed(full, L"gone", (dir / L"mods" / L"gone").wstring()),
          "mods: past a full list (kModsMax), a mod whose mod.json is there counts; a removed one doesn't");

    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    WritePrivateProfileStringW(L"launcher", L"game", L"ats", ini.c_str());
    const ModEntry& demo = mods[1];
    const ModSetting& glare = demo.settings[0];
    check(mod_setting_value(ini, L"demo", glare) == "1", "mods: an unset setting is its default");
    check(write_mod_setting(ini, L"demo", glare, "0") && mod_setting_value(ini, L"demo", glare) == "0",
          "mods: a setting is written to [mod_<id>]");
    check(!write_mod_setting(ini, L"demo", glare, "maybe"), "mods: a value the setting doesn't have isn't written");
    const ModSetting& gain = demo.settings[1];
    check(mod_setting_value(ini, L"demo", gain) == "0.3", "mods: an unset slider is its default");
    check(write_mod_setting(ini, L"demo", gain, "0.66") && mod_setting_value(ini, L"demo", gain) == "0.7",
          "mods: a slider is written on its step");
    check(write_mod_setting(ini, L"demo", gain, "5") && mod_setting_value(ini, L"demo", gain) == "1.0",
          "mods: a slider is written within its range");
    check(!write_mod_setting(ini, L"demo", gain, "loud"), "mods: a slider's text that isn't a number isn't written");
    WritePrivateProfileStringW(L"mod_demo", L"gain", L"nonsense", ini.c_str());
    check(mod_setting_value(ini, L"demo", gain) == "0.3", "mods: a slider's bad ini value reads as its default");
    check(!per_game_key(L"mod_demo", L"glare") && !per_game_key(L"mods", L"demo_sha256"),
          "mods: mods' settings and approvals are shared, not per game");

    ModStatus st = mod_status(demo, ini, false);
    check(st.approvable && st.offline.trust == mod_api::ModTrust::Refused && !st.facts.signatureTrusted,
          "mods: an unsigned third-party mod needs an approval");
    mod_api::ModApproval a;
    a.sha256 = st.facts.sha256;
    a.online = true;
    mod_api::write_mod_approval(ini, L"demo", a);
    st = mod_status(demo, ini, false);
    check(st.offline.trust == mod_api::ModTrust::Community && st.online.trust == mod_api::ModTrust::Refused,
          "mods: approved, it loads offline; unsigned, never online");
    put(dir / L"mods" / L"demo" / L"demo.dll", "an update");
    st = mod_status(demo, ini, false);
    check(st.offline.trust == mod_api::ModTrust::Refused && st.approvable, "mods: a changed DLL needs approving again");
    {
        ModEntry patching = demo;
        patching.patchesGameCode = true;
        mod_api::ModApproval again;
        again.sha256 = mod_status(patching, ini, false).facts.sha256;
        again.online = true;
        mod_api::write_mod_approval(ini, L"demo", again);
        const ModStatus ps = mod_status(patching, ini, false);
        check(ps.offline.trust == mod_api::ModTrust::Community && ps.online.trust == mod_api::ModTrust::Refused &&
                  ps.online.why.find("patches game code") != std::string::npos,
              "mods: a mod that patches game code, approved: offline yes, online never");
    }
    fs::remove_all(dir, ec);
}

// A standalone mod's own ini imported into [mod_<id>] once (mod.json "importIni"; mod_catalog.h import_mod_ini): each
// value converted to its setting's type, the ones it can't take skipped and said, the standalone ini never written.
void mod_import_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-mod-import-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"game" / L"x64" / L"qvfr");
    ModEntry m;
    std::wstring error;
    check(parse_mod_manifest(R"({"id":"ams2","dll":"ams2.dll","source":"https://github.com/someone/ams2","license":"MIT",
                                "games":[{"id":"ams2"}],
                                "importIni":{"path":"x64\\qvfr\\qvfr.ini","map":{
                                  "quad.eye_tracking":"gaze","quad.mode":"mode","quad.periphery":"periphery",
                                  "quad.focus":"focus","quad.count":"count","quad.missing":"gaze2","quad.note":"about",
                                  "quad.bad_toggle":"gaze3","quad.bad_mode":"mode2","dlss.v1.sharp":"sharp"}}})",
                             m, error) &&
              m.importPath == L"x64\\qvfr\\qvfr.ini" && m.importMap.size() == 10 && m.importProblem.empty(),
          "import: importIni read (path, and 10 entries)");
    // A bad block is left out (the mod still reads), and said.
    for (const char* bad : {R"("importIni":{"path":"C:\\x.ini","map":{"a.b":"c"}})", R"("importIni":{"path":"..\\x.ini","map":{"a.b":"c"}})",
                            R"("importIni":{"path":"x.ini","map":{}})", R"("importIni":{"path":"x.ini","map":{"nodot":"c"}})",
                            R"("importIni":{"path":"x.ini","map":{"a.b":"Not A Key"}})", R"("importIni":"x.ini")"}) {
        ModEntry b;
        check(parse_mod_manifest(std::string(R"({"id":"ams2","dll":"ams2.dll","source":"https://github.com/someone/ams2","license":"MIT",)") +
                                     bad + "}",
                                 b, error) &&
                  b.importPath.empty() && b.importMap.empty() && !b.importProblem.empty(),
              "import: a bad importIni is left out and said; the mod still reads");
    }
    check(parse_mod_settings(R"({"settings":[
            {"key":"gaze","type":"toggle"},{"key":"gaze2","type":"toggle"},{"key":"gaze3","type":"toggle","default":true},
            {"key":"mode","type":"choice","default":"fixed","options":[{"value":"fixed","label":"Fixed"},{"value":"eye","label":"Eye tracked"}]},
            {"key":"mode2","type":"choice","options":[{"value":"a"},{"value":"b"}]},
            {"key":"periphery","type":"slider","min":10,"max":100,"step":5,"default":50,"unit":"%"},
            {"key":"focus","type":"slider","min":10,"max":100,"step":5,"default":50},
            {"key":"count","type":"number","min":1,"max":8,"integer":true,"default":2},
            {"key":"sharp","type":"number","min":0,"max":1,"step":0.01,"default":0.5},
            {"key":"about","type":"text","label":"About","text":"x"}]})",
                             m.settings, error),
          "import: the mod's settings.json");
    const std::wstring standalone = (dir / L"game" / L"x64" / L"qvfr" / L"qvfr.ini").wstring();
    const std::string standaloneText = "[quad]\r\neye_tracking=true\r\nmode=Eye Tracked\r\nperiphery=37\r\nfocus=250\r\ncount= 3 \r\n"
                                       "note=hello\r\nbad_toggle=maybe\r\nbad_mode=c\r\n[dlss.v1]\r\nsharp=0.333\r\n";
    write_file(standalone, standaloneText);
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    write_file(ini, "[mods]\r\n[mod_ams2]\r\n");
    std::string value;
    check(mod_import_value(m.settings[0], L"ON", value) && value == "1" && mod_import_value(m.settings[0], L"no", value) &&
              value == "0" && !mod_import_value(m.settings[0], L"2", value),
          "import: a toggle from 1/0, true/false, on/off, yes/no");
    check(mod_import_value(m.settings[3], L"EYE", value) && value == "eye" && mod_import_value(m.settings[3], L"eye tracked", value) &&
              value == "eye" && !mod_import_value(m.settings[3], L"auto", value),
          "import: a choice by its value or label, any case");
    check(mod_import_value(m.settings[5], L"37", value) && value == "35" && !mod_import_value(m.settings[5], L"5", value) &&
              !mod_import_value(m.settings[5], L"37x", value),
          "import: a slider on its step, out of range or not a number refused");

    check(mod_import_due(ini, m), "import: due before the first launch");
    const std::vector<std::wstring> lines = import_mod_ini(ini, m, (dir / L"game").wstring());
    const ModValues v = mod_values(ini, L"ams2", m.settings);
    check(v.at("gaze") == "1" && v.at("mode") == "eye" && v.at("periphery") == "35" && v.at("count") == "3" &&
              v.at("sharp") == "0.33",
          "import: toggle, choice (by label), slider (on its step), number, a dotted section");
    check(v.at("focus") == "50" && v.at("gaze2") == "0" && v.at("gaze3") == "1" && v.at("mode2") == "a",
          "import: out of range, missing and unknown values leave the defaults");
    const auto said = [&](const wchar_t* what) {
        return std::any_of(lines.begin(), lines.end(), [&](const std::wstring& l) { return l.find(what) != std::wstring::npos; });
    };
    check(!lines.empty() && lines[0].find(L"5 of 10 settings") != std::wstring::npos && said(L"quad.focus -> focus skipped") &&
              said(L"quad.missing -> gaze2 skipped (not in the file)") && said(L"quad.note -> about skipped") &&
              said(L"\"maybe\"") && said(L"\"c\""),
          "import: what it took, and each skip said for the log");
    check(read_text(standalone) == standaloneText, "import: the standalone mod's ini is never written");
    check(!mod_import_due(ini, m) && import_mod_ini(ini, m, (dir / L"game").wstring()).empty(),
          "import: once (recorded), nothing on the next launch");
    write_mod_setting(ini, L"ams2", m.settings[0], "0");
    check(!mod_import_due(ini, m) && mod_values(ini, L"ams2", m.settings).at("gaze") == "0",
          "import: the player's own change since stays");
    write_file(ini, "[mods]\r\nams2_imported=1\r\n");
    check(mod_import_due(ini, m), "import: due again when [mod_ams2] holds none of the mapped settings");
    write_file(ini, "[mods]\r\n");
    ModEntry none = m;
    check(import_mod_ini(ini, none, (dir / L"elsewhere").wstring()).size() == 1 && mod_import_due(ini, none),
          "import: no file to read: said, not recorded (the next launch looks again)");
    fs::remove_all(dir, ec);
}

// This file's failed checks (test_util.h counts them per source file), added up by main.
int mods_failures() {
    return failures;
}

}  // namespace launcher_state_test_impl
