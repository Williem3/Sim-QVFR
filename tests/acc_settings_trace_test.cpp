// Offline check of ACC's settings resilience trace (games/acc/settings_trace.h, pass_classify.h), no device:
//   - ACC's graphics settings only from its files (menuSettings.json's two graphics blocks and texCap/texDDS/texMips,
//     vrSettings.json, GameUserSettings.ini's ScalabilityGroups and resolution/HDR keys, Engine.ini's three sections):
//     nothing else of them (driver names, server passwords, paths) in the snapshot line;
//   - a change to a graphics key found by the file watch and logged as one line; a change elsewhere in the file not;
//   - the ledger by windows (phase 3): its line at the first base pass, a tick every 5 s from a noisy sequence built
//     from the real run's numbers, the flapping field, a was, now line for the real break and not for the noise, and no
//     5 s of frames without a line; refusals, tone double claims, the self-check; the guided step script (the shipped
//     file, its clock, lines and tag); near misses at most 3 per key and epoch; the pass record line round trip;
//   - the fixes' hands-free A/B (acc_settings_ab_seconds): ON at the start, a flip every N seconds by the clock at the
//     frames' ends, one flip for a stall; captures at most one per 5 seconds, the dropped ones counted; the recognisers
//     with the settings resilience fixes on and off (R11G11B10 scene colour by identity, a 10-bit final target).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <windows.h>

#include "games/acc/pass_classify.h"
#include "games/acc/settings_trace.h"

namespace st = acc::settings_trace;
namespace pc = acc::pass_classify;
namespace fs = std::filesystem;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}
bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

std::string menu_json(const char* dlss, const char* shadows, const char* password) {
    return std::string("{\r\n"
                       "\t\"singlePlayerSeason\": {\"driverName\": \"Jane Racer\", \"carModel\": 31},\r\n"
                       "\t\"currentLanguage\": \"en\",\r\n"
                       "\t\"serverPasswords\": [ {\"server\": \"private league\", \"password\": \"") +
           password +
           "\"} ],\r\n"
           "\t\"graphicOptions\": {\r\n"
           "\t\t\"lastLoadedPresetName\": \"Epic\",\r\n"
           "\t\t\"resolution\": {\"x\": 2560, \"y\": 1440},\r\n"
           "\t\t\"dLSSEnable\": " + dlss + ",\r\n"
           "\t\t\"dLSSQuality\": 2,\r\n"
           "\t\t\"sharpen\": 0.5\r\n"
           "\t},\r\n"
           "\t\"texCap\": 0,\r\n"
           "\t\"texDDS\": 1,\r\n"
           "\t\"texMips\": 1,\r\n"
           "\t\"customGraphicOptions\": {\r\n"
           "\t\t\"shadowQuality\": " + shadows + ",\r\n"
           "\t\t\"volumetricFog\": 1,\r\n"
           "\t\t\"temporalUpsampling\": false\r\n"
           "\t},\r\n"
           "\t\"customDriverInfoNames\": [\"Jane\", \"Racer\"],\r\n"
           "\t\"lastFilter\": \"C:\\\\Users\\\\jane\\\\Documents\"\r\n"
           "}\r\n";
}

void spill(const fs::path& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << bytes;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    // ---- the files' graphics keys only ----
    const st::Settings menu = st::parse_menu_settings(menu_json("true", "3", "hunter2"));
    std::string line = st::snapshot_line(menu);
    check(menu.size() == 12 && menu.count("menu.graphicOptions.dLSSEnable") && menu.count("menu.customGraphicOptions.shadowQuality") &&
              menu.count("menu.graphicOptions.resolution.x") && menu.count("menu.texDDS"),
          "menuSettings.json: the two graphics blocks (and resolution's x, y) and texCap/texDDS/texMips: " +
              std::to_string(menu.size()) + " keys");
    check(!has(line, "Jane") && !has(line, "hunter2") && !has(line, "private league") && !has(line, "Users") &&
              !has(line, "currentLanguage") && !has(line, "singlePlayerSeason"),
          "nothing else of menuSettings.json in the snapshot (no driver name, server password, path, language)");
    std::printf("     sample: %s\n", line.c_str());
    {
        std::string bom = "\xEF\xBB\xBF" + menu_json("true", "3", "x");
        std::string utf16 = "\xFF\xFE";
        for (const char c : menu_json("true", "3", "x")) {
            utf16 += c;
            utf16 += '\0';
        }
        check(st::parse_menu_settings(bom) == menu && st::parse_menu_settings(utf16) == menu,
              "menuSettings.json read alike with a UTF-8 BOM and as UTF-16");
    }
    const st::Settings vr = st::parse_vr_settings("{\r\n\t\"mainMenuLayerDistance\": 150,\r\n\t\"hUDLayerSize\": 100,\r\n"
                                                  "\t\"spectatorScreenMode\": 1\r\n}");
    check(vr.size() == 3 && vr.at("vr.spectatorScreenMode") == "1", "vrSettings.json: every key (3)");
    const std::string gusText = "[ScalabilityGroups]\r\nsg.ShadingQuality=3\r\nsg.ShadowQuality=2\r\n"
                                "[/Script/Engine.GameUserSettings]\r\nbUseDynamicResolution=False\r\nResolutionSizeX=2560\r\n"
                                "ResolutionSizeY=1440\r\nbUseHDRDisplayOutput=False\r\nHDRDisplayOutputNits=1000\r\n"
                                "AudioQualityLevel=0\r\nLastCPUBenchmarkResult=-1.000000\r\nFullscreenMode=1\r\n"
                                "[Internationalization]\r\nCulture=en\r\n";
    const st::Settings gus = st::parse_game_user_settings(gusText);
    check(gus.size() == 8 && gus.count("gus.ScalabilityGroups.sg.ShadowQuality") && gus.count("gus.GameUserSettings.HDRDisplayOutputNits") &&
              !gus.count("gus.GameUserSettings.AudioQualityLevel") && !gus.count("gus.GameUserSettings.LastCPUBenchmarkResult"),
          "GameUserSettings.ini: ScalabilityGroups, the resolution/screen/HDR keys, nothing else (" + std::to_string(gus.size()) + ")");
    const st::Settings engine = st::parse_engine_ini("[Core.System]\r\nPaths=../../../Engine/Content\r\nPaths=C:/Users/jane\r\n"
                                                     "[SystemSettings]\r\nr.ScreenPercentage=100\r\n+r.Tonemapper.Sharpen=0.5\r\n"
                                                     "[ConsoleVariables]\r\nr.DefaultFeature.AntiAliasing=2\r\n");
    check(engine.size() == 3 && engine.count("engine.SystemSettings.r.Tonemapper.Sharpen") && !has(st::snapshot_line(engine), "Users"),
          "Engine.ini: SystemSettings and ConsoleVariables only (no Core.System paths)");

    // ---- changes ----
    {
        const st::Settings after = st::parse_menu_settings(menu_json("false", "1", "hunter3"));
        const std::vector<st::Change> d = st::diff(menu, after);
        std::string lines;
        for (const st::Change& c : d)
            lines += st::change_line(c, 1234) + "\n";
        check(d.size() == 2 && d[0].key == "menu.customGraphicOptions.shadowQuality" && d[0].before == "3" && d[0].after == "1" &&
                  d[1].key == "menu.graphicOptions.dLSSEnable" && !has(lines, "hunter"),
              "a diff: the two graphics keys changed (shadows 3 -> 1, DLSS true -> false), the password's change not seen");
        std::printf("     sample: %s", lines.c_str());
    }
    {  // the watch over real files: a change to a graphics key logged once, a change elsewhere not
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / L"simqvfr-acc-settings-trace-test";
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
        st::Files files;
        files.menu = (dir / L"menuSettings.json").wstring();
        files.vr = (dir / L"vrSettings.json").wstring();
        files.gameUser = (dir / L"GameUserSettings.ini").wstring();
        files.engine = (dir / L"missing-Engine.ini").wstring();
        spill(files.menu, menu_json("true", "3", "hunter2"));
        spill(files.vr, "{\"spectatorScreenMode\": 1}");
        spill(files.gameUser, gusText);
        st::clear_recent_lines();
        st::Watch w;
        w.start(files);
        const bool changedSame = w.poll(10, 5000);
        spill(files.menu, menu_json("true", "3", "a much longer password now"));  // not a graphics key
        const bool changedPassword = w.poll(11, 6100);
        spill(files.menu, menu_json("true", "10", "a much longer password now"));
        const bool tooSoon = w.poll(12, 6500);  // (once a second)
        const bool changedShadows = w.poll(13, 7200);
        const std::vector<std::string> log = st::recent_lines();
        int snapshots = 0, changes = 0, missing = 0;
        std::string changeLine;
        for (const std::string& l : log) {
            snapshots += has(l, "acc settings: snapshot") ? 1 : 0;
            missing += has(l, "acc settings: not read: Engine.ini") ? 1 : 0;
            if (has(l, "acc settings: changed")) {
                ++changes;
                changeLine = l;
            }
        }
        check(snapshots == 1 && missing == 1 && !changedSame && !changedPassword && !tooSoon && changedShadows && changes == 1 &&
                  changeLine == "acc settings: changed menu.customGraphicOptions.shadowQuality 3 to 10 (frame 13)",
              "the watch: one snapshot (Engine.ini said missing), the password's change ignored, the shadows' logged once: " + changeLine);
        fs::remove_all(dir, ec);
    }

    // ---- the ledger: by windows, never silent ----
    {
        // A noisy sequence built from the real run (2026-12-02 session-20261202-065916.log): 90 frames a second, per-eye
        // draws about 87 and outputs without a twin about 8 (each +-20% from frame to frame), a tone field that
        // alternates every frame (the tone pass's DrawRectangle recognised / NOT recognised 3,371 times each); at 15 s
        // the break of 07:12:25: outputs without a twin 19-26, per-eye draws 62.
        st::clear_recent_lines();
        st::set_step_tag("");
        st::WindowLedger ledger;
        uint32_t seed = 12345;
        const auto noisy = [&](double centre) {  // +-20%
            seed = seed * 1664525u + 1013904223u;
            const double u = (seed >> 8) / 16777216.0;
            return static_cast<uint64_t>(std::llround(centre * (0.8 + 0.4 * u)));
        };
        int first = 0, ticks = 0, changes = 0;
        for (int f = 0; f < 30 * 90; ++f) {
            const double ms = f * 1000.0 / 90;
            const bool broken = ms >= 15000;
            const std::vector<st::Field> fields = {
                st::count_field("base", noisy(300)), st::count_field("eyeDraws", noisy(broken ? 62 : 87)),
                st::count_field("skipNoTwin", broken ? 19 + (f % 8) : noisy(8)),
                st::exact_field("sceneColour", "R16G16B16A16_FLOAT(10)"),
                st::exact_field("toneOutputPass", f % 2 ? "1,1" : "1,0"), st::exact_field("fixes", "on")};
            const st::WindowLedger::Result r = ledger.frame(static_cast<uint64_t>(f), ms, true, fields);
            first += r.first ? 1 : 0;
            ticks += r.tick ? 1 : 0;
            changes += r.changed ? 1 : 0;
        }
        int frameLines = 0, tickLines = 0, flapLines = 0, wasLines = 0, wasBreak = 0;
        std::string flap, was, tick;
        for (const std::string& l : st::recent_lines()) {
            frameLines += l.rfind("acc pipeline: frame 0 ", 0) == 0 ? 1 : 0;
            if (l.rfind("acc pipeline: tick", 0) == 0) {
                ++tickLines;
                if (tick.empty())
                    tick = l;
            }
            if (l.rfind("acc pipeline: flapping toneOutputPass", 0) == 0) {
                ++flapLines;
                flap = l;
            }
            if (l.rfind("acc pipeline: was, now", 0) == 0) {
                ++wasLines;
                if (has(l, "skipNoTwin") && has(l, "eyeDraws")) {
                    ++wasBreak;
                    was = l;
                }
            }
        }
        check(first == 1 && frameLines == 1, "the ledger: its full line at the first frame with a base pass, nothing held");
        check(ticks >= 5 && tickLines == ticks && has(tick, "eyeDraws=") && has(tick, "toneOutputPass=1,") && has(tick, "/1,"),
              "the ledger: a tick every 5 s whatever the noise (" + std::to_string(ticks) + " in 30 s): " + tick);
        check(flapLines == ticks && has(flap, " x") && has(flap, "1,1") && has(flap, "1,0"),
              "the ledger: the alternating field logged as flapping in every window: " + flap);
        check(wasBreak >= 1 && wasLines <= 2 && changes == wasLines && !has(was, "toneOutputPass") && !has(was, " base "),
              "the ledger: was, now for the break (outputs without a twin up, per-eye draws down), not for +-20% noise "
              "or the steady flap (" + std::to_string(wasLines) + " lines): " + was);
        // Never silent: at 30 to 144 frames a second, with stalls, no base pass at all: every 5 s of frames (and one
        // frame) holds a ledger line.
        bool silent = false;
        std::string where;
        for (const double fps : {30.0, 45.0, 72.0, 90.0, 144.0}) {
            st::WindowLedger quiet;
            double ms = 123.4, lastLine = ms, longestFrame = 0;
            unsigned lines = 0;
            for (int f = 0; f < static_cast<int>(fps * 60); ++f) {
                const double step = (f % 500 == 250) ? 900.0 : 1000.0 / fps;  // a stall now and then
                ms += step;
                longestFrame = std::max(longestFrame, step);
                quiet.frame(static_cast<uint64_t>(f), ms, false, {st::count_field("base", 0), st::exact_field("views", "0,0")});
                if (quiet.lines() != lines) {
                    lines = quiet.lines();
                    lastLine = ms;
                } else if (ms - lastLine > st::WindowLedger::kWindowMs + longestFrame) {
                    silent = true;
                    where = std::to_string(fps) + " fps at frame " + std::to_string(f);
                }
            }
        }
        check(!silent, "the ledger cannot stay silent: every 5 s of frames holds a line (no base pass, stalls, 30-144 fps)" +
                           (where.empty() ? std::string() : ": silent at " + where));
        check(st::window_value("n", true, {"8", "10", "7", "9", "8"}, nullptr) == "8(7-10)" &&
                  st::window_value("n", true, {"4", "4"}, nullptr) == "4" &&
                  st::window_value("f", false, {"a", "a", "b", "b", "b"}, nullptr) == "b" &&
                  !st::window_differs(true, "87(70-104)", "80(66-99)") && st::window_differs(true, "87(70-104)", "62(50-74)") &&
                  st::window_differs(true, "8(6-10)", "22(19-26)") && st::window_differs(true, "0", "1") &&
                  !st::window_differs(true, "2", "3"),
              "a window's values: a count's median and range, an exact field's majority (one lasting change is no flap); "
              "counts differ by bucket or by more than 20% and 2");
        // the step tag on the ledger's lines
        st::clear_recent_lines();
        st::set_step_tag("step=7");
        st::WindowLedger tagged;
        for (int f = 0; f < 600; ++f)
            tagged.frame(static_cast<uint64_t>(f), f * 11.1, true, {st::count_field("base", 3)});
        bool allTagged = tagged.lines() > 0;
        for (const std::string& l : st::recent_lines())
            allTagged = allTagged && l.size() > 7 && l.compare(l.size() - 7, 7, " step=7") == 0;
        st::set_step_tag("");
        check(allTagged, "the ledger's lines carry the step (step=7)");
    }
    {  // refusals by their first failed test; tone claims per eye and frame
        st::Refusals r;
        for (int i = 0; i < 5; ++i)
            r.add("toneLike", true, nullptr);
        for (int i = 0; i < 3; ++i)
            r.add("toneLike", false, "final format");
        r.add("toneLike", false, "3D colour table");
        r.add("mask", false, "8-bit format");
        const std::vector<std::string> l = r.lines();
        check(l.size() == 2 && l[0] == "acc pipeline: refusals mask: claimed x0; 8-bit format x1" &&
                  l[1] == "acc pipeline: refusals toneLike: claimed x5; final format x3, 3D colour table x1",
              "refusals: every refusal counted by its first failed test, claims beside (" + (l.empty() ? std::string() : l.back()) + ")");
        st::ToneClaims t;
        for (int f = 0; f < 10; ++f) {  // eye 0 right; eye 1 a second (wrong) pass claimed besides the right one
            t.claim("eye-size", 0, "vp 0,0 2076x1666 target 4152x1666 B8G8R8A8_UNORM(87)", 1);
            t.claim("eye-size", 1, "vp 2076,0 2076x1666 target 4152x1666 B8G8R8A8_UNORM(87)", 1);
            t.claim("eye-size", 1, "vp 2076,0 2076x1666 target 4152x1666 B8G8R8A8_UNORM(87)", 0);
            t.frame_end();
        }
        const std::vector<std::string> c = t.lines();
        check(c.size() == 1 && t.double_claims() == 10 && has(c[0], "eye0 10 in 10 frames, eye1 20 in 10 frames, double claims 10") &&
                  has(c[0], "rect no x10"),
              "tone claims: a second claim of one eye in a frame is a double claim, with its viewport, target and rule: " +
                  (c.empty() ? std::string() : c[0]));
    }
    {  // the self-check
        std::string n;
        const std::string ok = st::self_check_line(14, 2, 90000, &n);
        std::string m;
        const std::string bad = st::self_check_line(0, 0, 90000, &m);
        check(ok == "acc pipeline: self-check OK: 14 ledger lines, 2 captures, 90000 near-miss checks evaluated" &&
                  bad.rfind("acc pipeline: self-check FAILED: no ledger line, no capture written", 0) == 0 &&
                  m == "no ledger line, no capture written",
              "the self-check: OK with ledger lines, a capture and checks; FAILED and why without (" + bad + ")");
    }
    {  // the guided step script: the shipped file, user-paced (phase 4), the lines and the tag
        std::string text, errors;
        if (std::ifstream in{SIM_QVFR_ACC_STEPS_FILE, std::ios::binary}; in)
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        const std::vector<st::Step> shipped = st::parse_steps(text, &errors);
        st::StepScript sc1;
        sc1.load(shipped);
        const auto req = st::parse_requires(text);
        bool reqOk = false;
        for (const auto& [k, v] : req)
            reqOk = reqOk || (k == "acc_cut_uv_rewrite" && v == "1");
        check(shipped.size() == 5 && errors.empty() && shipped[0].title == "Baseline" && !shipped[0].restore &&
                  !shipped[0].change && shipped[1].title == "Mirrors quality: lowest" && sc1.half_ms(2) == 20000 &&
                  shipped[2].title == "Effects: High" && shipped[3].title == "Effects: Mid" && shipped[4].title == "Effects: Low" &&
                  reqOk && req.size() >= 11,
              "the shipped steps file (accset7 launch 1): 5 steps, a baseline, Mirrors lowest with 20 s halves, Effects High, "
              "Mid, Low; its require line (" + std::to_string(shipped.size()) + " steps, " + std::to_string(req.size()) +
                  " required keys" + (errors.empty() ? std::string() : ", " + errors) + ")");
        {  // phase 8 (S1): the launch file's expected keys against what the session read
            st::Settings now;
            now["menu.customGraphicOptions.effectsQuality"] = "3";
            now["menu.customGraphicOptions.bloomLevel"] = "0.30000001192092896";
            now["gus.ScalabilityGroups.sg.ShadingQuality"] = "3";
            now["gus.ScalabilityGroups.sg.EffectsQuality"] = "0";
            const std::string expected = "# by acc-profiles.ps1\r\nlaunch=launch-1\r\nwritten=1796256853\r\n"
                                         "menu.customGraphicOptions.effectsQuality=3\r\nmenu.customGraphicOptions.bloomLevel=0.3000000119\r\n"
                                         "gus.ScalabilityGroups.sg.ShadingQuality=3\r\ngus.ScalabilityGroups.sg.EffectsQuality=(none)\r\n";
            size_t n = 0;
            long long at = 0;
            const std::vector<std::string> d = st::expected_differences(now, expected, &n, &at);
            check(n == 4 && at == 1796256853 && d.size() == 1 && d[0] == "gus.ScalabilityGroups.sg.EffectsQuality is 0 (wanted (none))",
                  "the launch's expected keys: accset6's leftover sg.EffectsQuality=0 named, numbers compared as numbers (" +
                      (d.empty() ? std::string("none") : d[0]) + ")");
            now.erase("gus.ScalabilityGroups.sg.EffectsQuality");
            check(st::expected_differences(now, expected).empty(), "the launch's expected keys: all as set up");
        }
        // the two other launches' files, beside it: a 30 s baseline (15 s fix ON, 15 s OFF), then two changes put back
        for (const char* name : {"acc-settings-steps-launch2.txt", "acc-settings-steps-launch3.txt"}) {
            std::string t, err;
            const std::string path = std::string(SIM_QVFR_ACC_STEPS_FILE).substr(0, std::string(SIM_QVFR_ACC_STEPS_FILE).rfind('/') + 1) + name;
            if (std::ifstream in{path, std::ios::binary}; in)
                t.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            const std::vector<st::Step> l = st::parse_steps(t, &err);
            st::StepScript sc;
            sc.load(l);
            check(l.size() == 3 && err.empty() && l[0].title == "Baseline" && !l[0].change && l[1].restore &&
                      l[2].restore && sc.half_ms(1) == 15000 && sc.half_ms(2) == 8000 && !st::parse_requires(t).empty(),
                  std::string("the steps file ") + name + ": 3 steps, a 30 s baseline (halves of 15 s) then two changes put back (" +
                      std::to_string(l.size()) + ")");
        }
        // which launch a session is, from its settings snapshot
        const auto plan = [](const char* dlss, const char* fsr, const char* taa, const char* skip) {
            st::Settings s;
            if (*dlss)
                s["menu.graphicOptions.dLSSEnable"] = dlss;
            s["menu.graphicOptions.aMDFSREnable"] = fsr;
            s["menu.graphicOptions.isAATemporal"] = taa;
            s["menu.skipIntroSequence"] = skip;
            return st::launch_of(s);
        };
        const st::LaunchPlan l1 = plan("true", "false", "false", "true"), l2 = plan("false", "false", "false", "true"),
                             l3 = plan("false", "true", "false", "true"), taa = plan("false", "false", "true", "true"),
                             both = plan("true", "true", "false", "true"), byHand = plan("true", "false", "false", "false"),
                             unread = plan("", "false", "false", "true");
        check(l1.number == 1 && l1.mismatch.empty() && l1.stepsFile == "acc-settings-steps.txt" && l1.doneText == "Quit ACC and run file 2" &&
                  l2.number == 2 && l2.condition == "DLSS off, FXAA" && l2.stepsFile == "acc-settings-steps-launch2.txt" &&
                  l3.number == 3 && l3.condition == "DLSS off, FSR" && l3.doneText == "Run 9 - Restore my ACC settings" &&
                  taa.number == 2 && taa.mismatch == "AA is TAA, not FXAA" && both.mismatch == "DLSS and FSR both on" &&
                  byHand.mismatch.find("numbered launch file") != std::string::npos && unread.mismatch == "ACC's settings not read",
              "the launches: DLSS on 1, DLSS off FXAA 2, FSR 3; settings not as intended named (" + taa.mismatch + "; " +
                  byHand.mismatch + ")");
        std::string bad;
        const std::vector<st::Step> some =
            st::parse_steps("# c\r\nA | do a\r\n30 | B | do b | norestore\r\nC\r\n2 | D | d\r\nE | e | sometimes\r\n", &bad);
        check(some.size() == 2 && some[1].waitSeconds == 30 && !some[1].restore && has(bad, "line 4") && has(bad, "line 5") &&
                  has(bad, "line 6"),
              "the steps file: comments skipped, a wait in front, bad lines named and left out (" + bad + ")");

        using K = st::StepScript::Kind;
        using H = st::StepScript::How;
        st::StepScript script;
        script.load({{20, "Base", "nothing", false, false}, {20, "A", "do a", true, true}, {20, "B", "do b", true, true},
                     {20, "C", "do c", false, true}});
        std::vector<std::pair<double, st::StepScript::Event>> events;
        std::string tags;
        bool fixesOk = true;
        const double fps = 90;
        // the user: changes A at 40 s (the trace sees it), puts it back at 65 s (seen); presses Ctrl+Alt+N for B at
        // 70 s, never puts B back (its wait passes); changes nothing for C (its wait passes)
        for (int f = 0; f < static_cast<int>(fps * 200); ++f) {
            const double ms = f * 1000.0 / fps;
            if (f == 90)  // on track at 1 s: the intro card 10 s, step 1 at 11 s
                script.on_track(ms);
            const bool seen = (f == static_cast<int>(40 * fps)) || (f == static_cast<int>(65 * fps));
            const bool key = f == static_cast<int>(70 * fps);
            for (const auto& e : script.tick(ms, seen, key))
                events.emplace_back(ms, e);
            if (tags.empty() || tags.substr(tags.rfind(' ') + 1) != script.tag())
                tags += " " + script.tag();
        }
        const auto at = [&](K k, int step) {
            for (const auto& [ms, e] : events)
                if (e.kind == k && e.step == step)
                    return ms;
            return -1.0;
        };
        const auto how = [&](K k, int step) {
            for (const auto& [ms, e] : events)
                if (e.kind == k && e.step == step)
                    return e.how;
            return H::kNone;
        };
        const auto soon = [](double a, double b) { return a >= b - 0.01 && a < b + 12; };  // (the next frame's end)
        // step 1 (nothing to change): halves at its card 11-19 ON, 19-27 OFF, no put-back; step 2 at 27 s waits for the
        // change (40 s), 40-48 ON, 48-56 OFF, put back at 56, seen at 65; step 3 at 65, key at 70, halves 70-86, put back
        // at 86, no change: 15 s, step 4 at 101, no change: 20 s, 121-137, no put-back: done at 137
        check(soon(at(K::kIntro, 0), 1000) && soon(at(K::kBegin, 1), 11000) && at(K::kChanged, 1) < 0 &&
                  soon(at(K::kCaptureOn, 1), 15000) && soon(at(K::kHalf, 1), 19000) && soon(at(K::kCaptureOff, 1), 23000) &&
                  at(K::kRestore, 1) < 0 && soon(at(K::kBegin, 2), 27000),
              "the step script: the intro card on track, a step with nothing to change runs its halves at its card, no put-back");
        check(soon(at(K::kChanged, 2), 40000) && how(K::kChanged, 2) == H::kSeen && soon(at(K::kHalf, 2), 48000) &&
                  soon(at(K::kRestore, 2), 56000) && soon(at(K::kPutBack, 2), 65000) && how(K::kPutBack, 2) == H::kSeen &&
                  soon(at(K::kBegin, 3), 65000),
              "the step script: waits for the change the trace sees, 8 s ON + 8 s OFF, waits for the put-back, next step at once");
        check(soon(at(K::kChanged, 3), 70000) && how(K::kChanged, 3) == H::kKey && soon(at(K::kRestore, 3), 86000) &&
                  soon(at(K::kPutBack, 3), 101000) && how(K::kPutBack, 3) == H::kTimeout && soon(at(K::kBegin, 4), 101000) &&
                  soon(at(K::kChanged, 4), 121000) && how(K::kChanged, 4) == H::kTimeout && at(K::kRestore, 4) < 0 &&
                  soon(at(K::kDone, 4), 137000) && script.done() && script.fixes_on(),
              "the step script: Ctrl+Alt+N moves a waiting step on, a put-back waits 15 s at most, a change 20 s; done after the last");
        (void)fixesOk;
        check(tags == " step=0 step=1 step=2 step=3 step=4 step=done", "the step tag:" + tags);
        // the fixes: OFF only in each step's second half
        st::StepScript h;
        h.load({{20, "A", "a", true, true}});
        h.on_track(0);
        h.tick(0);
        h.tick(10000, true);  // card at 10 s, the change seen at once
        const bool onFirst = h.fixes_on();
        h.tick(18100);
        const bool offSecond = !h.fixes_on();
        h.tick(26100);
        check(onFirst && offSecond && h.fixes_on() && h.waiting(), "the step script: the fixes ON, then OFF, then ON while it waits for the put-back");
        check(st::step_begin_line(3, 14, "Effects: Low", 1830) == "acc step: 3/14 begin Effects: Low (frame 1830)" &&
                  st::step_changed_line(3, 14, H::kSeen, 1900) == "acc step: 3/14 changed (the trace saw it) (frame 1900)" &&
                  st::step_restore_line(3, 14, 2190) == "acc step: 3/14 restore (frame 2190)" &&
                  st::step_put_back_line(3, 14, H::kKey, 2300) == "acc step: 3/14 put back (Ctrl+Alt+N) (frame 2300)" &&
                  st::step_done_line(14, 99000) == "acc step: done, 14 steps (frame 99000)",
              "the step script's log lines");
        st::StepScript stall;
        stall.load({{20, "A", "a", true, true}});
        stall.on_track(0);
        const size_t burst = stall.tick(500000).size();
        check(burst == 9 && stall.done() && stall.fixes_on(),
              "the step script: a long stall runs the missed phases in order by their waits and ends with the fixes ON (" +
                  std::to_string(burst) + " events)");
    }

    {  // near misses: 3 per key and epoch
        st::NearMisses n;
        int yes = 0;
        for (int i = 0; i < 10; ++i)
            yes += n.wanted(0, "mask", "8-bit format", "R10G10B10A2_UNORM(24)") ? 1 : 0;
        for (int i = 0; i < 10; ++i)
            yes += n.wanted(0, "mask", "8-bit format", "R16G16B16A16_FLOAT(10)") ? 1 : 0;
        for (int i = 0; i < 10; ++i)
            yes += n.wanted(1, "mask", "8-bit format", "R10G10B10A2_UNORM(24)") ? 1 : 0;
        check(yes == 9, "near misses: 3 lines per (recogniser, test, value) and epoch (" + std::to_string(yes) + " of 30)");
    }
    {  // captures: armed, due, done
        st::Captures c;
        c.arm(160);
        c.arm(160);
        c.arm(203);
        const bool ok = !c.due(159) && c.due(160) && c.any_from(161);
        c.done(160);
        check(ok && !c.due(160) && c.due(203) && !c.any_from(204), "captures: armed once, due at their frame, gone when done");
    }

    {  // the fixes' A/B: 20 s at 90 frames a second for 70 s
        st::AutoAb ab;
        int changes = 0;
        check(!ab.active() && ab.tick(1e9) == 0, "A/B: off until started (no flip)");
        ab.start(20, 1000);
        std::vector<std::pair<int, int>> flips;  // (frame, +1 on / -1 off)
        for (int f = 0; f < 70 * 90; ++f)
            if (const int t = ab.tick(1000 + f * 1000.0 / 90)) {
                flips.emplace_back(f, t);
                ++changes;
            }
        check(ab.active() && changes == 3 && flips[0] == std::make_pair(1800, -1) && flips[1] == std::make_pair(3600, 1) &&
                  flips[2] == std::make_pair(5400, -1) && !ab.fixes_on() && ab.flips() == 3,
              "A/B: ON at the start, OFF at 20 s (frame 1800), ON at 40 s, OFF at 60 s (" + std::to_string(changes) + " flips)");
        st::AutoAb late;
        late.start(20, 0);
        const int a = late.tick(95000), b = late.tick(95100), c = late.tick(114999), d = late.tick(115000);
        check(a == -1 && b == 0 && c == 0 && d == 1, "A/B: a 95 s stall flips once, the next flip a whole period after it");
        check(st::ab_line(true, 1800, 20, 2) == "acc pipeline: fixes ON (frame 1800); A/B every 20 s, flip 2" &&
                  st::ab_line(false, 3600, 20, 3).rfind("acc pipeline: fixes OFF (frame 3600)", 0) == 0,
              "A/B: its log lines (" + st::ab_line(true, 1800, 20, 2) + ")");
    }
    {  // captures at most one per 5 s, whatever armed them
        st::CaptureLimit limit;
        // at 90 fps: a flip's capture (frame 1860), the ledger change after it (1950, 1 s later), the marker (2000),
        // then one 6 s after the first (2400) and one right after that (2401)
        const bool first = limit.allow(1860, 1860 * 1000.0 / 90);
        const bool second = limit.allow(1950, 1950 * 1000.0 / 90);
        const bool third = limit.allow(2000, 2000 * 1000.0 / 90);
        const bool fourth = limit.allow(2400, 2400 * 1000.0 / 90);
        const bool fifth = limit.allow(2401, 2401 * 1000.0 / 90);
        check(first && !second && !third && fourth && !fifth && limit.dropped() == 3 && limit.last_frame() == 2400,
              "captures: one per 5 s (frames 1860 and 2400 taken; 1950, 2000, 2401 dropped)");
        const std::string l = st::capture_dropped_line(1950, 1860, 1000);
        check(l == "acc pipeline: capture frame 1950 dropped: at most one per 5 s, the last at frame 1860 1.0 s ago",
              "captures: the dropped one's log line (" + l + ")");
    }
    {  // a setting change's headset notice
        std::vector<st::Change> c = {{"menu.customGraphicOptions.shadowQuality", "3", "2"},
                                     {"menu.graphicOptions.dLSSEnable", "true", "false"}};
        check(st::settings_notice_lines(c) == "menu.customGraphicOptions.shadowQuality = 2\nmenu.graphicOptions.dLSSEnable = false",
              "a setting change's notice: key = new value, one line each");
        for (int i = 0; i < 5; ++i)
            c.push_back({"k" + std::to_string(i), "0", "1"});
        const std::string n = st::settings_notice_lines(c);
        check(std::count(n.begin(), n.end(), '\n') == 4 && has(n, "+3 more"), "a setting change's notice: four lines, then +N more");
    }

    // ---- the pass record line ----
    {
        pc::PassDesc p;
        p.index = 7;
        p.kind = pc::Kind::kDIinst;
        p.count = 9;
        p.instances = 2;
        p.vp[2] = 258;
        p.vp[3] = 96;
        p.rt[0] = {true, 2, 260, 99, 1, 10, 10, 1, pc::kSceneColour};
        p.rt[1] = {true, 2, 260, 99, 1, 28, 28, 1, 0};
        p.dsv = {true, 2, 260, 99, 1, 39, 40, 1, pc::kEyeDepth};
        p.srv[3] = {true, 3, 16, 12, 4, 10, 10, 1, 0};
        p.srv[5] = {true, 2, 100, 100, 1, 41, 41, 2, pc::kHzb};
        p.vsCb[1] = {8192, pc::kCbView};
        p.psCb[0] = {256, pc::kCbEyeW | pc::kCbEyeX1};
        p.depthEnable = p.depthWrite = true;
        p.depthFunc = 5;
        p.role = "base";
        const std::string l = pc::pass_line(p);
        pc::PassDesc q;
        const bool parsed = pc::parse_pass_line(l, q);
        check(parsed && pc::pass_line(q) == l && q.rt_count() == 2 && q.any_srv(pc::kHzb) && q.dsv.flags == pc::kEyeDepth &&
                  q.srv[3].d == 4 && q.psCb[0].flags == (pc::kCbEyeW | pc::kCbEyeX1),
              "a pass record line written and read back the same");
        std::printf("     sample: %s\n", l.c_str());
    }
    // ---- recognisers: their answers and refusals ----
    {
        pc::MaskFacts m{true, true, 1, true, false, DXGI_FORMAT_R10G10B10A2_UNORM};
        const pc::Verdict v = pc::mask(m, true);
        const pc::Verdict quiet = pc::mask(m);  // (no words made unless asked: the hot path)
        check(!v.yes && v.near_miss() && std::string(v.refusal.test) == "8-bit format" && v.refusal.got == "R10G10B10A2_UNORM(24)" &&
                  quiet.near_miss() && quiet.refusal.got.empty(),
              "the mask recogniser's near miss on a 10-bit target, with its words only when asked");
        pc::ScreenLightFacts l;
        l.level = 0;
        l.dsv = true;
        l.rtTop = 1;
        l.rt0 = true;
        l.count = 3;
        l.instances = 1;
        l.maskThisFrame = false;
        l.rt0Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        l.depthInput = true;
        const pc::Verdict s = pc::screen_light(l, true);
        check(!s.yes && s.failed == 2, "the sun light without this frame's mask: two tests failed (the mask drawn, the mask read): not a near miss");
        // the settings resilience fixes: scene colour R11G11B10_FLOAT by identity (acc_scene_colour_any_format)
        l.maskThisFrame = l.maskInput = true;
        l.rt0Format = DXGI_FORMAT_R11G11B10_FLOAT;
        l.targetIsScene = true;
        const pc::Verdict off = pc::screen_light(l, true);
        l.anyFormat = true;
        const pc::Verdict on = pc::screen_light(l, true);
        l.targetIsScene = false;
        const pc::Verdict notScene = pc::screen_light(l, true);
        check(off.near_miss() && std::string(off.refusal.test) == "scene colour format" && on.yes && notScene.near_miss(),
              "the sun light into R11G11B10 scene colour: refused without the fix, taken with it, refused when the target "
              "isn't the base pass's target 0");
        pc::TraceFacts t;
        t.rtTop = 1;
        t.rt0 = true;
        t.rt0Format = DXGI_FORMAT_R11G11B10_FLOAT;
        t.hzbInput = t.tallInput = true;
        const bool traceOff = pc::own_float_target(t) || pc::traces(t).yes;
        t.anyFormat = true;
        const bool traceOn = pc::own_float_target(t) && pc::traces(t).yes;
        t.targetIsSceneColour = true;
        check(!traceOff && traceOn && !pc::own_float_target(t), "a tracing pass into R11G11B10 of its own: taken with the fix only, never scene colour");
        pc::ToneFacts tone{true, 0, false, 1, true, true, DXGI_FORMAT_R10G10B10A2_UNORM, true, false, false, false};
        const pc::Verdict toneOff = pc::tone_like(tone, true);
        tone.anyFinal = true;
        const bool toneOn = pc::tone_like(tone).yes;
        tone.rt0Format = DXGI_FORMAT_R10G10B10A2_TYPELESS;
        const bool toneTypeless = pc::tone_like(tone).yes;
        tone.rt0Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        check(toneOff.near_miss() && toneOn && toneTypeless && !pc::tone_like(tone).yes,
              "the tone pass into a 10-bit final target: taken with acc_tone_any_final_format only (UNORM and typeless; 16-bit float never)");
        // phase 4: an 8-bit first input is a pass over the final image (FSR's render-size FXAA), refused with
        // acc_tone_single_claim; the no-gap pair and its right eye from the eye's own size; the right eye's DrawRectangle
        // reading a pair-wide colour at U = its x
        pc::ToneFacts fxaa{true, 0, false, 1, true, true, DXGI_FORMAT_B8G8R8A8_UNORM, true, false, false, true};
        fxaa.input8bit = true;
        const bool fxaaOff = pc::tone_like(fxaa).yes;
        fxaa.singleClaim = true;
        const pc::Verdict fxaaOn = pc::tone_like(fxaa, true);
        check(fxaaOff && !fxaaOn.yes && std::string(fxaaOn.refusal.test) == "scene colour input",
              "a tone-like pass reading an 8-bit image: taken before acc_tone_single_claim, refused with it");
        check(pc::no_gap_pair(6186, 2484, 3093, 2484) && !pc::no_gap_pair(6192, 2484, 3093, 2484) &&
                  pc::no_gap_pair(2 * 1825, 1466, 1825, 1466) && pc::no_gap_eye(3093, 0, 3093, 2484, 3093, 2484) == 1 &&
                  pc::no_gap_eye(0, 0, 3093, 2484, 3093, 2484) == 0 && pc::no_gap_eye(3096, 0, 3093, 2484, 3093, 2484) == -1,
              "the no-gap pair: two eyes wide exactly, at any size; the right eye at x = the eye's width");
        float rect[12] = {3093, 2484, 0, 0, 3093, 2484, 3093, 0, 1.0f / 3093, 1.0f / 2484, 1.0f / 6186, 1.0f / 2484};
        const bool rightOff = pc::tone_rect(rect, 3093, 2484, 6186, 2484);
        const bool rightOn = pc::tone_rect(rect, 3093, 2484, 6186, 2484, 3093);
        rect[6] = 0;
        rect[10] = 1.0f / 3093;
        check(!rightOff && rightOn && pc::tone_rect(rect, 3093, 2484, 3093, 2484, 3093),
              "the output tone pass's DrawRectangle: the right eye reading a pair-wide colour at U = its x taken with "
              "acc_tone_no_gap_target; the left eye's as before");
    }
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
